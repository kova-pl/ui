#pragma once

#include "kova/dev/fast_refresh.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kova::dev {

enum class UiCompatibilityAction : uint8_t {
    PreserveState = 0,
    InitializerReset = 1,
    LocalOwnerReset = 2,
    RestartRequired = 3,
};

enum class AsyncDeliveryStatus : uint8_t {
    Committed = 0,
    RejectedStaleGeneration = 1,
    RejectedOwnerReplacedOrUnmounted = 2,
    RejectedInputMismatch = 3,
    RejectedSchemaMismatch = 4,
};

enum class LifecycleBudgetStatus : uint8_t {
    Admitted = 0,
    Queued = 1,
    RejectedOverBudget = 2,
    RestartRecommended = 3,
};

struct UiLifecycleBudget {
    size_t max_live_owners = 1024;
    size_t max_in_flight_tasks = 64;
    size_t max_retained_retired_generations = 4;
    bool queue_when_async_full = false;
};

struct UiOwnerSpec {
    std::string stable_key;
    std::string control_kind = "view";
    uint64_t schema_fingerprint = 0;
    uint64_t initializer_fingerprint = 0;
    uint64_t input_fingerprint = 0;
    std::string initial_value;
    GenerationLibraryPool::Lease code_lease{};
    std::shared_ptr<const void> synthetic_code_pin{};
};

struct UiUpdateDescriptor {
    ArtifactContract new_contract{};
    std::optional<StateSchema> target_state_schema{};
    bool abi_compatible = true;
    bool closure_capture_compatible = true;
    bool metadata_known = true;
    uint64_t new_schema_fingerprint = 0;
    uint64_t new_initializer_fingerprint = 0;
    std::string new_initial_value;
    bool explicit_reset = false;
    GenerationLibraryPool::Lease new_code_lease{};
    std::shared_ptr<const void> new_synthetic_code_pin{};
};

struct LifecycleResetReceipt {
    uint64_t owner_id = 0;
    std::string stable_key;
    UiCompatibilityAction action = UiCompatibilityAction::PreserveState;
    uint64_t previous_generation = 0;
    uint64_t new_generation = 0;
    uint64_t previous_mount_epoch = 0;
    uint64_t new_mount_epoch = 0;
    bool state_reset = false;
    bool initializer_reapplied = false;
    std::string reason;
};

struct UiResourceMetrics {
    size_t live_owners = 0;
    size_t live_subscriptions = 0;
    size_t live_timers = 0;
    size_t live_native_callbacks = 0;
    size_t in_flight_async_tasks = 0;
    size_t queued_async_tasks = 0;
    size_t retained_retired_generations = 0;
    uint64_t total_cleanups_executed = 0;
    uint64_t stale_async_rejections = 0;
};

// Adapts native UI controls, timers, subscriptions, callbacks, and async completions
// onto upstream FastRefreshCoordinator & GenerationLibraryPool::Lease (KOV-619 / UI F4).
class NativeUiLifecycleAdapter {
public:
    using EventCallback = std::function<void(std::string_view payload)>;
    using CleanupHook = std::function<void()>;
    using AsyncApplyFn = std::function<void(std::string& control_value_out)>;

    NativeUiLifecycleAdapter(FastRefreshCoordinator& coordinator,
                             UiLifecycleBudget budget = {});
    ~NativeUiLifecycleAdapter();

    NativeUiLifecycleAdapter(const NativeUiLifecycleAdapter&) = delete;
    NativeUiLifecycleAdapter& operator=(const NativeUiLifecycleAdapter&) = delete;

    // Mounts or looks up an owner-bound native control. Returns 0 if live_owners budget exceeded.
    uint64_t mount_control(UiOwnerSpec spec);

    // Fences, unregisters all subscriptions/timers/callbacks, runs cleanups once, and retires owner.
    bool unmount_control(uint64_t owner_id);

    // Updates owner Input fingerprint (e.g. search query changed while async request is in flight).
    bool update_owner_input(uint64_t owner_id, uint64_t new_input_fingerprint);

    // Binds a deduplicated event subscription to `owner_id` + `event_topic`.
    // Re-subscribing the same (owner_id, event_topic) fences & cleans up the old handler first,
    // guaranteeing a single user click never fires twice!
    uint64_t bind_subscription(uint64_t owner_id,
                               std::string event_topic,
                               EventCallback on_event,
                               CleanupHook on_cleanup = {});

    uint64_t bind_timer(uint64_t owner_id,
                        EventCallback on_tick,
                        CleanupHook on_cleanup = {});

    // Registers a native OS callback holding an execution keep-alive guard while running.
    uint64_t register_native_callback(uint64_t owner_id,
                                      EventCallback callback,
                                      CleanupHook on_unregister = {});
    bool invoke_native_callback(uint64_t callback_id, std::string_view payload);

    // Dispatches a user/UI event (e.g. "click") to live subscriptions of `owner_id` at current epoch.
    size_t dispatch_event(uint64_t owner_id, std::string_view event_topic, std::string_view payload);

    // Evaluates compatibility matrix for an owner across a generation update:
    // preserves state when compatible, applies observable local/initializer reset when needed,
    // or refuses unsafe migration with RestartRequired (never forcibly unloading active code leases!).
    LifecycleResetReceipt reconcile_owner_update(uint64_t owner_id,
                                                 const ArtifactContract& old_contract,
                                                 const StateSnapshot* current_snapshot,
                                                 const UiUpdateDescriptor& update,
                                                 LifecycleBudgetStatus* out_budget = nullptr);

    // Starts an async operation bound to (owner_id, mount_epoch, active_generation, input, schema),
    // retaining the owner's code lease until both completion/rejection AND cleanup finish!
    LifecycleBudgetStatus start_async_task(uint64_t owner_id,
                                           CleanupHook task_cleanup,
                                           uint64_t* out_task_id = nullptr);

    // Attempts to commit an async result: validates FastRefreshCoordinator::begin_async_completion,
    // mount_epoch, input_fingerprint, and schema_fingerprint. Always runs task_cleanup exactly once
    // while code lease is still held, then releases retired generation leases when refcount hits 0!
    AsyncDeliveryStatus complete_async_task(uint64_t task_id, const AsyncApplyFn& apply_fn);

    [[nodiscard]] std::optional<std::string> control_value(uint64_t owner_id) const;
    [[nodiscard]] bool set_control_value(uint64_t owner_id, std::string value);
    [[nodiscard]] UiResourceMetrics metrics() const;
    [[nodiscard]] std::vector<LifecycleResetReceipt> reset_receipts() const;

private:
    struct CodeKeepAlive {
        uint64_t generation = 0;
        GenerationLibraryPool::Lease library_lease;
        std::shared_ptr<const void> synthetic_pin;
    };

    struct SubscriptionEntry {
        uint64_t sub_id = 0;
        uint64_t owner_id = 0;
        uint64_t mount_epoch = 0;
        uint64_t generation = 0;
        std::string topic;
        EventCallback fn;
        CleanupHook cleanup;
        std::shared_ptr<CodeKeepAlive> keep_alive;
    };

    struct TimerEntry {
        uint64_t timer_id = 0;
        uint64_t owner_id = 0;
        uint64_t mount_epoch = 0;
        EventCallback fn;
        CleanupHook cleanup;
        std::shared_ptr<CodeKeepAlive> keep_alive;
    };

    struct CallbackEntry {
        uint64_t callback_id = 0;
        uint64_t owner_id = 0;
        uint64_t mount_epoch = 0;
        uint64_t generation = 0;
        EventCallback fn;
        CleanupHook cleanup;
        std::shared_ptr<CodeKeepAlive> keep_alive;
    };

    struct AsyncTaskEntry {
        uint64_t task_id = 0;
        uint64_t owner_id = 0;
        uint64_t target_mount_epoch = 0;
        uint64_t issued_generation = 0;
        uint64_t expected_schema_fingerprint = 0;
        uint64_t expected_input_fingerprint = 0;
        bool queued = false;
        CleanupHook cleanup;
        std::shared_ptr<CodeKeepAlive> keep_alive;
    };

    struct OwnerRecord {
        uint64_t owner_id = 0;
        uint64_t mount_epoch = 1;
        uint64_t generation = 1;
        std::string stable_key;
        std::string control_kind;
        uint64_t schema_fingerprint = 0;
        uint64_t initializer_fingerprint = 0;
        uint64_t input_fingerprint = 0;
        std::string current_value;
        std::shared_ptr<CodeKeepAlive> keep_alive;
    };

    void fence_and_purge_owner_attachments_locked(uint64_t owner_id,
                                                  std::vector<CleanupHook>& deferred_cleanups,
                                                  std::vector<std::shared_ptr<CodeKeepAlive>>& pins);
    void gc_retired_generations_locked();

    mutable std::mutex mutex_;
    FastRefreshCoordinator& coordinator_;
    UiLifecycleBudget budget_;

    uint64_t next_owner_id_ = 1;
    uint64_t next_mount_epoch_ = 1;
    uint64_t next_attachment_id_ = 1;
    uint64_t next_task_id_ = 1;

    uint64_t total_cleanups_executed_ = 0;
    uint64_t stale_async_rejections_ = 0;

    std::unordered_map<uint64_t, OwnerRecord> owners_;
    std::vector<SubscriptionEntry> subscriptions_;
    std::vector<TimerEntry> timers_;
    std::vector<CallbackEntry> callbacks_;
    std::unordered_map<uint64_t, AsyncTaskEntry> async_tasks_;
    std::unordered_map<uint64_t, std::weak_ptr<CodeKeepAlive>> retired_generation_pins_;
    std::vector<LifecycleResetReceipt> reset_receipts_;
};

} // namespace kova::dev
