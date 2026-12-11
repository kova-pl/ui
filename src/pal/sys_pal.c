#include "kova/pal/kova_sys_pal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
void* kova_pal_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); } void  kova_pal_free(void* ptr) { free(ptr); }
void  kova_pal_fast_exit(int32_t code) { _Exit((int)code); } static uint8_t* read_stream_all(FILE* fp, size_t* out_len) {
size_t cap = 4096, len = 0; uint8_t* buf = (uint8_t*)malloc(cap); if (!buf) return NULL; while (!feof(fp)) { if (len + 4096 > cap) {
cap *= 2; uint8_t* nb = (uint8_t*)realloc(buf, cap); if (!nb) { free(buf); return NULL; } buf = nb; }
size_t got = fread(buf + len, 1, 4096, fp); len += got; if (got == 0) break; } buf[len] = 0; if (out_len) *out_len = len; return buf; }
uint8_t* kova_pal_fs_read_file(const char* path_utf8, size_t* out_len) { if (out_len) *out_len = 0; if (!path_utf8) return NULL;
FILE* fp = fopen(path_utf8, "rb"); if (!fp) return NULL; uint8_t* res = read_stream_all(fp, out_len); fclose(fp); return res; }
uint8_t* kova_pal_stdin_read_all(size_t* out_len) { if (out_len) *out_len = 0; return read_stream_all(stdin, out_len); }
static uint32_t pal_crc32(const uint8_t* data, size_t len) { uint32_t c = 0xffffffffu; for (size_t i = 0; i < len; ++i) { c ^= data[i];
for (int b = 0; b < 8; ++b) c = (c >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(c & 1u))); } return ~c; }
static void put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v; } static void append_png_chunk(uint8_t** buf, size_t* len, size_t* cap,
const char type[4], const uint8_t* payload, uint32_t plen) { size_t need = *len + 12u + (size_t)plen; if (need > *cap) {
size_t ncap = (*cap == 0) ? 4096 : *cap; while (ncap < need) ncap *= 2; *buf = (uint8_t*)realloc(*buf, ncap); *cap = ncap; }
uint8_t* dst = *buf + *len; put_be32(dst, plen); memcpy(dst + 4, type, 4); if (plen > 0 && payload) memcpy(dst + 8, payload, plen);
uint32_t crc = pal_crc32(dst + 4, 4u + (size_t)plen); put_be32(dst + 8 + plen, crc); *len += 12u + (size_t)plen; }
uint8_t* kova_pal_encode_png_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len) { if (out_len) *out_len = 0;
if (!rgba || width == 0 || height == 0) return NULL; size_t row_raw = 1u + (size_t)width * 4u; size_t raw_total = row_raw * (size_t)height;
size_t blocks = (raw_total + 65534u) / 65535u; if (blocks == 0) blocks = 1; size_t zlen = 2u + blocks * 5u + raw_total + 4u;
uint8_t* zbuf = (uint8_t*)malloc(zlen); if (!zbuf) return NULL; zbuf[0] = 0x78u; zbuf[1] = 0x01u; size_t zpos = 2u, rem = raw_total;
uint32_t s1 = 1u, s2 = 0u; uint8_t* scan = (uint8_t*)malloc(raw_total); if (!scan) { free(zbuf); return NULL; }
for (uint32_t y = 0; y < height; ++y) { uint8_t* dst_row = scan + (size_t)y * row_raw; dst_row[0] = 0;
memcpy(dst_row + 1, rgba + (size_t)y * (size_t)width * 4u, (size_t)width * 4u); } for (size_t i = 0; i < raw_total; ++i) {
s1 = (s1 + scan[i]) % 65521u; s2 = (s2 + s1) % 65521u; } size_t spos = 0; while (rem > 0) {
uint16_t chunk = (rem > 65535u) ? 65535u : (uint16_t)rem; uint8_t final_bit = (rem <= 65535u) ? 1u : 0u; zbuf[zpos++] = final_bit;
zbuf[zpos++] = (uint8_t)(chunk & 0xffu); zbuf[zpos++] = (uint8_t)(chunk >> 8); uint16_t nchunk = (uint16_t)~chunk;
zbuf[zpos++] = (uint8_t)(nchunk & 0xffu); zbuf[zpos++] = (uint8_t)(nchunk >> 8); memcpy(zbuf + zpos, scan + spos, chunk);
zpos += chunk; spos += chunk; rem -= chunk; } free(scan); put_be32(zbuf + zpos, (s2 << 16) | s1); zpos += 4u; uint8_t* out = NULL;
size_t olen = 0, ocap = 0; static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10}; ocap = zpos + 128u;
out = (uint8_t*)malloc(ocap); memcpy(out, sig, 8); olen = 8; uint8_t ihdr[13] = {0}; put_be32(ihdr, width); put_be32(ihdr + 4, height);
ihdr[8] = 8; ihdr[9] = 6;
append_png_chunk(&out, &olen, &ocap, "IHDR", ihdr, 13);
append_png_chunk(&out, &olen, &ocap, "IDAT", zbuf, (uint32_t)zpos); append_png_chunk(&out, &olen, &ocap, "IEND", NULL, 0); free(zbuf);
if (out_len) *out_len = olen; return out; }
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
static volatile LONG g_stop_flag = 0; static DWORD g_orig_in_mode = 0, g_orig_out_mode = 0; static bool g_tty_saved = false;
bool kova_pal_tty_enter_raw(void) { HANDLE hin = GetStdHandle(STD_INPUT_HANDLE), hout = GetStdHandle(STD_OUTPUT_HANDLE);
if (hin == INVALID_HANDLE_VALUE || !GetConsoleMode(hin, &g_orig_in_mode)) return false; (void)GetConsoleMode(hout, &g_orig_out_mode);
g_tty_saved = true; SetConsoleMode(hin, (g_orig_in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT)) |
ENABLE_VIRTUAL_TERMINAL_INPUT); SetConsoleMode(hout, g_orig_out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING); return true; }
void kova_pal_tty_leave_raw(void) { if (!g_tty_saved) return; SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), g_orig_in_mode);
SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), g_orig_out_mode); g_tty_saved = false; }
bool kova_pal_tty_get_size(uint16_t* out_cols, uint16_t* out_rows) { CONSOLE_SCREEN_BUFFER_INFO csbi;
if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) return false;
if (out_cols) *out_cols = (uint16_t)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
if (out_rows) *out_rows = (uint16_t)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1); return true; }
ptrdiff_t kova_pal_tty_read(uint8_t* dst, size_t max_len) { DWORD got = 0;
return ReadFile(GetStdHandle(STD_INPUT_HANDLE), dst, (DWORD)max_len, &got, NULL) ? (ptrdiff_t)got : -1; }
ptrdiff_t kova_pal_tty_write(const uint8_t* src, size_t len) { DWORD put = 0;
return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), src, (DWORD)len, &put, NULL) ? (ptrdiff_t)put : -1; }
void* kova_pal_dynlib_open(const char* path_utf8) { if (!path_utf8) return NULL;
int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, NULL, 0); if (wlen <= 0) return NULL;
wchar_t* wbuf = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t)); MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wbuf, wlen);
HMODULE mod = LoadLibraryW(wbuf); free(wbuf); return (void*)mod; } void* kova_pal_dynlib_symbol(void* handle, const char* symbol_name) {
return (handle && symbol_name) ? (void*)GetProcAddress((HMODULE)handle, symbol_name) : NULL; }
void kova_pal_dynlib_close(void* handle) { if (handle) FreeLibrary((HMODULE)handle); } static void ensure_wsa(void) {
static bool inited = false; if (!inited) { WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa); inited = true; } }
int32_t kova_pal_net_listen_loopback(uint16_t port_or_zero, uint16_t* out_bound_port) { ensure_wsa();
SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); if (s == INVALID_SOCKET) return -1;
struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); addr.sin_port = htons(port_or_zero); int len = (int)sizeof(addr);
if (bind(s, (struct sockaddr*)&addr, len) != 0 || getsockname(s, (struct sockaddr*)&addr, &len) != 0 || listen(s, 32) != 0) {
closesocket(s); return -1; } u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); if (out_bound_port) *out_bound_port = ntohs(addr.sin_port);
return (int32_t)s; } int32_t kova_pal_net_accept_nb(int32_t listen_fd) { SOCKET c = accept((SOCKET)listen_fd, NULL, NULL);
if (c == INVALID_SOCKET) return -1; u_long nb = 1; ioctlsocket(c, FIONBIO, &nb); return (int32_t)c; }
int32_t kova_pal_net_poll(const int32_t* fds, const uint16_t* events, uint16_t* out_revents, uint32_t nfds, int32_t timeout_ms) {
WSAPOLLFD stack_pfds[64]; WSAPOLLFD* pfds = (nfds <= 64) ? stack_pfds : (WSAPOLLFD*)malloc(nfds * sizeof(WSAPOLLFD)); if (!pfds) return -1;
for (uint32_t i = 0; i < nfds; ++i) { pfds[i].fd = (SOCKET)fds[i]; pfds[i].events = (SHORT)events[i]; pfds[i].revents = 0; }
int rc = WSAPoll(pfds, (ULONG)nfds, timeout_ms); for (uint32_t i = 0; i < nfds; ++i) out_revents[i] = (uint16_t)pfds[i].revents;
if (pfds != stack_pfds) free(pfds); return rc; }
ptrdiff_t kova_pal_net_recv_nb(int32_t fd, uint8_t* dst, size_t max_len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0; int n = recv((SOCKET)fd, (char*)dst, (int)max_len, 0);
if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) { if (out_would_block) *out_would_block = 1; return -1; } return (ptrdiff_t)n; }
ptrdiff_t kova_pal_net_send_nb(int32_t fd, const uint8_t* src, size_t len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0; int n = send((SOCKET)fd, (const char*)src, (int)len, 0);
if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) { if (out_would_block) *out_would_block = 1; return -1; } return (ptrdiff_t)n; }
void kova_pal_net_close(int32_t fd) { if (fd >= 0) closesocket((SOCKET)fd); }
int64_t kova_pal_proc_pid(void) { return (int64_t)GetCurrentProcessId(); } int64_t kova_pal_proc_start_time_ns(int64_t pid) {
HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid); if (!h) return 1; FILETIME ct, et, kt, ut; int64_t res = 1;
if (GetProcessTimes(h, &ct, &et, &kt, &ut)) { ULARGE_INTEGER u; u.LowPart = ct.dwLowDateTime; u.HighPart = ct.dwHighDateTime;
res = (int64_t)(u.QuadPart * 100ULL); } CloseHandle(h); return res > 0 ? res : 1; } int64_t kova_pal_monotonic_ns(void) {
LARGE_INTEGER freq, now; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&now);
return (int64_t)((now.QuadPart * 1000000000LL) / freq.QuadPart); } void kova_pal_sleep_ms(uint32_t ms) { Sleep(ms); }
int64_t kova_pal_file_mtime_ns(const char* path_utf8) { struct _stat64 st;
return (!path_utf8 || _stat64(path_utf8, &st) != 0) ? -1 : (int64_t)st.st_mtime * 1000000000LL; } bool kova_pal_proc_is_alive(int64_t pid) {
HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid); if (!h) return false;
DWORD code = 0; bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE; CloseHandle(h); return alive; }
void kova_pal_install_shutdown_signals(int32_t listen_fd) { (void)listen_fd; }
bool kova_pal_shutdown_requested(void) { return InterlockedCompareExchange(&g_stop_flag, 0, 0) != 0; }
void kova_pal_request_shutdown(void) { InterlockedExchange(&g_stop_flag, 1); } int32_t kova_pal_fs_exists(const char* p) {
struct _stat64 st; if (!p || _stat64(p, &st) != 0) return 0; return (st.st_mode & _S_IFDIR) ? 2 : 1; }
bool kova_pal_fs_mkdir_p(const char* path_utf8) { if (!path_utf8 || !*path_utf8) return false;
char tmp[4096]; strncpy(tmp, path_utf8, sizeof(tmp) - 1); tmp[sizeof(tmp) - 1] = 0; for (char* p = tmp + 1; *p; ++p) {
if (*p == '/' || *p == '\\') { char sv = *p; *p = 0; _mkdir(tmp); *p = sv; } } _mkdir(tmp); return kova_pal_fs_exists(tmp) == 2; }
bool kova_pal_fs_write_file(const char* path_utf8, const uint8_t* data, size_t len, bool executable) { (void)executable;
if (!path_utf8) return false; FILE* fp = fopen(path_utf8, "wb"); if (!fp) return false;
bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len); fclose(fp); return ok; }
bool kova_pal_fs_write_atomic(const char* path_utf8, const uint8_t* data, size_t len) { if (!path_utf8) return false;
char tmp[4096]; snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", path_utf8, (unsigned long)GetCurrentProcessId());
if (!kova_pal_fs_write_file(tmp, data, len, false)) return false; return MoveFileExA(tmp, path_utf8, MOVEFILE_REPLACE_EXISTING) != 0; }
bool kova_pal_fs_copy_file(const char* s, const char* d) { return s && d && CopyFileA(s, d, FALSE) != 0; }
bool kova_pal_fs_remove_all(const char* p) { return p && (_unlink(p) == 0 || _rmdir(p) == 0); }
char* kova_pal_fs_realpath(const char* p) { return p ? _fullpath(NULL, p, 0) : NULL; }
char* kova_pal_fs_list_dir_lines(const char* dir_utf8) { (void)dir_utf8; return strdup(""); }
int32_t kova_pal_proc_exec_capture(const char* const* argv_utf8, const char* cwd_utf8, const char* env_lines_utf8,
uint8_t** out_stdout, size_t* out_stdout_len, uint8_t** out_stderr, size_t* out_stderr_len) {
(void)argv_utf8; (void)cwd_utf8; (void)env_lines_utf8; if (out_stdout) *out_stdout = NULL; if (out_stdout_len) *out_stdout_len = 0;
if (out_stderr) *out_stderr = NULL; if (out_stderr_len) *out_stderr_len = 0; return -1; }
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
static volatile sig_atomic_t g_stop_flag = 0; static int32_t g_sig_listen_fd = -1; static struct termios g_saved_termios;
static bool g_tty_saved = false; static void on_shutdown_sig(int sig) { (void)sig; g_stop_flag = 1;
if (g_sig_listen_fd >= 0) (void)shutdown(g_sig_listen_fd, SHUT_RDWR); } bool kova_pal_tty_enter_raw(void) {
if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &g_saved_termios) != 0) return false; struct termios raw = g_saved_termios;
raw.c_iflag &= (tcflag_t)~(BRKINT | ICRNL | INPCK | ISTRIP | IXON); raw.c_oflag &= (tcflag_t)~(OPOST); raw.c_cflag |= (tcflag_t)(CS8);
raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG); raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 1;
if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false; g_tty_saved = true; return true; } void kova_pal_tty_leave_raw(void) {
if (g_tty_saved) { (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_termios); g_tty_saved = false; } }
bool kova_pal_tty_get_size(uint16_t* out_cols, uint16_t* out_rows) { struct winsize ws;
if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) return false; if (out_cols) *out_cols = ws.ws_col;
if (out_rows) *out_rows = ws.ws_row; return true; }
ptrdiff_t kova_pal_tty_read(uint8_t* dst, size_t max_len) { return (ptrdiff_t)read(STDIN_FILENO, dst, max_len); }
ptrdiff_t kova_pal_tty_write(const uint8_t* src, size_t len) { return (ptrdiff_t)write(STDOUT_FILENO, src, len); }
void* kova_pal_dynlib_open(const char* path_utf8) { return path_utf8 ? dlopen(path_utf8, RTLD_NOW | RTLD_LOCAL) : NULL; }
void* kova_pal_dynlib_symbol(void* handle, const char* sym) { return (handle && sym) ? dlsym(handle, sym) : NULL; }
void  kova_pal_dynlib_close(void* handle) { if (handle) (void)dlclose(handle); } static void configure_nb_socket(int fd) {
int flags = fcntl(fd, F_GETFL, 0); if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
int one = 1; (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
int sndbuf = 4 * 1024 * 1024; (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)); }
int32_t kova_pal_net_listen_loopback(uint16_t port_or_zero, uint16_t* out_bound_port) { int fd = socket(AF_INET, SOCK_STREAM, 0);
if (fd < 0) return -1; int reuse = 1; (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); addr.sin_port = htons(port_or_zero); socklen_t len = sizeof(addr);
if (bind(fd, (struct sockaddr*)&addr, len) != 0 || getsockname(fd, (struct sockaddr*)&addr, &len) != 0 || listen(fd, 32) != 0) {
close(fd); return -1; } configure_nb_socket(fd); if (out_bound_port) *out_bound_port = ntohs(addr.sin_port); return (int32_t)fd; }
int32_t kova_pal_net_accept_nb(int32_t listen_fd) { struct sockaddr_in peer; socklen_t plen = sizeof(peer);
int c = accept(listen_fd, (struct sockaddr*)&peer, &plen); if (c >= 0) configure_nb_socket(c); return (int32_t)c; }
int32_t kova_pal_net_poll(const int32_t* fds, const uint16_t* events, uint16_t* out_revents, uint32_t nfds, int32_t timeout_ms) {
struct pollfd stack_pfds[64]; struct pollfd* pfds = (nfds <= 64) ? stack_pfds : (struct pollfd*)malloc(nfds * sizeof(struct pollfd));
if (!pfds) return -1; for (uint32_t i = 0; i < nfds; ++i) { pfds[i].fd = fds[i]; pfds[i].events = (short)events[i]; pfds[i].revents = 0; }
int rc = poll(pfds, (nfds_t)nfds, timeout_ms); for (uint32_t i = 0; i < nfds; ++i) out_revents[i] = (uint16_t)pfds[i].revents;
if (pfds != stack_pfds) free(pfds); return rc; }
ptrdiff_t kova_pal_net_recv_nb(int32_t fd, uint8_t* dst, size_t max_len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0; ssize_t n; do { n = recv(fd, dst, max_len, 0); } while (n < 0 && errno == EINTR);
if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { if (out_would_block) *out_would_block = 1; } return (ptrdiff_t)n; }
ptrdiff_t kova_pal_net_send_nb(int32_t fd, const uint8_t* src, size_t len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0;
#ifdef MSG_NOSIGNAL
const int flags = MSG_NOSIGNAL;
#else
const int flags = 0;
#endif
ssize_t n; do { n = send(fd, src, len, flags); } while (n < 0 && errno == EINTR);
if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { if (out_would_block) *out_would_block = 1; } return (ptrdiff_t)n; }
void kova_pal_net_close(int32_t fd) { if (fd >= 0) close(fd); } int64_t kova_pal_proc_pid(void) { return (int64_t)getpid(); }
int64_t kova_pal_proc_start_time_ns(int64_t pid) { char path[64]; snprintf(path, sizeof(path), "/proc/%lld/stat", (long long)pid);
FILE* fp = fopen(path, "r"); if (fp) { char buf[1024]; size_t n = fread(buf, 1, sizeof(buf) - 1, fp); fclose(fp); buf[n] = 0;
char* rp = strrchr(buf, ')'); if (rp && rp[1] == ' ') { char* p = rp + 2; for (int field = 0; field < 19 && *p; ++field) {
while (*p && *p != ' ') ++p; while (*p == ' ') ++p; } long long ticks = atoll(p); long clk = sysconf(_SC_CLK_TCK);
if (clk > 0 && ticks >= 0) { long long ns = (ticks * 1000000000LL) / clk; return ns > 1 ? (int64_t)ns : 1; } } } struct timespec ts;
return (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec > 0) ? (int64_t)ts.tv_sec * 1000000000LL : 1; }
int64_t kova_pal_monotonic_ns(void) { struct timespec ts;
return (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) ? (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec : 0; }
void kova_pal_sleep_ms(uint32_t ms) { struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L }; nanosleep(&ts, NULL); }
int64_t kova_pal_file_mtime_ns(const char* path_utf8) { struct stat st; if (!path_utf8 || stat(path_utf8, &st) != 0) return -1;
#if defined(__APPLE__)
return (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + (int64_t)st.st_mtimespec.tv_nsec;
#else
return (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
#endif
} bool kova_pal_proc_is_alive(int64_t pid) { return pid > 0 && (kill((pid_t)pid, 0) == 0 || errno == EPERM); }
void kova_pal_install_shutdown_signals(int32_t listen_fd) { g_stop_flag = 0; g_sig_listen_fd = listen_fd;
signal(SIGPIPE, SIG_IGN); signal(SIGTERM, on_shutdown_sig); signal(SIGINT, on_shutdown_sig); }
bool kova_pal_shutdown_requested(void) { return g_stop_flag != 0; } void kova_pal_request_shutdown(void) { g_stop_flag = 1; }
int32_t kova_pal_fs_exists(const char* path_utf8) { struct stat st; if (!path_utf8 || stat(path_utf8, &st) != 0) return 0;
return S_ISDIR(st.st_mode) ? 2 : 1; } bool kova_pal_fs_mkdir_p(const char* path_utf8) { if (!path_utf8 || !*path_utf8) return false;
char tmp[4096]; strncpy(tmp, path_utf8, sizeof(tmp) - 1); tmp[sizeof(tmp) - 1] = 0; for (char* p = tmp + 1; *p; ++p) {
if (*p == '/') { *p = 0; (void)mkdir(tmp, 0755); *p = '/'; } } (void)mkdir(tmp, 0755); return kova_pal_fs_exists(tmp) == 2; }
static bool ensure_parent_dir(const char* path_utf8) { const char* slash = strrchr(path_utf8, '/');
if (!slash || slash == path_utf8) return true; size_t plen = (size_t)(slash - path_utf8); if (plen >= 4096) return false;
char dir[4096]; memcpy(dir, path_utf8, plen); dir[plen] = 0; return kova_pal_fs_mkdir_p(dir); }
bool kova_pal_fs_write_file(const char* path_utf8, const uint8_t* data, size_t len, bool executable) {
if (!path_utf8 || !ensure_parent_dir(path_utf8)) return false;
int fd = open(path_utf8, O_WRONLY | O_CREAT | O_TRUNC, executable ? 0755 : 0644); if (fd < 0) return false; size_t off = 0;
while (off < len) { ssize_t n = write(fd, data + off, len - off); if (n <= 0) { if (errno == EINTR) continue; close(fd); return false; }
off += (size_t)n; } if (executable) (void)fchmod(fd, 0755); close(fd); return true; }
bool kova_pal_fs_write_atomic(const char* path_utf8, const uint8_t* data, size_t len) {
if (!path_utf8 || !ensure_parent_dir(path_utf8)) return false; char tmp[4096];
snprintf(tmp, sizeof(tmp), "%s.%lld.tmp", path_utf8, (long long)getpid()); int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
if (fd < 0) return false; size_t off = 0; while (off < len) { ssize_t n = write(fd, data + off, len - off);
if (n <= 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return false; } off += (size_t)n; } (void)fsync(fd); close(fd);
if (rename(tmp, path_utf8) != 0) { unlink(tmp); return false; } return true; }
bool kova_pal_fs_copy_file(const char* src_utf8, const char* dst_utf8) { size_t len = 0;
uint8_t* data = kova_pal_fs_read_file(src_utf8, &len); if (!data) return false; struct stat st;
bool exec = (stat(src_utf8, &st) == 0) && ((st.st_mode & S_IXUSR) != 0); bool ok = kova_pal_fs_write_file(dst_utf8, data, len, exec);
free(data); return ok; } bool kova_pal_fs_remove_all(const char* path_utf8) { if (!path_utf8) return false; struct stat st;
if (lstat(path_utf8, &st) != 0) return true; if (!S_ISDIR(st.st_mode)) return unlink(path_utf8) == 0; DIR* d = opendir(path_utf8);
if (!d) return false; struct dirent* ent; while ((ent = readdir(d)) != NULL) {
if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue; char child[4096];
snprintf(child, sizeof(child), "%s/%s", path_utf8, ent->d_name); kova_pal_fs_remove_all(child); } closedir(d); return rmdir(path_utf8) == 0;
} char* kova_pal_fs_realpath(const char* path_utf8) { return path_utf8 ? realpath(path_utf8, NULL) : NULL; }
char* kova_pal_fs_list_dir_lines(const char* dir_utf8) { if (!dir_utf8) return NULL; DIR* d = opendir(dir_utf8); if (!d) return NULL;
size_t cap = 1024, len = 0; char* out = (char*)malloc(cap); out[0] = 0; struct dirent* ent; while ((ent = readdir(d)) != NULL) {
if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue; size_t nlen = strlen(ent->d_name);
if (len + nlen + 2 > cap) { cap = (cap + nlen + 2) * 2; out = (char*)realloc(out, cap); } memcpy(out + len, ent->d_name, nlen); len += nlen;
out[len++] = '\n'; out[len] = 0; } closedir(d); return out; }
int32_t kova_pal_proc_exec_capture(const char* const* argv_utf8, const char* cwd_utf8, const char* env_lines_utf8,
uint8_t** out_stdout, size_t* out_stdout_len, uint8_t** out_stderr, size_t* out_stderr_len) { if (out_stdout) *out_stdout = NULL;
if (out_stdout_len) *out_stdout_len = 0; if (out_stderr) *out_stderr = NULL; if (out_stderr_len) *out_stderr_len = 0;
if (!argv_utf8 || !argv_utf8[0]) return -1; int out_pipe[2], err_pipe[2]; if (pipe(out_pipe) != 0) return -1;
if (pipe(err_pipe) != 0) { close(out_pipe[0]); close(out_pipe[1]); return -1; } pid_t pid = fork(); if (pid < 0) {
close(out_pipe[0]); close(out_pipe[1]); close(err_pipe[0]); close(err_pipe[1]); return -1; } if (pid == 0) {
close(out_pipe[0]); close(err_pipe[0]); dup2(out_pipe[1], STDOUT_FILENO); dup2(err_pipe[1], STDERR_FILENO);
close(out_pipe[1]); close(err_pipe[1]); if (cwd_utf8 && *cwd_utf8 && chdir(cwd_utf8) != 0) _Exit(127);
if (env_lines_utf8 && *env_lines_utf8) { const char* p = env_lines_utf8; while (*p) { const char* eol = strchr(p, '\n');
size_t l = eol ? (size_t)(eol - p) : strlen(p); const char* eq = (const char*)memchr(p, '=', l); if (eq) { char k[256], v[4096];
size_t kl = (size_t)(eq - p), vl = l - kl - 1; if (kl < sizeof(k) && vl < sizeof(v)) { memcpy(k, p, kl); k[kl] = 0;
memcpy(v, eq + 1, vl); v[vl] = 0; setenv(k, v, 1); } } if (!eol) break; p = eol + 1; } } execvp(argv_utf8[0], (char* const*)argv_utf8);
_Exit(127); } close(out_pipe[1]); close(err_pipe[1]); fcntl(out_pipe[0], F_SETFL, O_NONBLOCK); fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
size_t ocap = 4096, olen = 0, ecap = 4096, elen = 0; uint8_t* obuf = (uint8_t*)malloc(ocap); uint8_t* ebuf = (uint8_t*)malloc(ecap);
bool o_open = true, e_open = true; while (o_open || e_open) { struct pollfd pfds[2] = { { o_open ? out_pipe[0] : -1, POLLIN, 0 },
{ e_open ? err_pipe[0] : -1, POLLIN, 0 }, }; int prc = poll(pfds, 2, 100); if (prc < 0 && errno == EINTR) continue;
if (o_open && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
if (olen + 4096 > ocap) { ocap *= 2; obuf = (uint8_t*)realloc(obuf, ocap); } ssize_t n = read(out_pipe[0], obuf + olen, 4096);
if (n > 0) olen += (size_t)n; else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) o_open = false; }
if (e_open && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
if (elen + 4096 > ecap) { ecap *= 2; ebuf = (uint8_t*)realloc(ebuf, ecap); } ssize_t n = read(err_pipe[0], ebuf + elen, 4096);
if (n > 0) elen += (size_t)n; else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) e_open = false; } }
close(out_pipe[0]); close(err_pipe[0]); obuf[olen] = 0; ebuf[elen] = 0; int status = 0;
while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} if (out_stdout) *out_stdout = obuf; else free(obuf);
if (out_stdout_len) *out_stdout_len = olen; if (out_stderr) *out_stderr = ebuf; else free(ebuf); if (out_stderr_len) *out_stderr_len = elen;
if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status); if (WIFSIGNALED(status)) return 128 + (int32_t)WTERMSIG(status); return 1; }
#endif
static uintptr_t g_kova_pal_global_slots[16] = {0}; uintptr_t* kova_pal_global_slot(uint32_t idx) {
return &g_kova_pal_global_slots[idx & 15u]; }

void kova_pal_call_void_i64(void* fn, int64_t a) { if (fn) ((void(*)(int64_t))fn)(a); }
bool kova_pal_call_bool_i64(void* fn, int64_t a) { return fn ? ((bool(*)(int64_t))fn)(a) : false; }
