#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <cstring>

struct KovaGpuTapeRect {
    float x;
    float y;
    float w;
    float h;
    uint32_t rgba;
};

inline uint32_t kova_gpu_tape_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
        (static_cast<uint32_t>(p[1]) << 8) |
        (static_cast<uint32_t>(p[2]) << 16) |
        (static_cast<uint32_t>(p[3]) << 24);
}

inline float kova_gpu_tape_f32(const uint8_t* p) {
    uint32_t bits = kova_gpu_tape_u32(p);
    float value = 0.0f;
    static_assert(sizeof(value) == sizeof(bits), "f32/u32 must have equal size");
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Decode the portable RTP2 commands into GPU rectangle primitives. This
// backend currently supports plain FillRect only. State-changing commands,
// rounded geometry, StrokeRect, and text are rejected so a capture can never
// silently omit part of the tape.
inline bool kova_gpu_decode_tape(const uint8_t* tape, size_t len, std::vector<KovaGpuTapeRect>& out) {
    if (!tape || len < 8 || kova_gpu_tape_u32(tape) != 0x52545032u) return false;
    const uint32_t op_count = kova_gpu_tape_u32(tape + 4);
    size_t cursor = 8;
    for (uint32_t op = 0; op < op_count; ++op) {
        if (cursor + 4 > len) return false;
        const uint32_t opcode = kova_gpu_tape_u32(tape + cursor);
        switch (opcode) {
        case 3:
            if (cursor + 28 > len) return false;
            if (kova_gpu_tape_f32(tape + cursor + 24) != 0.0f) return false;
            out.push_back({kova_gpu_tape_f32(tape + cursor + 4), kova_gpu_tape_f32(tape + cursor + 8),
                kova_gpu_tape_f32(tape + cursor + 12), kova_gpu_tape_f32(tape + cursor + 16),
                kova_gpu_tape_u32(tape + cursor + 20)});
            cursor += 28;
            break;
        default: return false;
        }
        if (cursor > len) return false;
    }
    return cursor == len;
}
