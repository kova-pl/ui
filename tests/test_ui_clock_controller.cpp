#include "kova_client.hpp"

#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <string_view>

namespace {

// Measure the clock in the Kova program so compilation and startup stay outside
// the non-blocking sanity bound. Both imports resolve to this checkout's sources.
constexpr std::string_view program = R"KOVA(
import std.collections.{Vec}
import std.sync.{Completion}
import std.task.{TaskMgr}
import std.time.{Instant}
import x.ui.clock
import x.ui.controller

fn test_seekable_clock() {
    let clock = SeekableClock.create(100)
    defer clock.destroy()
    let fired = Vec[u64].with_capacity(5)
    defer fired.destroy()
    let canceled = clock.schedule(2, || assert_msg(false, "canceled timer fired"))
    clock.cancel(canceled)
    let later_canceled = clock.schedule(50, || assert_msg(false, "timer canceled by callback fired"))
    let _ = clock.schedule(25, || fired.push(clock.now_ms()))
    let _ = clock.schedule(10, || {
        fired.push(1)
        clock.cancel(later_canceled)
        let _ = clock.schedule(0, || fired.push(3))
        let _ = clock.schedule(5, || fired.push(clock.now_ms()))
    })
    let _ = clock.schedule(10, || {
        assert_eq(clock.now_ms(), 110 as u64)
        fired.push(2)
    })

    let start = Instant.now()
    clock.advance(9)
    assert_eq(fired.len(), 0)
    clock.advance(1)
    assert_eq(fired.len(), 3)
    assert_eq(fired.index_get(0), 1 as u64)
    assert_eq(fired.index_get(1), 2 as u64)
    assert_eq(fired.index_get(2), 3 as u64)
    assert_eq(clock.settle(10), 10 as u64)
    assert_eq(clock.now_ms(), 120 as u64)
    assert_eq(fired.index_get(3), 115 as u64)
    assert(!clock.is_quiescent())
    assert_eq(clock.settle(100), 5 as u64)
    assert_eq(fired.len(), 5)
    assert_eq(fired.index_get(4), 125 as u64)
    assert(clock.is_quiescent())
    assert_eq(clock.settle(100), 0 as u64)
    assert_msg(start.elapsed_ns() < 5000000000, "virtual clock operations took at least 5 s")
}

@no_suspend fn schedule_zero_chain(clock: SeekableClock, fired: Vec[u64]) {
    let _ = clock.schedule(0, || {
        let _ = fired.set(0, fired.index_get(0) + 1)
        schedule_zero_chain(clock, fired)
    })
}

fn test_zero_delay_settle_is_bounded() {
    let clock = SeekableClock.create(7)
    defer clock.destroy()
    let fired = Vec[u64].with_capacity(1)
    defer fired.destroy()
    fired.push(0)
    schedule_zero_chain(clock, fired)

    assert_eq(clock.settle(0), 0 as u64)
    assert_eq(clock.now_ms(), 7 as u64)
    assert(fired.index_get(0) > 0)
    assert(!clock.is_quiescent())
}

fn test_settle_after_capped_advance() {
    let clock = SeekableClock.create(100)
    defer clock.destroy()
    let mut scheduled: u64 = 0
    while scheduled < 513 {
        let _ = clock.schedule(5, || {})
        scheduled += 1
    }

    clock.advance(10)
    assert_eq(clock.now_ms(), 110 as u64)
    assert(!clock.is_quiescent())

    assert_eq(clock.settle(0), 0 as u64)
    assert_eq(clock.now_ms(), 110 as u64)
    assert(clock.is_quiescent())
}

fn test_film_and_lease() {
    let clock = SeekableClock.create(40)
    defer clock.destroy()
    let lease = ApprovalLease.start()
    assert(ApprovalLease.with_max_age(0).is_expired())

    let samples = Vec[u64].with_capacity(4)
    defer samples.destroy()
    let fired = Vec[u64].with_capacity(1)
    defer fired.destroy()
    let _ = clock.schedule(6, || fired.push(clock.now_ms()))
    clock.film(10, 4, |relative: u64| {
        assert_eq(clock.now_ms(), 40 + relative)
        assert_eq(fired.len(), if relative < 6 { 0 } else { 1 })
        samples.push(relative)
    })
    assert_eq(samples.len(), 4)
    assert_eq(samples.index_get(0), 0 as u64)
    assert_eq(samples.index_get(1), 4 as u64)
    assert_eq(samples.index_get(2), 8 as u64)
    assert_eq(samples.index_get(3), 10 as u64)
    assert_eq(fired.index_get(0), 46 as u64)

    clock.advance(300000)
    assert(!lease.is_expired())
    let _ = clock.schedule(300000, || {})
    assert_eq(clock.settle(300000), 300000 as u64)
    assert(!lease.is_expired())
    clock.film(300000, 300000, |_: u64| {})
    assert(!lease.is_expired())
}

fn test_system_clock() {
    let clock = SystemFrameClock.create(1000)
    defer clock.destroy()
    let fired = Vec[u64].with_capacity(1)
    defer fired.destroy()
    let _ = clock.schedule(10, || fired.push(clock.now_ms()))
    clock.on_frame(1009)
    assert(fired.is_empty())
    clock.on_frame(1012)
    assert_eq(fired.len(), 1)
    assert_eq(fired.index_get(0), 1012 as u64)
    clock.on_frame(1000)
    assert_eq(clock.now_ms(), 1012 as u64)
}

@pure @no_alloc @no_suspend
fn validate_value(value: i64, change: ChangeMeta) -> Result[void, String] {
    if value < 0 {
        return Err("value must be nonnegative")
    }
    if value == 1 && change.committed {
        return Err("first change must be transient")
    }
    return Ok(void)
}

fn expect_source(actual: ChangeSource, expected: ChangeSource) {
    match expected {
        .Keyboard => assert(actual == ChangeSource.Keyboard),
        .Agent(expected_turn) => match actual {
            .Agent(turn_id) => assert_eq(turn_id, expected_turn),
            _ => assert_msg(false, "agent source was lost"),
        },
        _ => assert_msg(false, "unexpected test source"),
    }
}

fn apply_after_suspension(
    tasks: TaskMgr,
    controller: Controller[i64],
    source: ChangeSource,
    value: i64,
    unmount_before_resume: bool,
) {
    let started = Completion.create()
    defer started.destroy()
    let resume = Completion.create()
    defer resume.destroy()
    let change = ChangeMeta {
        source: source, reason: ChangeReason.ActionResolved, committed: value != 1,
    }

    tasks.spawn(move || {
        with (UI_CHANGE_SOURCE: change.source) {
            started.complete()
            // The other task can signal resume only after this task yields
            // the sole worker in wait().
            resume.wait() catch |_| { assert_msg(false, "resume failed") }
            let scoped = ChangeMeta.from_current(change.reason, change.committed)
            expect_source(scoped.source, change.source)
            with (UI_CHANGE_SOURCE: ChangeSource.Programmatic) {
                match controller.apply_change(value, change) {
                    Ok(_) => assert(!unmount_before_resume),
                    Err(message) => {
                        assert(unmount_before_resume)
                        assert_eq(message, "unmounted")
                    },
                }
            }
        }
    }) catch |_| { assert_msg(false, "could not spawn action") }
    tasks.spawn(move || {
        started.wait() catch |_| { assert_msg(false, "action did not start") }
        if unmount_before_resume {
            controller.unmount()
        }
        resume.complete()
    }) catch |_| { assert_msg(false, "could not spawn resumer") }
    assert(tasks.join(0))
}

fn test_controller() {
    let tasks = TaskMgr.local(2)
    defer tasks.destroy()
    let delivered = Vec[ChangeMeta].with_capacity(2)
    defer delivered.destroy()
    let controller = Controller[i64].create(0, Some(validate_value),
        Some(|_: i64, change: ChangeMeta| delivered.push(change)))
    defer controller.destroy()

    let keyboard = ChangeSource.Keyboard
    let agent = ChangeSource.Agent { turn_id: 987 }
    let rejected = ChangeMeta { source: keyboard, reason: ChangeReason.InputChange }
    match controller.apply_change(-1, rejected) {
        Ok(_) => assert_msg(false, "invalid value was accepted"),
        Err(message) => assert_eq(message, "value must be nonnegative"),
    }
    assert_eq(controller.value(), 0)
    assert(delivered.is_empty())

    apply_after_suspension(tasks, controller, keyboard, 1, false)
    assert_eq(controller.value(), 1)
    assert_eq(delivered.len(), 1)
    assert_eq(delivered.index_get(0).reason, ChangeReason.ActionResolved)
    assert(!delivered.index_get(0).committed)
    expect_source(delivered.index_get(0).source, keyboard)

    apply_after_suspension(tasks, controller, agent, 2, false)
    assert_eq(controller.value(), 2)
    assert_eq(delivered.len(), 2)
    assert(delivered.index_get(1).committed)
    expect_source(delivered.index_get(1).source, agent)

    apply_after_suspension(tasks, controller, agent, -1, true)
    assert_eq(controller.value(), 2)
    assert_eq(delivered.len(), 2)
}

fn main() {
    test_seekable_clock()
    test_zero_delay_settle_is_bounded()
    test_settle_after_capped_advance()
    test_film_and_lease()
    test_system_clock()
    test_controller()
}
)KOVA";

constexpr std::string_view invalid_validator = R"KOVA(
import x.ui.controller

fn impure(value: i64, change: ChangeMeta) -> Result[void, String] {
    println(value)
    return Ok(void)
}

fn main() {
    let _ = Controller[i64].create(0, Some(impure), None)
}
)KOVA";

bool require_fragments(std::string_view source, std::string_view name,
                       std::initializer_list<std::string_view> fragments) {
    bool valid = true;
    for (const auto fragment : fragments) {
        if (source.find(fragment) != std::string_view::npos) continue;
        std::cerr << name << " is missing expected contract `" << fragment << "`\n";
        valid = false;
    }
    return valid;
}

bool validate_source_contracts(const std::filesystem::path& root) {
    using kova::ui_tool::read_file;
    const auto ui = root / "x" / "ui";
    const auto clock = read_file(ui / "clock.kova");
    const auto controller = read_file(ui / "controller.kova");

    bool valid = true;
    valid = require_fragments(clock, "x/ui/clock.kova", {
        "pub trait UiClock",
        "pub struct SystemFrameClock",
        "pub struct SeekableClock",
        "pub fn advance(self, delta_ms: u64)",
        "pub fn settle(self, max_budget_ms: u64) -> u64",
        "pub fn is_quiescent",
        "pub fn film(",
        "pub struct ApprovalLease",
        "MAX_CALLBACKS_PER_DRIVE",
    }) && valid;
    valid = require_fragments(controller, "x/ui/controller.kova", {
        "pub enum ChangeSource",
        "pub enum ChangeReason",
        "pub struct ChangeMeta",
        "pub type ValidateFn[T]",
        "pub struct Controller[T]",
        "pub fn create(",
        "pub fn apply_change(",
        "pub fn unmount(",
        "UI_CHANGE_SOURCE",
    }) && valid;
    valid = require_fragments(program, "clock/controller fixture", {
        "import x.ui.clock",
        "import x.ui.controller",
        "test_seekable_clock()",
        "test_zero_delay_settle_is_bounded()",
        "test_settle_after_capped_advance()",
        "test_controller()",
    }) && valid;
    return valid;
}

}  // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    using kova::ui_tool::run_process;
    using kova::ui_tool::ScratchDirectory;
    using kova::ui_tool::write_file;

    if (argc < 2 || argc > 3) return 1;
    const fs::path source_root = argv[1];
    if (!validate_source_contracts(source_root)) return 1;

    const fs::path compiler = argc == 3 ? argv[2] : fs::path{};
    if (compiler.empty() || compiler.string().ends_with("-NOTFOUND")) {
        std::cout << "Kova source contract checks passed; set KOVA_UI_KOVA_BIN "
                     "to run the clock/controller behavior checks.\n";
        return 0;
    }
    if (!fs::is_regular_file(compiler)) {
        std::cerr << "The configured Kova compiler does not exist: " << compiler << '\n';
        return 1;
    }

    const fs::path sources = source_root / "x" / "ui";
    const ScratchDirectory fixture;
    const fs::path modules = fixture.path() / "x" / "ui";
    fs::create_directories(modules);
    for (const auto name : {"clock.kova", "controller.kova"}) {
        fs::copy_file(sources / name, modules / name);
    }

    write_file(fixture.path() / "positive.kova", program);
    const auto result = run_process(compiler, {"run", "positive.kova"}, fixture.path());
    if (result.status != 0) {
        std::cerr << result.out << result.err;
        return 1;
    }

    write_file(fixture.path() / "negative.kova", invalid_validator);
    const auto rejected = run_process(compiler, {"check", "negative.kova"}, fixture.path());
    if (rejected.status == 0 || rejected.err.find("E0729") == std::string::npos) {
        std::cerr << "Expected an effect error for the impure validator.\n" << rejected.out << rejected.err;
        return 1;
    }
    return 0;
}
