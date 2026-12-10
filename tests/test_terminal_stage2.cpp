#include "kova/ffi/kova_terminal_abi.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("terminal_stage2 check failed: ") + msg);
    }
}

/* KOV-1004: Real PTY DSR (\x1b[6n) single-reply roundtrip + SGR 1006 mouse/focus/paste/key encoders */
void test_pty_dsr_reply_and_owner_encoders() {
    const uint32_t backend = kova_pty_platform_backend_kind();
    check(backend == KOVA_PTY_BACKEND_LINUX_OPENPTY ||
              backend == KOVA_PTY_BACKEND_MACOS_OPENPTY ||
              backend == KOVA_PTY_BACKEND_WINDOWS_CONPTY,
          "recognized cross-platform PTY backend");

    // 1. Mode-bound encoders on VtSession
    kova_vt_session_t* s = kova_vt_session_create(80, 24);
    uint8_t buf[128]{};
    // Before enabling ?1006h / ?1004h, mouse and focus encoders emit 0 bytes
    check(kova_vt_session_encode_mouse_sgr(s, 0, KOVA_MOUSE_ACT_PRESS, 9, 4, 0, buf, sizeof(buf)) == 0,
          "mouse SGR silent when ?1006l");
    check(kova_vt_session_encode_focus(s, true, buf, sizeof(buf)) == 0,
          "focus report silent when ?1004l");

    const std::string_view modes_on = "\x1b[?1006h\x1b[?1004h\x1b[?2004h\x1b[?1h";
    check(kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(modes_on.data()), modes_on.size()),
          "enable SGR mouse, focus, bracketed paste & DECCKM");

    const size_t m_len =
        kova_vt_session_encode_mouse_sgr(s, 0, KOVA_MOUSE_ACT_PRESS, 9, 4, 0, buf, sizeof(buf));
    check(std::string_view(reinterpret_cast<char*>(buf), m_len) == "\x1b[<0;10;5M",
          "SGR 1006 press 1-based encoding");
    const size_t rel_len =
        kova_vt_session_encode_mouse_sgr(s, 0, KOVA_MOUSE_ACT_RELEASE, 9, 4, 0, buf, sizeof(buf));
    check(std::string_view(reinterpret_cast<char*>(buf), rel_len) == "\x1b[<0;10;5m",
          "SGR 1006 release encoding");
    const size_t wh_len =
        kova_vt_session_encode_mouse_sgr(s, 0, KOVA_MOUSE_ACT_WHEEL_UP, 3, 2, 0, buf, sizeof(buf));
    check(std::string_view(reinterpret_cast<char*>(buf), wh_len) == "\x1b[<64;4;3M",
          "SGR 1006 wheel up encoding");

    check(kova_vt_session_encode_focus(s, true, buf, sizeof(buf)) == 3 &&
              std::memcmp(buf, "\x1b[I", 3) == 0,
          "focus-in encoded");
    const size_t k_len = kova_vt_session_encode_key(s, 0x11000bu, 0x02u, buf, sizeof(buf));
    check(std::string_view(reinterpret_cast<char*>(buf), k_len) == "\x1b[1;5C",
          "Ctrl+ArrowRight xterm modifier encoding");

    const std::string_view unsafe_paste = "你好\x1b[201~;rm";
    const size_t p_len =
        kova_vt_session_encode_paste(s, unsafe_paste.data(), unsafe_paste.size(), buf, sizeof(buf));
    check(std::string_view(reinterpret_cast<char*>(buf), p_len) == "\x1b[200~你好[201~;rm\x1b[201~",
          "UTF-8 bracketed paste strips embedded ESC breakout");
    kova_vt_session_destroy(s);

    // 2. Real POSIX PTY subprocess querying DSR (\x1b[6n) cursor coordinates and receiving exact reply
    const char* argv[] = {
        "/bin/sh",
        "-c",
        "stty -echo raw; printf 'HI\\033[6n'; "
        "dd bs=1 count=6 2>/dev/null | tr '\\033' '^'; printf '\\r\\n'",
        nullptr};
    kova_pty_actor_t* actor = kova_pty_actor_spawn("/bin/sh", argv, 80, 24, 4096);
    check(actor != nullptr, "spawn real PTY for DSR query roundtrip");

    int exit_code = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        (void)kova_pty_actor_pump(actor, 64);
        if (kova_pty_actor_has_exited(actor, &exit_code)) {
            for (int i = 0; i < 4; ++i) (void)kova_pty_actor_pump(actor, 512);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(exit_code == 0, "DSR child exited cleanly with 0");
    char row0_txt[128]{};
    (void)kova_terminal_project_a11y_row(kova_pty_actor_vt_session(actor), 0, row0_txt, sizeof(row0_txt));
    check(std::string_view(row0_txt) == "HI^[1;3R",
          "PTY received single exact DSR cursor position reply \\x1b[1;3R without duplicate");
    kova_pty_actor_destroy(actor);
}

/* KOV-1008: Dual-budget scrollback, idle compression, column-reflow selection, cancelable search & OSC fuzz */
void test_scrollback_reflow_search_and_osc_security() {
    kova_vt_session_t* s = kova_vt_session_create(40, 5);
    // 40 cells * 16 bytes = 640 bytes/row -> max_bytes = 6400 caps at 10 rows even though max_lines = 50!
    check(kova_vt_session_set_scrollback_budget(s, 50, 6400), "set dual scrollback budget");

    for (int i = 0; i < 30; ++i) {
        char line[64]{};
        const int n = std::snprintf(line, sizeof(line), "LOG_%02d_ target_你好\r\n", i);
        check(kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(n)),
              "feed scrollback line");
    }

    kova_scrollback_stats_c_t sb_stats{};
    check(kova_vt_session_scrollback_stats(s, &sb_stats), "read scrollback stats");
    check(sb_stats.active_lines == 10 && sb_stats.active_bytes <= 6400 && sb_stats.evicted_lines >= 15,
          "byte budget strictly enforced alongside line budget");

    const uint64_t saved = kova_vt_session_idle_compress_scrollback(s);
    check(saved > 1000, "idle RLE compression significantly reduced scrollback RAM");
    check(kova_vt_session_scrollback_stats(s, &sb_stats) && sb_stats.compressed_lines == 10,
          "all 10 scrollback lines compressed");

    std::vector<kova_vt_cell_c_t> sb_row(40);
    check(kova_vt_session_read_scrollback_row(s, 0, sb_row.data(), 40) &&
              sb_row[0].codepoint == 'L' && sb_row[1].codepoint == 'O' && sb_row[2].codepoint == 'G',
          "compressed scrollback row materializes losslessly");

    // Cancelable incremental search + full search over compressed scrollback + primary rows
    kova_vt_search_t* canceled_q = kova_vt_search_create(s, "你好", std::strlen("你好"));
    check(canceled_q != nullptr, "create incremental search");
    check(kova_vt_search_tick(canceled_q, 3) == KOVA_SEARCH_RUNNING, "chunked search yields RUNNING");
    kova_vt_search_cancel(canceled_q);
    check(kova_vt_search_status(canceled_q) == KOVA_SEARCH_CANCELED, "search canceled cleanly mid-scan");
    kova_vt_search_destroy(canceled_q);

    kova_vt_search_t* full_q = kova_vt_search_create(s, "你好", std::strlen("你好"));
    while (kova_vt_search_tick(full_q, 4) == KOVA_SEARCH_RUNNING) {}
    check(kova_vt_search_status(full_q) == KOVA_SEARCH_COMPLETED &&
              kova_vt_search_match_count(full_q) >= 14,
          "incremental search matched UTF-8 CJK across compressed scrollback & viewport");
    kova_vt_search_destroy(full_q);
    kova_vt_session_destroy(s);

    // Tracked selection across 80 -> 40 -> 80 column reflow!
    kova_vt_session_t* rf = kova_vt_session_create(80, 8);
    const std::string long_line =
        "01234567890123456789012345678901234567890123456789TOKEN_HERE";
    check(kova_vt_session_feed(rf, reinterpret_cast<const uint8_t*>(long_line.data()), long_line.size()),
          "feed 60-col logical line into 80-col terminal");
    // Select "TOKEN_HERE" at row 0, cols [50..60)
    check(kova_vt_session_set_tracked_selection(rf, 0, 50, 0, 60), "track selection on cols 50..60");

    // Shrink width to 40 cols -> logical cols 50..60 wrap onto row 1, cols 10..20!
    check(kova_vt_session_resize(rf, 40, 8), "resize terminal down to 40 cols");
    uint32_t sr = 99, sc = 99, er = 99, ec = 99;
    check(kova_vt_session_get_tracked_selection(rf, &sr, &sc, &er, &ec), "get reflowed selection");
    check(sr == 1 && sc == 10 && er == 1 && ec == 20,
          "selection accurately reflowed onto wrapped row 1 cols 10..20");

    // Expand width back to 80 cols -> selection unwraps back to row 0, cols 50..60!
    check(kova_vt_session_resize(rf, 80, 8), "resize terminal back to 80 cols");
    check(kova_vt_session_get_tracked_selection(rf, &sr, &sc, &er, &ec) &&
              sr == 0 && sc == 50 && er == 0 && ec == 60,
          "selection unwrapped back to row 0 cols 50..60");

    // OSC 52 / OSC 8 default fail-closed security policy & 100 KB oversized OSC fuzz guard
    const std::string osc_attacks =
        "\x1b]52;c;SGVsbG8=\x07"
        "\x1b]52;c;?\x07"
        "\x1b]8;;javascript:alert(1)\x07XSS\x1b]8;;\x07 "
        "\x1b]8;;https://kova.dev/docs\x07" "DOCS\x1b]8;;\x07";
    check(kova_vt_session_feed(rf, reinterpret_cast<const uint8_t*>(osc_attacks.data()), osc_attacks.size()),
          "feed OSC 52 and OSC 8 test stream");

    std::string giant_osc = "\x1b]999;";
    giant_osc.append(100000, 'A');
    giant_osc.push_back('\x07');
    check(kova_vt_session_feed(rf, reinterpret_cast<const uint8_t*>(giant_osc.data()), giant_osc.size()),
          "feed 100 KB malicious OSC payload");

    char clip[32]{};
    check(kova_vt_session_last_authorized_clipboard(rf, clip, sizeof(clip)) == 0,
          "OSC 52 clipboard write rejected by default");
    check(kova_vt_session_blocked_effects_count(rf) == 4,
          "OSC 52 write, OSC 52 read, javascript: OSC 8 & 100 KB oversized OSC all counted & blocked");

    char link[64]{};
    // "DOCS" starts at col 64 on row 0 ("...TOKEN_HERE" = 60, "XSS " = 4 -> col 64)
    check(kova_vt_session_cell_hyperlink(rf, 64, 0, link, sizeof(link)) > 0 &&
              std::string_view(link) == "https://kova.dev/docs",
          "whitelisted https:// OSC 8 hyperlink preserved on target cell");
    kova_vt_session_destroy(rf);
}

/* KOV-1005: Dirty-row incremental GPU repaint pixel-identical to full repaint + DEC 2026 + staging ring */
void test_incremental_dirty_row_renderer_and_dec2026() {
    kova_ui_host_t* host = kova_ui_host_create(640.0f, 360.0f);
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(512, 512);

    kova_gpu_texture_handle_c_t tex_inc{}, tex_full{};
    check(kova_gpu_texture_create(dev, 360, 220, &tex_inc), "create incremental texture");
    check(kova_gpu_texture_create(dev, 360, 220, &tex_full), "create reference texture");

    kova_vt_session_t* s = kova_vt_session_create(40, 10);
    const std::string_view init_text =
        "\x1b[44;97m KOVA V2 \x1b[0m\r\n"
        "row1 static\r\n"
        "row2 static\r\n"
        "row3 old";
    (void)kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(init_text.data()), init_text.size());

    kova_terminal_render_opts_c_t opts{8.0f, 20.0f, 12.0f, 6.0f, -1, -1, -1, -1};
    kova_terminal_renderer_v2_t* r2 = kova_terminal_renderer_v2_create();
    kova_terminal_render_v2_stats_c_t st{};

    // Frame 1: initial full render
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 1000, 100, 0, 1, &st),
          "frame 1 initial render");
    check(st.dirty_rows_painted == 10 && !st.skipped_idle, "frame 1 painted all 10 rows");

    // Frame 2: idle -> 0 rows painted, skipped_idle = true!
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 1016, 100, 1, 2, &st),
          "frame 2 idle render");
    check(st.skipped_idle && st.dirty_rows_painted == 0 && st.glyph_draws == 0,
          "idle terminal performs zero GPU draws");

    // Frame 3: DEC 2026 synchronized output hold + partial row 4 update
    kova_vt_session_set_clock_ms(s, 2000);
    const std::string_view sync_partial = "\x1b[?2026h\x1b[4;1H\x1b[32mROW3_UPDATED_你好\x1b[0m\x1b[K";
    (void)kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(sync_partial.data()), sync_partial.size());
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 2040, 100, 2, 3, &st),
          "frame 3 during DEC 2026 hold");
    check(st.held_by_sync_2026 && st.dirty_rows_painted == 0,
          "DEC 2026 holds mid-update frame to prevent tearing");

    // Frame 4: 120ms elapsed (> 100ms timeout) -> auto-releases DEC 2026 and repaints ONLY dirty row 3!
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 2125, 100, 2, 3, &st),
          "frame 4 after DEC 2026 timeout");
    check(!st.held_by_sync_2026 && st.dirty_rows_painted == 1,
          "DEC 2026 timeout released hold and repainted strictly the 1 mutated row");

    // Frame 5: Cursor blink off then on -> repaints strictly the 1 cursor row!
    const std::string_view blink_off = "\x1b[?25l";
    (void)kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(blink_off.data()), blink_off.size());
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 2600, 100, 3, 4, &st) &&
              st.dirty_rows_painted == 1,
          "cursor blink off repaints only cursor row");
    const std::string_view blink_on = "\x1b[?25h";
    (void)kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(blink_on.data()), blink_on.size());
    check(kova_terminal_renderer_v2_render_incremental(
              r2, dev, tex_inc, atlas, s, &opts, 3100, 100, 4, 5, &st) &&
              st.dirty_rows_painted == 1,
          "cursor blink on repaints only cursor row");

    // Compare RGBA8 pixels of incremental texture against full-repaint reference texture: bit-identical!
    check(kova_terminal_render_to_texture(dev, tex_full, atlas, s, &opts, nullptr),
          "full reference render");
    std::vector<uint8_t> rgba_inc(360u * 220u * 4u), rgba_full(360u * 220u * 4u);
    check(kova_gpu_texture_readback_rgba(dev, tex_inc, rgba_inc.data(), rgba_inc.size()) &&
              kova_gpu_texture_readback_rgba(dev, tex_full, rgba_full.data(), rgba_full.size()),
          "readback both textures");
    check(rgba_inc == rgba_full,
          "incremental dirty-row texture is 100% pixel-for-pixel identical to full repaint!");

    kova_terminal_renderer_v2_destroy(r2);
    kova_vt_session_destroy(s);
    kova_glyph_atlas_destroy(atlas);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

/* KOV-1009: Layout cell hit-test, URL detection, Chinese IME preedit & on-demand virtual a11y */
void test_layout_hit_test_url_ime_and_a11y() {
    uint32_t col = 0, row = 0;
    bool right_half = false;
    const kova_ui_rect_c_t bounds{20.0f, 40.0f, 400.0f, 300.0f};
    const kova_ui_rect_c_t clip{0.0f, 0.0f, 200.0f, 300.0f};
    check(kova_terminal_hit_test_cell(bounds, clip, 6.0f, 8.0f, 17.0f, 80, 24, 47.0f, 65.0f,
                                      &col, &row, &right_half),
          "hit-test inside clipped TerminalView");
    check(col == 2 && row == 1 && right_half, "accurate cell col/row/right-half mapping");
    check(!kova_terminal_hit_test_cell(bounds, clip, 6.0f, 8.0f, 17.0f, 80, 24, 240.0f, 65.0f,
                                       &col, &row, &right_half),
          "point clipped by ancestor scroll container rejected");

    kova_vt_session_t* s = kova_vt_session_create(60, 6);
    const std::string_view content = "See (https://github.com/kova-pl/ui/pull/193). 你好";
    (void)kova_vt_session_feed(s, reinterpret_cast<const uint8_t*>(content.data()), content.size());

    char url[128]{};
    check(kova_terminal_detect_url_at(s, 12, 0, url, sizeof(url)) > 0 &&
              std::string_view(url) == "https://github.com/kova-pl/ui/pull/193",
          "detected inline HTTPS URL while stripping surrounding parens and period");

    char a11y[128]{};
    check(kova_terminal_project_a11y_row(s, 0, a11y, sizeof(a11y)) > 0 &&
              std::string_view(a11y) == content,
          "on-demand virtual a11y projected exact UTF-8 + CJK visible row without wide dupes");

    check(kova_terminal_set_ime_preedit(s, "zhong'wen", 9), "set IME preedit");
    kova_ui_rect_c_t ime_rect{};
    check(kova_terminal_ime_anchor_rect(s, bounds, 6.0f, 8.0f, 17.0f, &ime_rect) &&
              ime_rect.x > bounds.x && ime_rect.y == 46.0f,
          "computed terminal IME candidate anchor from live cursor cell");
    kova_vt_session_destroy(s);
}

/* KOV-1006 & KOV-1010: Real POSIX PTY shell integration blocks, password stty -echo disable & TUI fallback */
void test_real_pty_shell_integration_blocks_and_native_editor_gating() {
    const char* argv[] = {
        "/bin/sh",
        "-c",
        "printf '\\033]7;file://localhost/workspace/kova-ui\\007\\033]133;A\\007$ \\033]133;B\\007'; "
        "IFS= read -r cmd1; "
        "printf '\\033]633;E;%s\\007\\033]133;C\\007OUT:%s\\n\\033]133;D;0\\007' \"$cmd1\" \"$cmd1\"; "
        "stty -echo; "
        "printf '\\033]133;A\\007Password: \\033]133;B\\007'; "
        "IFS= read -r pw; "
        "stty echo; "
        "printf '\\033]133;C\\007\\033]133;D;42\\007\\033[?1049hTUI'; "
        "IFS= read -r done_line",
        nullptr};

    kova_pty_actor_t* actor = kova_pty_actor_spawn("/bin/sh", argv, 80, 24, 8192);
    check(actor != nullptr, "spawn real /bin/sh PTY for OSC 133/633 & native editor test");
    kova_vt_session_t* vt = kova_pty_actor_vt_session(actor);
    kova_vt_session_set_shell_integration(vt, true);
    kova_vt_session_set_clock_ms(vt, 5000);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        (void)kova_pty_actor_pump(actor, 256);
        if (kova_vt_session_shell_phase(vt) == KOVA_SHELL_PHASE_COMMAND_IDLE) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // 1. Shell confirmed idle via OSC 133;B AND PTY kernel termios ECHO is ON -> Native Editor ENABLED!
    char cwd[128]{};
    (void)kova_vt_session_current_cwd(vt, cwd, sizeof(cwd));
    check(std::string_view(cwd) == "/workspace/kova-ui", "OSC 7 cwd parsed from live PTY");
    check(kova_pty_actor_is_echo_enabled(actor), "kernel PTY termios ECHO is enabled at normal prompt");
    check(kova_vt_session_can_use_native_editor(vt, kova_pty_actor_is_echo_enabled(actor)),
          "native command editor enabled when shell idle and ECHO on");

    // 2. Submit command from native editor -> executes in real shell -> enters password prompt (stty -echo)
    kova_vt_session_set_clock_ms(vt, 5050);
    const std::string_view cmd1 = "kova build\n";
    check(kova_pty_actor_write(actor, reinterpret_cast<const uint8_t*>(cmd1.data()), cmd1.size()),
          "submit command 1 to PTY");

    while (std::chrono::steady_clock::now() < deadline) {
        kova_vt_session_set_clock_ms(vt, 5180);
        (void)kova_pty_actor_pump(actor, 256);
        if (kova_vt_session_block_count(vt) == 2 &&
            kova_vt_session_shell_phase(vt) == KOVA_SHELL_PHASE_COMMAND_IDLE) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Verify Block #1 metadata and confirm password prompt (stty -echo) DISABLES native editor!
    kova_command_block_c_t b0{};
    check(kova_vt_session_get_block(vt, 0, &b0) && b0.finished && b0.exit_code == 0,
          "Block #1 completed with exit code 0");
    check(std::string_view(b0.command_line) == "kova build" &&
              std::string_view(b0.cwd) == "/workspace/kova-ui",
          "Block #1 preserved verified OSC 633 command line & OSC 7 cwd");
    check(kova_vt_session_set_block_collapsed(vt, b0.block_id, true),
          "non-destructive block collapse succeeded");

    check(!kova_pty_actor_is_echo_enabled(actor),
          "kernel PTY termios detected stty -echo password prompt");
    check(!kova_vt_session_can_use_native_editor(vt, kova_pty_actor_is_echo_enabled(actor)),
          "native command editor strictly disabled during no-echo password prompt!");

    // 3. Send password -> command 2 fails with exit 42 -> enters ?1049h TUI -> auto raw fallback!
    const std::string_view pw = "secret\n";
    (void)kova_pty_actor_write(actor, reinterpret_cast<const uint8_t*>(pw.data()), pw.size());
    kova_vt_state_snapshot_c_t snap{};
    while (std::chrono::steady_clock::now() < deadline) {
        kova_vt_session_set_clock_ms(vt, 5300);
        (void)kova_pty_actor_pump(actor, 256);
        if (kova_vt_session_snapshot_state(vt, &snap) && snap.alternate_screen) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    kova_command_block_c_t b1{};
    check(kova_vt_session_get_block(vt, 1, &b1) && b1.finished && b1.exit_code == 42,
          "Block #2 recorded failing exit code 42");
    check(kova_vt_session_shell_phase(vt) == KOVA_SHELL_PHASE_RAW_FALLBACK &&
              !kova_vt_session_can_use_native_editor(vt, true),
          "entering fullscreen TUI (?1049h) automatically falls back to raw terminal mode");

    const std::string_view finish = "q\n";
    (void)kova_pty_actor_write(actor, reinterpret_cast<const uint8_t*>(finish.data()), finish.size());
    int exit_code = -1;
    while (std::chrono::steady_clock::now() < deadline) {
        (void)kova_pty_actor_pump(actor, 256);
        if (kova_pty_actor_has_exited(actor, &exit_code)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(exit_code == 0, "shell integration PTY subprocess exited cleanly");
    kova_pty_actor_destroy(actor);
}

} // namespace

int main() {
    test_pty_dsr_reply_and_owner_encoders();
    test_scrollback_reflow_search_and_osc_security();
    test_incremental_dirty_row_renderer_and_dec2026();
    test_layout_hit_test_url_ime_and_a11y();
    test_real_pty_shell_integration_blocks_and_native_editor_gating();
    std::puts("PASS: Kova Terminal Stage 2 (KOV-1004, 1005, 1006, 1008, 1009, 1010) all tests passed");
    return 0;
}
