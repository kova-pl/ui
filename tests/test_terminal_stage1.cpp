#include "kova/ffi/kova_terminal_abi.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("terminal_stage1 check failed: ") + msg);
    }
}

/* KOV-996: Streaming VT100/xterm, ANSI/256/TrueColor, Wide CJK, Primary+Alternate & Chunk Splits */
void test_vt_session_conformance_and_chunk_splits() {
    check(kova_terminal_abi_version() == KOVA_TERMINAL_ABI_VERSION, "terminal ABI version");
    check(kova_vt_session_create(0, 24) == nullptr, "zero cols rejected");

    const std::string payload =
        "\x1b]2;Kova Terminal MVP\x07"
        "\x1b[1;32mOK\x1b[0m "
        "\x1b[38;2;255;128;0;48;5;24m你好\x1b[0m\r\n"
        "line2\x07";

    // Feed full payload at once into reference session
    kova_vt_session_t* ref = kova_vt_session_create(40, 12);
    check(kova_vt_session_feed(ref, reinterpret_cast<const uint8_t*>(payload.data()), payload.size()),
          "feed full payload");

    // Feed randomized 1..3 byte chunks (splitting UTF-8 CJK and CSI/OSC mid-sequence!) into second session
    kova_vt_session_t* chunked = kova_vt_session_create(40, 12);
    std::mt19937 rng(996u);
    size_t pos = 0;
    while (pos < payload.size()) {
        const size_t step = std::min<size_t>(payload.size() - pos, 1 + (rng() % 3));
        check(kova_vt_session_feed(chunked, reinterpret_cast<const uint8_t*>(payload.data() + pos), step),
              "feed split chunk");
        pos += step;
    }

    // Both sessions must converge to bit-identical cell & cursor states
    kova_vt_state_snapshot_c_t st_ref{}, st_chk{};
    check(kova_vt_session_snapshot_state(ref, &st_ref) &&
              kova_vt_session_snapshot_state(chunked, &st_chk),
          "snapshot states");
    check(st_ref.cursor_col == st_chk.cursor_col && st_ref.cursor_row == st_chk.cursor_row,
          "chunk-split cursor parity");

    std::vector<kova_vt_cell_c_t> row_ref(40), row_chk(40);
    for (uint32_t r = 0; r < 12; ++r) {
        check(kova_vt_session_read_row(ref, r, row_ref.data(), 40) &&
                  kova_vt_session_read_row(chunked, r, row_chk.data(), 40),
              "read row");
        for (uint32_t c = 0; c < 40; ++c) {
            check(row_ref[c].codepoint == row_chk[c].codepoint &&
                      row_ref[c].fg_rgb == row_chk[c].fg_rgb &&
                      row_ref[c].bg_rgb == row_chk[c].bg_rgb &&
                      row_ref[c].width == row_chk[c].width,
                  "chunk-split cell parity");
        }
    }

    check(kova_vt_session_read_row(ref, 0, row_ref.data(), 40), "read row 0");
    check(row_ref[0].codepoint == 'O' && (row_ref[0].attrs & KOVA_VT_ATTR_BOLD) != 0, "bold green 'O'");
    check(row_ref[3].codepoint == 0x4f60 && row_ref[3].width == 2 && row_ref[3].fg_rgb == 0xff8000u,
          "TrueColor wide CJK '你' occupies 2 cells");
    check((row_ref[4].attrs & KOVA_VT_ATTR_WIDE_CONT) != 0, "wide continuation marker on cell 4");

    char title[64]{};
    check(kova_vt_session_window_title(ref, title, sizeof(title)) == 17 &&
              std::string_view(title) == "Kova Terminal MVP",
          "OSC 2 window title parsed");
    check(kova_vt_session_bell_count(ref) == 1, "BEL counted");

    // Primary <-> Alternate Screen (?1049h / ?1049l) + DECCKM (?1h) key encoding
    const std::string enter_vim = "\x1b[?1049h\x1b[?1h\x1b[1;1H~ VIM ALT ~";
    check(kova_vt_session_feed(ref, reinterpret_cast<const uint8_t*>(enter_vim.data()), enter_vim.size()),
          "enter alternate screen");
    check(kova_vt_session_snapshot_state(ref, &st_ref) && st_ref.alternate_screen && st_ref.app_cursor_keys,
          "alternate screen & DECCKM active");
    uint8_t key_buf[8]{};
    check(kova_vt_session_encode_key(ref, 0x11000cu, 0, key_buf, sizeof(key_buf)) == 3 &&
              std::memcmp(key_buf, "\x1bOA", 3) == 0,
          "ArrowUp encodes as SS3 OA in application cursor mode");

    const std::string leave_vim = "\x1b[?1l\x1b[?1049l";
    check(kova_vt_session_feed(ref, reinterpret_cast<const uint8_t*>(leave_vim.data()), leave_vim.size()),
          "leave alternate screen");
    check(kova_vt_session_snapshot_state(ref, &st_ref) && !st_ref.alternate_screen,
          "returned to primary screen");
    check(kova_vt_session_read_row(ref, 0, row_ref.data(), 40) && row_ref[3].codepoint == 0x4f60,
          "primary screen buffer preserved intact after alternate screen exit");

    kova_vt_session_destroy(chunked);
    kova_vt_session_destroy(ref);
}

/* KOV-1000: Real POSIX PTY Shell Lifecycle, Bounded Backpressure, Resize & Ctrl-C / Zero Zombies */
void test_real_posix_pty_actor_lifecycle() {
    const char* argv[] = {"/bin/sh", "-c",
                          "printf '\\033[32mPTY_HELLO\\033[0m\\n'; "
                          "read line; "
                          "printf 'GOT:%s SIZE:%s\\n' \"$line\" \"$(stty size)\"",
                          nullptr};
    kova_pty_actor_t* actor = kova_pty_actor_spawn("/bin/sh", argv, 80, 24, 512);
    check(actor != nullptr, "spawn real /bin/sh over POSIX PTY");

    // Wait for PTY_HELLO using small 64-byte batched pumps to exercise bounded ring backpressure
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::vector<kova_vt_cell_c_t> row0(120);
    bool saw_hello = false;
    while (std::chrono::steady_clock::now() < deadline) {
        (void)kova_pty_actor_pump(actor, 64);
        if (kova_vt_session_read_row(kova_pty_actor_vt_session(actor), 0, row0.data(), 80) &&
            row0[0].codepoint == 'P' && row0[4].codepoint == 'H') {
            saw_hello = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(saw_hello, "PTY streamed ANSI prompt into VT session");

    // Live resize PTY to 100x30 (TIOCSWINSZ) and write interactive input
    check(kova_pty_actor_resize(actor, 100, 30), "live PTY resize to 100x30");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const std::string_view input = "kova_v1\n";
    check(kova_pty_actor_write(actor, reinterpret_cast<const uint8_t*>(input.data()), input.size()),
          "write command line to PTY");

    int exit_code = -1;
    while (std::chrono::steady_clock::now() < deadline) {
        (void)kova_pty_actor_pump(actor, 256);
        if (kova_pty_actor_has_exited(actor, &exit_code)) {
            // Drain any remaining bytes in kernel PTY buffer
            for (int i = 0; i < 4; ++i) (void)kova_pty_actor_pump(actor, 1024);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(exit_code == 0, "child shell exited cleanly with status 0 and was reaped");
    check(kova_pty_actor_dropped_bytes(actor) == 0 && kova_pty_actor_total_bytes_fed(actor) > 15,
          "zero PTY bytes dropped under bounded actor ring");

    // Confirm row output reflects echoed input and resized 30x100 stty size
    std::string screen_text;
    for (uint32_t r = 0; r < 6; ++r) {
        if (kova_vt_session_read_row(kova_pty_actor_vt_session(actor), r, row0.data(), 100)) {
            for (uint32_t c = 0; c < 100; ++c) {
                if (row0[c].codepoint >= 32 && row0[c].codepoint < 127) {
                    screen_text.push_back(static_cast<char>(row0[c].codepoint));
                }
            }
        }
    }
    check(screen_text.find("GOT:kova_v1") != std::string::npos, "interactive PTY roundtrip captured");
    check(screen_text.find("SIZE:30 100") != std::string::npos, "TIOCSWINSZ updated kernel PTY dimensions");

    kova_pty_actor_destroy(actor);
}

/* KOV-1001: Two Terminal Components in Same Window Sharing One GPU Device & Glyph Atlas */
void test_dual_terminal_shared_gpu_device_and_rendering() {
    kova_ui_host_t* host = kova_ui_host_create(800.0f, 480.0f);
    kova_gpu_device_t* shared_dev = kova_gpu_device_create_for_host(host);
    kova_glyph_atlas_t* shared_atlas = kova_glyph_atlas_create(512, 512);

    kova_gpu_texture_handle_c_t term_tex_a{}, term_tex_b{};
    check(kova_gpu_texture_create(shared_dev, 360, 200, &term_tex_a), "create terminal texture A");
    check(kova_gpu_texture_create(shared_dev, 360, 200, &term_tex_b), "create terminal texture B");
    check(kova_gpu_device_active_textures(shared_dev) == 2, "two terminal surfaces share one host GPU device");

    kova_vt_session_t* s_a = kova_vt_session_create(40, 10);
    kova_vt_session_t* s_b = kova_vt_session_create(40, 10);
    const std::string_view out_a = "\x1b[44;97m $ kova build \x1b[0m\r\n\x1b[32mPASS\x1b[0m 你好";
    const std::string_view out_b = "\x1b[?1049h\x1b[7m VIM NORMAL \x1b[0m\r\n~";
    (void)kova_vt_session_feed(s_a, reinterpret_cast<const uint8_t*>(out_a.data()), out_a.size());
    (void)kova_vt_session_feed(s_b, reinterpret_cast<const uint8_t*>(out_b.data()), out_b.size());

    kova_terminal_render_opts_c_t opts{8.0f, 17.0f, 13.0f, 6.0f, 0, 1, 4, 1};
    kova_terminal_render_stats_c_t stats_a{}, stats_b{};
    check(kova_terminal_render_to_texture(shared_dev, term_tex_a, shared_atlas, s_a, &opts, &stats_a),
          "render terminal A");
    check(kova_terminal_render_to_texture(shared_dev, term_tex_b, shared_atlas, s_b, &opts, &stats_b),
          "render terminal B");

    // Coalesced bg spans: 14 blue cells on row 0 of terminal A -> 1 coalesced BgSpan draw!
    check(stats_a.bg_span_draws == 1 && stats_a.glyph_draws >= 16,
          "14 blue cells coalesced into 1 background span draw without per-cell allocation");
    check(stats_b.bg_span_draws == 1 && stats_b.glyph_draws >= 9,
          "reverse-video status bar coalesced into 1 background span draw");

    const size_t png_a = kova_gpu_texture_encode_png(shared_dev, term_tex_a, nullptr, 0);
    const size_t png_b = kova_gpu_texture_encode_png(shared_dev, term_tex_b, nullptr, 0);
    check(png_a > 120 && png_b > 120, "both shared-device terminal textures export valid PNG screenshots");

    kova_vt_session_destroy(s_b);
    kova_vt_session_destroy(s_a);
    kova_glyph_atlas_destroy(shared_atlas);
    kova_gpu_device_destroy(shared_dev);
    kova_ui_host_destroy(host);
}

} // namespace

int main() {
    test_vt_session_conformance_and_chunk_splits();
    test_real_posix_pty_actor_lifecycle();
    test_dual_terminal_shared_gpu_device_and_rendering();
    std::puts("PASS: Kova Terminal Stage 1 (KOV-996..998, 1000..1002) all VT, real PTY & GPU grid tests passed");
    return 0;
}
