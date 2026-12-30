#include "kova/pal/kova_android_tape_wire.h"
#include "kova/ui_host/android_tape_shell.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define KOVA_CHECK(cond)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

using kova::ui_host::AndroidTapeShell;

void test_golden_krt1_wire_vector() {
    const auto golden = AndroidTapeShell::build_golden_krt1();
    KOVA_CHECK(golden.size() == 155u);

    // Header magic "KRT1", version=1, flags=0x05, op_count=6, payload_bytes=123
    KOVA_CHECK(golden[0] == 'K' && golden[1] == 'R' && golden[2] == 'T' && golden[3] == '1');
    KOVA_CHECK(kova_wire_read_u16_le(golden.data() + 4) == 1u);
    KOVA_CHECK(kova_wire_read_u16_le(golden.data() + 6) ==
               (KOVA_KRT_FLAG_DARK_MODE | KOVA_KRT_FLAG_EDGE_TO_EDGE));
    KOVA_CHECK(kova_wire_read_u32_le(golden.data() + 8) == 6u);
    KOVA_CHECK(kova_wire_read_u32_le(golden.data() + 12) == 123u);
    KOVA_CHECK(kova_wire_read_f32_le(golden.data() + 16) == 412.0f);
    KOVA_CHECK(kova_wire_read_f32_le(golden.data() + 20) == 915.0f);
    KOVA_CHECK(kova_wire_read_f32_le(golden.data() + 24) == 3.0f);
    KOVA_CHECK(kova_wire_read_u32_le(golden.data() + 28) == 0x09090BFFu);

    // Exact UTF-8 bytes for "你好 Kova" immediately precede the trailing 4B RESTORE op.
    const uint8_t expected_utf8[] = {
        0xE4u, 0xBDu, 0xA0u, 0xE5u, 0xA5u, 0xBDu,
        0x20u, 0x4Bu, 0x6Fu, 0x76u, 0x61u,
    };
    const size_t utf8_off = golden.size() - 4u - sizeof(expected_utf8);
    KOVA_CHECK(std::memcmp(golden.data() + utf8_off, expected_utf8, sizeof(expected_utf8)) == 0);

    uint32_t op_count = 0;
    KOVA_CHECK(kova_krt1_validate(golden.data(), golden.size(), &op_count));
    KOVA_CHECK(op_count == 6u);

    kova_krt1_header_t hdr{};
    KOVA_CHECK(kova_krt1_read_header(golden.data(), golden.size(), &hdr));
    KOVA_CHECK(hdr.op_count == 6u);
    KOVA_CHECK(hdr.payload_bytes == 123u);

    // Walk commands and verify opcodes & payloads
    size_t cursor = KOVA_KRT1_HEADER_SIZE;
    kova_krt1_cmd_view_t cmd{};

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_DRAW_RRECT && cmd.payload_len == 28u);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 0) == 16.0f);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 4) == 60.0f);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 8) == 380.0f);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 12) == 120.0f);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 16) == 12.0f);
    KOVA_CHECK(kova_wire_read_u32_le(cmd.payload + 20) == 0x18181BFFu);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 24) == 0.0f);

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_BACKDROP_BLUR && cmd.payload_len == 28u);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 20) == 12.0f);
    KOVA_CHECK(kova_wire_read_u32_le(cmd.payload + 24) == 0x141418CCu);

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_SAVE && cmd.payload_len == 0u);

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_TRANSLATE && cmd.payload_len == 8u);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 0) == 24.0f);
    KOVA_CHECK(kova_wire_read_f32_le(cmd.payload + 4) == 96.0f);

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_DRAW_TEXT && cmd.payload_len == 35u);
    KOVA_CHECK(kova_wire_read_u16_le(cmd.payload + 20) == 600u);
    KOVA_CHECK(kova_wire_read_u16_le(cmd.payload + 22) == 11u);
    KOVA_CHECK(std::memcmp(cmd.payload + 24, expected_utf8, sizeof(expected_utf8)) == 0);

    KOVA_CHECK(kova_krt1_read_cmd(golden.data(), golden.size(), &cursor, &cmd));
    KOVA_CHECK(cmd.op == KOVA_KRT_OP_RESTORE && cmd.payload_len == 0u);
    KOVA_CHECK(cursor == golden.size());

    // Color conversion check
    KOVA_CHECK(kova_krt1_rgba_to_argb(0x09090BFFu) == 0xFF09090Bu);
    KOVA_CHECK(kova_krt1_rgba_to_argb(0x141418CCu) == 0xCC141418u);
}

void test_rejects_malformed_tapes() {
    uint32_t ops = 999;
    KOVA_CHECK(!kova_krt1_validate(nullptr, 0, &ops));
    KOVA_CHECK(kova_krt1_validate_ex(nullptr, 0, &ops) == KOVA_KRT1_ERR_NULL);

    auto golden = AndroidTapeShell::build_golden_krt1();

    // Truncated header
    KOVA_CHECK(kova_krt1_validate_ex(golden.data(), 16u, &ops) == KOVA_KRT1_ERR_TRUNCATED);

    // Truncated payload
    KOVA_CHECK(kova_krt1_validate_ex(golden.data(), golden.size() - 8u, &ops) == KOVA_KRT1_ERR_TRUNCATED);

    // Trailing bytes
    auto extra = golden;
    extra.push_back(0x00u);
    KOVA_CHECK(kova_krt1_validate_ex(extra.data(), extra.size(), &ops) == KOVA_KRT1_ERR_SIZE_MISMATCH);

    // Bad magic
    auto bad_magic = golden;
    bad_magic[0] = 'X';
    KOVA_CHECK(kova_krt1_validate_ex(bad_magic.data(), bad_magic.size(), &ops) == KOVA_KRT1_ERR_BAD_MAGIC);

    // Bad version
    auto bad_ver = golden;
    kova_wire_write_u16_le(bad_ver.data() + 4, 99u);
    KOVA_CHECK(kova_krt1_validate_ex(bad_ver.data(), bad_ver.size(), &ops) == KOVA_KRT1_ERR_BAD_VERSION);

    // Non-positive density
    auto bad_density = golden;
    kova_wire_write_f32_le(bad_density.data() + 24, 0.0f);
    KOVA_CHECK(kova_krt1_validate_ex(bad_density.data(), bad_density.size(), &ops) == KOVA_KRT1_ERR_BAD_HEADER);

    // Unknown opcode
    auto bad_op = golden;
    bad_op[KOVA_KRT1_HEADER_SIZE] = 0x7Fu;
    KOVA_CHECK(kova_krt1_validate_ex(bad_op.data(), bad_op.size(), &ops) == KOVA_KRT1_ERR_UNKNOWN_OP);
}

void test_kai1_round_trip() {
    const std::string text = "你好 Android";
    kova_kai1_packet_t in{};
    in.kind         = KOVA_KAI_IME_COMMIT;
    in.utf8_len     = static_cast<uint16_t>(text.size());
    in.arg0         = 4;
    in.arg1         = 1;
    in.timestamp_ms = 987654321ULL;
    in.a            = 12.5f;
    in.b            = 34.25f;
    in.c            = 1.0f;
    in.d            = 8.0f;

    std::vector<uint8_t> buf(KOVA_KAI1_HEADER_SIZE + text.size());
    KOVA_CHECK(kova_kai1_write(buf.data(), buf.size(), &in,
                               reinterpret_cast<const uint8_t*>(text.data())));

    kova_kai1_packet_t out{};
    const uint8_t* utf8 = nullptr;
    KOVA_CHECK(kova_kai1_read(buf.data(), buf.size(), &out, &utf8));
    KOVA_CHECK(out.magic == KOVA_KAI1_MAGIC);
    KOVA_CHECK(out.kind == KOVA_KAI_IME_COMMIT);
    KOVA_CHECK(out.utf8_len == text.size());
    KOVA_CHECK(out.arg0 == 4);
    KOVA_CHECK(out.arg1 == 1);
    KOVA_CHECK(out.timestamp_ms == 987654321ULL);
    KOVA_CHECK(out.a == 12.5f && out.b == 34.25f && out.c == 1.0f && out.d == 8.0f);
    KOVA_CHECK(std::string(reinterpret_cast<const char*>(utf8), out.utf8_len) == text);

    // Reject bad kind / truncated packet
    buf[0] = 0;
    KOVA_CHECK(!kova_kai1_read(buf.data(), buf.size(), &out, &utf8));
}

void test_shell_idle_wake_and_input_fifo() {
    AndroidTapeShell shell;
    uint32_t wakes = 0;
    shell.set_wake_callback([&wakes]() { ++wakes; });

    KOVA_CHECK(!shell.is_dirty());
    KOVA_CHECK(!shell.consume_dirty());
    KOVA_CHECK(wakes == 0u);

    // Reject malformed tape without waking or marking dirty
    const uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    KOVA_CHECK(!shell.submit_tape(junk, sizeof(junk)));
    KOVA_CHECK(!shell.is_dirty());
    KOVA_CHECK(wakes == 0u);
    KOVA_CHECK(shell.telemetry().rejected_tapes == 1u);

    // First valid submit transitions clean -> dirty and triggers exactly 1 wake
    KOVA_CHECK(shell.submit_demo_golden_tape());
    KOVA_CHECK(shell.is_dirty());
    KOVA_CHECK(wakes == 1u);

    // Coalescing: second submit while already dirty does NOT spam extra wakes
    KOVA_CHECK(shell.submit_demo_golden_tape());
    KOVA_CHECK(wakes == 1u);

    const auto pinned = shell.acquire_pinned_tape_view();
    KOVA_CHECK(pinned.size() == 155u);
    KOVA_CHECK(shell.consume_dirty());
    KOVA_CHECK(!shell.consume_dirty()); // clean -> 0% idle CPU

    // After consuming dirty, next submit wakes again
    KOVA_CHECK(shell.submit_demo_golden_tape());
    KOVA_CHECK(wakes == 2u);

    // FIFO input ordering
    for (int i = 0; i < 3; ++i) {
        kova_kai1_packet_t pkt{};
        pkt.kind         = KOVA_KAI_TOUCH_DOWN;
        pkt.arg0         = i;
        pkt.timestamp_ms = static_cast<uint64_t>(100 + i);
        pkt.a            = static_cast<float>(i * 10);
        uint8_t raw[KOVA_KAI1_HEADER_SIZE];
        KOVA_CHECK(kova_kai1_write(raw, sizeof(raw), &pkt, nullptr));
        KOVA_CHECK(shell.push_input(raw, sizeof(raw)));
    }
    KOVA_CHECK(shell.pending_input_count() == 3u);

    for (int i = 0; i < 3; ++i) {
        kova_kai1_packet_t out{};
        std::string utf8;
        KOVA_CHECK(shell.poll_input(out, utf8));
        KOVA_CHECK(out.arg0 == i);
        KOVA_CHECK(out.timestamp_ms == static_cast<uint64_t>(100 + i));
        KOVA_CHECK(out.a == static_cast<float>(i * 10));
        KOVA_CHECK(utf8.empty());
    }
    KOVA_CHECK(shell.pending_input_count() == 0u);

    const auto stats = shell.telemetry();
    KOVA_CHECK(stats.submitted_frames == 3u);
    KOVA_CHECK(stats.rejected_tapes == 1u);
    KOVA_CHECK(stats.last_tape_bytes == 155u);
    KOVA_CHECK(stats.last_op_count == 6u);
    KOVA_CHECK(stats.pushed_inputs == 3u);
    KOVA_CHECK(stats.polled_inputs == 3u);
}

} // namespace

int main() {
    test_golden_krt1_wire_vector();
    test_rejects_malformed_tapes();
    test_kai1_round_trip();
    test_shell_idle_wake_and_input_fifo();
    std::printf("[PASS] kova_android_wire_tests (4/4)\n");
    return 0;
}
