#pragma once

#include "kova/runtime/rt_conc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KOVA_IO_OK = 0,
    KOVA_IO_EOF = 1,
    KOVA_IO_CLOSED = 2,
    KOVA_IO_LIMIT_EXCEEDED = 3,
    KOVA_IO_CANCELED = 4,
    KOVA_IO_PERMISSION_DENIED = 5,
    KOVA_IO_NOT_FOUND = 6,
    KOVA_IO_READ_ONLY = 7,
    KOVA_IO_INVALID_PATH = 8,
    KOVA_IO_WOULD_BLOCK = 9,
    KOVA_IO_OTHER = 10,
} kova_io_err_t;

typedef struct kova_iobuf kova_iobuf_t;
typedef struct kova_inflight_io kova_inflight_io_t;
typedef struct kova_io_loop kova_io_loop_t;

typedef enum {
    KOVA_IOBUF_OWNED_USER,
    KOVA_IOBUF_IN_FLIGHT_KERNEL,
    KOVA_IOBUF_ORPHANED_AWAITING_CQE,
    KOVA_IOBUF_FREED,
} kova_iobuf_state_t;

typedef struct {
    size_t transferred;
    kova_io_err_t error;
} kova_io_result_t;

typedef enum {
    KOVA_IO_BACKEND_EPOLL,
    KOVA_IO_BACKEND_IO_URING,
    KOVA_IO_BACKEND_KQUEUE,
    KOVA_IO_BACKEND_IOCP,
    KOVA_IO_BACKEND_SIMULATED,
} kova_io_backend_t;

/* Only runtime-allocated buffers can be submitted. A data borrow ends at
 * submission or free. The state accessor is intended for diagnostics. */
kova_iobuf_t* kova_iobuf_alloc(size_t size);
bool kova_iobuf_free(kova_iobuf_t* buf);
void* kova_iobuf_data(kova_iobuf_t* buf);
size_t kova_iobuf_size(const kova_iobuf_t* buf);
kova_iobuf_state_t kova_iobuf_state(const kova_iobuf_t* buf);
size_t kova_iobuf_live_count(void);

kova_io_loop_t* kova_io_loop_create(void);
kova_io_backend_t kova_io_loop_backend(const kova_io_loop_t* loop);
/* Call after consuming all user-owned in-flight handles and excluding new
 * API calls. Waits for orphan completions. Returns false if user handles or
 * uncompleted simulated requests still exist. */
bool kova_io_loop_destroy(kova_io_loop_t* loop);

/* Positional I/O on a regular file. On Windows, fd is a file HANDLE opened
 * with sharing for the requested access. The loop retains its own file
 * reference. Null return leaves *buf owned by the caller. Success moves
 * *buf and sets it to NULL.
 * The resulting handle belongs to this execution's cleanup chain. */
kova_inflight_io_t* kova_io_submit_read(kova_io_loop_t* loop, intptr_t fd, kova_iobuf_t** buf, uint64_t offset);
kova_inflight_io_t* kova_io_submit_write(kova_io_loop_t* loop, intptr_t fd, kova_iobuf_t** buf, uint64_t offset);

/* Await and cancel consume the handle on its owning execution. A successful
 * wait returns the operation's result (including I/O errors) and the buffer.
 * An interrupted wait cancels and returns no buffer. A submitted write may
 * still take effect after cancellation. Outputs are required. */
kova_io_err_t kova_io_await_inflight(kova_inflight_io_t* io, kova_io_result_t* out_res, kova_iobuf_t** out_iobuf);
void kova_io_cancel_inflight(kova_inflight_io_t* io);

size_t kova_io_orphan_count(kova_io_loop_t* loop);
/* Dispatches any queued simulated completions and reports the orphans reaped
 * since the last call. Native loops also dispatch on their driver threads. */
size_t kova_io_reap_orphans(kova_io_loop_t* loop);

/* Deterministic completion source for runtime tests and simulation. It does
 * not use fd. Posting a CQE does not dispatch it until the next reap. */
kova_io_loop_t* kova_io_loop_create_simulated(void);
uint64_t kova_io_inflight_id(const kova_inflight_io_t* io);
bool kova_io_sim_post_cqe(kova_io_loop_t* loop, uint64_t id, kova_io_result_t result);

// Partial-transfer progress error (std.io.TransferErr)
typedef struct {
    size_t transferred;
    kova_io_err_t cause;
} kova_transfer_err_t;

// Async IoEngine backed by Linux epoll / macOS kqueue / Windows watcher with shielded cleanup
#if defined(_WIN32)
typedef struct {
    int fd;
    void* tag;
} kova_io_watch_entry_t;
#endif

typedef struct {
    int epoll_fd;
    uint64_t submitted_ops;
    uint64_t shielded_closes;
#if defined(_WIN32)
    kova_io_watch_entry_t watches[32];
    int watch_count;
#endif
} kova_io_engine_t;

bool kova_io_engine_init(kova_io_engine_t* eng);
void kova_io_engine_destroy(kova_io_engine_t* eng);
bool kova_io_engine_watch_read(kova_io_engine_t* eng, int fd, void* tag);
int kova_io_engine_poll(kova_io_engine_t* eng, void** ready_tags, int max_events, int timeout_ms);
// Shielded close: succeeds even when caller's CancelState is already canceled
kova_io_err_t kova_io_engine_close_shielded(kova_io_engine_t* eng, int* fd_slot);

typedef struct kova_reactor kova_reactor_t;
enum { KOVA_REACTOR_READ = 1, KOVA_REACTOR_WRITE = 2 };

kova_reactor_t* kova_reactor_create(void);
/* Closes admission, wakes existing waits with CLOSED, and joins the driver.
 * The owner must exclude new API calls while destroying the reactor. */
void kova_reactor_destroy(kova_reactor_t* reactor);
/* Absolute monotonic deadline, or zero for no deadline. Readiness is advisory
 * and includes peer EOF. On Windows fd is a Winsock SOCKET. */
kova_io_err_t kova_reactor_wait_fd(kova_reactor_t* reactor, intptr_t fd, unsigned events,
                                  kova_cancel_state_t* cancel, uint64_t deadline_ns);
kova_io_err_t kova_reactor_sleep_ns(kova_reactor_t* reactor, uint64_t ns,
                                   kova_cancel_state_t* cancel);
/* Non-blocking watch for stackless (Tier 4) consumers. The callback runs
 * exactly once after the registration is unlinked. Asynchronous results are
 * delivered on the reactor driver thread; a result that is already final at
 * registration time (closed shard, expired deadline, watch failure) is
 * delivered on the calling thread. Closing the fd or destroying the reactor
 * reports KOVA_IO_CLOSED; an expired deadline reports KOVA_IO_WOULD_BLOCK. */
typedef void (*kova_io_waker_cb_t)(void* ctx, kova_io_err_t status);
kova_io_err_t kova_reactor_watch_fd_async(kova_reactor_t* reactor, intptr_t fd, unsigned events,
                                         uint64_t deadline_ns, kova_io_waker_cb_t cb, void* ctx);
/* Retire all watches before releasing the descriptor number to the OS. Use
 * this instead of a raw close on a watched fd, and serialize ownership of the
 * fd against new waits and replacement (including dup2). */
kova_io_err_t kova_reactor_close_fd(kova_reactor_t* reactor, intptr_t fd);

/* Borrowed process-wide reactor. Each socket uses a single backend shard. */
kova_reactor_t* kova_default_reactor(void);

int64_t kova_tcp_listen_loopback(int64_t port_hint);
int64_t kova_tcp_local_port(int64_t fd);
int64_t kova_tcp_connect_loopback(int64_t port);
int64_t kova_tcp_accept(int64_t listen_fd);
int64_t kova_tcp_send_str(int64_t fd, const char* text);
int64_t kova_tcp_send_bytes(int64_t fd, const char* data, int64_t len);
/* Read a single available chunk. Peek leaves the bytes in the receive queue. */
int64_t kova_tcp_recv_bytes(int64_t fd, char* data, int64_t len, int32_t peek);
const char* kova_tcp_recv_str(int64_t fd, int64_t max_bytes);
const char* kova_tcp_recv_chunk(int64_t fd, int64_t max_bytes);
/* Read one Content-Length-framed HTTP/1.1 message. An empty string marks
 * clean EOF before a message. NULL marks a framing, allocation, or I/O error.
 * Serialize reads and discard the stream after a framing error. */
const char* kova_tcp_recv_http(int64_t fd, int64_t max_bytes);
/* The response to HEAD has no wire body even when it advertises a length. */
const char* kova_tcp_recv_http_response(int64_t fd, int64_t max_bytes, int32_t head_request);
/* std.http header classification. Returns -1 for invalid fields and 0 for extension fields. */
int32_t kova_http_header_kind(const char* headers, int64_t start, int64_t colon, int64_t end);
/* One owner per HTTP connection. The handle owns the socket. */
int64_t kova_http_conn_create(int64_t fd);
/* Copy the host into the connection's HTTP Host header prefix. */
int64_t kova_http_conn_create_for_host(int64_t fd, const char* host);
const char* kova_http_conn_host_header(int64_t handle);
int64_t kova_http_conn_fd(int64_t handle);
int64_t kova_http_conn_request_flags(int64_t handle);
void kova_http_conn_set_request_flags(int64_t handle, int64_t flags);
void kova_http_conn_disconnect(int64_t handle);
void kova_http_conn_destroy(int64_t handle);
/* Same return convention as kova_tcp_recv_http, with pipelined bytes retained
 * in the handle. After a protocol or I/O error, discard the connection. */
const char* kova_http_conn_recv_http(int64_t handle, int64_t max_bytes);
const char* kova_http_conn_recv_http_response(int64_t handle, int64_t max_bytes, int32_t head_request);
/* Read buffered or new bytes for a close-delimited response body. */
const char* kova_http_conn_recv_chunk(int64_t handle, int64_t max_bytes);
/* Return wire bytes sent, -2 for an oversized head, or -1 on other errors. */
int64_t kova_http_conn_send_response(int64_t handle, int64_t status, const char* status_text,
                                     const char* content_type, const char* body, int32_t keep_alive);
void kova_tcp_close(int64_t fd);

int64_t kova_udp_bind_loopback(int64_t port_hint);
int64_t kova_udp_local_port(int64_t fd);
int64_t kova_udp_send_to_loopback(int64_t fd, int64_t port, const char* data, int64_t len);
const char* kova_udp_recv_from(int64_t fd, int64_t max_bytes);
void kova_udp_close(int64_t fd);

// Stream Reader / Writer vtable + bounded read + write_all with TransferErr
typedef struct kova_reader {
    void* ctx;
    kova_io_err_t (*read)(void* ctx, uint8_t* buf, size_t len, size_t* out_n);
} kova_reader_t;

typedef struct kova_writer {
    void* ctx;
    kova_io_err_t (*write)(void* ctx, const uint8_t* buf, size_t len, size_t* out_n);
} kova_writer_t;

// Enforces hard max_bytes ceiling (returns KOVA_IO_LIMIT_EXCEEDED if exceeded)
kova_io_err_t kova_io_read_all_bounded(kova_reader_t r, uint8_t* out_buf, size_t max_bytes, size_t* out_len);

// Writes all bytes, returning exact `transferred` count on partial write / cancel
kova_transfer_err_t kova_io_write_all(kova_writer_t w, const uint8_t* data, size_t len, const kova_cancel_state_t* cancel);

// ConnPool[C] with Tainted Eviction state machine
#define KOVA_CONN_POOL_MAX 16
typedef struct {
    int fd;
    bool in_use;
    bool tainted;
    bool alive;
} kova_conn_slot_t;

typedef struct {
    kova_conn_slot_t slots[KOVA_CONN_POOL_MAX];
    size_t cap;
    uint64_t evicted_tainted_count;
    uint64_t reused_count;
} kova_conn_pool_t;

void kova_conn_pool_init(kova_conn_pool_t* pool, size_t cap);
int kova_conn_pool_acquire(kova_conn_pool_t* pool, int (*factory)(void));
void kova_conn_pool_mark_tainted(kova_conn_pool_t* pool, int slot_idx);
void kova_conn_pool_release(kova_conn_pool_t* pool, int slot_idx, void (*destroy_fn)(int fd));

// Blocking C FFI offload wrapper
typedef int64_t (*kova_blocking_fn_t)(void* arg);
typedef struct kova_offload_pool kova_offload_pool_t;

/* Capacity counts queued jobs, in addition to the running jobs. Both
 * dimensions must be nonzero. */
kova_offload_pool_t* kova_offload_pool_create(size_t workers, size_t capacity);
/* Close admission and drain accepted work. Exclude new API calls during
 * destruction and call from outside the pool and its waiting tasks. */
void kova_offload_pool_destroy(kova_offload_pool_t* pool);
/* Parks the current carrier after admission. Returns WOULD_BLOCK if the
 * queue is full. Cancellation removes queued work promptly, but waits for
 * running work to finish before returning so fn can safely borrow arg.
 * Writes out_res only on success. */
kova_io_err_t kova_offload_pool_run(kova_offload_pool_t* pool, kova_blocking_fn_t fn, void* arg,
                                   kova_cancel_state_t* cancel, int64_t* out_res);
/* Virtual threads park for admission and completion on the process-wide
 * pool. Raw threads and callers without an available pool run inline. */
int64_t kova_ffi_offload_blocking(kova_blocking_fn_t fn, void* arg);

#ifdef __cplusplus
}
#endif
