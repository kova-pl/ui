#pragma once

#include "kova/runtime/rt_coro.h"
#include "kova/runtime/rt_stackless.h"
#include "kova/runtime/rt_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque i64 handles. Creation returns zero on failure. Pass live handles of
 * the corresponding kind, and serialize destruction with all other calls.
 * Zero selects the default worker count or an unlimited task count. */
int64_t kova_vthread_isolated_create(int64_t workers, int64_t max_tasks);
int64_t kova_vthread_local_create(int64_t max_tasks);
void kova_vthread_destroy(int64_t manager);

/* Spawn returns a KOVA_SPAWN_* status. The dispatch variant links against
 * one top-level Kova function in the application:
 *     fn kova_vthread_entry(entry: i64, arg: i64) void
 * Both compilers emit kova_fn_kova_vthread_entry for that definition. The
 * caller must keep any resources referenced by arg alive until tasks drain. */
int64_t kova_vthread_spawn_dispatch(int64_t manager, int64_t entry, int64_t arg);
int64_t kova_vthread_spawn_native(int64_t manager, kova_coro_fn_t fn, void* arg);
/* Tier 4 spawn: drives an LLVM switched-resume coroutine on the
 * manager's stackless scheduler. Returns a KOVA_SPAWN_* status. */
int64_t kova_vthread_spawn_stackless(int64_t manager, kova_sl_entry_fn_t entry, void* arg);

/* Join waits for the manager to drain, returning 1 on success and 0 on
 * timeout or an invalid caller. The deadline is absolute monotonic time in
 * nanoseconds, or zero for an indefinite wait. The local manager's owner
 * drives its tasks by joining. Call join and destroy outside managed work. */
int64_t kova_vthread_join(int64_t manager, int64_t deadline_ns);
int64_t kova_vthread_spawned(int64_t manager);
int64_t kova_vthread_completed(int64_t manager);
int64_t kova_vthread_active(int64_t manager);
/* Reports the current isolated worker index, or -1 outside isolated workers.
 * A virtual thread can observe a different index after a blocking call. */
int64_t kova_vthread_worker_index(void);
int64_t kova_sl_stats_spawned(void);
int64_t kova_sl_stats_suspends(void);
int64_t kova_sl_stats_frame_bytes_peak(void);

int64_t kova_vthread_chan_create(int64_t capacity);
void kova_vthread_chan_close(int64_t channel);
void kova_vthread_chan_destroy(int64_t channel);

/* Send and receive wait indefinitely and return a KOVA_WAIT_* status.
 * Receive updates the caller-owned slot on success. Keep each slot private
 * to one receiver and use a separate slot for each concurrent receive. */
int64_t kova_vthread_chan_send(int64_t channel, int64_t value);
int64_t kova_vthread_chan_recv(int64_t channel, int64_t slot);
/* Nonblocking receive returns 1 if a value was transferred, or 0 otherwise. */
int64_t kova_vthread_chan_try_recv(int64_t channel, int64_t slot);
int64_t kova_vthread_slot_create(void);
int64_t kova_vthread_slot_value(int64_t slot);
void kova_vthread_slot_destroy(int64_t slot);

/* Scoped dispatch uses the same application entry point as manager dispatch.
 * The scope borrows its manager. For a local manager, drive pending children
 * with the manager's owner or join from a task running on that manager. */
int64_t kova_vthread_scope_create(int64_t manager, int64_t deadline_ns);
int64_t kova_vthread_scope_spawn_dispatch(int64_t scope, int64_t entry, int64_t arg);
void kova_vthread_scope_cancel(int64_t scope);
int64_t kova_vthread_scope_join(int64_t scope);
void kova_vthread_scope_destroy(int64_t scope);

/* Scoped children can cancel or time out these waits. Slots follow the same
 * ownership rules as the vthread channel ABI above. */
int64_t kova_sync_chan_send(int64_t channel, int64_t value);
int64_t kova_sync_chan_recv(int64_t channel, int64_t slot);
void kova_sync_chan_destroy(int64_t channel);

/* Configure each arm on caller-owned scratch before waiting. Serialize use
 * of a select handle and keep its borrowed channels alive through the wait.
 * Tick delays are relative nanoseconds, with nonpositive delays ready at
 * entry. Wait returns a zero-based winning arm, or -1 without a winner. */
int64_t kova_abi_select_create(int64_t arm_count);
void kova_abi_select_set_recv(int64_t sel, int64_t index, int64_t channel_handle);
void kova_abi_select_set_send(int64_t sel, int64_t index, int64_t channel_handle, int64_t value);
void kova_abi_select_set_tick(int64_t sel, int64_t index, int64_t delay_ns);
void kova_abi_select_set_canceled(int64_t sel, int64_t index);
int64_t kova_abi_select_wait(int64_t sel);
int64_t kova_abi_select_status(int64_t sel); /* KOVA_SYNC_WAIT_* */
int64_t kova_abi_select_value(int64_t sel);  /* valid for a successful recv */
void kova_abi_select_destroy(int64_t sel);
/* Flat, platform-independent arm layout for the stack-inline select fast
 * path. Using three i64 fields avoids C union/enum padding differences across
 * macOS, Linux, and Windows. `kind` uses the kova_select_kind_t values, while
 * `arg0`/`arg1` carry a channel handle and (for send) the packed payload, or
 * a relative tick delay for a deadline arm. */
typedef struct {
    int64_t kind;
    int64_t arg0;
    int64_t arg1;
} kova_abi_select_arm_t;
/* Stack-buffer fast path for future compiler lowering: at most 16 arms,
 * caller-owned scratch, relative tick delays. Returns the winning zero-based
 * arm or -1, writing a successful receive to value_out. */
int64_t kova_abi_select_wait_inline(kova_select_arm_t* arms, int64_t arm_count,
                                    int64_t* value_out);
/* Stack-buffer fast path with the flat arm layout above. Returns the winning
 * zero-based arm or -1, writing a successful receive to value_out and the
 * exact kova_select_wait status to status_out. */
int64_t kova_abi_select_wait_inline_ex(kova_abi_select_arm_t* arms, int64_t arm_count,
                                       int64_t* value_out, int64_t* status_out);

/* Runtime-internal marker. Its deadline field carries the entry clock sample
 * and subsequent arms retain their zero-based source ordinals. */
#define KOVA_SELECT_ABI_ORDERED ((kova_select_kind_t)(KOVA_SELECT_DEADLINE + 1))

int64_t kova_sync_mutex_create(void);
int64_t kova_sync_mutex_lock(int64_t mutex);
void kova_sync_mutex_unlock(int64_t mutex);
void kova_sync_mutex_destroy(int64_t mutex);

int64_t kova_sync_sem_create(int64_t permits);
int64_t kova_sync_sem_acquire(int64_t semaphore);
void kova_sync_sem_release(int64_t semaphore);
void kova_sync_sem_destroy(int64_t semaphore);

int64_t kova_sync_completion_create(void);
void kova_sync_completion_complete(int64_t completion);
int64_t kova_sync_completion_wait(int64_t completion);
void kova_sync_completion_destroy(int64_t completion);

enum {
    KOVA_SYNC_SHARE_CHANNEL = 1,
    KOVA_SYNC_SHARE_MUTEX,
    KOVA_SYNC_SHARE_SEMAPHORE,
    KOVA_SYNC_SHARE_COMPLETION,
};
/* Share a borrowed, kind-checked token through a scalar dispatch argument.
 * A token stays valid until destruction. The owner must let borrowers finish
 * before destroying the resource. A failed lookup returns zero. */
int64_t kova_sync_export_handle(int64_t handle, int64_t kind);
int64_t kova_sync_import_handle(int64_t token, int64_t kind);

int64_t kova_io_reactor_create(void);
/* A deadline that cuts the sleep short returns KOVA_IO_WOULD_BLOCK. */
int64_t kova_io_reactor_sleep_ns(int64_t reactor, int64_t ns);
void kova_io_reactor_destroy(int64_t reactor);
int64_t kova_io_offload_create(int64_t workers, int64_t capacity);
void kova_io_offload_destroy(int64_t pool);

int64_t kova_fs_os_open(const char* root);
int64_t kova_fs_os_mkdir_all(int64_t fs, const char* path);
const char* kova_fs_os_temp_dir(int64_t fs);
int64_t kova_fs_os_write_atomic(int64_t fs, const char* path, const char* content);
int64_t kova_fs_os_write_bytes_atomic(int64_t fs, const char* path, int64_t bytes_handle);
const char* kova_fs_os_read_string(int64_t fs, const char* path, int64_t max_bytes);
int64_t kova_fs_os_exists(int64_t fs, const char* path);
int64_t kova_fs_os_is_dir(int64_t fs, const char* path);
int64_t kova_fs_os_is_file(int64_t fs, const char* path);
/* Rename within the capability root. Returns a KOVA_IO_* status. */
int64_t kova_fs_os_rename(int64_t fs, const char* from, const char* to);
/* Sorted direct entry names, newline separated, in the active arena when one
 * is scoped; otherwise the caller owns the returned bytes. */
const char* kova_fs_os_read_dir(int64_t fs, const char* path);
int64_t kova_fs_os_remove(int64_t fs, const char* path);
void kova_fs_os_destroy(int64_t fs);
/* Read immediately after open/read/temp_dir without an intervening suspension.
 * Empty files return "" with KOVA_IO_OK. Strings outlive the Fs handle. */
int64_t kova_fs_os_last_err(void);

int64_t kova_os_args_count(void);
const char* kova_os_arg(int64_t index);
const char* kova_os_cwd(void);
int64_t kova_os_pid(void);
void kova_os_exit(int64_t code);
/* POSIX CLOCK_REALTIME / Windows FILETIME converted to Unix epoch ns. */
int64_t kova_wall_now_ns(void);
/* Runtime-internal environment override used by the self-hosted CLI
 * to forward --coro-mode to the embedded backend. */
void kova_rt_set_env(const char* name, const char* value);

#ifdef __cplusplus
}
#endif
