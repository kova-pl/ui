#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#if !defined(_WIN32)
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_GNU_SOURCE) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include "kova/pal/kova_sys_pal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#if defined(_WIN32) || defined(KOVA_PAL_TEST_QPC_SCALE)
static int64_t pal_qpc_ticks_to_ns(int64_t ticks, int64_t freq) {
    const uint64_t ns_per_sec = 1000000000ULL, max_ns = (uint64_t)INT64_MAX;
    if (ticks <= 0 || freq <= 0) return 0;
    uint64_t t = (uint64_t)ticks, f = (uint64_t)freq; uint64_t whole_sec = t / f, rem = t % f;
    if (whole_sec > max_ns / ns_per_sec) return INT64_MAX;
    uint64_t whole_ns = whole_sec * ns_per_sec, rem_ns = 0;
    if (rem <= UINT64_MAX / ns_per_sec) { rem_ns = (rem * ns_per_sec) / f; }
    else { uint64_t acc = 0;
        for (int bit = 29; bit >= 0; --bit) {
            rem_ns <<= 1; acc <<= 1; if (acc >= f) { acc -= f; ++rem_ns; }
            if ((ns_per_sec >> bit) & 1ULL) { acc += rem; if (acc >= f) { acc -= f; ++rem_ns; } }
        }
    }
    if (rem_ns > max_ns - whole_ns) return INT64_MAX;
    return (int64_t)(whole_ns + rem_ns);
}
#endif
#define KOVA_PAL_ALLOC_FAIL_SLOT 6u
#define KOVA_PAL_LOCK_ALLOC 2u
static uintptr_t g_kova_pal_global_slots[16] = {0};
uintptr_t* kova_pal_global_slot(uint32_t idx) { return &g_kova_pal_global_slots[idx & 15u]; }
void kova_pal_global_slot_lock(uint32_t domain);
void kova_pal_global_slot_unlock(uint32_t domain);
static bool pal_alloc_should_fail(void) {
    kova_pal_global_slot_lock(KOVA_PAL_LOCK_ALLOC);
    uintptr_t countdown = g_kova_pal_global_slots[KOVA_PAL_ALLOC_FAIL_SLOT];
    bool fail = false;
    if (countdown == 1u) {
        g_kova_pal_global_slots[KOVA_PAL_ALLOC_FAIL_SLOT] = 0u;
        fail = true;
    } else if (countdown > 1u) {
        g_kova_pal_global_slots[KOVA_PAL_ALLOC_FAIL_SLOT] = countdown - 1u;
    }
    kova_pal_global_slot_unlock(KOVA_PAL_LOCK_ALLOC);
    if (fail) errno = ENOMEM;
    return fail;
}
static void* pal_malloc(size_t size) {
    if (pal_alloc_should_fail()) return NULL;
    return malloc(size);
}
static void* pal_realloc(void* ptr, size_t size) {
    if (pal_alloc_should_fail()) return NULL;
    return realloc(ptr, size);
}
int32_t kova_pal_format_g(char* out, size_t capacity, double value, int32_t precision) {
return snprintf(out, capacity, "%.*g", (int)precision, value); }
void* kova_pal_calloc(size_t nmemb, size_t size) {
    if (pal_alloc_should_fail()) return NULL;
    return calloc(nmemb, size);
}
void  kova_pal_free(void* ptr) { free(ptr); }
void  kova_pal_fast_exit(int32_t code) { _Exit((int)code); }
static uint8_t* read_stream_all(FILE* fp, size_t* out_len) {
    size_t cap = 4097u, len = 0;
    uint8_t* buf = (uint8_t*)pal_malloc(cap);
    if (!buf) return NULL;
    while (!feof(fp)) {
        if (len > SIZE_MAX - 4097u) { free(buf); return NULL; }
        if (len + 4096u + 1u > cap) {
            if (cap > SIZE_MAX / 2u) { free(buf); return NULL; }
            size_t ncap = cap * 2u;
            uint8_t* nb = (uint8_t*)pal_realloc(buf, ncap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
            cap = ncap;
        }
        size_t got = fread(buf + len, 1, 4096, fp);
        len += got;
        if (got == 0) break;
    }
    if (ferror(fp)) { free(buf); return NULL; }
    buf[len] = 0;
    if (out_len) *out_len = len;
    return buf;
}
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#if defined(_MSC_VER) || defined(__clang__)
#pragma comment(lib, "ws2_32.lib")
#endif
#include <direct.h>
#include <io.h>
#include <wchar.h>
static SRWLOCK g_kova_pal_global_slot_locks[4] = {
    SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT
};
void kova_pal_global_slot_lock(uint32_t domain) { AcquireSRWLockExclusive(&g_kova_pal_global_slot_locks[domain & 3u]); }
void kova_pal_global_slot_unlock(uint32_t domain) { ReleaseSRWLockExclusive(&g_kova_pal_global_slot_locks[domain & 3u]); }
static void pal_init_binary_stdio(void) { (void)_set_fmode(_O_BINARY); (void)_setmode(_fileno(stdin), _O_BINARY);
(void)_setmode(_fileno(stdout), _O_BINARY); (void)_setmode(_fileno(stderr), _O_BINARY); }
#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (*const pal_init_binary_stdio_ptr)(void) = pal_init_binary_stdio;
#pragma comment(linker, "/INCLUDE:pal_init_binary_stdio_ptr")
#endif
static wchar_t* pal_utf8_to_wide_early(const char* s) { if (!s) return NULL; int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
if (n <= 0) return NULL; wchar_t* w = (wchar_t*)pal_malloc((size_t)n * sizeof(wchar_t)); if (!w) return NULL;
if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) { free(w); return NULL; } return w; }
#else
static pthread_mutex_t g_kova_pal_global_slot_locks[4] = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER
};
void kova_pal_global_slot_lock(uint32_t domain) { (void)pthread_mutex_lock(&g_kova_pal_global_slot_locks[domain & 3u]); }
void kova_pal_global_slot_unlock(uint32_t domain) { (void)pthread_mutex_unlock(&g_kova_pal_global_slot_locks[domain & 3u]); }
#endif
uint8_t* kova_pal_fs_read_file(const char* path_utf8, size_t* out_len) { if (out_len) *out_len = 0; if (!path_utf8) return NULL;
#if defined(_WIN32)
wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return NULL; FILE* fp = _wfopen(wpath, L"rb"); free(wpath);
#else
FILE* fp = fopen(path_utf8, "rb");
#endif
if (!fp) return NULL; uint8_t* res = read_stream_all(fp, out_len); fclose(fp); return res; } uint8_t* kova_pal_stdin_read_all(size_t* out_len) {
if (out_len) *out_len = 0;
#if defined(_WIN32)
(void)_setmode(_fileno(stdin), _O_BINARY);
#endif
return read_stream_all(stdin, out_len); }
static uint32_t pal_crc32(const uint8_t* data, size_t len) { uint32_t c = 0xffffffffu; for (size_t i = 0; i < len; ++i) { c ^= data[i];
for (int b = 0; b < 8; ++b) c = (c >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(c & 1u))); } return ~c; }
static void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

#ifdef KOVA_PAL_ZLIB
#include <zlib.h>
#else
// Standalone Kova tools compile this C file without any compression library.
// Sub-filtered flat colors and ramps repeat at a distance of one RGBA pixel.
typedef struct { uint8_t* dst; unsigned bits, pending; } pal_bits;

static void emit_bits(pal_bits* stream, unsigned value, unsigned count) {
    stream->bits |= value << stream->pending;
    stream->pending += count;
    while (stream->pending >= 8) {
        *stream->dst++ = (uint8_t)stream->bits;
        stream->bits >>= 8;
        stream->pending -= 8;
    }
}

static void fixed_symbol(pal_bits* stream, unsigned symbol) {
    unsigned code, count;
    if (symbol < 144) { code = 48 + symbol; count = 8; }
    else if (symbol < 256) { code = 400 + symbol - 144; count = 9; }
    else if (symbol < 280) { code = symbol - 256; count = 7; }
    else { code = 192 + symbol - 280; count = 8; }
    // Huffman codes are transmitted most significant bit first.
    unsigned reversed = 0;
    for (unsigned i = 0; i < count; ++i) {
        reversed = reversed * 2 + (code & 1);
        code >>= 1;
    }
    emit_bits(stream, reversed, count);
}

static size_t fixed_deflate(uint8_t* dst, const uint8_t* src, size_t n) {
    static const unsigned base[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
                                     35,43,51,59,67,83,99,115,131,163,195,227,258};
    dst[0] = 0x78;
    dst[1] = 0x01;
    pal_bits stream = {dst + 2, 0, 0};
    emit_bits(&stream, 3, 3); // final block, fixed Huffman
    for (size_t i = 0; i < n;) {
        unsigned len = 0;
        if (i >= 4) {
            while (len < 258 && len < n-i && src[i+len] == src[i+len-4]) ++len;
        }
        if (len < 3) {
            fixed_symbol(&stream, src[i++]);
            continue;
        }
        unsigned k = 0;
        while (k < 28 && base[k+1] <= len) ++k;
        fixed_symbol(&stream, 257+k);
        if (k >= 8 && k < 28) emit_bits(&stream, len-base[k], k/4-1);
        emit_bits(&stream, 24, 5); // distance code 3 (00011 reversed)
        i += len;
    }
    fixed_symbol(&stream, 256);
    if (stream.pending) emit_bits(&stream, 0, 8-stream.pending);
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + src[i]) % 65521;
        b = (b + a) % 65521;
    }
    put_be32(stream.dst, (b << 16) | a);
    return (size_t)(stream.dst - dst) + 4;
}
#endif

// The payload is already in place at offset 8.
static void finish_chunk(uint8_t* dst, const char type[4], uint32_t len) {
    put_be32(dst, len);
    memcpy(dst + 4, type, 4);
    put_be32(dst + 8 + len, pal_crc32(dst + 4, 4u + len));
}

uint8_t* kova_pal_encode_png_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!rgba || !width || !height || width > (INT32_MAX-1)/4) return NULL;
    const size_t stride = 1 + (size_t)width * 4;
    if (height > INT32_MAX / stride) return NULL;
    const size_t n = stride * height;
#ifdef KOVA_PAL_ZLIB
    uLongf capacity = compressBound((uLong)n);
#else
    // At most nine bits per literal, plus block header, end code and zlib wrapper.
    size_t capacity = n + n/8 + 10;
#endif
    if (capacity > INT32_MAX) return NULL;
    uint8_t* scan = (uint8_t*)pal_malloc(n);
    uint8_t* png = (uint8_t*)pal_malloc(capacity + 57);
    if (!scan || !png) { free(scan); free(png); return NULL; }
    for (size_t y = 0; y < height; ++y) {
        uint8_t* row = scan + y * stride;
        *row++ = 1; // PNG Sub
        memcpy(row, rgba, 4);
        for (size_t i = 4; i < stride-1; ++i) row[i] = (uint8_t)(rgba[i] - rgba[i-4]);
        rgba += stride-1;
    }
#ifdef KOVA_PAL_ZLIB
    if (compress2(png + 41, &capacity, scan, (uLong)n, Z_DEFAULT_COMPRESSION) != Z_OK) {
        free(scan); free(png); return NULL;
    }
#else
    capacity = fixed_deflate(png + 41, scan, n);
#endif
    free(scan);
    memcpy(png, "\211PNG\r\n\032\n", 8);
    put_be32(png + 16, width);
    put_be32(png + 20, height);
    memcpy(png + 24, "\010\006\000\000\000", 5);
    finish_chunk(png + 8, "IHDR", 13);
    finish_chunk(png + 33, "IDAT", (uint32_t)capacity);
    finish_chunk(png + 45 + capacity, "IEND", 0);
    if (out_len) *out_len = capacity + 57;
    uint8_t* compact = (uint8_t*)pal_realloc(png, capacity + 57);
    return compact ? compact : png;
}
#if defined(_WIN32)
static volatile LONG g_stop_flag = 0; static SOCKET g_sig_listen_sock = INVALID_SOCKET; static DWORD g_orig_in_mode = 0, g_orig_out_mode = 0;
static bool g_tty_saved = false; static volatile LONG g_win_atomic_seq = 0;
static BOOL WINAPI pal_console_ctrl_handler(DWORD ctrl_type) { switch (ctrl_type) { case CTRL_C_EVENT:
case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT: case CTRL_SHUTDOWN_EVENT: InterlockedExchange(&g_stop_flag, 1);
if (g_sig_listen_sock != INVALID_SOCKET) { (void)shutdown(g_sig_listen_sock, SD_BOTH); } return TRUE; default: return FALSE; } }
static char* pal_wide_to_utf8(const wchar_t* w) { if (!w) return NULL; int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
if (n <= 0) return NULL; char* s = (char*)pal_malloc((size_t)n); if (!s) return NULL; if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
free(s); return NULL; } return s; } bool kova_pal_tty_enter_raw(void) {
HANDLE hin = GetStdHandle(STD_INPUT_HANDLE), hout = GetStdHandle(STD_OUTPUT_HANDLE);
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
void* kova_pal_dynlib_open(const char* path_utf8) { wchar_t* wbuf = pal_utf8_to_wide_early(path_utf8); if (!wbuf) return NULL;
HMODULE mod = LoadLibraryW(wbuf); free(wbuf); return (void*)mod; } void* kova_pal_dynlib_symbol(void* handle, const char* symbol_name) {
return (handle && symbol_name) ? (void*)GetProcAddress((HMODULE)handle, symbol_name) : NULL; } void kova_pal_dynlib_close(void* handle) {
if (handle) FreeLibrary((HMODULE)handle); } static void ensure_wsa(void) { static bool inited = false; if (!inited) { WSADATA wsa;
WSAStartup(MAKEWORD(2, 2), &wsa); inited = true; } } int32_t kova_pal_net_listen_loopback(uint16_t port_or_zero, uint16_t* out_bound_port) {
ensure_wsa(); SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); if (s == INVALID_SOCKET) return -1; BOOL excl = TRUE;
(void)setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl)); struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); addr.sin_port = htons(port_or_zero); int len = (int)sizeof(addr);
if (bind(s, (struct sockaddr*)&addr, len) != 0 || getsockname(s, (struct sockaddr*)&addr, &len) != 0 || listen(s, 32) != 0) { closesocket(s);
return -1; } u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); if (out_bound_port) *out_bound_port = ntohs(addr.sin_port); return (int32_t)s; }
int32_t kova_pal_net_accept_nb(int32_t listen_fd) { SOCKET c = accept((SOCKET)listen_fd, NULL, NULL); if (c == INVALID_SOCKET) return -1;
u_long nb = 1; ioctlsocket(c, FIONBIO, &nb); return (int32_t)c; }
int32_t kova_pal_net_poll(const int32_t* fds, const uint16_t* events, uint16_t* out_revents, uint32_t nfds, int32_t timeout_ms) {
WSAPOLLFD stack_pfds[64];
size_t ncount = (size_t)nfds; if (ncount > 64u && ncount > SIZE_MAX / sizeof(WSAPOLLFD)) return -1;
WSAPOLLFD* pfds = (nfds <= 64) ? stack_pfds : (WSAPOLLFD*)pal_malloc((size_t)nfds * sizeof(WSAPOLLFD)); if (!pfds) return -1;
for (uint32_t i = 0; i < nfds; ++i) { pfds[i].fd = (SOCKET)fds[i]; SHORT ev = 0; if (events[i] & 0x0001u) ev |= POLLIN;
if (events[i] & 0x0004u) ev |= POLLOUT; pfds[i].events = ev; pfds[i].revents = 0; } int rc = WSAPoll(pfds, (ULONG)nfds, timeout_ms);
for (uint32_t i = 0; i < nfds; ++i) { uint16_t rev = 0; if (pfds[i].revents & (POLLIN | POLLRDNORM | POLLRDBAND)) rev |= 0x0001u;
if (pfds[i].revents & (POLLOUT | POLLWRNORM)) rev |= 0x0004u; if (pfds[i].revents & POLLERR) rev |= 0x0008u;
if (pfds[i].revents & POLLHUP) rev |= 0x0010u; if (pfds[i].revents & POLLNVAL) rev |= 0x0020u; out_revents[i] = rev; }
if (pfds != stack_pfds) free(pfds); return rc; } ptrdiff_t kova_pal_net_recv_nb(int32_t fd, uint8_t* dst, size_t max_len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0; int n = recv((SOCKET)fd, (char*)dst, (int)max_len, 0); if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
if (out_would_block) *out_would_block = 1; return -1; } return (ptrdiff_t)n; }
ptrdiff_t kova_pal_net_send_nb(int32_t fd, const uint8_t* src, size_t len, int32_t* out_would_block) { if (out_would_block) *out_would_block = 0;
int n = send((SOCKET)fd, (const char*)src, (int)len, 0); if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
if (out_would_block) *out_would_block = 1; return -1; } return (ptrdiff_t)n; } void kova_pal_net_close(int32_t fd) {
if (fd >= 0) closesocket((SOCKET)fd); } int64_t kova_pal_proc_pid(void) { return (int64_t)GetCurrentProcessId(); }
int64_t kova_pal_proc_start_time_ns(int64_t pid) { HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid); if (!h) return 1;
FILETIME ct, et, kt, ut; int64_t res = 1; if (GetProcessTimes(h, &ct, &et, &kt, &ut)) { ULARGE_INTEGER u; u.LowPart = ct.dwLowDateTime;
u.HighPart = ct.dwHighDateTime; if (u.QuadPart > 116444736000000000ULL) { res = (int64_t)((u.QuadPart - 116444736000000000ULL) * 100ULL); } }
CloseHandle(h); return res > 0 ? res : 1; } int64_t kova_pal_monotonic_ns(void) { LARGE_INTEGER freq, now; if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&now)) return 0;
return pal_qpc_ticks_to_ns((int64_t)now.QuadPart, (int64_t)freq.QuadPart); } void kova_pal_sleep_ms(uint32_t ms) { Sleep(ms); }
int64_t kova_pal_file_mtime_ns(const char* path_utf8) { wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return -1;
WIN32_FILE_ATTRIBUTE_DATA data; BOOL ok = GetFileAttributesExW(wpath, GetFileExInfoStandard, &data); free(wpath); if (!ok) return -1;
ULARGE_INTEGER u; u.LowPart = data.ftLastWriteTime.dwLowDateTime; u.HighPart = data.ftLastWriteTime.dwHighDateTime;
if (u.QuadPart <= 116444736000000000ULL) return 0; return (int64_t)((u.QuadPart - 116444736000000000ULL) * 100ULL); }
bool kova_pal_proc_is_alive(int64_t pid) { if (pid <= 0) return false; HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
if (!h) return GetLastError() == ERROR_ACCESS_DENIED; DWORD code = 0; bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
CloseHandle(h); return alive; } void kova_pal_install_shutdown_signals(int32_t listen_fd) { InterlockedExchange(&g_stop_flag, 0);
g_sig_listen_sock = (listen_fd >= 0) ? (SOCKET)listen_fd : INVALID_SOCKET; (void)SetConsoleCtrlHandler(pal_console_ctrl_handler, TRUE); }
bool kova_pal_shutdown_requested(void) { return InterlockedCompareExchange(&g_stop_flag, 0, 0) != 0; }
void kova_pal_request_shutdown(void) { InterlockedExchange(&g_stop_flag, 1); } int32_t kova_pal_fs_exists(const char* path_utf8) {
wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return 0; DWORD attrs = GetFileAttributesW(wpath); free(wpath);
if (attrs == INVALID_FILE_ATTRIBUTES) return 0; return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1; }
static bool pal_mkdir_p_wide(const wchar_t* wpath) { if (!wpath || !*wpath) return false; size_t len = wcslen(wpath);
wchar_t* tmp = (wchar_t*)pal_malloc((len + 1) * sizeof(wchar_t)); if (!tmp) return false; memcpy(tmp, wpath, (len + 1) * sizeof(wchar_t));
for (wchar_t* p = tmp; *p; ++p) { if (*p == L'/' || *p == L'\\') { if (p == tmp || (p == tmp + 2 && tmp[1] == L':')) continue; wchar_t sv = *p;
*p = 0; (void)CreateDirectoryW(tmp, NULL); *p = sv; } } (void)CreateDirectoryW(tmp, NULL); DWORD attrs = GetFileAttributesW(tmp); free(tmp);
return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0; } bool kova_pal_fs_mkdir_p(const char* path_utf8) {
wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return false; bool ok = pal_mkdir_p_wide(wpath); free(wpath); return ok; }
static bool ensure_parent_dir_wide(const wchar_t* wpath) { const wchar_t* last = NULL; for (const wchar_t* p = wpath; *p; ++p) {
if (*p == L'/' || *p == L'\\') last = p; } if (!last || last == wpath || (last == wpath + 2 && wpath[1] == L':')) return true;
size_t plen = (size_t)(last - wpath); wchar_t* dir = (wchar_t*)pal_malloc((plen + 1) * sizeof(wchar_t)); if (!dir) return false;
memcpy(dir, wpath, plen * sizeof(wchar_t)); dir[plen] = 0; bool ok = pal_mkdir_p_wide(dir); free(dir); return ok; }
bool kova_pal_fs_write_file(const char* path_utf8, const uint8_t* data, size_t len, bool executable) { (void)executable;
if (len > 0 && !data) return false;
wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return false; if (!ensure_parent_dir_wide(wpath)) { free(wpath); return false; }
FILE* fp = _wfopen(wpath, L"wb"); free(wpath); if (!fp) return false; bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len); fclose(fp);
return ok; }
bool kova_pal_fs_write_atomic(const char* path_utf8, const uint8_t* data, size_t len) {
    if (!path_utf8 || !*path_utf8 || (len > 0 && !data)) return false;
    wchar_t* wpath = pal_utf8_to_wide_early(path_utf8);
    if (!wpath) return false;
    size_t plen = wcslen(wpath);
    if (plen == 0 || wpath[plen - 1] == L'/' || wpath[plen - 1] == L'\\') { free(wpath); return false; }
    if (!ensure_parent_dir_wide(wpath)) { free(wpath); return false; }
    const wchar_t* last = NULL;
    for (const wchar_t* p = wpath; *p; ++p) { if (*p == L'/' || *p == L'\\') last = p; }
    size_t dlen = last ? (size_t)(last - wpath + 1) : 0;
    size_t tcap = dlen + 64u;
    wchar_t* wtmp = (wchar_t*)pal_malloc(tcap * sizeof(wchar_t));
    if (!wtmp) { free(wpath); return false; }
    HANDLE fh = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 64; ++attempt) {
        LONG seq = InterlockedIncrement(&g_win_atomic_seq);
        if (dlen > 0) memcpy(wtmp, wpath, dlen * sizeof(wchar_t));
        int n = _snwprintf(wtmp + dlen, tcap - dlen, L".kova-tmp-%lu-%lu-%ld",
                           (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(), (long)seq);
        if (n <= 0 || (size_t)n >= tcap - dlen) { free(wtmp); free(wpath); return false; }
        fh = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (fh == INVALID_HANDLE_VALUE) { free(wtmp); free(wpath); return false; }
    bool ok = true;
    size_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off > 0x40000000u) ? 0x40000000u : (DWORD)(len - off);
        DWORD wrote = 0;
        if (!WriteFile(fh, data + off, chunk, &wrote, NULL) || wrote == 0) { ok = false; break; }
        off += (size_t)wrote;
    }
    if (ok) (void)FlushFileBuffers(fh);
    CloseHandle(fh);
    if (!ok) { (void)DeleteFileW(wtmp); free(wtmp); free(wpath); return false; }
    BOOL moved = MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!moved) (void)DeleteFileW(wtmp);
    free(wtmp);
    free(wpath);
    return moved != 0;
}
bool kova_pal_fs_copy_file(const char* src_utf8, const char* dst_utf8) {
wchar_t* wsrc = pal_utf8_to_wide_early(src_utf8); wchar_t* wdst = pal_utf8_to_wide_early(dst_utf8);
if (!wsrc || !wdst) { free(wsrc); free(wdst); return false; } bool ok = ensure_parent_dir_wide(wdst) && (CopyFileW(wsrc, wdst, FALSE) != 0);
free(wsrc); free(wdst); return ok; } static bool pal_remove_all_wide(const wchar_t* wpath) { DWORD attrs = GetFileAttributesW(wpath);
if (attrs == INVALID_FILE_ATTRIBUTES) return true; if (attrs & FILE_ATTRIBUTE_READONLY) {
(void)SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY); } if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) { return RemoveDirectoryW(wpath) != 0; } size_t plen = wcslen(wpath);
wchar_t* pattern = (wchar_t*)pal_malloc((plen + 4) * sizeof(wchar_t)); if (!pattern) return false; memcpy(pattern, wpath, plen * sizeof(wchar_t));
size_t pos = plen; if (pos > 0 && pattern[pos - 1] != L'\\' && pattern[pos - 1] != L'/') pattern[pos++] = L'\\'; pattern[pos++] = L'*';
pattern[pos] = 0; WIN32_FIND_DATAW fdata; HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fdata, FindExSearchNameMatch, NULL,
FIND_FIRST_EX_LARGE_FETCH); free(pattern); if (h != INVALID_HANDLE_VALUE) { do {
if (wcscmp(fdata.cFileName, L".") == 0 || wcscmp(fdata.cFileName, L"..") == 0) continue; size_t clen = wcslen(fdata.cFileName);
wchar_t* child = (wchar_t*)pal_malloc((plen + clen + 3) * sizeof(wchar_t)); if (!child) continue; memcpy(child, wpath, plen * sizeof(wchar_t));
size_t cpos = plen; if (cpos > 0 && child[cpos - 1] != L'\\' && child[cpos - 1] != L'/') child[cpos++] = L'\\';
memcpy(child + cpos, fdata.cFileName, (clen + 1) * sizeof(wchar_t)); (void)pal_remove_all_wide(child); free(child);
} while (FindNextFileW(h, &fdata)); FindClose(h); } return RemoveDirectoryW(wpath) != 0; } return DeleteFileW(wpath) != 0; }
bool kova_pal_fs_remove_all(const char* path_utf8) { wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return false;
bool ok = pal_remove_all_wide(wpath); free(wpath); return ok; } char* kova_pal_fs_realpath(const char* path_utf8) {
wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return NULL; wchar_t* wfull = _wfullpath(NULL, wpath, 0); free(wpath);
if (!wfull) return NULL; char* utf8 = pal_wide_to_utf8(wfull); free(wfull); if (utf8) { for (char* p = utf8; *p; ++p) { if (*p == '\\') *p = '/'; } }
return utf8; } char* kova_pal_fs_list_dir_lines(const char* dir_utf8) { wchar_t* wdir = pal_utf8_to_wide_early(dir_utf8); if (!wdir) return NULL;
size_t dlen = wcslen(wdir); wchar_t* pattern = (wchar_t*)pal_malloc((dlen + 4) * sizeof(wchar_t)); if (!pattern) { free(wdir); return NULL; }
memcpy(pattern, wdir, dlen * sizeof(wchar_t)); size_t pos = dlen;
if (pos > 0 && pattern[pos - 1] != L'\\' && pattern[pos - 1] != L'/') pattern[pos++] = L'\\'; pattern[pos++] = L'*'; pattern[pos] = 0; free(wdir);
WIN32_FIND_DATAW fdata; HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fdata, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
free(pattern); if (h == INVALID_HANDLE_VALUE) return NULL; size_t cap = 1024, len = 0; char* out = (char*)pal_malloc(cap);
if (!out) { FindClose(h); return NULL; } out[0] = 0; do { if (wcscmp(fdata.cFileName, L".") == 0 || wcscmp(fdata.cFileName, L"..") == 0) continue;
char* name = pal_wide_to_utf8(fdata.cFileName); if (!name) { free(out); FindClose(h); return NULL; } size_t nlen = strlen(name);
if (nlen > SIZE_MAX - 2u || len > SIZE_MAX - nlen - 2u) { free(name); free(out); FindClose(h); return NULL; }
size_t needed = len + nlen + 2u;
if (needed > cap) {
size_t ncap = (needed <= SIZE_MAX / 2u) ? (needed * 2u) : needed;
char* nb = (char*)pal_realloc(out, ncap); if (!nb) { free(name); free(out); FindClose(h); return NULL; } out = nb; cap = ncap; }
memcpy(out + len, name, nlen); len += nlen; out[len++] = '\n'; out[len] = 0; free(name); } while (FindNextFileW(h, &fdata));
FindClose(h); return out; }
typedef struct { HANDLE pipe; uint8_t* data; size_t len; size_t cap; bool oom; } PalPipeDrain;
static DWORD WINAPI pal_drain_pipe_thread(LPVOID param) {
    PalPipeDrain* d = (PalPipeDrain*)param;
    d->cap = 4097u; d->len = 0; d->oom = false;
    d->data = (uint8_t*)pal_malloc(d->cap);
    if (!d->data) {
        d->oom = true;
        if (d->pipe) { CloseHandle(d->pipe); d->pipe = NULL; }
        return 1;
    }
    uint8_t chunk[4096]; DWORD got = 0;
    while (ReadFile(d->pipe, chunk, sizeof(chunk), &got, NULL) && got > 0) {
        if (d->len > SIZE_MAX - (size_t)got - 1u) {
            free(d->data); d->data = NULL; d->len = 0; d->oom = true;
            if (d->pipe) { CloseHandle(d->pipe); d->pipe = NULL; }
            return 1;
        }
        size_t needed = d->len + (size_t)got + 1u;
        if (needed > d->cap) {
            size_t ncap = d->cap;
            while (ncap < needed) {
                if (ncap > SIZE_MAX / 2u) { ncap = needed; break; }
                ncap *= 2u;
            }
            uint8_t* nb = (uint8_t*)pal_realloc(d->data, ncap);
            if (!nb) {
                free(d->data); d->data = NULL; d->len = 0; d->oom = true;
                if (d->pipe) { CloseHandle(d->pipe); d->pipe = NULL; }
                return 1;
            }
            d->data = nb; d->cap = ncap;
        }
        memcpy(d->data + d->len, chunk, got); d->len += got;
    }
    d->data[d->len] = 0;
    if (d->pipe) { CloseHandle(d->pipe); d->pipe = NULL; }
    return 0;
}
static bool pal_is_batch_ext(const wchar_t* path) {
const wchar_t* dot = wcsrchr(path, L'.'); if (!dot) return false; return _wcsicmp(dot, L".bat") == 0 || _wcsicmp(dot, L".cmd") == 0; }
static bool pal_has_bad_batch_char(const wchar_t* arg) {
    for (const wchar_t* p = arg; *p; ++p) {
        if (*p == L'"' || *p == L'%' || *p == L'!' || *p == L'\r' || *p == L'\n') return true;
    }
    return false;
}
static bool pal_wstr_append(wchar_t** buf, size_t* len, size_t* cap, const wchar_t* src, size_t slen) {
    const size_t max_wchars = SIZE_MAX / sizeof(wchar_t);
    if (slen >= max_wchars || *len >= max_wchars - slen) return false;
    size_t needed = *len + slen + 1u;
    if (needed > *cap) {
        size_t ncap = (*cap == 0) ? 512u : *cap;
        while (ncap < needed) {
            if (ncap > max_wchars / 2u) { ncap = needed; break; }
            ncap *= 2u;
        }
        if (ncap > max_wchars) return false;
        wchar_t* nb = (wchar_t*)pal_realloc(*buf, ncap * sizeof(wchar_t));
        if (!nb) return false;
        *buf = nb;
        *cap = ncap;
    }
    if (slen > 0) memcpy(*buf + *len, src, slen * sizeof(wchar_t));
    *len += slen;
    (*buf)[*len] = 0;
    return true;
} static bool pal_append_win_arg(wchar_t** buf, size_t* len, size_t* cap, const wchar_t* arg) {
if (*len > 0 && !pal_wstr_append(buf, len, cap, L" ", 1)) return false; if (!pal_wstr_append(buf, len, cap, L"\"", 1)) return false;
for (const wchar_t* p = arg; ; ++p) { size_t slashes = 0; while (*p == L'\\') { ++slashes; ++p; } if (*p == 0) {
for (size_t i = 0; i < slashes * 2; ++i) if (!pal_wstr_append(buf, len, cap, L"\\", 1)) return false; break; } if (*p == L'"') {
for (size_t i = 0; i < slashes * 2 + 1; ++i) if (!pal_wstr_append(buf, len, cap, L"\\", 1)) return false; } else {
for (size_t i = 0; i < slashes; ++i) if (!pal_wstr_append(buf, len, cap, L"\\", 1)) return false; }
if (!pal_wstr_append(buf, len, cap, p, 1)) return false; } return pal_wstr_append(buf, len, cap, L"\"", 1); }
static bool pal_append_batch_arg(wchar_t** buf, size_t* len, size_t* cap, const wchar_t* arg, bool leading_space) {
for (const wchar_t* p = arg; *p; ++p) { if (*p == L'"' || *p == L'%' || *p == L'!' || *p == L'\r' || *p == L'\n') return false; }
if (leading_space && !pal_wstr_append(buf, len, cap, L" ", 1)) return false; return pal_wstr_append(buf, len, cap, L"\"", 1) &&
pal_wstr_append(buf, len, cap, arg, wcslen(arg)) && pal_wstr_append(buf, len, cap, L"\"", 1); } static int pal_env_cmp(const void* a, const void* b) {
const wchar_t* sa = *(const wchar_t* const*)a; const wchar_t* sb = *(const wchar_t* const*)b; const wchar_t* eqa = wcschr(sa, L'=');
const wchar_t* eqb = wcschr(sb, L'='); int la = eqa ? (int)(eqa - sa) : (int)wcslen(sa); int lb = eqb ? (int)(eqb - sb) : (int)wcslen(sb);
int r = CompareStringOrdinal(sa, la, sb, lb, TRUE); return (r == CSTR_LESS_THAN) ? -1 : (r == CSTR_GREATER_THAN ? 1 : 0); }
static wchar_t* pal_build_env_block(const char* env_lines_utf8) {
    if (!env_lines_utf8 || !*env_lines_utf8) return NULL;
    size_t count = 0, cap = 64;
    wchar_t** entries = (wchar_t**)pal_malloc(cap * sizeof(wchar_t*));
    if (!entries) return NULL;
    bool oom = false;
    LPWCH base = GetEnvironmentStringsW();
    if (base) {
        for (const wchar_t* p = base; *p; p += wcslen(p) + 1) {
            size_t elen = wcslen(p);
            wchar_t* copy = (wchar_t*)pal_malloc((elen + 1) * sizeof(wchar_t));
            if (!copy) { oom = true; break; }
            memcpy(copy, p, (elen + 1) * sizeof(wchar_t));
            if (count == cap) {
                if (cap > SIZE_MAX / (2u * sizeof(wchar_t*))) { free(copy); oom = true; break; }
                size_t ncap = cap * 2u;
                wchar_t** nb = (wchar_t**)pal_realloc(entries, ncap * sizeof(wchar_t*));
                if (!nb) { free(copy); oom = true; break; }
                entries = nb; cap = ncap;
            }
            entries[count++] = copy;
        }
        FreeEnvironmentStringsW(base);
    }
    if (oom) { for (size_t i = 0; i < count; ++i) free(entries[i]); free(entries); return NULL; }
    const char* p = env_lines_utf8;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t l = eol ? (size_t)(eol - p) : strlen(p);
        if (l > 0 && p[l - 1] == '\r') --l;
        const char* eq = (const char*)memchr(p, '=', l);
        if (eq && eq > p) {
            char* line = (char*)pal_malloc(l + 1);
            if (!line) { oom = true; break; }
            memcpy(line, p, l); line[l] = 0;
            wchar_t* wline = pal_utf8_to_wide_early(line); free(line);
            if (!wline) { oom = true; break; }
            const wchar_t* weq = wcschr(wline, L'='); int klen = weq ? (int)(weq - wline) : 0; bool replaced = false;
            for (size_t i = 0; i < count; ++i) {
                const wchar_t* eeq = wcschr(entries[i], L'='); int eklen = eeq ? (int)(eeq - entries[i]) : 0;
                if (eklen == klen && CompareStringOrdinal(entries[i], eklen, wline, klen, TRUE) == CSTR_EQUAL) {
                    free(entries[i]); entries[i] = wline; replaced = true; break;
                }
            }
            if (!replaced) {
                if (count == cap) {
                    if (cap > SIZE_MAX / (2u * sizeof(wchar_t*))) { free(wline); oom = true; break; }
                    size_t ncap = cap * 2u;
                    wchar_t** nb = (wchar_t**)pal_realloc(entries, ncap * sizeof(wchar_t*));
                    if (!nb) { free(wline); oom = true; break; }
                    entries = nb; cap = ncap;
                }
                entries[count++] = wline;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (oom) { for (size_t i = 0; i < count; ++i) free(entries[i]); free(entries); return NULL; }
    qsort(entries, count, sizeof(wchar_t*), pal_env_cmp);
    size_t total = 1;
    for (size_t i = 0; i < count; ++i) total += wcslen(entries[i]) + 1;
    wchar_t* block = (wchar_t*)pal_malloc(total * sizeof(wchar_t));
    if (block) {
        size_t pos = 0;
        for (size_t i = 0; i < count; ++i) {
            size_t elen = wcslen(entries[i]) + 1;
            memcpy(block + pos, entries[i], elen * sizeof(wchar_t));
            pos += elen;
        }
        block[pos] = 0;
    }
    for (size_t i = 0; i < count; ++i) free(entries[i]);
    free(entries);
    return block;
}
int32_t kova_pal_proc_exec_capture(const char* const* argv_utf8, const char* cwd_utf8, const char* env_lines_utf8,
uint8_t** out_stdout, size_t* out_stdout_len, uint8_t** out_stderr, size_t* out_stderr_len) { if (out_stdout) *out_stdout = NULL;
if (out_stdout_len) *out_stdout_len = 0; if (out_stderr) *out_stderr = NULL; if (out_stderr_len) *out_stderr_len = 0;
if (!argv_utf8 || !argv_utf8[0] || !argv_utf8[0][0]) return -1; wchar_t* wprog = pal_utf8_to_wide_early(argv_utf8[0]); if (!wprog) return -1;
wchar_t resolved[32768]; wchar_t* filename = NULL; bool is_batch = false; DWORD rlen = SearchPathW(NULL, wprog, NULL, 32768, resolved, &filename);
if (rlen > 0 && rlen < 32768 && pal_is_batch_ext(resolved)) { is_batch = true; } else {
rlen = SearchPathW(NULL, wprog, L".exe", 32768, resolved, &filename); if (rlen == 0 || rlen >= 32768) {
rlen = SearchPathW(NULL, wprog, L".bat", 32768, resolved, &filename); if (rlen > 0 && rlen < 32768) is_batch = true; else {
rlen = SearchPathW(NULL, wprog, L".cmd", 32768, resolved, &filename); if (rlen > 0 && rlen < 32768) is_batch = true; } } }
if (rlen == 0 || rlen >= 32768) { free(wprog); return 127; } wchar_t app_path[32768]; wchar_t* cmdline = NULL; size_t clen = 0, ccap = 0;
bool ok = true; bool bad_arg = false; if (is_batch) { UINT slen = GetSystemDirectoryW(app_path, 32760); if (slen == 0 || slen >= 32760) { free(wprog); return 126; }
wcscpy(app_path + slen, L"\\cmd.exe");
if (pal_has_bad_batch_char(resolved)) { bad_arg = true; ok = false; }
else { ok = pal_append_win_arg(&cmdline, &clen, &ccap, app_path) &&
pal_wstr_append(&cmdline, &clen, &ccap, L" /d /v:off /s /c \"", 18) && pal_append_batch_arg(&cmdline, &clen, &ccap, resolved, false); }
for (size_t i = 1; ok && argv_utf8[i]; ++i) { wchar_t* warg = pal_utf8_to_wide_early(argv_utf8[i]);
if (!warg) { ok = false; } else if (pal_has_bad_batch_char(warg)) { bad_arg = true; ok = false; }
else { ok = pal_append_batch_arg(&cmdline, &clen, &ccap, warg, true); } free(warg); }
ok = ok && pal_wstr_append(&cmdline, &clen, &ccap, L"\"", 1);
} else { wcscpy(app_path, resolved); ok = pal_append_win_arg(&cmdline, &clen, &ccap, wprog); for (size_t i = 1; ok && argv_utf8[i]; ++i) {
wchar_t* warg = pal_utf8_to_wide_early(argv_utf8[i]); ok = warg && pal_append_win_arg(&cmdline, &clen, &ccap, warg); free(warg); } } free(wprog);
if (!ok || !cmdline) { free(cmdline); return bad_arg ? 126 : -1; }
if (clen >= 32767) { free(cmdline); return 126; }
SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
HANDLE child_io[3] = { INVALID_HANDLE_VALUE, NULL, NULL }; HANDLE out_read = NULL, err_read = NULL;
child_io[0] = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
if (child_io[0] == INVALID_HANDLE_VALUE || !CreatePipe(&out_read, &child_io[1], &sa, 0) || !SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0) ||
!CreatePipe(&err_read, &child_io[2], &sa, 0) || !SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0)) {
if (child_io[0] != INVALID_HANDLE_VALUE) CloseHandle(child_io[0]); if (child_io[1]) CloseHandle(child_io[1]);
if (child_io[2]) CloseHandle(child_io[2]); if (out_read) CloseHandle(out_read); if (err_read) CloseHandle(err_read); free(cmdline); return -1; }
SIZE_T attr_size = 0; InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
LPPROC_THREAD_ATTRIBUTE_LIST attr_list = (attr_size > 0) ? (LPPROC_THREAD_ATTRIBUTE_LIST)pal_malloc(attr_size) : NULL;
const bool need_cwd = (cwd_utf8 && *cwd_utf8);
const bool need_env = (env_lines_utf8 && *env_lines_utf8);
wchar_t* wcwd = need_cwd ? pal_utf8_to_wide_early(cwd_utf8) : NULL;
wchar_t* env_block = need_env ? pal_build_env_block(env_lines_utf8) : NULL;
if (!attr_list || (need_cwd && !wcwd) || (need_env && !env_block)) {
    free(attr_list); free(env_block); free(wcwd); free(cmdline);
    CloseHandle(child_io[0]); CloseHandle(child_io[1]); CloseHandle(child_io[2]);
    CloseHandle(out_read); CloseHandle(err_read);
    return -1;
}
STARTUPINFOEXW si; memset(&si, 0, sizeof(si));
si.StartupInfo.cb = sizeof(si); si.StartupInfo.dwFlags = STARTF_USESTDHANDLES; si.StartupInfo.hStdInput = child_io[0];
si.StartupInfo.hStdOutput = child_io[1]; si.StartupInfo.hStdError = child_io[2]; si.lpAttributeList = attr_list;
PROCESS_INFORMATION pi; memset(&pi, 0, sizeof(pi)); BOOL started = FALSE;
if (InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
if (UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, child_io, sizeof(child_io), NULL, NULL)) {
DWORD flags = EXTENDED_STARTUPINFO_PRESENT | (env_block ? CREATE_UNICODE_ENVIRONMENT : 0);
started = CreateProcessW(app_path, cmdline, NULL, NULL, TRUE, flags, env_block, wcwd, &si.StartupInfo, &pi); }
DeleteProcThreadAttributeList(attr_list); } free(attr_list); free(env_block); free(wcwd); free(cmdline); CloseHandle(child_io[0]);
CloseHandle(child_io[1]); CloseHandle(child_io[2]); if (!started) { CloseHandle(out_read); CloseHandle(err_read); return 126; }
CloseHandle(pi.hThread); PalPipeDrain err_drain = { err_read, NULL, 0, 0, false }; PalPipeDrain out_drain = { out_read, NULL, 0, 0, false };
HANDLE err_thread = CreateThread(NULL, 0, pal_drain_pipe_thread, &err_drain, 0, NULL);
(void)pal_drain_pipe_thread(&out_drain);
if (err_thread) {
    WaitForSingleObject(err_thread, INFINITE);
    CloseHandle(err_thread);
} else if (out_drain.oom) {
    if (err_drain.pipe) { CloseHandle(err_drain.pipe); err_drain.pipe = NULL; }
} else {
    (void)pal_drain_pipe_thread(&err_drain);
}
if (out_drain.pipe) { CloseHandle(out_drain.pipe); out_drain.pipe = NULL; }
if (err_drain.pipe) { CloseHandle(err_drain.pipe); err_drain.pipe = NULL; }
WaitForSingleObject(pi.hProcess, INFINITE); DWORD exit_code = 1; (void)GetExitCodeProcess(pi.hProcess, &exit_code);
CloseHandle(pi.hProcess);
if (out_drain.oom || err_drain.oom) {
    free(out_drain.data);
    free(err_drain.data);
    return -1;
}
if (out_stdout) *out_stdout = out_drain.data; else free(out_drain.data);
if (out_stdout_len) *out_stdout_len = out_drain.len; if (out_stderr) *out_stderr = err_drain.data; else free(err_drain.data);
if (out_stderr_len) *out_stderr_len = err_drain.len; return (int32_t)exit_code; }
/* Minimal Win32 shims for Pure-Kova tooling/tests that probe symlinks or env vars via POSIX names. */
ptrdiff_t readlink(const char* path_utf8, char* buf, size_t bufsiz) { wchar_t* wpath = pal_utf8_to_wide_early(path_utf8); if (!wpath) return -1;
DWORD attrs = GetFileAttributesW(wpath); free(wpath); if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return -1;
if (buf && bufsiz > 0) buf[0] = '/'; return 1; } int setenv(const char* name, const char* value, int overwrite) {
if (!name || !*name || !value) return -1; if (!overwrite && getenv(name) != NULL) return 0; return _putenv_s(name, value) == 0 ? 0 : -1; }
int unsetenv(const char* name) { if (!name || !*name) return -1; return _putenv_s(name, "") == 0 ? 0 : -1; }
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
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
struct pollfd stack_pfds[64];
size_t ncount = (size_t)nfds; if (ncount > 64u && ncount > SIZE_MAX / sizeof(struct pollfd)) return -1;
struct pollfd* pfds = (nfds <= 64) ? stack_pfds : (struct pollfd*)pal_malloc((size_t)nfds * sizeof(struct pollfd));
if (!pfds) return -1; for (uint32_t i = 0; i < nfds; ++i) { pfds[i].fd = fds[i]; pfds[i].events = (short)events[i]; pfds[i].revents = 0; }
int rc = poll(pfds, (nfds_t)nfds, timeout_ms); for (uint32_t i = 0; i < nfds; ++i) out_revents[i] = (uint16_t)pfds[i].revents;
if (pfds != stack_pfds) free(pfds); return rc; } ptrdiff_t kova_pal_net_recv_nb(int32_t fd, uint8_t* dst, size_t max_len, int32_t* out_would_block) {
if (out_would_block) *out_would_block = 0; ssize_t n; do { n = recv(fd, dst, max_len, 0); } while (n < 0 && errno == EINTR);
if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { if (out_would_block) *out_would_block = 1; } return (ptrdiff_t)n; }
ptrdiff_t kova_pal_net_send_nb(int32_t fd, const uint8_t* src, size_t len, int32_t* out_would_block) { if (out_would_block) *out_would_block = 0;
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
return S_ISDIR(st.st_mode) ? 2 : 1; }
bool kova_pal_fs_mkdir_p(const char* path_utf8) {
    if (!path_utf8 || !*path_utf8) return false;
    size_t plen = strlen(path_utf8);
    char* tmp = (char*)pal_malloc(plen + 1u);
    if (!tmp) return false;
    memcpy(tmp, path_utf8, plen + 1u);
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = 0;
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
    bool ok = (kova_pal_fs_exists(tmp) == 2);
    free(tmp);
    return ok;
}
static bool ensure_parent_dir(const char* path_utf8) {
    const char* slash = strrchr(path_utf8, '/');
    if (!slash || slash == path_utf8) return true;
    size_t plen = (size_t)(slash - path_utf8);
    char* dir = (char*)pal_malloc(plen + 1u);
    if (!dir) return false;
    memcpy(dir, path_utf8, plen);
    dir[plen] = 0;
    bool ok = kova_pal_fs_mkdir_p(dir);
    free(dir);
    return ok;
}
bool kova_pal_fs_write_file(const char* path_utf8, const uint8_t* data, size_t len, bool executable) {
    if (!path_utf8 || !*path_utf8 || (len > 0 && !data) || !ensure_parent_dir(path_utf8)) return false;
    int fd = open(path_utf8, O_WRONLY | O_CREAT | O_TRUNC, executable ? 0755 : 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += (size_t)n;
    }
    if (executable) (void)fchmod(fd, 0755);
    return close(fd) == 0;
}
bool kova_pal_fs_write_atomic(const char* path_utf8, const uint8_t* data, size_t len) {
    if (!path_utf8 || !*path_utf8 || (len > 0 && !data)) return false;
    size_t plen = strlen(path_utf8);
    if (path_utf8[plen - 1u] == '/') return false;
    if (!ensure_parent_dir(path_utf8)) return false;
    static const char k_suffix[] = ".kova-tmp-XXXXXX";
    const size_t suffix_len = sizeof(k_suffix) - 1u;
    const char* slash = strrchr(path_utf8, '/');
    size_t prefix_len = slash ? (size_t)(slash - path_utf8 + 1) : 0u;
    if (prefix_len > SIZE_MAX - suffix_len - 1u) return false;
    char* tmp = (char*)pal_malloc(prefix_len + suffix_len + 1u);
    if (!tmp) return false;
    if (prefix_len > 0u) memcpy(tmp, path_utf8, prefix_len);
    memcpy(tmp + prefix_len, k_suffix, suffix_len + 1u);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(tmp);
        return false;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            (void)unlink(tmp);
            free(tmp);
            return false;
        }
        off += (size_t)n;
    }
    if (fsync(fd) != 0 && errno != EINVAL && errno != EROFS) {
        close(fd);
        (void)unlink(tmp);
        free(tmp);
        return false;
    }
    if (close(fd) != 0) {
        (void)unlink(tmp);
        free(tmp);
        return false;
    }
    if (rename(tmp, path_utf8) != 0) {
        (void)unlink(tmp);
        free(tmp);
        return false;
    }
    free(tmp);
    return true;
}
bool kova_pal_fs_copy_file(const char* src_utf8, const char* dst_utf8) { size_t len = 0;
uint8_t* data = kova_pal_fs_read_file(src_utf8, &len); if (!data) return false; struct stat st;
bool exec = (stat(src_utf8, &st) == 0) && ((st.st_mode & S_IXUSR) != 0); bool ok = kova_pal_fs_write_file(dst_utf8, data, len, exec);
free(data); return ok; }
bool kova_pal_fs_remove_all(const char* path_utf8) {
    if (!path_utf8) return false;
    struct stat st;
    if (lstat(path_utf8, &st) != 0) return true;
    if (!S_ISDIR(st.st_mode)) return unlink(path_utf8) == 0;
    DIR* d = opendir(path_utf8);
    if (!d) return false;
    size_t plen = strlen(path_utf8);
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t nlen = strlen(ent->d_name);
        if (nlen > SIZE_MAX - 2u || plen > SIZE_MAX - nlen - 2u) { closedir(d); return false; }
        char* child = (char*)pal_malloc(plen + nlen + 2u);
        if (!child) { closedir(d); return false; }
        memcpy(child, path_utf8, plen);
        child[plen] = '/';
        memcpy(child + plen + 1u, ent->d_name, nlen + 1u);
        (void)kova_pal_fs_remove_all(child);
        free(child);
    }
    closedir(d);
    return rmdir(path_utf8) == 0;
}
char* kova_pal_fs_realpath(const char* path_utf8) { return path_utf8 ? realpath(path_utf8, NULL) : NULL; }
char* kova_pal_fs_list_dir_lines(const char* dir_utf8) {
    if (!dir_utf8) return NULL;
    DIR* d = opendir(dir_utf8);
    if (!d) return NULL;
    size_t cap = 1024, len = 0;
    char* out = (char*)pal_malloc(cap);
    if (!out) {
        closedir(d);
        return NULL;
    }
    out[0] = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t nlen = strlen(ent->d_name);
        if (nlen > SIZE_MAX - 2u || len > SIZE_MAX - nlen - 2u) {
            free(out);
            closedir(d);
            return NULL;
        }
        size_t needed = len + nlen + 2u;
        if (needed > cap) {
            size_t ncap = (needed <= SIZE_MAX / 2u) ? (needed * 2u) : needed;
            char* nb = (char*)pal_realloc(out, ncap);
            if (!nb) {
                free(out);
                closedir(d);
                return NULL;
            }
            out = nb;
            cap = ncap;
        }
        memcpy(out + len, ent->d_name, nlen);
        len += nlen;
        out[len++] = '\n';
        out[len] = 0;
    }
    closedir(d);
    return out;
}
int32_t kova_pal_proc_exec_capture(const char* const* argv_utf8, const char* cwd_utf8, const char* env_lines_utf8,
uint8_t** out_stdout, size_t* out_stdout_len, uint8_t** out_stderr, size_t* out_stderr_len) {
    if (out_stdout) *out_stdout = NULL;
    if (out_stdout_len) *out_stdout_len = 0;
    if (out_stderr) *out_stderr = NULL;
    if (out_stderr_len) *out_stderr_len = 0;
    if (!argv_utf8 || !argv_utf8[0] || !argv_utf8[0][0]) return -1;
    int out_pipe[2], err_pipe[2];
    if (pipe(out_pipe) != 0) return -1;
    if (pipe(err_pipe) != 0) { close(out_pipe[0]); close(out_pipe[1]); return -1; }
    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]); close(err_pipe[0]); close(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        close(out_pipe[0]); close(err_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO); dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[1]); close(err_pipe[1]);
        if (cwd_utf8 && *cwd_utf8 && chdir(cwd_utf8) != 0) _Exit(127);
        if (env_lines_utf8 && *env_lines_utf8) {
            const char* p = env_lines_utf8;
            while (*p) {
                const char* eol = strchr(p, '\n');
                size_t l = eol ? (size_t)(eol - p) : strlen(p);
                const char* eq = (const char*)memchr(p, '=', l);
                if (eq) {
                    char k[256], v[4096];
                    size_t kl = (size_t)(eq - p), vl = l - kl - 1u;
                    if (kl < sizeof(k) && vl < sizeof(v)) {
                        memcpy(k, p, kl); k[kl] = 0;
                        memcpy(v, eq + 1, vl); v[vl] = 0;
                        setenv(k, v, 1);
                    }
                }
                if (!eol) break;
                p = eol + 1;
            }
        }
        execvp(argv_utf8[0], (char* const*)argv_utf8);
        _Exit(127);
    }
    close(out_pipe[1]); close(err_pipe[1]);
    (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    size_t ocap = 4097u, olen = 0, ecap = 4097u, elen = 0;
    uint8_t* obuf = (uint8_t*)pal_malloc(ocap);
    uint8_t* ebuf = (uint8_t*)pal_malloc(ecap);
    bool oom = (!obuf || !ebuf);
    bool o_open = !oom, e_open = !oom;
    while ((o_open || e_open) && !oom) {
        struct pollfd pfds[2] = {
            { o_open ? out_pipe[0] : -1, POLLIN, 0 },
            { e_open ? err_pipe[0] : -1, POLLIN, 0 },
        };
        int prc = poll(pfds, 2, 100);
        if (prc < 0 && errno == EINTR) continue;
        if (o_open && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (olen > SIZE_MAX - 4097u) { oom = true; break; }
            if (olen + 4096u + 1u > ocap) {
                if (ocap > SIZE_MAX / 2u) { oom = true; break; }
                size_t ncap = ocap * 2u;
                uint8_t* nb = (uint8_t*)pal_realloc(obuf, ncap);
                if (!nb) { oom = true; break; }
                obuf = nb;
                ocap = ncap;
            }
            ssize_t n = read(out_pipe[0], obuf + olen, 4096);
            if (n > 0) olen += (size_t)n;
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) o_open = false;
        }
        if (e_open && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (elen > SIZE_MAX - 4097u) { oom = true; break; }
            if (elen + 4096u + 1u > ecap) {
                if (ecap > SIZE_MAX / 2u) { oom = true; break; }
                size_t ncap = ecap * 2u;
                uint8_t* nb = (uint8_t*)pal_realloc(ebuf, ncap);
                if (!nb) { oom = true; break; }
                ebuf = nb;
                ecap = ncap;
            }
            ssize_t n = read(err_pipe[0], ebuf + elen, 4096);
            if (n > 0) elen += (size_t)n;
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) e_open = false;
        }
    }
    close(out_pipe[0]); close(err_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (oom) {
        free(obuf);
        free(ebuf);
        return -1;
    }
    obuf[olen] = 0; ebuf[elen] = 0;
    if (out_stdout) *out_stdout = obuf; else free(obuf);
    if (out_stdout_len) *out_stdout_len = olen;
    if (out_stderr) *out_stderr = ebuf; else free(ebuf);
    if (out_stderr_len) *out_stderr_len = elen;
    if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + (int32_t)WTERMSIG(status);
    return 1;
}
#endif
void kova_pal_call_void_i64(void* fn, int64_t a) { if (fn) ((void(*)(int64_t))fn)(a); }
bool kova_pal_call_bool_i64(void* fn, int64_t a) { return fn ? ((bool(*)(int64_t))fn)(a) : false; }
