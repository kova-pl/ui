#include "kova/dev/native_ui_lifecycle_adapter.hpp"

#include <algorithm>
#include <utility>

namespace kova::dev {

NativeUiLifecycleAdapter::NativeUiLifecycleAdapter(FastRefreshCoordinator& coordinator,
                                                   UiLifecycleBudget budget)
    : coordinator_(coordinator), budget_(budget) {}

NativeUiLifecycleAdapter::~NativeUiLifecycleAdapter() {
    std::vector<CleanupHook> cleanups;
    std::vector<std::shared_ptr<CodeKeepAlive>> pins;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<uint64_t> ids;
        ids.reserve(owners_.size());
        for (const auto& [id, _] : owners_) {
            ids.push_back(id);
        }
        for (uint64_t id : ids) {
            fence_and_purge_owner_attachments_locked(id, cleanups, pins);
        }
        owners_.clear();
        for (auto& [_, task] : async_tasks_) {
            if (task.cleanup) {
                cleanups.push_back(std::move(task.cleanup));
                pins.push_back(std::move(task.keep_alive));
            }
        }
        async_tasks_.clear();
    }
    for (size_t i = 0; i < cleanups.size(); ++i) {
        if (cleanups[i]) {
            cleanups[i]();
            std::lock_guard<std::mutex> lock(mutex_);
            total_cleanups_executed_ += 1;
        }
        pins[i].reset();
    }
}

void NativeUiLifecycleAdapter::gc_retired_generations_locked() {
    for (auto it = retired_generation_pins_.begin(); it != retired_generation_pins_.end();) {
        if (it->second.expired()) {
            it = retired_generation_pins_.erase(it);
        } else {
            ++it;
        }
    }
}

void NativeUiLifecycleAdapter::fence_and_purge_owner_attachments_locked(
    uint64_t owner_id,
    std::vector<CleanupHook>& deferred_cleanups,
    std::vector<std::shared_ptr<CodeKeepAlive>>& pins) {
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
        if (it->owner_id == owner_id) {
            if (it->cleanup) {
                deferred_cleanups.push_back(std::move(it->cleanup));
                pins.push_back(std::move(it->keep_alive));
            }
            it = subscriptions_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = timers_.begin(); it != timers_.end();) {
        if (it->owner_id == owner_id) {
            if (it->cleanup) {
                deferred_cleanups.push_back(std::move(it->cleanup));
                pins.push_back(std::move(it->keep_alive));
            }
            it = timers_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = callbacks_.begin(); it != callbacks_.end();) {
        if (it->owner_id == owner_id) {
            if (it->cleanup) {
                deferred_cleanups.push_back(std::move(it->cleanup));
                pins.push_back(std::move(it->keep_alive));
            }
            it = callbacks_.erase(it);
        } else {
            ++it;
        }
    }
}

uint64_t NativeUiLifecycleAdapter::mount_control(UiOwnerSpec spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (owners_.size() >= budget_.max_live_owners) {
        return 0;
    }
    const uint64_t gen = coordinator_.active_generation();
    const uint64_t oid = next_owner_id_++;
    const uint64_t mepoch = next_mount_epoch_++;

    auto ka = std::make_shared<CodeKeepAlive>();
    ka->generation = gen;
    ka->library_lease = std::move(spec.code_lease);
    ka->synthetic_pin = std::move(spec.synthetic_code_pin);

    OwnerRecord rec{
        .owner_id = oid,
        .mount_epoch = mepoch,
        .generation = gen,
        .stable_key = std::move(spec.stable_key),
        .control_kind = std::move(spec.control_kind),
        .schema_fingerprint = spec.schema_fingerprint,
        .initializer_fingerprint = spec.initializer_fingerprint,
        .input_fingerprint = spec.input_fingerprint,
        .current_value = std::move(spec.initial_value),
        .keep_alive = std::move(ka),
    };
    owners_.emplace(oid, std::move(rec));
    return oid;
}

bool NativeUiLifecycleAdapter::unmount_control(uint64_t owner_id) {
    std::vector<CleanupHook> cleanups;
    std::vector<std::shared_ptr<CodeKeepAlive>> pins;
    std::shared_ptr<CodeKeepAlive> owner_pin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = owners_.find(owner_id);
        if (it == owners_.end()) return false;
        owner_pin = it->second.keep_alive;
        if (owner_pin) {
            // Track unconditionally so any in-flight async/callback outliving unmount is accounted for.
            retired_generation_pins_[owner_pin->generation] = owner_pin;
        }
        fence_and_purge_owner_attachments_locked(owner_id, cleanups, pins);
        owners_.erase(it);
    }
    for (size_t i = 0; i < cleanups.size(); ++i) {
        if (cleanups[i]) {
            cleanups[i]();
            std::lock_guard<std::mutex> lock(mutex_);
            total_cleanups_executed_ += 1;
        }
        pins[i].reset();
    }
    owner_pin.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gc_retired_generations_locked();
    }
    return true;
}

bool NativeUiLifecycleAdapter::update_owner_input(uint64_t owner_id,
                                                  uint64_t new_input_fingerprint) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = owners_.find(owner_id);
    if (it == owners_.end()) return false;
    it->second.input_fingerprint = new_input_fingerprint;
    return true;
}

uint64_t NativeUiLifecycleAdapter::bind_subscription(uint64_t owner_id,
                                                     std::string event_topic,
                                                     EventCallback on_event,
                                                     CleanupHook on_cleanup) {
    if (!on_event) return 0;
    CleanupHook old_cleanup;
    std::shared_ptr<CodeKeepAlive> old_pin;
    uint64_t sub_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto oit = owners_.find(owner_id);
        if (oit == owners_.end()) return 0;

        // Deduplicate per (owner_id, event_topic): fence & remove existing subscription first!
        for (auto it = subscriptions_.begin(); it != subscriptions_.end(); ++it) {
            if (it->owner_id == owner_id && it->topic == event_topic) {
                old_cleanup = std::move(it->cleanup);
                old_pin = std::move(it->keep_alive);
                subscriptions_.erase(it);
                break;
            }
        }

        sub_id = next_attachment_id_++;
        subscriptions_.push_back(SubscriptionEntry{
            .sub_id = sub_id,
            .owner_id = owner_id,
            .mount_epoch = oit->second.mount_epoch,
            .generation = oit->second.generation,
            .topic = std::move(event_topic),
            .fn = std::move(on_event),
            .cleanup = std::move(on_cleanup),
            .keep_alive = oit->second.keep_alive,
        });
    }
    if (old_cleanup) {
        old_cleanup();
        std::lock_guard<std::mutex> lock(mutex_);
        total_cleanups_executed_ += 1;
    }
    old_pin.reset();
    return sub_id;
}

uint64_t NativeUiLifecycleAdapter::bind_timer(uint64_t owner_id,
                                              EventCallback on_tick,
                                              CleanupHook on_cleanup) {
    if (!on_tick) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    auto oit = owners_.find(owner_id);
    if (oit == owners_.end()) return 0;
    const uint64_t tid = next_attachment_id_++;
    timers_.push_back(TimerEntry{
        .timer_id = tid,
        .owner_id = owner_id,
        .mount_epoch = oit->second.mount_epoch,
        .fn = std::move(on_tick),
        .cleanup = std::move(on_cleanup),
        .keep_alive = oit->second.keep_alive,
    });
    return tid;
}

uint64_t NativeUiLifecycleAdapter::register_native_callback(uint64_t owner_id,
                                                            EventCallback callback,
                                                            CleanupHook on_unregister) {
    if (!callback) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    auto oit = owners_.find(owner_id);
    if (oit == owners_.end()) return 0;
    const uint64_t cid = next_attachment_id_++;
    callbacks_.push_back(CallbackEntry{
        .callback_id = cid,
        .owner_id = owner_id,
        .mount_epoch = oit->second.mount_epoch,
        .generation = oit->second.generation,
        .fn = std::move(callback),
        .cleanup = std::move(on_unregister),
        .keep_alive = oit->second.keep_alive,
    });
    return cid;
}

bool NativeUiLifecycleAdapter::invoke_native_callback(uint64_t callback_id,
                                                      std::string_view payload) {
    EventCallback fn;
    std::shared_ptr<CodeKeepAlive> pin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(callbacks_.begin(), callbacks_.end(),
                               [&](const CallbackEntry& c) { return c.callback_id == callback_id; });
        if (it == callbacks_.end()) return false;
        auto oit = owners_.find(it->owner_id);
        if (oit == owners_.end() || oit->second.mount_epoch != it->mount_epoch ||
            it->generation != coordinator_.active_generation()) {
            return false;
        }
        fn = it->fn;
        // Retain code lease on the executing stack frame across the entire callback invocation!
        pin = it->keep_alive;
    }
    if (fn) {
        fn(payload);
    }
    pin.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gc_retired_generations_locked();
    }
    return true;
}

size_t NativeUiLifecycleAdapter::dispatch_event(uint64_t owner_id,
                                                std::string_view event_topic,
                                                std::string_view payload) {
    std::vector<std::pair<EventCallback, std::shared_ptr<CodeKeepAlive>>> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto oit = owners_.find(owner_id);
        if (oit == owners_.end()) return 0;
        const uint64_t active_gen = coordinator_.active_generation();
        if (oit->second.generation != active_gen) return 0;

        for (const auto& sub : subscriptions_) {
            if (sub.owner_id == owner_id && sub.topic == event_topic &&
                sub.mount_epoch == oit->second.mount_epoch && sub.generation == active_gen) {
                targets.emplace_back(sub.fn, sub.keep_alive);
            }
        }
    }
    for (auto& [fn, pin] : targets) {
        if (fn) fn(payload);
        pin.reset();
    }
    return targets.size();
}

LifecycleResetReceipt NativeUiLifecycleAdapter::reconcile_owner_update(
    uint64_t owner_id,
    const ArtifactContract& old_contract,
    const StateSnapshot* current_snapshot,
    const UiUpdateDescriptor& update,
    LifecycleBudgetStatus* out_budget) {
    std::vector<CleanupHook> cleanups;
    std::vector<std::shared_ptr<CodeKeepAlive>> pins;
    LifecycleResetReceipt receipt;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        gc_retired_generations_locked();

        auto oit = owners_.find(owner_id);
        if (oit == owners_.end()) {
            if (out_budget) *out_budget = LifecycleBudgetStatus::RejectedOverBudget;
            receipt.action = UiCompatibilityAction::RestartRequired;
            receipt.reason = "owner_not_found";
            return receipt;
        }

        const uint64_t active_gen = coordinator_.active_generation();
        size_t active_retired_count = 0;
        for (const auto& [gen, wp] : retired_generation_pins_) {
            if (gen < active_gen && !wp.expired()) {
                ++active_retired_count;
            }
        }

        // Never forcibly unload active retired code leases; if retired budget is full, recommend restart!
        if (active_retired_count >= budget_.max_retained_retired_generations) {
            if (out_budget) *out_budget = LifecycleBudgetStatus::RestartRecommended;
            receipt.owner_id = owner_id;
            receipt.stable_key = oit->second.stable_key;
            receipt.action = UiCompatibilityAction::RestartRequired;
            receipt.previous_generation = oit->second.generation;
            receipt.new_generation = active_gen;
            receipt.previous_mount_epoch = oit->second.mount_epoch;
            receipt.new_mount_epoch = oit->second.mount_epoch;
            receipt.state_reset = false;
            receipt.reason = "retired_code_lease_budget_exhausted_no_forced_unload";
            reset_receipts_.push_back(receipt);
            return receipt;
        }
        if (out_budget) *out_budget = LifecycleBudgetStatus::Admitted;

        auto& owner = oit->second;
        const uint64_t next_gen = active_gen;
        receipt.owner_id = owner_id;
        receipt.stable_key = owner.stable_key;
        receipt.previous_generation = owner.generation;
        receipt.new_generation = next_gen;
        receipt.previous_mount_epoch = owner.mount_epoch;

        // Consume upstream FastRefreshPath (Path0/PathA/PathB) & StateMigrationResult — never invent unsafe migration!
        const FastRefreshPath upstream_path = classify_refresh_path(old_contract, update.new_contract);
        bool state_schema_ok = (owner.schema_fingerprint == update.new_schema_fingerprint);
        if (upstream_path == FastRefreshPath::PathB) {
            if (!current_snapshot || !update.target_state_schema.has_value() ||
                old_contract.callback_sig_digest != update.new_contract.callback_sig_digest ||
                old_contract.capture_contract_digest != update.new_contract.capture_contract_digest) {
                state_schema_ok = false;
            }
        }
        if (current_snapshot && update.target_state_schema.has_value()) {
            const auto mig = migrate_state_snapshot(*current_snapshot, *update.target_state_schema);
            if (!mig) {
                state_schema_ok = false;
            }
        }

        if (!update.metadata_known || !update.abi_compatible) {
            receipt.action = UiCompatibilityAction::RestartRequired;
            receipt.new_mount_epoch = owner.mount_epoch;
            receipt.state_reset = true;
            receipt.reason = !update.metadata_known ? "unknown_compatibility_metadata"
                                                    : "incompatible_abi_restart_required";
            reset_receipts_.push_back(receipt);
            return receipt;
        }

        // Fence and clean up old subscriptions/timers/callbacks bound to previous generation!
        if (owner.keep_alive && owner.generation < next_gen) {
            retired_generation_pins_[owner.generation] = owner.keep_alive;
        }
        fence_and_purge_owner_attachments_locked(owner_id, cleanups, pins);

        auto next_ka = std::make_shared<CodeKeepAlive>();
        next_ka->generation = next_gen;
        next_ka->library_lease = update.new_code_lease;
        next_ka->synthetic_pin = update.new_synthetic_code_pin;
        owner.keep_alive = std::move(next_ka);
        owner.generation = next_gen;

        if (update.explicit_reset || !update.closure_capture_compatible || !state_schema_ok) {
            owner.mount_epoch = next_mount_epoch_++;
            owner.schema_fingerprint = update.new_schema_fingerprint;
            owner.initializer_fingerprint = update.new_initializer_fingerprint;
            owner.current_value = update.new_initial_value;

            receipt.action = UiCompatibilityAction::LocalOwnerReset;
            receipt.new_mount_epoch = owner.mount_epoch;
            receipt.state_reset = true;
            receipt.initializer_reapplied = true;
            receipt.reason = update.explicit_reset ? "explicit_owner_reset"
                                                   : "incompatible_schema_or_closure_capture";
            reset_receipts_.push_back(receipt);
        } else if (owner.initializer_fingerprint != update.new_initializer_fingerprint) {
            owner.mount_epoch = next_mount_epoch_++;
            owner.initializer_fingerprint = update.new_initializer_fingerprint;
            owner.current_value = update.new_initial_value;

            receipt.action = UiCompatibilityAction::InitializerReset;
            receipt.new_mount_epoch = owner.mount_epoch;
            receipt.state_reset = true;
            receipt.initializer_reapplied = true;
            receipt.reason = "initializer_changed";
            reset_receipts_.push_back(receipt);
        } else {
            // Preserve state & mount_epoch in place!
            receipt.action = UiCompatibilityAction::PreserveState;
            receipt.new_mount_epoch = owner.mount_epoch;
            receipt.state_reset = false;
            receipt.initializer_reapplied = false;
            receipt.reason = "compatible_preserved";
        }
    }

    for (size_t i = 0; i < cleanups.size(); ++i) {
        if (cleanups[i]) {
            cleanups[i]();
            std::lock_guard<std::mutex> lock(mutex_);
            total_cleanups_executed_ += 1;
        }
        pins[i].reset();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gc_retired_generations_locked();
    }
    return receipt;
}

LifecycleBudgetStatus NativeUiLifecycleAdapter::start_async_task(uint64_t owner_id,
                                                                 CleanupHook task_cleanup,
                                                                 uint64_t* out_task_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    gc_retired_generations_locked();
    auto oit = owners_.find(owner_id);
    if (oit == owners_.end()) {
        return LifecycleBudgetStatus::RejectedOverBudget;
    }
    const uint64_t active_gen = coordinator_.active_generation();
    size_t active_retired_count = 0;
    for (const auto& [gen, wp] : retired_generation_pins_) {
        if (gen < active_gen && !wp.expired()) {
            ++active_retired_count;
        }
    }
    if (active_retired_count >= budget_.max_retained_retired_generations) {
        return LifecycleBudgetStatus::RestartRecommended;
    }

    size_t active_in_flight = 0;
    for (const auto& [_, t] : async_tasks_) {
        if (!t.queued) ++active_in_flight;
    }

    bool mark_queued = false;
    if (active_in_flight >= budget_.max_in_flight_tasks) {
        if (!budget_.queue_when_async_full) {
            return LifecycleBudgetStatus::RejectedOverBudget;
        }
        mark_queued = true;
    }

    const uint64_t tid = next_task_id_++;
    const auto& owner = oit->second;
    async_tasks_.emplace(tid, AsyncTaskEntry{
        .task_id = tid,
        .owner_id = owner_id,
        .target_mount_epoch = owner.mount_epoch,
        .issued_generation = owner.generation,
        .expected_schema_fingerprint = owner.schema_fingerprint,
        .expected_input_fingerprint = owner.input_fingerprint,
        .queued = mark_queued,
        .cleanup = std::move(task_cleanup),
        .keep_alive = owner.keep_alive,
    });
    if (out_task_id) *out_task_id = tid;
    return mark_queued ? LifecycleBudgetStatus::Queued : LifecycleBudgetStatus::Admitted;
}

AsyncDeliveryStatus NativeUiLifecycleAdapter::complete_async_task(uint64_t task_id,
                                                                  const AsyncApplyFn& apply_fn) {
    CleanupHook cleanup;
    std::shared_ptr<CodeKeepAlive> pin;
    AsyncDeliveryStatus status = AsyncDeliveryStatus::Committed;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto tit = async_tasks_.find(task_id);
        if (tit == async_tasks_.end()) {
            stale_async_rejections_ += 1;
            return AsyncDeliveryStatus::RejectedOwnerReplacedOrUnmounted;
        }
        AsyncTaskEntry task = std::move(tit->second);
        async_tasks_.erase(tit);
        cleanup = std::move(task.cleanup);
        pin = std::move(task.keep_alive);

        auto oit = owners_.find(task.owner_id);
        // 1. Verify target control is still mounted & has NOT been replaced by reset/remount!
        if (oit == owners_.end() || oit->second.mount_epoch != task.target_mount_epoch) {
            stale_async_rejections_ += 1;
            status = AsyncDeliveryStatus::RejectedOwnerReplacedOrUnmounted;
        } else {
            // 2. Consult upstream FastRefreshCoordinator generation fence!
            auto frame = coordinator_.begin_async_completion(task.issued_generation, task.owner_id);
            if (!frame.has_value() || oit->second.generation != task.issued_generation) {
                stale_async_rejections_ += 1;
                status = AsyncDeliveryStatus::RejectedStaleGeneration;
            } else if (oit->second.schema_fingerprint != task.expected_schema_fingerprint) {
                stale_async_rejections_ += 1;
                status = AsyncDeliveryStatus::RejectedSchemaMismatch;
            } else if (oit->second.input_fingerprint != task.expected_input_fingerprint) {
                stale_async_rejections_ += 1;
                status = AsyncDeliveryStatus::RejectedInputMismatch;
            } else {
                if (apply_fn) {
                    apply_fn(oit->second.current_value);
                }
                status = AsyncDeliveryStatus::Committed;
            }
        }
    }

    // Cleanup responsibility MUST NEVER be lost, and MUST execute while `pin` still keeps old code alive!
    if (cleanup) {
        cleanup();
        std::lock_guard<std::mutex> lock(mutex_);
        total_cleanups_executed_ += 1;
    }
    pin.reset();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Promote one queued async task if a slot freed up.
        size_t active_in_flight = 0;
        for (const auto& [_, t] : async_tasks_) {
            if (!t.queued) ++active_in_flight;
        }
        if (active_in_flight < budget_.max_in_flight_tasks) {
            for (auto& [_, t] : async_tasks_) {
                if (t.queued) {
                    t.queued = false;
                    break;
                }
            }
        }
        gc_retired_generations_locked();
    }
    return status;
}

std::optional<std::string> NativeUiLifecycleAdapter::control_value(uint64_t owner_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = owners_.find(owner_id);
    if (it == owners_.end()) return std::nullopt;
    return it->second.current_value;
}

bool NativeUiLifecycleAdapter::set_control_value(uint64_t owner_id, std::string value) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = owners_.find(owner_id);
    if (it == owners_.end()) return false;
    it->second.current_value = std::move(value);
    return true;
}

UiResourceMetrics NativeUiLifecycleAdapter::metrics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t active_gen = coordinator_.active_generation();
    size_t active_async = 0;
    size_t queued_async = 0;
    for (const auto& [_, t] : async_tasks_) {
        if (t.queued) ++queued_async;
        else ++active_async;
    }
    size_t live_retired = 0;
    for (const auto& [gen, wp] : retired_generation_pins_) {
        if (gen < active_gen && !wp.expired()) {
            ++live_retired;
        }
    }
    return UiResourceMetrics{
        .live_owners = owners_.size(),
        .live_subscriptions = subscriptions_.size(),
        .live_timers = timers_.size(),
        .live_native_callbacks = callbacks_.size(),
        .in_flight_async_tasks = active_async,
        .queued_async_tasks = queued_async,
        .retained_retired_generations = live_retired,
        .total_cleanups_executed = total_cleanups_executed_,
        .stale_async_rejections = stale_async_rejections_,
    };
}

std::vector<LifecycleResetReceipt> NativeUiLifecycleAdapter::reset_receipts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reset_receipts_;
}

} // namespace kova::dev
