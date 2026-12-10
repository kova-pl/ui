#include "kova/dev/cdp_edit_batch_build.hpp"

#include "kova/common/sha256.hpp"

namespace {
constexpr int kCdpErrCapabilityUnsupported = -32001;
} // namespace

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace kova::dev {

namespace {

void append_json_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

std::string json_quote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    append_json_escaped(out, s);
    return out;
}

std::string format_double(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    return std::string(buf);
}

std::string sha256_str(std::string_view data) {
    return kova::common::sha256_hex(data);
}

bool read_exact_file_bytes(const std::filesystem::path& path, std::string& out_bytes) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out_bytes = ss.str();
    return true;
}

bool is_path_within(const std::filesystem::path& candidate, const std::filesystem::path& root) {
    if (candidate.empty() || root.empty()) return false;
    const auto norm_cand = candidate.lexically_normal().string();
    auto norm_root = root.lexically_normal().string();
    if (norm_root.size() > 1 && norm_root.back() == '/') {
        norm_root.pop_back();
    }
    if (norm_cand == norm_root) return true;
    return norm_cand.size() > norm_root.size() && norm_cand.starts_with(norm_root + "/");
}

std::string format_trace_record_json(const EditBatchTraceRecord& r) {
    std::string out = "{";
    out += "\"batchSeq\":" + std::to_string(r.batch_seq);
    out += ",\"batchId\":" + json_quote(r.batch_id);
    out += ",\"triggerKind\":" + json_quote(r.trigger_kind);
    out += ",\"isCheckpoint\":" + std::string(r.is_checkpoint ? "true" : "false");
    out += ",\"stage\":" + json_quote(r.stage);
    out += ",\"rejectionCode\":" + json_quote(r.rejection_code);
    out += ",\"diagnostic\":" + json_quote(r.diagnostic);
    out += ",\"worktreeId\":" + json_quote(r.worktree_id);
    out += ",\"applicationRunId\":" + json_quote(r.application_run_id);
    out += ",\"sourceRevision\":" + json_quote(r.source_revision);
    out += ",\"inputSnapshotDigest\":" + json_quote(r.input_snapshot_digest);
    out += ",\"resourceDigest\":" + json_quote(r.resource_digest);
    out += ",\"configFingerprint\":" + json_quote(r.config_fingerprint);
    out += ",\"targetTriple\":" + json_quote(r.target_triple);
    out += ",\"abiTag\":" + json_quote(r.abi_tag);
    out += ",\"buildIdentity\":" + json_quote(r.build_identity);
    out += ",\"writableOutputPath\":" + json_quote(r.writable_output_path);
    out += ",\"compileMs\":" + format_double(r.compile_ms);
    out += ",\"loadMs\":" + format_double(r.load_ms);
    out += ",\"composeFrameMs\":" + format_double(r.compose_frame_ms);
    out += ",\"frameRefreshed\":" + std::string(r.frame_refreshed ? "true" : "false");
    out += ",\"compileCompleteMeansFrameRefreshed\":false";
    out += ",\"loadedCodeEpoch\":" + std::to_string(r.loaded_code_epoch);
    out += ",\"composedFrameId\":" + std::to_string(r.composed_frame_id);
    out += ",\"frozenFileCount\":" + std::to_string(r.frozen_files.size());
    out += ",\"frozenFiles\":[";
    for (size_t i = 0; i < r.frozen_files.size(); ++i) {
        if (i > 0) out += ",";
        out += "{\"relativePath\":" + json_quote(r.frozen_files[i].relative_path) +
               ",\"contentSha256\":" + json_quote(r.frozen_files[i].content_sha256) +
               ",\"byteLength\":" + std::to_string(r.frozen_files[i].content.size()) + "}";
    }
    out += "],\"compilerDiagnostics\":[";
    for (size_t i = 0; i < r.compiler_diagnostics.size(); ++i) {
        if (i > 0) out += ",";
        out += json_quote(r.compiler_diagnostics[i]);
    }
    out += "]}";
    return out;
}

} // namespace

CdpEditBatchBuildManager::CdpEditBatchBuildManager(DevSession& session,
                                                   CdpObservationBarrierManager& barrier,
                                                   std::string host_target_triple,
                                                   std::string host_abi_tag,
                                                   size_t max_trace_history)
    : session_(session),
      barrier_(barrier),
      host_target_triple_(std::move(host_target_triple)),
      host_abi_tag_(std::move(host_abi_tag)),
      max_trace_history_(std::max<size_t>(4, max_trace_history)) {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_active_from_process_locked();
}

void CdpEditBatchBuildManager::sync_active_from_process_locked() {
    auto* proc = session_.active_process();
    if (!proc) return;
    if (active_source_revision_.empty()) {
        active_source_revision_ = proc->config().source_revision;
    }
    if (active_build_identity_.empty()) {
        active_build_identity_ = proc->config().build_identity;
    }
}

void CdpEditBatchBuildManager::push_history_locked(const EditBatchTraceRecord& rec) {
    trace_ring_.push_back(rec);
    while (trace_ring_.size() > max_trace_history_) {
        trace_ring_.pop_front();
    }
}

EditBatchTraceRecord CdpEditBatchBuildManager::submit_edit_batch(const EditBatchSubmitSpec& spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_active_from_process_locked();

    EditBatchTraceRecord rec;
    rec.batch_seq = next_batch_seq_++;
    rec.batch_id = spec.batch_id.empty() ? ("batch_" + std::to_string(rec.batch_seq)) : spec.batch_id;
    rec.trigger_kind =
        spec.trigger_kind.empty() ? "explicit_agent_batch" : spec.trigger_kind;
    rec.is_checkpoint = spec.is_checkpoint;
    rec.config_fingerprint = spec.config_fingerprint;
    rec.target_triple = spec.target_triple;
    rec.abi_tag = spec.abi_tag;
    rec.frame_refreshed = false;

    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        rec.stage = "rejected";
        rec.rejection_code = "NO_ACTIVE_PROCESS";
        rec.diagnostic = "DevSession has no active ready process";
        push_history_locked(rec);
        return rec;
    }
    rec.worktree_id = proc->config().worktree_id;
    rec.application_run_id = proc->config().application_run_id;

    // 1. Expected-base optimistic concurrency check (prevents stale Agent batches overwriting newer edits)
    if (!spec.expected_base_revision.empty() &&
        spec.expected_base_revision != active_source_revision_) {
        rec.stage = "rejected";
        rec.rejection_code = "EXPECTED_BASE_MISMATCH";
        rec.diagnostic = "expected base '" + spec.expected_base_revision +
                         "' != active source revision '" + active_source_revision_ + "'";
        push_history_locked(rec);
        return rec;
    }

    // 2. Multi-file completeness & atomic single-read snapshot freeze
    if (spec.declared_files.empty()) {
        rec.stage = "rejected";
        rec.rejection_code = "INCOMPLETE_MULTI_FILE_BATCH";
        rec.diagnostic = "declared_files must not be empty";
        push_history_locked(rec);
        return rec;
    }

    std::vector<std::string> sorted_paths = spec.declared_files;
    std::sort(sorted_paths.begin(), sorted_paths.end());
    sorted_paths.erase(std::unique(sorted_paths.begin(), sorted_paths.end()), sorted_paths.end());
    if (sorted_paths.size() != spec.declared_files.size()) {
        rec.stage = "rejected";
        rec.rejection_code = "INCOMPLETE_MULTI_FILE_BATCH";
        rec.diagnostic = "duplicate entries in declared_files";
        push_history_locked(rec);
        return rec;
    }

    const std::filesystem::path wt_root(proc->config().worktree_root);
    for (const auto& rel : sorted_paths) {
        if (rel.empty() || std::filesystem::path(rel).is_absolute() || rel.find("..") != std::string::npos) {
            rec.stage = "rejected";
            rec.rejection_code = "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED";
            rec.diagnostic = "declared file escapes worktree_root: " + rel;
            push_history_locked(rec);
            return rec;
        }
        std::string bytes;
        auto it = spec.inline_contents.find(rel);
        if (it != spec.inline_contents.end()) {
            bytes = it->second;
        } else {
            if (!read_exact_file_bytes(wt_root / rel, bytes)) {
                rec.stage = "rejected";
                rec.rejection_code = "INCOMPLETE_MULTI_FILE_BATCH";
                rec.diagnostic = "missing declared file in multi-file edit batch: " + rel;
                push_history_locked(rec);
                return rec;
            }
        }
        // Detect explicitly incomplete half-written file markers during file-watcher debounce
        if (bytes.find("<<<KOV_PARTIAL_WRITE_IN_PROGRESS>>>") != std::string::npos) {
            rec.stage = "rejected";
            rec.rejection_code = "INCOMPLETE_MULTI_FILE_BATCH";
            rec.diagnostic = "partial multi-file write in progress: " + rel;
            push_history_locked(rec);
            return rec;
        }
        FrozenSnapshotFile ff;
        ff.relative_path = rel;
        ff.content_sha256 = sha256_str(bytes);
        ff.content = std::move(bytes);
        rec.frozen_files.push_back(std::move(ff));
    }

    // 3. Freeze resource input snapshot (if any) from the exact same point in time
    std::string res_bytes;
    if (spec.has_inline_resource) {
        res_bytes = spec.inline_resource_content;
    } else if (!spec.resource_relative_path.empty()) {
        if (std::filesystem::path(spec.resource_relative_path).is_absolute() ||
            spec.resource_relative_path.find("..") != std::string::npos ||
            !read_exact_file_bytes(wt_root / spec.resource_relative_path, res_bytes)) {
            rec.stage = "rejected";
            rec.rejection_code = "INCOMPLETE_MULTI_FILE_BATCH";
            rec.diagnostic = "missing or out-of-worktree resource input: " + spec.resource_relative_path;
            push_history_locked(rec);
            return rec;
        }
    }
    rec.resource_digest =
        (spec.has_inline_resource || !spec.resource_relative_path.empty())
            ? ("res_" + sha256_str(spec.resource_relative_path + ":" + res_bytes).substr(0, 24))
            : "res_none";

    // 4. Compute canonical `source_revision` and `input_snapshot_digest` strictly from the frozen bytes
    std::string src_manifest;
    for (const auto& f : rec.frozen_files) {
        src_manifest += f.relative_path + ":" + f.content_sha256 + "\n";
    }
    rec.source_revision = "src_" + sha256_str(src_manifest).substr(0, 24);

    const std::string full_action_input =
        src_manifest + "|res=" + rec.resource_digest + "|triple=" + rec.target_triple +
        "|abi=" + rec.abi_tag + "|cfg=" + rec.config_fingerprint;
    rec.input_snapshot_digest = "inp_" + sha256_str(full_action_input).substr(0, 32);
    rec.stage = "submitted";
    rec.diagnostic = "frozen multi-file snapshot ready for incremental compile";

    batches_by_seq_[rec.batch_seq] = rec;
    push_history_locked(rec);
    return rec;
}

EditBatchTraceRecord CdpEditBatchBuildManager::complete_build_artifact(
    const ArtifactCompletionSpec& spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_active_from_process_locked();

    auto it = batches_by_seq_.find(spec.batch_seq);
    if (it == batches_by_seq_.end()) {
        EditBatchTraceRecord miss;
        miss.batch_seq = spec.batch_seq;
        miss.stage = "rejected";
        miss.rejection_code = "UNKNOWN_BATCH_SEQ";
        miss.diagnostic = "batch_seq was never submitted or already purged";
        push_history_locked(miss);
        return miss;
    }

    EditBatchTraceRecord& rec = it->second;
    rec.compile_ms = std::max(0.0, spec.compile_ms);
    rec.compiler_diagnostics = spec.diagnostics;
    rec.writable_output_path = spec.writable_output_path;
    rec.frame_refreshed = false; // Compile completion NEVER implies frame refresh!

    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        rec.stage = "rejected";
        rec.rejection_code = "NO_ACTIVE_PROCESS";
        rec.diagnostic = "no active ready process during artifact completion";
        push_history_locked(rec);
        return rec;
    }

    // 1. Verify input_snapshot_digest matches the frozen snapshot (zero TOCTOU mismatch!)
    if (!spec.input_snapshot_digest.empty() &&
        spec.input_snapshot_digest != rec.input_snapshot_digest) {
        rec.stage = "rejected";
        rec.rejection_code = "SNAPSHOT_DIGEST_MISMATCH";
        rec.diagnostic = "compiler read mutated bytes instead of frozen input_snapshot_digest";
        push_history_locked(rec);
        return rec;
    }

    // 2. Verify `(worktree_id, application_run_id)` run attribution
    const std::string eff_wt = spec.worktree_id.empty() ? rec.worktree_id : spec.worktree_id;
    const std::string eff_run =
        spec.application_run_id.empty() ? rec.application_run_id : spec.application_run_id;
    if (eff_wt != proc->config().worktree_id || eff_run != proc->config().application_run_id) {
        rec.stage = "rejected";
        rec.rejection_code = "RUN_ATTRIBUTION_MISMATCH";
        rec.diagnostic = "artifact attributed to foreign worktree_id or application_run_id";
        push_history_locked(rec);
        return rec;
    }

    // 3. Verify target triple & ABI compatibility
    if (spec.target_triple != host_target_triple_ || spec.abi_tag != host_abi_tag_) {
        rec.stage = "rejected";
        rec.rejection_code = "TARGET_OR_ABI_MISMATCH";
        rec.diagnostic = "artifact target_triple/abi_tag incompatible with running dev host";
        push_history_locked(rec);
        return rec;
    }

    // 4. Verify writable output path isolation (two worktrees MUST NEVER consume each other's writable outputs!)
    if (!spec.writable_output_path.empty()) {
        const std::filesystem::path out_p(spec.writable_output_path);
        if (!spec.foreign_writable_root.empty() &&
            is_path_within(out_p, std::filesystem::path(spec.foreign_writable_root))) {
            rec.stage = "rejected";
            rec.rejection_code = "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED";
            rec.diagnostic = "writable output path resides inside foreign worktree writable dir";
            push_history_locked(rec);
            return rec;
        }
        const bool in_wt =
            !proc->config().worktree_root.empty() &&
            is_path_within(out_p, std::filesystem::path(proc->config().worktree_root));
        const bool in_prof =
            !proc->config().profile_dir.empty() &&
            is_path_within(out_p, std::filesystem::path(proc->config().profile_dir).parent_path());
        if (!in_wt && !in_prof) {
            rec.stage = "rejected";
            rec.rejection_code = "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED";
            rec.diagnostic =
                "writable output path is outside owned worktree_root and run namespace";
            push_history_locked(rec);
            return rec;
        }
    }

    // 5. Compile failure -> keep previous active build untouched and surface structured diagnostics
    if (!spec.compile_ok) {
        rec.stage = "rejected";
        rec.rejection_code = "COMPILE_FAILED";
        rec.diagnostic = spec.diagnostics.empty()
                             ? "incremental build failed; keeping previous valid build"
                             : spec.diagnostics.front();
        push_history_locked(rec);
        return rec;
    }

    // 6. Out-of-order completion guard: an older batch MUST NEVER overwrite an already-loaded newer batch!
    if (rec.batch_seq <= highest_loaded_seq_) {
        rec.stage = "rejected";
        rec.rejection_code = "SUPERSEDED_OLDER_BATCH";
        rec.diagnostic = "out-of-order build completion seq=" + std::to_string(rec.batch_seq) +
                         " <= highest_loaded_seq=" + std::to_string(highest_loaded_seq_);
        push_history_locked(rec);
        return rec;
    }

    // Also supersede any OLDER non-checkpoint ready batches sitting in ready_queue_ if a newer batch is ready
    rec.build_identity =
        spec.build_identity.empty()
            ? ("bld_" + sha256_str(rec.input_snapshot_digest).substr(0, 24))
            : spec.build_identity;
    rec.stage = "artifact_ready";
    rec.rejection_code.clear();
    rec.diagnostic = "artifact compiled and attributed; awaiting host load & frame composition";

    if (std::find(ready_queue_.begin(), ready_queue_.end(), rec.batch_seq) == ready_queue_.end()) {
        ready_queue_.push_back(rec.batch_seq);
        std::sort(ready_queue_.begin(), ready_queue_.end());
    }
    push_history_locked(rec);
    return rec;
}

EditBatchLoadSummary CdpEditBatchBuildManager::load_ready_batches(
    bool compose_frame,
    std::string_view target_id,
    std::string_view cdp_session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_active_from_process_locked();

    EditBatchLoadSummary summary;
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        summary.ok = false;
        return summary;
    }

    // Filter ready_queue_ strictly to batches > highest_loaded_seq_
    std::vector<uint64_t> candidates;
    for (uint64_t seq : ready_queue_) {
        if (seq <= highest_loaded_seq_) continue;
        auto it = batches_by_seq_.find(seq);
        if (it != batches_by_seq_.end() && it->second.stage == "artifact_ready") {
            candidates.push_back(seq);
        }
    }
    ready_queue_.clear();

    if (candidates.empty()) {
        summary.active_source_revision = active_source_revision_;
        summary.active_build_identity = active_build_identity_;
        summary.active_code_epoch = proc->code_epoch();
        summary.composed_frame_id = proc->frame_id();
        summary.frame_refreshed = false;
        return summary;
    }

    std::string eff_tid(target_id);
    if (eff_tid.empty() && !proc->live_windows().empty()) {
        eff_tid = proc->live_windows().front().target_id;
    }

    // Coalesce ordinary non-checkpoint intermediate batches; preserve checkpoints + final batch!
    std::vector<uint64_t> to_load;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const uint64_t seq = candidates[i];
        auto& rec = batches_by_seq_.at(seq);
        const bool is_last = (i + 1 == candidates.size());
        if (!rec.is_checkpoint && !is_last) {
            rec.stage = "coalesced_superseded";
            rec.diagnostic = "ordinary pending build coalesced into newer ready batch";
            rec.frame_refreshed = false;
            summary.coalesced_count += 1;
            push_history_locked(rec);
        } else {
            to_load.push_back(seq);
        }
    }

    for (uint64_t seq : to_load) {
        auto& rec = batches_by_seq_.at(seq);
        const auto t_load0 = std::chrono::steady_clock::now();
        proc->apply_in_place_code_epoch(rec.source_revision, rec.build_identity, {});
        const auto t_load1 = std::chrono::steady_clock::now();
        rec.load_ms = std::chrono::duration<double, std::milli>(t_load1 - t_load0).count();
        rec.loaded_code_epoch = proc->code_epoch();
        rec.stage = "artifact_loaded";
        rec.frame_refreshed = false; // Loaded into process != composed frame yet!
        rec.diagnostic = "artifact loaded into active run; awaiting native frame composition";

        highest_loaded_seq_ = std::max(highest_loaded_seq_, seq);
        active_source_revision_ = rec.source_revision;
        active_build_identity_ = rec.build_identity;
        summary.loaded_count += 1;
        summary.total_load_ms += rec.load_ms;
        push_history_locked(rec);

        if (compose_frame && !eff_tid.empty()) {
            const auto t_comp0 = std::chrono::steady_clock::now();
            PendingBuildBatch pb{
                .source_revision = rec.source_revision,
                .build_identity = rec.build_identity,
                .is_checkpoint = rec.is_checkpoint,
            };
            const auto milestones =
                barrier_.publish_build_burst({pb}, eff_tid, cdp_session_id, 3, 0);
            const auto t_comp1 = std::chrono::steady_clock::now();
            rec.compose_frame_ms =
                std::chrono::duration<double, std::milli>(t_comp1 - t_comp0).count();
            if (!milestones.empty() && milestones.back().status == "ready") {
                rec.stage = "frame_composed";
                rec.frame_refreshed = true;
                rec.loaded_code_epoch = milestones.back().code_epoch;
                rec.composed_frame_id = milestones.back().frame_id;
                rec.diagnostic = "native frame composed and verified at observation barrier";
            }
            summary.total_compose_frame_ms += rec.compose_frame_ms;
            push_history_locked(rec);
        }
    }

    summary.active_source_revision = active_source_revision_;
    summary.active_build_identity = active_build_identity_;
    summary.active_code_epoch = proc->code_epoch();
    summary.composed_frame_id = proc->frame_id();
    summary.frame_refreshed = compose_frame && !eff_tid.empty() &&
                              batches_by_seq_.at(to_load.back()).frame_refreshed;
    return summary;
}

std::vector<EditBatchTraceRecord> CdpEditBatchBuildManager::trace_history() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {trace_ring_.begin(), trace_ring_.end()};
}

std::string CdpEditBatchBuildManager::active_source_revision() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_source_revision_;
}

std::string CdpEditBatchBuildManager::active_build_identity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_build_identity_;
}

uint64_t CdpEditBatchBuildManager::highest_loaded_seq() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return highest_loaded_seq_;
}

CdpDomainHandlerResult CdpEditBatchBuildManager::handle_kovadev_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.submitEditBatch") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        EditBatchSubmitSpec spec;
        spec.batch_id = ctx.params.at("batchId").text();
        spec.trigger_kind = ctx.params.at("triggerKind").text("explicit_agent_batch");
        spec.expected_base_revision = ctx.params.at("expectedBaseRevision").text();
        if (ctx.params.at("declaredFiles").is_array()) {
            for (const auto f : ctx.params.at("declaredFiles").items()) {
                spec.declared_files.push_back(f.text());
            }
        }
        if (ctx.params.at("inlineFiles").is_array()) {
            for (const auto item : ctx.params.at("inlineFiles").items()) {
                spec.inline_contents[item.at("relativePath").text()] = item.at("content").text();
            }
        }
        spec.resource_relative_path = ctx.params.at("resourceRelativePath").text();
        if (ctx.params.at("inlineResourceContent").is_string()) {
            spec.has_inline_resource = true;
            spec.inline_resource_content = ctx.params.at("inlineResourceContent").text();
        }
        spec.target_triple = ctx.params.at("targetTriple").text(host_target_triple_);
        spec.abi_tag = ctx.params.at("abiTag").text(host_abi_tag_);
        spec.config_fingerprint =
            ctx.params.at("configFingerprint").text("cfg_debug_fastlink_v1");
        spec.is_checkpoint = ctx.params.at("isCheckpoint").flag();

        const auto rec = submit_edit_batch(spec);
        return {.handled = true, .ok = true, .result_json = format_trace_record_json(rec)};
    }

    if (ctx.method == "KovaDev.completeEditBatchArtifact") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        ArtifactCompletionSpec spec;
        spec.batch_seq = ctx.params.at("batchSeq").number<uint64_t>().value_or(0);
        spec.input_snapshot_digest = ctx.params.at("inputSnapshotDigest").text();
        spec.build_identity = ctx.params.at("buildIdentity").text();
        spec.worktree_id = ctx.params.at("worktreeId").text();
        spec.application_run_id = ctx.params.at("applicationRunId").text();
        spec.target_triple = ctx.params.at("targetTriple").text(host_target_triple_);
        spec.abi_tag = ctx.params.at("abiTag").text(host_abi_tag_);
        spec.writable_output_path = ctx.params.at("writableOutputPath").text();
        spec.foreign_writable_root = ctx.params.at("foreignWritableRoot").text();
        spec.compile_ok =
            !ctx.params.at("compileOk").is_bool() || ctx.params.at("compileOk").flag();
        spec.compile_ms = ctx.params.at("compileMs").number<double>().value_or(0.0);
        if (ctx.params.at("diagnostics").is_array()) {
            for (const auto d : ctx.params.at("diagnostics").items()) {
                spec.diagnostics.push_back(d.text());
            }
        }
        const auto rec = complete_build_artifact(spec);
        return {.handled = true, .ok = true, .result_json = format_trace_record_json(rec)};
    }

    if (ctx.method == "KovaDev.loadReadyEditBatches") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        const bool compose_frame =
            !ctx.params.at("composeFrame").is_bool() || ctx.params.at("composeFrame").flag();
        const auto sum = load_ready_batches(compose_frame, ctx.target_id, ctx.cdp_session_id);
        std::string out = "{";
        out += "\"ok\":" + std::string(sum.ok ? "true" : "false");
        out += ",\"loadedCount\":" + std::to_string(sum.loaded_count);
        out += ",\"coalescedCount\":" + std::to_string(sum.coalesced_count);
        out += ",\"activeSourceRevision\":" + json_quote(sum.active_source_revision);
        out += ",\"activeBuildIdentity\":" + json_quote(sum.active_build_identity);
        out += ",\"activeCodeEpoch\":" + std::to_string(sum.active_code_epoch);
        out += ",\"composedFrameId\":" + std::to_string(sum.composed_frame_id);
        out += ",\"frameRefreshed\":" + std::string(sum.frame_refreshed ? "true" : "false");
        out += ",\"totalLoadMs\":" + format_double(sum.total_load_ms);
        out += ",\"totalComposeFrameMs\":" + format_double(sum.total_compose_frame_ms);
        out += "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    if (ctx.method == "KovaDev.getEditBatchBuildTrace") {
        const auto hist = trace_history();
        std::string out = "{";
        out += "\"activeSourceRevision\":" + json_quote(active_source_revision());
        out += ",\"activeBuildIdentity\":" + json_quote(active_build_identity());
        out += ",\"highestLoadedSeq\":" + std::to_string(highest_loaded_seq());
        out += ",\"compileCompleteMeansFrameRefreshed\":false";
        out += ",\"trace\":[";
        for (size_t i = 0; i < hist.size(); ++i) {
            if (i > 0) out += ",";
            out += format_trace_record_json(hist[i]);
        }
        out += "]}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    return {.handled = false};
}

void install_cdp_edit_batch_build_handlers(CdpRouter& router,
                                           CdpEditBatchBuildManager& manager) {
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
