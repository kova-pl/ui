#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/ffi/kova_terminal_abi.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace {

void check(bool cond,
           std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

std::string base64_encode(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    for (size_t i = 0; i < len; i += 3u) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1u < len) ? data[i + 1u] : 0u;
        const uint32_t b2 = (i + 2u < len) ? data[i + 2u] : 0u;
        const uint32_t t = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(kTbl[(t >> 18u) & 0x3Fu]);
        out.push_back(kTbl[(t >> 12u) & 0x3Fu]);
        out.push_back((i + 1u < len) ? kTbl[(t >> 6u) & 0x3Fu] : '=');
        out.push_back((i + 2u < len) ? kTbl[t & 0x3Fu] : '=');
    }
    return out;
}

void feed_str(kova_vt_session_t* vt, std::string_view sv) {
    check(kova_vt_session_feed(vt, reinterpret_cast<const uint8_t*>(sv.data()), sv.size()));
}

// 1. KOV-1012: Pluggable PtyTransport across Local / System SSH / Remote Session Broker
void test_kov1012_remote_ssh_transport_and_session_broker() {
    kova_ssh_transport_spec_c_t spec{
        .host = "bastion.kova.dev",
        .user = "sre",
        .port = 2222,
        .connect_timeout_sec = 7,
        .strict_host_key = true,
    };
    char cmd_buf[256]{};
    const size_t n = kova_pty_transport_format_ssh_command(&spec, cmd_buf, sizeof(cmd_buf));
    check(n > 0);
    const std::string cmd(cmd_buf);
    check(cmd.find("ssh -tt -o BatchMode=yes -o StrictHostKeyChecking=yes") == 0);
    check(cmd.find("-p 2222 sre@bastion.kova.dev") != std::string::npos);

    check(kova_pty_transport_classify_ssh_error(
              "WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!\nHost key verification failed.") ==
          KOVA_TRANSPORT_STATE_HOST_KEY_FAILED);
    check(kova_pty_transport_classify_ssh_error("sre@bastion: Permission denied (publickey).") ==
          KOVA_TRANSPORT_STATE_AUTH_FAILED);

    // Run identical alternate-screen TUI stream over LocalPty AND SystemSsh transports -> identical VT state!
    kova_vt_session_t* vt_local = kova_vt_session_create(40, 10);
    kova_vt_session_t* vt_ssh = kova_vt_session_create(40, 10);
    kova_pty_transport_t* tp_local =
        kova_pty_transport_create(KOVA_TRANSPORT_KIND_LOCAL_PTY, 40, 10, 128, 0);
    kova_pty_transport_t* tp_ssh =
        kova_pty_transport_create(KOVA_TRANSPORT_KIND_SYSTEM_SSH, 40, 10, 128, 0);

    const std::string tui_stream = "\x1b[?1049h\x1b[2;4H\x1b[32mREMOTE_TUI_OK\x1b[0m";
    check(kova_pty_transport_inject_rx(
        tp_local, reinterpret_cast<const uint8_t*>(tui_stream.data()), tui_stream.size()));
    check(kova_pty_transport_inject_rx(
        tp_ssh, reinterpret_cast<const uint8_t*>(tui_stream.data()), tui_stream.size()));
    check(kova_pty_transport_pump_to_vt(tp_local, vt_local, 4096) == tui_stream.size());
    check(kova_pty_transport_pump_to_vt(tp_ssh, vt_ssh, 4096) == tui_stream.size());

    // Remote SSH without OSC 133 markers stays safely in KOVA_SHELL_PHASE_RAW_FALLBACK!
    check(kova_vt_session_shell_phase(vt_ssh) == KOVA_SHELL_PHASE_RAW_FALLBACK);

    std::vector<kova_vt_cell_c_t> r_loc(40), r_ssh(40);
    check(kova_vt_session_read_row(vt_local, 1, r_loc.data(), 40));
    check(kova_vt_session_read_row(vt_ssh, 1, r_ssh.data(), 40));
    for (size_t i = 0; i < 40; ++i) {
        check(r_loc[i].codepoint == r_ssh[i].codepoint && r_loc[i].fg_rgb == r_ssh[i].fg_rgb);
    }

    // Backpressure watermark enforcement (max_tx_pending = 128)
    std::vector<uint8_t> burst(100, 'A');
    check(kova_pty_transport_write(tp_ssh, burst.data(), burst.size()));
    check(kova_pty_transport_state(tp_ssh) == KOVA_TRANSPORT_STATE_BACKPRESSURED);
    check(!kova_pty_transport_write(tp_ssh, burst.data(), 40)); // Rejected over budget!
    uint8_t drained[80]{};
    check(kova_pty_transport_drain_tx(tp_ssh, drained, sizeof(drained)) == 80u);
    check(kova_pty_transport_state(tp_ssh) == KOVA_TRANSPORT_STATE_CONNECTED);

    // Resize propagation
    check(kova_pty_transport_resize(tp_ssh, vt_ssh, 100, 30));
    kova_vt_state_snapshot_c_t st_ssh{};
    check(kova_vt_session_snapshot_state(vt_ssh, &st_ssh));
    check(st_ssh.cols == 100u && st_ssh.rows == 30u);

    // Raw SSH EOF disconnect MUST NOT pretend it resumed a live remote process!
    kova_pty_transport_simulate_eof(tp_ssh, true);
    bool resumed_live = true;
    check(!kova_pty_transport_reconnect(tp_ssh, 0x9999ULL, &resumed_live) && !resumed_live);
    check(kova_pty_transport_reconnect(tp_ssh, 0ULL, &resumed_live) && !resumed_live);

    // RemoteSessionBroker WITH live token DOES resume live process!
    kova_pty_transport_t* tp_broker =
        kova_pty_transport_create(KOVA_TRANSPORT_KIND_REMOTE_BROKER, 80, 24, 4096, 0xCAFEBABEULL);
    kova_pty_transport_simulate_eof(tp_broker, true);
    check(kova_pty_transport_reconnect(tp_broker, 0xCAFEBABEULL, &resumed_live) && resumed_live);

    kova_pty_transport_destroy(tp_broker);
    kova_pty_transport_destroy(tp_ssh);
    kova_pty_transport_destroy(tp_local);
    kova_vt_session_destroy(vt_ssh);
    kova_vt_session_destroy(vt_local);
}

// 2. KOV-1016: Opt-in redacted recording, active-first KVTS v3 snapshot & negative corruption/UID guards
void test_kov1016_opt_in_recording_and_kvts_active_first_snapshot() {
    kova_vt_recorder_t* rec = kova_vt_recorder_create(256);
    check(!kova_vt_recorder_is_enabled(rec)); // Default OFF!
    check(!kova_vt_recorder_record(rec, 10, KOVA_REC_EVENT_PTY_OUTPUT,
                                   reinterpret_cast<const uint8_t*>("leak"), 4));

    kova_vt_recorder_set_enabled(rec, true);
    check(kova_vt_recorder_record(rec, 20, KOVA_REC_EVENT_PTY_OUTPUT,
                                  reinterpret_cast<const uint8_t*>("PROMPT$ "), 8));
    check(kova_vt_recorder_record(rec, 30, KOVA_REC_EVENT_USER_INPUT,
                                  reinterpret_cast<const uint8_t*>("super_secret_pw"), 15));
    // Sensitive stty -echo prompt -> even PTY output is automatically redacted!
    kova_vt_recorder_set_echo_enabled(rec, false);
    check(kova_vt_recorder_record(rec, 40, KOVA_REC_EVENT_PTY_OUTPUT,
                                  reinterpret_cast<const uint8_t*>("echo_off_token"), 14));

    char jsonl[1024]{};
    check(kova_vt_recorder_export_jsonl(rec, jsonl, sizeof(jsonl)) > 0);
    const std::string log_str(jsonl);
    check(log_str.find("PROMPT$ ") != std::string::npos);
    check(log_str.find("super_secret_pw") == std::string::npos);
    check(log_str.find("echo_off_token") == std::string::npos);
    check(log_str.find("[REDACTED]") != std::string::npos);

    kova_vt_recorder_purge(rec);
    check(kova_vt_recorder_event_count(rec) == 0 && kova_vt_recorder_used_bytes(rec) == 0);
    kova_vt_recorder_destroy(rec);

    // Build a session with 40 scrollback lines + active screen text "ACTIVE_FRAME_V3"
    kova_vt_session_t* src = kova_vt_session_create(30, 4);
    for (int i = 0; i < 44; ++i) {
        feed_str(src, "HIST_LINE_" + std::to_string(i) + "\r\n");
    }
    feed_str(src, "ACTIVE_FRAME_V3");

    const size_t blob_len = kova_vt_snapshot_serialize(src, /*owner_uid=*/1000u, nullptr, 0);
    check(blob_len > 64);
    std::vector<uint8_t> blob(blob_len);
    check(kova_vt_snapshot_serialize(src, 1000u, blob.data(), blob.size()) == blob_len);

    kova_vt_session_t* dst = kova_vt_session_create(10, 2);
    kova_snapshot_restore_info_c_t rinfo{};

    // Negative 1: Unauthorized UID rejected!
    check(kova_vt_snapshot_restore_active_first(blob.data(), blob.size(), 9999u, false, dst, &rinfo) ==
          KOVA_SNAPSHOT_ERR_PERMISSION_UID);
    // Negative 2: Truncated partial buffer rejected!
    check(kova_vt_snapshot_restore_active_first(blob.data(), 48u, 1000u, false, dst, &rinfo) ==
          KOVA_SNAPSHOT_ERR_TRUNCATED);
    // Negative 3: Incompatible old version rejected!
    {
        auto old_ver = blob;
        old_ver[4] = 2u;
        check(kova_vt_snapshot_restore_active_first(old_ver.data(), old_ver.size(), 1000u, false, dst, &rinfo) ==
              KOVA_SNAPSHOT_ERR_INCOMPATIBLE_VERSION);
    }
    // Negative 4: Corrupted payload checksum rejected!
    {
        auto bad_crc = blob;
        bad_crc.back() ^= 0xFFu;
        check(kova_vt_snapshot_restore_active_first(bad_crc.data(), bad_crc.size(), 1000u, false, dst, &rinfo) ==
              KOVA_SNAPSHOT_ERR_CHECKSUM);
    }

    // Positive: Active-first restore immediately restores active 30x4 frame BEFORE loading scrollback!
    check(kova_vt_snapshot_restore_active_first(blob.data(), blob.size(), 1000u, false, dst, &rinfo) ==
          KOVA_SNAPSHOT_OK);
    check(rinfo.active_frame_restored);
    check(!rinfo.has_live_broker_process); // Honest: visual restore alone has NO live OS process!
    check(rinfo.total_scrollback_rows >= 40u && rinfo.restored_scrollback_rows == 0u);

    std::vector<kova_vt_cell_c_t> active_row(30);
    check(kova_vt_session_read_row(dst, 3, active_row.data(), 30));
    check(active_row[0].codepoint == 'A' && active_row[6].codepoint == '_' && active_row[14].codepoint == '3');

    // Incremental history restore in chunks of 16 rows
    uint32_t loaded1 = 0, loaded2 = 0;
    check(kova_vt_snapshot_restore_history_chunk(blob.data(), blob.size(), 1000u, 0, 16, dst, &loaded1) ==
          KOVA_SNAPSHOT_OK);
    check(loaded1 == 16u);
    check(kova_vt_snapshot_restore_history_chunk(blob.data(), blob.size(), 1000u, 16, 100, dst, &loaded2) ==
          KOVA_SNAPSHOT_OK);
    check(loaded1 + loaded2 == rinfo.total_scrollback_rows);

    kova_vt_session_destroy(dst);
    kova_vt_session_destroy(src);
}

// 3. KOV-1013: Real Kitty Graphics APC (\x1b_G...;\x1b\\) chunked base64, bomb limit, partial update,
//    GPU memory reclaim, CJK/Emoji/ligatures & 6-layer Z-order pixel verification
void test_kov1013_kitty_graphics_complex_text_and_layer_z_order() {
    kova_ui_host_t* host = kova_ui_host_create(320.0f, 160.0f);
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(256, 256);
    kova_gpu_texture_handle_c_t tex{};
    check(kova_gpu_texture_create(dev, 160, 80, &tex));

    kova_vt_session_t* vt = kova_vt_session_create(16, 4);
    kova_kitty_budget_c_t budget{128u, 65536u, 131072u};
    kova_vt_session_set_kitty_budget(vt, &budget);

    // A. Malicious 4096x4096 image bomb MUST be blocked in O(1)!
    feed_str(vt, "\x1b_Ga=T,f=32,i=99,s=4096,v=4096;AAAA\x1b\\");
    check(kova_vt_session_kitty_image_count(vt) == 0u);
    check(kova_vt_session_blocked_effects_count(vt) == 1u);

    // B. Real 4x4 pure red RGBA image (i=1, z=-1 UNDER text) transmitted in 2 streaming base64 chunks (m=1 -> m=0)
    std::vector<uint8_t> red_4x4(4u * 4u * 4u, 0u);
    for (size_t p = 0; p < 16u; ++p) {
        red_4x4[p * 4 + 0] = 220u;
        red_4x4[p * 4 + 1] = 38u;
        red_4x4[p * 4 + 2] = 38u;
        red_4x4[p * 4 + 3] = 255u;
    }
    const std::string b64_red = base64_encode(red_4x4.data(), red_4x4.size());
    const std::string c1 = b64_red.substr(0, 24);
    const std::string c2 = b64_red.substr(24);
    feed_str(vt, "\x1b[1;1H");
    feed_str(vt, "\x1b_Ga=T,f=32,i=1,s=4,v=4,c=2,r=1,z=-1,m=1;" + c1 + "\x1b\\");
    check(kova_vt_session_kitty_image_count(vt) == 0u); // Not committed until m=0!
    feed_str(vt, "\x1b_Gm=0;" + c2 + "\x1b\\");
    check(kova_vt_session_kitty_image_count(vt) == 1u);
    check(kova_vt_session_kitty_resident_bytes(vt) == 64u);

    // Partial subrect update on image i=1 bumps generation from 1 -> 2
    std::vector<uint8_t> green_2x2(2u * 2u * 4u, 0u);
    for (size_t p = 0; p < 4u; ++p) {
        green_2x2[p * 4 + 1] = 240u;
        green_2x2[p * 4 + 3] = 255u;
    }
    check(kova_vt_session_kitty_update_subrect(vt, 1, 0, 0, 2, 2, green_2x2.data(), green_2x2.size()));
    kova_kitty_image_info_c_t info1{};
    check(kova_vt_session_kitty_get_image(vt, 1, &info1) && info1.generation == 2u);

    // C. Feed CJK wide + Emoji + opt-in programming ligature `->` on row 0, plus an ABOVE-text image (i=2, z=+2) at col 6
    feed_str(vt, "\x1b[1;1HA->中🚀");
    std::vector<uint8_t> blue_4x4(4u * 4u * 4u, 0u);
    for (size_t p = 0; p < 16u; ++p) {
        blue_4x4[p * 4 + 2] = 250u;
        blue_4x4[p * 4 + 3] = 255u;
    }
    feed_str(vt, "\x1b[1;7H\x1b_Ga=T,f=32,i=2,s=4,v=4,c=2,r=1,z=2;" +
                     base64_encode(blue_4x4.data(), blue_4x4.size()) + "\x1b\\");
    check(kova_vt_session_kitty_image_count(vt) == 2u);

    kova_terminal_render_opts_c_t opts{8.0f, 16.0f, 12.0f, 0.0f, 0, 0, 4, 0};
    kova_terminal_v3_layer_stats_c_t lstats{};
    check(kova_terminal_render_v3_layers_to_texture(
        dev, tex, atlas, vt, &opts, /*opt_in_ligatures=*/true, &lstats));
    check(lstats.under_text_image_draws == 1u);
    check(lstats.above_text_image_draws == 1u);
    check(lstats.glyph_draws >= 3u);
    check(lstats.selection_draws == 1u);
    check(lstats.cursor_draws == 1u);

    // Verify 6-layer Z-order pixels:
    // - At col 6 (x=50, y=4), top-most yellow CursorCaret (Layer 6) blends OVER the blue image (Layer 4)!
    // - At col 7 (x=58, y=4), the 2-column blue Kitty image (Layer 4) paints pure blue (b >= 240)!
    std::vector<uint8_t> readback(160u * 80u * 4u, 0u);
    check(kova_gpu_texture_readback_rgba(dev, tex, readback.data(), readback.size()));
    const size_t cursor_over_img_off = (4u * 160u + 50u) * 4u;
    const size_t pure_img_off = (4u * 160u + 58u) * 4u;
    check(readback[cursor_over_img_off + 0] >= 150u && readback[cursor_over_img_off + 1] >= 150u,
          "cursor caret (layer 6) must composite above inline image (layer 4)");
    check(readback[pure_img_off + 2] >= 240u && readback[pure_img_off + 0] < 20u,
          "above-text Kitty image must paint blue pixels into target texture");

    // D. Delete all Kitty images via `\x1b_Ga=d,d=A;\x1b\\` -> resident drops to 0 and reclaimed == 128!
    feed_str(vt, "\x1b_Ga=d,d=A;\x1b\\");
    check(kova_vt_session_kitty_image_count(vt) == 0u);
    check(kova_vt_session_kitty_resident_bytes(vt) == 0u);
    check(kova_vt_session_kitty_reclaimed_bytes(vt) >= 128u);

    kova_vt_session_destroy(vt);
    (void)kova_gpu_texture_release(dev, tex);
    kova_glyph_atlas_destroy(atlas);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

// 4. KOV-1017, KOV-1014 & KOV-1018: Multi-pane hidden frame pause, Web/mobile profiles,
//    4-pane split workbench with single input owner & settings restore, and explicit block export/rerun
void test_kov1017_1014_1018_multipane_workbench_and_remote_blocks() {
    // Web Wasm capability profile MUST NOT link desktop native binary or claim local OS PTY!
    kova_terminal_embed_profile_c_t web_prof{}, ios_prof{};
    check(kova_terminal_query_embed_profile(KOVA_EMBED_BROWSER_WASM_WEBGPU, &web_prof));
    check(!web_prof.links_desktop_native_binary && !web_prof.supports_local_os_pty &&
          web_prof.supports_remote_broker);
    check(kova_terminal_query_embed_profile(KOVA_EMBED_MOBILE_IOS_TOUCH_IME, &ios_prof));
    check(ios_prof.supports_mobile_touch_ime && ios_prof.supports_remote_broker);

    kova_ui_host_t* host = kova_ui_host_create(640.0f, 400.0f);
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(256, 256);

    // Create 4 live panes in one window sharing `dev` and `atlas` (KOV-1014 + KOV-1017)
    kova_vt_session_t* s1 = kova_vt_session_create(40, 10);
    kova_vt_session_t* s2 = kova_vt_session_create(40, 10);
    kova_vt_session_t* s3 = kova_vt_session_create(40, 10);
    kova_gpu_texture_handle_c_t t1{}, t2{}, t3{}, t4{};
    check(kova_gpu_texture_create(dev, 160, 80, &t1));
    check(kova_gpu_texture_create(dev, 160, 80, &t2));
    check(kova_gpu_texture_create(dev, 160, 80, &t3));
    check(kova_gpu_texture_create(dev, 160, 80, &t4));

    kova_terminal_multipane_t* mp = kova_terminal_multipane_create(dev, atlas);
    check(kova_terminal_multipane_add_pane(mp, 1, s1, t1, true));
    check(kova_terminal_multipane_add_pane(mp, 2, s2, t2, true));
    check(kova_terminal_multipane_add_pane(mp, 3, s3, t3, false)); // Hidden pane!
    check(kova_terminal_multipane_add_pane(mp, 4, s1, t4, true));  // Mirrored session s1!

    const char* msg_hidden = "HIDDEN_PTY_STREAM_OK";
    check(kova_terminal_multipane_feed_pane(
        mp, 3, reinterpret_cast<const uint8_t*>(msg_hidden), std::strlen(msg_hidden)));
    kova_terminal_render_opts_c_t opts{4.0f, 8.0f, 10.0f, 0.0f, -1, -1, -1, -1};
    // Visible panes 1, 2, 4 render; hidden pane 3 consumes PTY bytes with 0 GPU frames!
    check(kova_terminal_multipane_render_visible(mp, &opts) == 3u);
    check(kova_terminal_multipane_pane_frames(mp, 3) == 0u);

    // Show pane 3 -> immediately renders its accumulated VT state!
    check(kova_terminal_multipane_set_visible(mp, 3, true));
    check(kova_terminal_multipane_render_visible(mp, &opts) == 1u);
    check(kova_terminal_multipane_pane_frames(mp, 3) == 1u);
    std::vector<kova_vt_cell_c_t> p3_row(40);
    check(kova_vt_session_read_row(s3, 0, p3_row.data(), 40));
    check(p3_row[0].codepoint == 'H' && p3_row[7].codepoint == 'P');

    // Full 4-pane split workbench + tab switch + single input owner + settings round-trip (KOV-1014)
    kova_terminal_workbench_v3_t* wb = kova_terminal_workbench_v3_create();
    check(kova_terminal_workbench_v3_open_pane(wb, 1, 1, s1, 0));
    check(kova_terminal_workbench_v3_open_pane(wb, 2, 1, s2, 0));
    check(kova_terminal_workbench_v3_open_pane(wb, 3, 1, s3, 0));
    check(kova_terminal_workbench_v3_open_pane(wb, 4, 1, s1, 1)); // 4 panes in tab 1!
    check(kova_terminal_workbench_v3_pane_count_in_tab(wb, 1) == 4u);
    check(kova_terminal_workbench_v3_input_owner_pane(wb) == 1u);
    check(kova_terminal_workbench_v3_focus_pane(wb, 2));
    check(kova_terminal_workbench_v3_input_owner_pane(wb) == 2u);
    check(kova_terminal_workbench_v3_send_input_to_owner(
        wb, reinterpret_cast<const uint8_t*>("OWNED_BY_P2"), 11));
    std::vector<kova_vt_cell_c_t> p2_row(40);
    check(kova_vt_session_read_row(s2, 0, p2_row.data(), 40) && p2_row[9].codepoint == 'P');

    char cfg_buf[256]{};
    check(kova_terminal_workbench_v3_save_settings(wb, "NordDark", 15, true, cfg_buf, sizeof(cfg_buf)) > 0);
    char loaded_theme[64]{};
    uint32_t loaded_fpx = 0;
    bool loaded_lig = false, loaded_local = false;
    check(kova_terminal_workbench_v3_load_settings(
        wb, cfg_buf, loaded_theme, sizeof(loaded_theme), &loaded_fpx, &loaded_lig, &loaded_local));
    check(std::string(loaded_theme) == "NordDark" && loaded_fpx == 15u && loaded_lig && loaded_local);

    // KOV-1018: Remote block annotation, Markdown export & explicit user-confirmed re-run guard
    kova_vt_session_set_shell_integration(s1, true);
    kova_vt_session_set_clock_ms(s1, 1000);
    feed_str(s1, "\x1b]7;file://prod/srv/app\x07\x1b]133;A\x07$ \x1b]133;B\x07"
                 "\x1b]633;E;./deploy.sh --check\x07\x1b]133;C\x07");
    kova_vt_session_set_clock_ms(s1, 1250);
    feed_str(s1, "OK\r\n\x1b]133;D;0\x07");
    check(kova_vt_session_block_count(s1) == 1u);
    kova_command_block_c_t blk{};
    check(kova_vt_session_get_block(s1, 0, &blk));
    check(kova_vt_session_annotate_block(s1, blk.block_id, "Canary check passed"));

    char md_buf[512]{};
    check(kova_vt_session_export_block_markdown(
              s1, blk.block_id, "sre@bastion.kova.dev", md_buf, sizeof(md_buf)) > 0);
    const std::string md(md_buf);
    check(md.find("sre@bastion.kova.dev:/srv/app") != std::string::npos);
    check(md.find("Canary check passed") != std::string::npos);
    check(md.find("./deploy.sh --check") != std::string::npos);

    char rerun_buf[128]{};
    // Unconfirmed or password echo-off MUST refuse re-run!
    check(kova_vt_session_build_explicit_block_rerun(s1, blk.block_id, false, true, rerun_buf, sizeof(rerun_buf)) == 0u);
    check(kova_vt_session_build_explicit_block_rerun(s1, blk.block_id, true, false, rerun_buf, sizeof(rerun_buf)) == 0u);
    check(kova_vt_session_build_explicit_block_rerun(s1, blk.block_id, true, true, rerun_buf, sizeof(rerun_buf)) > 0u);
    check(std::string(rerun_buf) == "./deploy.sh --check\n");

    kova_terminal_workbench_v3_destroy(wb);
    kova_terminal_multipane_destroy(mp);
    (void)kova_gpu_texture_release(dev, t4);
    (void)kova_gpu_texture_release(dev, t3);
    (void)kova_gpu_texture_release(dev, t2);
    (void)kova_gpu_texture_release(dev, t1);
    kova_vt_session_destroy(s3);
    kova_vt_session_destroy(s2);
    kova_vt_session_destroy(s1);
    kova_glyph_atlas_destroy(atlas);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

} // namespace

int main() {
    test_kov1012_remote_ssh_transport_and_session_broker();
    test_kov1016_opt_in_recording_and_kvts_active_first_snapshot();
    test_kov1013_kitty_graphics_complex_text_and_layer_z_order();
    test_kov1017_1014_1018_multipane_workbench_and_remote_blocks();
    std::cout << "[PASS] kova_terminal_stage3_tests (KOV-1012..1018)\n";
    return 0;
}
