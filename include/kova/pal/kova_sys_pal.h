#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int32_t kova_pal_format_g(char* out, size_t capacity, double value, int32_t precision);
void* kova_pal_calloc(size_t nmemb, size_t size); void  kova_pal_free(void* ptr); bool      kova_pal_tty_enter_raw(void);
void      kova_pal_tty_leave_raw(void); bool      kova_pal_tty_get_size(uint16_t* out_cols, uint16_t* out_rows);
ptrdiff_t kova_pal_tty_read(uint8_t* dst, size_t max_len); ptrdiff_t kova_pal_tty_write(const uint8_t* src, size_t len);
void* kova_pal_dynlib_open(const char* path_utf8); void* kova_pal_dynlib_symbol(void* handle, const char* symbol_name);
void  kova_pal_dynlib_close(void* handle); int32_t   kova_pal_net_listen_loopback(uint16_t port_or_zero, uint16_t* out_bound_port);
int32_t   kova_pal_net_accept_nb(int32_t listen_fd);
int32_t   kova_pal_net_poll(const int32_t* fds, const uint16_t* events, uint16_t* out_revents, uint32_t nfds, int32_t timeout_ms);
ptrdiff_t kova_pal_net_recv_nb(int32_t fd, uint8_t* dst, size_t max_len, int32_t* out_would_block);
ptrdiff_t kova_pal_net_send_nb(int32_t fd, const uint8_t* src, size_t len, int32_t* out_would_block);
void      kova_pal_net_close(int32_t fd); int64_t kova_pal_proc_pid(void); int64_t kova_pal_proc_start_time_ns(int64_t pid);
int64_t kova_pal_monotonic_ns(void); void    kova_pal_sleep_ms(uint32_t ms); int64_t kova_pal_file_mtime_ns(const char* path_utf8);
bool    kova_pal_proc_is_alive(int64_t pid); void    kova_pal_install_shutdown_signals(int32_t listen_fd);
bool    kova_pal_shutdown_requested(void); void    kova_pal_request_shutdown(void); void    kova_pal_fast_exit(int32_t code);
int32_t kova_pal_fs_exists(const char* path_utf8); bool    kova_pal_fs_mkdir_p(const char* path_utf8);
bool    kova_pal_fs_write_file(const char* path_utf8, const uint8_t* data, size_t len, bool executable);
bool    kova_pal_fs_write_atomic(const char* path_utf8, const uint8_t* data, size_t len);
uint8_t* kova_pal_fs_read_file(const char* path_utf8, size_t* out_len); uint8_t* kova_pal_stdin_read_all(size_t* out_len);
bool    kova_pal_fs_copy_file(const char* src_utf8, const char* dst_utf8); bool    kova_pal_fs_remove_all(const char* path_utf8);
char*   kova_pal_fs_realpath(const char* path_utf8); char*   kova_pal_fs_list_dir_lines(const char* dir_utf8);
int32_t kova_pal_proc_exec_capture(const char* const* argv_utf8, const char* cwd_utf8, const char* env_lines_utf8,
uint8_t** out_stdout, size_t* out_stdout_len, uint8_t** out_stderr, size_t* out_stderr_len);
uint8_t* kova_pal_encode_png_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len);
#ifdef __cplusplus
}
#endif
