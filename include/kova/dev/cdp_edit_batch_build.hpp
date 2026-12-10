#pragma once

#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kova::dev {

struct FrozenSnapshotFile {
    std::string relative_path;
    std::string content;
    std::string content_sha256;
};

struct EditBatchSubmitSpec {
    std::string batch_id;
    std::string trigger_kind = "explicit_agent_batch"; // explicit_agent_batch | file_watcher_debounced
    std::string expected_base_revision;
    std::vector<std::string> declared_files;
    // Optional inline snapshot overrides; any declared file absent here is read once from worktree_root.
    std::unordered_map<std::string, std::string> inline_contents;
    std::string resource_relative_path;
    std::string inline_resource_content;
    bool has_inline_resource = false;
    std::string target_triple = "native-host-v1";
    std::string abi_tag = "kova-ui-abi-v1";
    std::string config_fingerprint = "cfg_debug_fastlink_v1";
    bool is_checkpoint = false;
};

struct ArtifactCompletionSpec {
    uint64_t batch_seq = 0;
    std::string input_snapshot_digest;
    std::string build_identity;
    std::string worktree_id;
    std::string application_run_id;
    std::string target_triple = "native-host-v1";
    std::string abi_tag = "kova-ui-abi-v1";
    std::string writable_output_path;
    std::string foreign_writable_root;
    bool compile_ok = true;
    double compile_ms = 0.0;
    std::vector<std::string> diagnostics;
};

struct EditBatchTraceRecord {
    uint64_t batch_seq = 0;
    std::string batch_id;
    std::string trigger_kind = "explicit_agent_batch";
    bool is_checkpoint = false;
    std::string stage = "submitted"; // submitted|artifact_ready|artifact_loaded|frame_composed|coalesced_superseded|rejected
    std::string rejection_code;
    std::string diagnostic;

    std::string worktree_id;
    std::string application_run_id;
    std::string source_revision;
    std::string input_snapshot_digest;
    std::string resource_digest;
    std::string config_fingerprint;
    std::string target_triple;
    std::string abi_tag;
    std::string build_identity;
    std::string writable_output_path;

    std::vector<FrozenSnapshotFile> frozen_files;
    std::vector<std::string> compiler_diagnostics;

    double compile_ms = 0.0;
    double load_ms = 0.0;
    double compose_frame_ms = 0.0;
    bool frame_refreshed = false;
    uint64_t loaded_code_epoch = 0;
    uint64_t composed_frame_id = 0;
};

struct EditBatchLoadSummary {
    bool ok = true;
    size_t loaded_count = 0;
    size_t coalesced_count = 0;
    std::string active_source_revision;
    std::string active_build_identity;
    uint64_t active_code_epoch = 1;
    uint64_t composed_frame_id = 0;
    bool frame_refreshed = false;
    double total_load_ms = 0.0;
    double total_compose_frame_ms = 0.0;
};

// UI F1 (KOV-616): Multi-file edit-batch snapshot freezer, out-of-order & expected-base guard,
// cross-worktree writable artifact attribution gate, pending ordinary build coalescer,
// and decoupled compile vs compose stage tracer.
class CdpEditBatchBuildManager {
public:
    CdpEditBatchBuildManager(DevSession& session,
                             CdpObservationBarrierManager& barrier,
                             std::string host_target_triple = "native-host-v1",
                             std::string host_abi_tag = "kova-ui-abi-v1",
                             size_t max_trace_history = 32);

    // 1. Freezes multi-file + resource + config snapshot atomically and computes `source_revision`
    //    and `input_snapshot_digest` from the exact frozen bytes.
    EditBatchTraceRecord submit_edit_batch(const EditBatchSubmitSpec& spec);

    // 2. Binds compiler output (`BuildIdentity`, writable output path, target/ABI, run attribution)
    //    to a submitted batch; rejects stale/out-of-order completions, foreign writable outputs,
    //    or compile errors while keeping the last valid active build intact.
    //    NOTE: Never marks `frame_refreshed = true` at compile completion!
    EditBatchTraceRecord complete_build_artifact(const ArtifactCompletionSpec& spec);

    // 3. Coalesces ordinary non-checkpoint ready artifacts (`is_checkpoint = false`), loads
    //    surviving checkpoints + newest ready artifact into `DevSession`, and (only when
    //    `compose_frame = true`) advances the native frame barrier to record `compose_frame_ms`.
    EditBatchLoadSummary load_ready_batches(bool compose_frame,
                                            std::string_view target_id = {},
                                            std::string_view cdp_session_id = {});

    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    [[nodiscard]] std::vector<EditBatchTraceRecord> trace_history() const;
    [[nodiscard]] std::string active_source_revision() const;
    [[nodiscard]] std::string active_build_identity() const;
    [[nodiscard]] uint64_t highest_loaded_seq() const;

private:
    void sync_active_from_process_locked();
    void push_history_locked(const EditBatchTraceRecord& rec);

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpObservationBarrierManager& barrier_;
    std::string host_target_triple_;
    std::string host_abi_tag_;
    size_t max_trace_history_ = 32;

    uint64_t next_batch_seq_ = 1;
    uint64_t highest_loaded_seq_ = 0;
    std::string active_source_revision_;
    std::string active_build_identity_;

    std::unordered_map<uint64_t, EditBatchTraceRecord> batches_by_seq_;
    std::vector<uint64_t> ready_queue_;
    std::deque<EditBatchTraceRecord> trace_ring_;
};

// Installs KovaDev.{submitEditBatch,completeEditBatchArtifact,loadReadyEditBatches,getEditBatchBuildTrace}.
void install_cdp_edit_batch_build_handlers(CdpRouter& router,
                                           CdpEditBatchBuildManager& manager);

} // namespace kova::dev
