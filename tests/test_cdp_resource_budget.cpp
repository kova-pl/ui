#include "kova/common/json.hpp"
#include "kova/dev/cdp_resource_budget.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <string>

namespace {

using kova::common::Json;
using kova::common::JsonReader;
using namespace kova::dev;

void check(bool cond,
           std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

DevHostLaunchConfig make_cfg() {
    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_w2_budget_0001";
    cfg.worktree_root = "/tmp/kova_wt_w2_budget";
    cfg.app_name = "KovaBudgetApp";
    cfg.application_run_id = "run_w2_0001";
    cfg.source_revision = "rev_w2_1";
    cfg.build_identity = "bld_w2_0001";
    cfg.run_token = "tok_w2_secret_0001";
    cfg.pid = 42420;
    cfg.start_time_ns = 1'700'000'000'000'000'000LL;
    return cfg;
}

} // namespace

int main() {
    DevSession session(
        "wt_w2_budget_0001",
        "/tmp/kova_wt_w2_budget",
        "KovaBudgetApp",
        []() { return std::make_unique<HeadlessDevHostAdapter>(false); });
    std::string err;
    check(session.launch(make_cfg(), &err), "launch failed");

    CdpRouter router(session);
    HardResourceCaps caps;
    caps.max_windows = 4;
    caps.max_in_flight_requests = 2;
    caps.max_queue_depth = 1;
    caps.max_cached_frames_per_client = 3;
    caps.max_total_cached_frame_bytes = 10'000;
    caps.max_encode_concurrency = 1;
    caps.max_evidence_bytes = 50'000;

    SoftResourceBudgets soft;
    soft.soft_readback_budget_bytes = 4'000;

    CdpResourceBudgetManager budget_mgr(session, router, "tkt_kov355_ui_01", caps, soft);
    install_cdp_resource_budget_handlers(router, budget_mgr);

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string sid;
    const uint64_t ctl = router.connect_page_client(tid, "controller", &sid, &err);
    check(ctl != 0);

    int next_id = 1;
    auto call = [&](std::string method, std::string params = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            ctl,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. Honest ledger attribution to application_run_id + never claims arbitrary app heap hard limit
    const Json l0 = call("KovaDev.getResourceLedger").at("result");
    check(l0.at("worktreeId").text() == "wt_w2_budget_0001");
    check(l0.at("applicationRunId").text() == "run_w2_0001");
    check(l0.at("budgetTicketId").text() == "tkt_kov355_ui_01");
    check(!l0.at("hardArbitraryAppHeapLimitClaimed").flag());
    check(!l0.at("businessClockPaused").flag());
    const int64_t tick0 = l0.at("businessClockTicks").number<int64_t>().value_or(0);

    // 2. Full-rate admission -> Soft readback / idle downsample (business clock NEVER pauses!) -> Queue -> Hard-cap Reject
    const Json a1 = call("KovaDev.admitBudgetWork",
                         "{\"requiresEncoder\":true,\"estimatedReadbackBytes\":3000,\"allowQueue\":false}")
                        .at("result");
    check(a1.at("status").text() == "admitted_full_rate");
    check(a1.at("downsampleScalePct").number<int64_t>().value_or(0) == 100);
    const int64_t p1 = a1.at("permitId").number<int64_t>().value_or(0);
    check(p1 > 0);

    // Second request exceeds softReadbackBudgetBytes (3000 + 2500 > 4000) & idle -> DegradedDownsampled, clock keeps advancing!
    const Json a2 = call("KovaDev.admitBudgetWork",
                         "{\"requiresEncoder\":false,\"estimatedReadbackBytes\":2500,\"allowQueue\":false,\"clientIdle\":true}")
                        .at("result");
    check(a2.at("status").text() == "degraded_downsampled");
    check(a2.at("downsampleScalePct").number<int64_t>().value_or(0) == 50);
    check(!a2.at("businessClockPaused").flag());
    check(a2.at("businessClockTicks").number<int64_t>().value_or(0) > tick0);
    const int64_t p2 = a2.at("permitId").number<int64_t>().value_or(0);

    // Third request hits maxInFlightRequests=2; with allowQueue=true -> QueuedWithBackpressure
    const Json a3 = call("KovaDev.admitBudgetWork",
                         "{\"requiresEncoder\":false,\"estimatedReadbackBytes\":1000,\"allowQueue\":true}")
                        .at("result");
    check(a3.at("status").text() == "queued_with_backpressure");
    const int64_t p3 = a3.at("permitId").number<int64_t>().value_or(0);

    // Fourth request exceeds both maxInFlightRequests=2 and maxQueueDepth=1 -> deterministic -32008 rejection!
    const Json a4 = call("KovaDev.admitBudgetWork",
                         "{\"requiresEncoder\":false,\"estimatedReadbackBytes\":1000,\"allowQueue\":true}");
    check(a4.at("error").at("code").number<int64_t>().value_or(0) == -32008);

    // Release p1 -> p3 auto-promoted from queue!
    check(call("KovaDev.releaseBudgetWork", "{\"permitId\":" + std::to_string(p1) + "}")
              .at("result")
              .at("ok")
              .flag());
    (void)p2;
    (void)p3;

    // 3. Slow-client bounded frame eviction (maxCachedFramesPerClient = 3, maxTotalCachedFrameBytes = 10000)
    for (int f = 1; f <= 6; ++f) {
        const Json cf = call("KovaDev.cacheClientFrame",
                             "{\"frameId\":" + std::to_string(f) +
                                 ",\"frameBytes\":3000,\"textureEstimateBytes\":6000}")
                            .at("result");
        check(cf.at("retainedFrames").number<int64_t>().value_or(99) <= 3);
    }
    const Json l_mid = call("KovaDev.getResourceLedger").at("result");
    check(l_mid.at("usage").at("totalCachedFrames").number<int64_t>().value_or(99) <= 3);
    check(l_mid.at("usage").at("totalCachedFrameBytes").number<int64_t>().value_or(99999) <= 10'000);
    check(l_mid.at("usage").at("evictedSlowClientFrames").number<int64_t>().value_or(0) >= 3);

    // 4. Client disconnect immediately reclaims 100% of slow client's cached frames & permits!
    (void)router.disconnect_client(ctl);
    const auto after_disc = budget_mgr.ledger_snapshot();
    check(after_disc.total_cached_frames == 0);
    check(after_disc.total_cached_frame_bytes == 0);
    check(after_disc.in_flight_requests == 0);
    check(after_disc.queued_requests == 0);

    // 5. Anti-collateral ownership check: reject PID-reuse spoofing & sibling worktree instances!
    ProcessOwnershipCandidate reused_pid_cand{
        .worktree_id = "wt_w2_budget_0001",
        .application_run_id = "run_w2_0001",
        .pid = 42420,
        .start_time_ns = 1'700'000'050'000'000'000LL, // +50s start_time_ns -> PID reused!
        .run_token = "tok_w2_secret_0001",
    };
    check(budget_mgr.verify_process_ownership(reused_pid_cand) ==
          ReapOwnershipVerdict::RejectedPidReused);

    ProcessOwnershipCandidate sibling_wt_cand{
        .worktree_id = "wt_w2_sibling_9999",
        .application_run_id = "run_w2_sibling",
        .pid = 42420,
        .start_time_ns = 1'700'000'000'000'000'000LL,
        .run_token = "tok_w2_secret_0001",
    };
    const auto cross_rep = budget_mgr.reap_resources(CleanupTrigger::LeaseExpired, {}, &sibling_wt_cand);
    check(cross_rep.ownership_verdict == ReapOwnershipVerdict::RejectedCrossWorktreeOrRun);
    check(!cross_rep.process_signal_allowed);
    check(!cross_rep.lease_converged); // Our active session was NOT touched by a sibling reap!
    check(budget_mgr.ledger_snapshot().lease_active);

    // Reused PID on lease expiry converges local stale lease WITHOUT signaling the reused PID!
    const auto reused_rep = budget_mgr.reap_resources(CleanupTrigger::LeaseExpired, {}, &reused_pid_cand);
    check(reused_rep.ownership_verdict == ReapOwnershipVerdict::RejectedPidReused);
    check(!reused_rep.process_signal_allowed);
    check(!reused_rep.killed_by_process_name);
    check(reused_rep.lease_converged);

    // 6. Roll up run-attributed bill into JSONL ledger file
    const auto ledger_path = std::filesystem::temp_directory_path() / "kova_kov625_ledger.jsonl";
    std::error_code ec;
    std::filesystem::remove(ledger_path, ec);
    check(budget_mgr.append_ledger_jsonl(ledger_path.string()));
    std::ifstream lin(ledger_path);
    std::string line;
    check(static_cast<bool>(std::getline(lin, line)) && !line.empty());
    const Json bill = JsonReader(line).read();
    check(bill.at("schema").text() == "kova.ui.resource_ledger.v1");
    check(bill.at("applicationRunId").text() == "run_w2_0001");
    check(!bill.at("hardArbitraryAppHeapLimitClaimed").flag());
    std::filesystem::remove(ledger_path, ec);

    session.shutdown();
    std::cout << "[PASS] kova_cdp_resource_budget_tests (KOV-625)\n";
    return 0;
}
