#include "kova/dev/native_ui_lifecycle_adapter.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <source_location>
#include <string>

namespace {

using namespace kova::dev;

void check(bool cond, std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

RefreshView html_view(std::string_view tag = "<p>ok</p>") {
    return RefreshView{
        .format = RefreshViewFormat::HtmlCss,
        .bytes = std::vector<uint8_t>(tag.begin(), tag.end()),
    };
}

RefreshGeneration make_gen(uint64_t g, const ArtifactContract& c) {
    RefreshGeneration rg;
    rg.generation = g;
    rg.contract = c;
    rg.view = html_view();
    rg.dispatch = std::make_shared<DispatchTable>();
    rg.island = std::make_shared<uint32_t>(1);
    return rg;
}

RefreshRequest make_path0_refresh(uint64_t g, const ArtifactContract& c) {
    return RefreshRequest{
        .generation = g,
        .contract = c,
        .view = html_view(),
    };
}

void test_deduplicated_click_and_late_async_rejection_with_code_keepalive() {
    AgentStreamSink sink([](std::string_view) {});
    DevIsolationController isolation(1, sink);
    ArtifactContract c1{
        .view_hir_digest = 101,
        .code_cgu_digest = 201,
        .state_layout_fingerprint = 301,
        .callback_sig_digest = 401,
        .capture_contract_digest = 501,
    };
    FastRefreshCoordinator coordinator(isolation, make_gen(1, c1));

    UiLifecycleBudget budget;
    budget.max_live_owners = 16;
    budget.max_in_flight_tasks = 2;
    budget.max_retained_retired_generations = 2;
    budget.queue_when_async_full = true;

    NativeUiLifecycleAdapter adapter(coordinator, budget);

    // Track whether generation-1 code unit is still loaded in memory!
    std::atomic<bool> gen1_code_alive{true};
    std::shared_ptr<const void> gen1_code_pin(
        reinterpret_cast<const void*>(0x1),
        [&](const void*) { gen1_code_alive.store(false); });

    const uint64_t search_box = adapter.mount_control(UiOwnerSpec{
        .stable_key = "search_input",
        .control_kind = "input",
        .schema_fingerprint = 301,
        .initializer_fingerprint = 11,
        .input_fingerprint = 1001,
        .initial_value = "v1_init",
        .synthetic_code_pin = gen1_code_pin,
    });
    check(search_box != 0);
    gen1_code_pin.reset(); // Adapter & any in-flight tasks now exclusively own gen1 keep-alive!
    check(gen1_code_alive.load());

    // 1. Repeated subscription binding MUST NOT cause a single click to fire twice,
    // and the superseded subscription's cleanup MUST run once!
    int click_executions = 0;
    int sub1_cleanups = 0;
    int sub2_cleanups = 0;
    check(adapter.bind_subscription(
              search_box, "click",
              [&](std::string_view) { click_executions += 10; },
              [&]() { sub1_cleanups += 1; }) != 0);
    check(adapter.bind_subscription(
              search_box, "click",
              [&](std::string_view) { click_executions += 1; },
              [&]() { sub2_cleanups += 1; }) != 0);
    check(sub1_cleanups == 1, "superseded subscription cleanup must execute immediately");
    check(adapter.dispatch_event(search_box, "click", "") == 1);
    check(click_executions == 1, "single click must execute exactly once, never twice");

    // 2. Start an async task in generation 1 whose cleanup reads gen1 code!
    uint64_t late_task_g1 = 0;
    bool g1_cleanup_saw_live_code = false;
    check(adapter.start_async_task(
              search_box,
              [&]() {
                  // Must still be alive during cleanup even after control moves to generation 2!
                  g1_cleanup_saw_live_code = gen1_code_alive.load();
              },
              &late_task_g1) == LifecycleBudgetStatus::Admitted);

    // Advance upstream FastRefreshCoordinator to generation 2 (Path 0 / compatible view refresh
    // followed by initializer change on search_box -> replaces control mount_epoch!).
    ArtifactContract c2 = c1;
    c2.view_hir_digest = 102;
    const auto rr = coordinator.refresh(make_path0_refresh(2, c2));
    check(bool(rr) && coordinator.active_generation() == 2);

    std::atomic<bool> gen2_code_alive{true};
    std::shared_ptr<const void> gen2_code_pin(
        reinterpret_cast<const void*>(0x2),
        [&](const void*) { gen2_code_alive.store(false); });

    const auto receipt_init = adapter.reconcile_owner_update(
        search_box, c1, nullptr,
        UiUpdateDescriptor{
            .new_contract = c2,
            .abi_compatible = true,
            .closure_capture_compatible = true,
            .metadata_known = true,
            .new_schema_fingerprint = 301,
            .new_initializer_fingerprint = 22, // Initializer changed!
            .new_initial_value = "v2_reinitialized",
            .new_synthetic_code_pin = gen2_code_pin,
        });
    gen2_code_pin.reset();
    check(receipt_init.action == UiCompatibilityAction::InitializerReset);
    check(receipt_init.state_reset && receipt_init.initializer_reapplied);
    check(sub2_cleanups == 1, "rebuild fence must unregister & clean up old subscription");
    check(adapter.control_value(search_box) == "v2_reinitialized");

    // Gen-1 code MUST STILL BE ALIVE because `late_task_g1` has not finished yet!
    check(gen1_code_alive.load(), "retired code must stay pinned while async closure/cleanup is pending");
    check(adapter.metrics().retained_retired_generations == 1);

    // Now `late_task_g1` arrives late: it MUST NOT overwrite `v2_reinitialized`,
    // its cleanup MUST run while gen1 code is still alive, and right after completion gen1 unloads!
    bool apply_called = false;
    const auto late_status = adapter.complete_async_task(
        late_task_g1, [&](std::string& val) {
            apply_called = true;
            val = "CORRUPTED_BY_STALE_GEN1";
        });
    check(late_status == AsyncDeliveryStatus::RejectedOwnerReplacedOrUnmounted);
    check(!apply_called && adapter.control_value(search_box) == "v2_reinitialized");
    check(g1_cleanup_saw_live_code, "task cleanup must execute before retired code lease releases");
    check(!gen1_code_alive.load(), "retired gen1 code lease must release once last task finishes");
    check(adapter.metrics().retained_retired_generations == 0);

    // 3. Input change rejection within the SAME generation + async queue budget enforcement!
    uint64_t t_a = 0, t_b = 0, t_c = 0;
    int clean_abc = 0;
    check(adapter.start_async_task(search_box, [&]() { ++clean_abc; }, &t_a) ==
          LifecycleBudgetStatus::Admitted);
    check(adapter.start_async_task(search_box, [&]() { ++clean_abc; }, &t_b) ==
          LifecycleBudgetStatus::Admitted);
    // 3rd concurrent async task hits max_in_flight_tasks=2 -> deterministically Queued!
    check(adapter.start_async_task(search_box, [&]() { ++clean_abc; }, &t_c) ==
          LifecycleBudgetStatus::Queued);
    check(adapter.metrics().in_flight_async_tasks == 2 &&
          adapter.metrics().queued_async_tasks == 1);

    // Mutate input fingerprint before t_a finishes -> t_a rejected with RejectedInputMismatch!
    check(adapter.update_owner_input(search_box, 2002));
    check(adapter.complete_async_task(t_a, [&](std::string& v) { v = "stale_query"; }) ==
          AsyncDeliveryStatus::RejectedInputMismatch);
    check(adapter.complete_async_task(t_b, [&](std::string& v) { v = "stale_query"; }) ==
          AsyncDeliveryStatus::RejectedInputMismatch);
    check(adapter.complete_async_task(t_c, [&](std::string& v) { v = "stale_query"; }) ==
          AsyncDeliveryStatus::RejectedInputMismatch);
    check(clean_abc == 3);

    // Valid async task matching current generation + mount_epoch + input commits cleanly!
    uint64_t t_ok = 0;
    check(adapter.start_async_task(search_box, []() {}, &t_ok) == LifecycleBudgetStatus::Admitted);
    check(adapter.complete_async_task(t_ok, [](std::string& v) { v = "fresh_query_result"; }) ==
          AsyncDeliveryStatus::Committed);
    check(adapter.control_value(search_box) == "fresh_query_result");
}

void test_executing_native_callback_keepalive_and_schema_compatibility_matrix() {
    AgentStreamSink sink([](std::string_view) {});
    DevIsolationController isolation(1, sink);
    ArtifactContract c1{10, 20, 30, 40, 50};
    FastRefreshCoordinator coordinator(isolation, make_gen(1, c1));
    NativeUiLifecycleAdapter adapter(coordinator);

    std::atomic<bool> gen1_alive{true};
    std::shared_ptr<const void> gen1_pin(
        reinterpret_cast<const void*>(0x11),
        [&](const void*) { gen1_alive.store(false); });

    const uint64_t slider = adapter.mount_control(UiOwnerSpec{
        .stable_key = "volume_slider",
        .control_kind = "slider",
        .schema_fingerprint = 30,
        .initializer_fingerprint = 1,
        .initial_value = "50",
        .synthetic_code_pin = gen1_pin,
    });
    gen1_pin.reset();

    bool cb_unregistered = false;
    bool code_alive_inside_active_frame_after_refresh = false;
    const uint64_t cb_id = adapter.register_native_callback(
        slider,
        [&](std::string_view) {
            // Re-entrantly advance generation & rebuild owner while this gen-1 callback stack frame is mid-flight!
            ArtifactContract c2 = c1;
            c2.view_hir_digest = 11;
            check(bool(coordinator.refresh(make_path0_refresh(2, c2))));
            const auto rec = adapter.reconcile_owner_update(
                slider, c1, nullptr,
                UiUpdateDescriptor{
                    .new_contract = c2,
                    .new_schema_fingerprint = 30,
                    .new_initializer_fingerprint = 1,
                });
            check(rec.action == UiCompatibilityAction::PreserveState);
            // Gen-1 code MUST remain alive for the duration of this executing callback frame!
            code_alive_inside_active_frame_after_refresh = gen1_alive.load();
        },
        [&]() { cb_unregistered = true; });
    check(cb_id != 0);

    check(adapter.invoke_native_callback(cb_id, "drag=75"));
    check(cb_unregistered, "owner update fence must unregister old native callback");
    check(code_alive_inside_active_frame_after_refresh,
          "executing native callback stack frame must keep retired code alive until return");
    check(!gen1_alive.load(), "retired code lease must release immediately after callback returns");
    check(!adapter.invoke_native_callback(cb_id, "drag=80"),
          "unregistered stale native callback must never fire again");

    // Verify upstream StateSnapshot -> StateSchema incompatible migration triggers LocalOwnerReset
    // rather than unsafe state migration, while ABI/unknown metadata triggers RestartRequired!
    StateSnapshot snap;
    StateSchema incompatible_schema;
    incompatible_schema.fields.push_back(StateSchemaField{
        .instance_key = InstanceKey{.component_id = 1},
        .declaring_type = "SliderState",
        .field_name = "required_new_field_without_default",
        .codec_id = 1,
        .required = true,
        .default_value = std::nullopt,
    });
    ArtifactContract c3 = c1;
    c3.view_hir_digest = 12;
    check(bool(coordinator.refresh(make_path0_refresh(3, c3))));
    const auto schema_rec = adapter.reconcile_owner_update(
        slider, c1, &snap,
        UiUpdateDescriptor{
            .new_contract = c3,
            .target_state_schema = incompatible_schema,
            .new_schema_fingerprint = 30,
            .new_initializer_fingerprint = 1,
            .new_initial_value = "50_reset",
        });
    check(schema_rec.action == UiCompatibilityAction::LocalOwnerReset);
    check(schema_rec.state_reset && adapter.control_value(slider) == "50_reset");

    const auto unknown_rec = adapter.reconcile_owner_update(
        slider, c3, nullptr,
        UiUpdateDescriptor{
            .new_contract = c3,
            .metadata_known = false,
        });
    check(unknown_rec.action == UiCompatibilityAction::RestartRequired);
}

void test_retired_code_budget_and_zero_unbounded_growth_over_100_updates() {
    AgentStreamSink sink([](std::string_view) {});
    DevIsolationController isolation(1, sink);
    ArtifactContract c{1, 1, 1, 1, 1};
    FastRefreshCoordinator coordinator(isolation, make_gen(1, c));

    UiLifecycleBudget budget;
    budget.max_live_owners = 8;
    budget.max_in_flight_tasks = 8;
    budget.max_retained_retired_generations = 2;

    NativeUiLifecycleAdapter adapter(coordinator, budget);
    const uint64_t btn = adapter.mount_control(UiOwnerSpec{
        .stable_key = "primary_btn",
        .control_kind = "button",
        .schema_fingerprint = 10,
        .initializer_fingerprint = 1,
        .initial_value = "ready",
    });
    check(btn != 0);

    // 100 consecutive update cycles (compatible + periodic explicit resets) -> zero unbounded resource growth!
    for (uint64_t g = 2; g <= 101; ++g) {
        ArtifactContract next_c = c;
        next_c.view_hir_digest = g;
        check(bool(coordinator.refresh(make_path0_refresh(g, next_c))));

        const bool periodic_reset = ((g % 25) == 0);
        const auto rec = adapter.reconcile_owner_update(
            btn, c, nullptr,
            UiUpdateDescriptor{
                .new_contract = next_c,
                .abi_compatible = true,
                .closure_capture_compatible = true,
                .metadata_known = true,
                .new_schema_fingerprint = 10,
                .new_initializer_fingerprint = 1,
                .new_initial_value = "reset_at_" + std::to_string(g),
                .explicit_reset = periodic_reset,
            });
        check(periodic_reset ? (rec.action == UiCompatibilityAction::LocalOwnerReset)
                             : (rec.action == UiCompatibilityAction::PreserveState));

        check(adapter.bind_subscription(btn, "click", [](std::string_view) {}, []() {}) != 0);
        check(adapter.bind_timer(btn, [](std::string_view) {}, []() {}) != 0);
        c = next_c;
    }

    const auto m = adapter.metrics();
    check(m.live_owners == 1);
    check(m.live_subscriptions == 1);
    check(m.live_timers == 1);
    check(m.in_flight_async_tasks == 0);
    check(m.retained_retired_generations == 0);
    check(adapter.reset_receipts().size() == 4, "4 explicit resets must be observable");

    // Pin 2 retired generations via hung async tasks -> 3rd update MUST return RestartRecommended
    // rather than forcibly unloading active retired code!
    uint64_t hung1 = 0, hung2 = 0;
    check(adapter.start_async_task(btn, []() {}, &hung1) == LifecycleBudgetStatus::Admitted);

    ArtifactContract c102 = c;
    c102.view_hir_digest = 102;
    check(bool(coordinator.refresh(make_path0_refresh(102, c102))));
    (void)adapter.reconcile_owner_update(btn, c, nullptr,
                                         UiUpdateDescriptor{.new_contract = c102,
                                                            .new_schema_fingerprint = 10,
                                                            .new_initializer_fingerprint = 1});
    check(adapter.start_async_task(btn, []() {}, &hung2) == LifecycleBudgetStatus::Admitted);

    ArtifactContract c103 = c102;
    c103.view_hir_digest = 103;
    check(bool(coordinator.refresh(make_path0_refresh(103, c103))));
    (void)adapter.reconcile_owner_update(btn, c102, nullptr,
                                         UiUpdateDescriptor{.new_contract = c103,
                                                            .new_schema_fingerprint = 10,
                                                            .new_initializer_fingerprint = 1});
    check(adapter.metrics().retained_retired_generations == 2);

    LifecycleBudgetStatus over_b = LifecycleBudgetStatus::Admitted;
    const auto over_rec = adapter.reconcile_owner_update(
        btn, c103, nullptr,
        UiUpdateDescriptor{.new_contract = c103,
                           .new_schema_fingerprint = 10,
                           .new_initializer_fingerprint = 1},
        &over_b);
    check(over_b == LifecycleBudgetStatus::RestartRecommended);
    check(over_rec.action == UiCompatibilityAction::RestartRequired);

    // Finish hung tasks -> retired leases drain back to 0!
    (void)adapter.complete_async_task(hung1, [](std::string&) {});
    (void)adapter.complete_async_task(hung2, [](std::string&) {});
    check(adapter.metrics().retained_retired_generations == 0);
}

} // namespace

int main() {
    test_deduplicated_click_and_late_async_rejection_with_code_keepalive();
    test_executing_native_callback_keepalive_and_schema_compatibility_matrix();
    test_retired_code_budget_and_zero_unbounded_growth_over_100_updates();
    std::cout << "kova_native_ui_lifecycle_adapter_tests: all checks passed\n";
    return 0;
}
