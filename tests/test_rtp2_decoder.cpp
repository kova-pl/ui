#include "rtp2_decoder.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace kova::ui_host::rtp2;

struct TapeBuilder {
  std::vector<uint8_t> bytes;
  uint32_t op_count = 0;

  TapeBuilder() {
    push_u32(kRtp2Magic);
    push_u32(0);
  }

  void push_u32(uint32_t v) {
    bytes.push_back(static_cast<uint8_t>(v & 0xffu));
    bytes.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
  }

  void push_f32_raw(uint32_t bits) { push_u32(bits); }

  void push_f32(float v) {
    uint32_t bits = 0;
    if (v != 0.0f) {
      std::memcpy(&bits, &v, sizeof(bits));
    }
    push_u32(bits);
  }

  void set_op_count(uint32_t n) {
    op_count = n;
    bytes[4] = static_cast<uint8_t>(n & 0xffu);
    bytes[5] = static_cast<uint8_t>((n >> 8) & 0xffu);
    bytes[6] = static_cast<uint8_t>((n >> 16) & 0xffu);
    bytes[7] = static_cast<uint8_t>((n >> 24) & 0xffu);
  }

  void push_clip(float x, float y, float w, float h, float r = 0.0f) {
    push_u32(1);
    push_f32(x);
    push_f32(y);
    push_f32(w);
    push_f32(h);
    push_f32(r);
    set_op_count(op_count + 1);
  }

  void pop_clip() {
    push_u32(2);
    set_op_count(op_count + 1);
  }

  void fill_rect(float x, float y, float w, float h, uint32_t rgba,
                 float r = 0.0f) {
    push_u32(3);
    push_f32(x);
    push_f32(y);
    push_f32(w);
    push_f32(h);
    push_u32(rgba);
    push_f32(r);
    set_op_count(op_count + 1);
  }

  void stroke_rect(float x, float y, float w, float h, uint32_t rgba,
                   float sw, float r = 0.0f) {
    push_u32(4);
    push_f32(x);
    push_f32(y);
    push_f32(w);
    push_f32(h);
    push_u32(rgba);
    push_f32(sw);
    push_f32(r);
    set_op_count(op_count + 1);
  }

  void draw_text(float x, float y, uint32_t rgba, float font_size,
                 std::string_view text) {
    push_u32(5);
    push_f32(x);
    push_f32(y);
    push_u32(rgba);
    push_f32(font_size);
    push_u32(static_cast<uint32_t>(text.size()));
    for (char ch : text) {
      bytes.push_back(static_cast<uint8_t>(ch));
    }
    set_op_count(op_count + 1);
  }

  void push_opacity(float op) {
    push_u32(6);
    push_f32(op);
    set_op_count(op_count + 1);
  }

  void pop_opacity() {
    push_u32(7);
    set_op_count(op_count + 1);
  }

  void push_transform(float tx, float ty, float sx, float sy) {
    push_u32(8);
    push_f32(tx);
    push_f32(ty);
    push_f32(sx);
    push_f32(sy);
    set_op_count(op_count + 1);
  }

  void pop_transform() {
    push_u32(9);
    set_op_count(op_count + 1);
  }
};

void test_empty_tape() {
  TapeBuilder tb;
  assert(tb.bytes.size() == 8);
  assert(tb.bytes[0] == 0x32 && tb.bytes[1] == 0x50 && tb.bytes[2] == 0x54 &&
         tb.bytes[3] == 0x52);

  size_t visited = 0;
  const auto summary = decode_rtp2(
      tb.bytes.data(), tb.bytes.size(),
      [&](const Rtp2Command&) { ++visited; });
  assert(summary.ok());
  assert(summary.op_count == 0);
  assert(summary.decoded_ops == 0);
  assert(summary.bytes_consumed == 8);
  assert(summary.digest == 0x4d25767f9dce13f5ULL);
  assert(visited == 0);
}

void test_golden_fixture_a_scene_v2_parity() {
  // Exact byte parity with tests/pure_kova/test_ui_scene_v2.kova::test_display_list_scratch_tape_header
  TapeBuilder tb;
  tb.fill_rect(1.0f, 2.0f, 30.0f, 40.0f, 0xAABBCCFFu, 0.0f);
  tb.draw_text(4.0f, 8.0f, 0xFFFFFFFFu, 12.0f, "ok");
  assert(tb.bytes.size() == 62);

  std::vector<Rtp2Command> cmds;
  const auto summary = decode_rtp2(
      tb.bytes.data(), tb.bytes.size(),
      [&](const Rtp2Command& cmd) { cmds.push_back(cmd); });
  assert(summary.ok());
  assert(summary.op_count == 2);
  assert(summary.decoded_ops == 2);
  assert(summary.fill_rect_count == 1);
  assert(summary.draw_text_count == 1);
  assert(summary.bytes_consumed == 62);
  assert(summary.digest == 0x2af5386036c6c2b1ULL);
  assert(cmds.size() == 2);

  assert(cmds[0].opcode == Rtp2Opcode::FillRect);
  assert(cmds[0].fill.x == 1.0f && cmds[0].fill.y == 2.0f);
  assert(cmds[0].fill.width == 30.0f && cmds[0].fill.height == 40.0f);
  assert(cmds[0].fill.color_rgba == 0xAABBCCFFu);
  assert(cmds[0].fill.corner_radius == 0.0f);

  const auto c0 = unpack_rgba8(cmds[0].fill.color_rgba);
  assert(c0.r == 0xAA && c0.g == 0xBB && c0.b == 0xCC && c0.a == 0xFF);

  assert(cmds[1].opcode == Rtp2Opcode::DrawTextRun);
  assert(cmds[1].text.x == 4.0f && cmds[1].text.y == 8.0f);
  assert(cmds[1].text.color_rgba == 0xFFFFFFFFu);
  assert(cmds[1].text.font_size == 12.0f);
  assert(cmds[1].text.text == "ok");
}

void test_golden_fixture_b_all_nine_opcodes() {
  TapeBuilder tb;
  tb.push_clip(10.0f, 20.0f, 320.0f, 240.0f, 8.0f);
  tb.push_opacity(0.75f);
  tb.push_transform(12.5f, -4.25f, 2.0f, 1.5f);
  tb.fill_rect(0.0f, 0.0f, 120.0f, 48.0f, 0x38BDF8FFu, 6.0f);
  tb.stroke_rect(2.0f, 3.0f, 116.0f, 42.0f, 0xF59E0BCCu, 2.5f, 4.0f);
  tb.draw_text(16.0f, 28.0f, 0xFAFAFAFFu, 14.0f, "Kova UI \xE2\x9C\x93");
  tb.pop_transform();
  tb.pop_opacity();
  tb.pop_clip();
  assert(tb.bytes.size() == 167);

  std::vector<Rtp2Command> cmds;
  const auto summary = decode_rtp2(
      tb.bytes.data(), tb.bytes.size(),
      [&](const Rtp2Command& cmd) { cmds.push_back(cmd); });

  assert(summary.ok());
  assert(summary.op_count == 9);
  assert(summary.decoded_ops == 9);
  assert(summary.push_clip_count == 1);
  assert(summary.push_opacity_count == 1);
  assert(summary.push_transform_count == 1);
  assert(summary.fill_rect_count == 1);
  assert(summary.stroke_rect_count == 1);
  assert(summary.draw_text_count == 1);
  assert(summary.max_clip_depth == 1);
  assert(summary.max_opacity_depth == 1);
  assert(summary.max_transform_depth == 1);
  assert(summary.bytes_consumed == 167);
  assert(summary.digest == 0x277d374267e5adfaULL);

  assert(cmds.size() == 9);
  assert(cmds[0].opcode == Rtp2Opcode::PushClip && cmds[0].clip.corner_radius == 8.0f);
  assert(cmds[1].opcode == Rtp2Opcode::PushOpacity && cmds[1].opacity.opacity == 0.75f);
  assert(cmds[2].opcode == Rtp2Opcode::PushTransform &&
         cmds[2].transform.translate_x == 12.5f &&
         cmds[2].transform.translate_y == -4.25f &&
         cmds[2].transform.scale_x == 2.0f && cmds[2].transform.scale_y == 1.5f);
  assert(cmds[3].opcode == Rtp2Opcode::FillRect &&
         cmds[3].fill.color_rgba == 0x38BDF8FFu && cmds[3].fill.corner_radius == 6.0f);
  assert(cmds[4].opcode == Rtp2Opcode::StrokeRect &&
         cmds[4].stroke.color_rgba == 0xF59E0BCCu &&
         cmds[4].stroke.stroke_width == 2.5f && cmds[4].stroke.corner_radius == 4.0f);
  assert(cmds[5].opcode == Rtp2Opcode::DrawTextRun &&
         cmds[5].text.text == "Kova UI \xE2\x9C\x93" &&
         cmds[5].text.font_size == 14.0f);
  assert(cmds[6].opcode == Rtp2Opcode::PopTransform);
  assert(cmds[7].opcode == Rtp2Opcode::PopOpacity);
  assert(cmds[8].opcode == Rtp2Opcode::PopClip);
}

void test_negative_zero_canonical_digest() {
  TapeBuilder pos_zero;
  pos_zero.fill_rect(0.0f, 0.0f, 10.0f, 10.0f, 0x112233FFu, 0.0f);

  TapeBuilder neg_zero;
  neg_zero.push_u32(3);
  neg_zero.push_f32_raw(0x80000000u);  // -0.0f
  neg_zero.push_f32_raw(0x80000000u);  // -0.0f
  neg_zero.push_f32(10.0f);
  neg_zero.push_f32(10.0f);
  neg_zero.push_u32(0x112233FFu);
  neg_zero.push_f32_raw(0x80000000u);  // -0.0f
  neg_zero.set_op_count(1);

  const auto s1 = validate_rtp2(pos_zero.bytes.data(), pos_zero.bytes.size());
  const auto s2 = validate_rtp2(neg_zero.bytes.data(), neg_zero.bytes.size());
  assert(s1.ok() && s2.ok());
  assert(s1.digest == s2.digest);
}

void test_reject_header_and_magic_errors() {
  assert(validate_rtp2(nullptr, 8).status == Rtp2Status::NullBuffer);

  const uint8_t short_buf[4] = {0x32, 0x50, 0x54, 0x52};
  assert(validate_rtp2(short_buf, 0).status == Rtp2Status::TruncatedHeader);
  assert(validate_rtp2(short_buf, 4).status == Rtp2Status::TruncatedHeader);

  // Big-endian "RTP2" must fail (wire is LE 0x52545032 -> "2PTR")
  const uint8_t bad_magic[8] = {'R', 'T', 'P', '2', 0, 0, 0, 0};
  assert(validate_rtp2(bad_magic, sizeof(bad_magic)).status ==
         Rtp2Status::InvalidMagic);

  // Huge forged op_count must fail fast with TruncatedOp
  const uint8_t forged_count[8] = {0x32, 0x50, 0x54, 0x52, 0xff, 0xff, 0xff, 0xff};
  assert(validate_rtp2(forged_count, sizeof(forged_count)).status ==
         Rtp2Status::TruncatedOp);
}

void test_reject_stack_imbalances_and_fail_closed() {
  // Unclosed clip after valid draw -> visitor must see ZERO commands!
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    tb.push_clip(0, 0, 5, 5, 0);
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) { ++visited; });
    assert(s.status == Rtp2Status::UnclosedClipStack);
    assert(visited == 0);
  }
  // Unclosed opacity
  {
    TapeBuilder tb;
    tb.push_opacity(0.5f);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::UnclosedOpacityStack);
  }
  // Unclosed transform
  {
    TapeBuilder tb;
    tb.push_transform(1.0f, 2.0f, 1.0f, 1.0f);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::UnclosedTransformStack);
  }
  // Clip underflow
  {
    TapeBuilder tb;
    tb.pop_clip();
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::ClipStackUnderflow);
  }
  // Opacity underflow
  {
    TapeBuilder tb;
    tb.pop_opacity();
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::OpacityStackUnderflow);
  }
  // Transform underflow
  {
    TapeBuilder tb;
    tb.pop_transform();
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::TransformStackUnderflow);
  }
}

void test_reject_malformed_payloads_and_non_finite() {
  // Truncated FillRect
  {
    TapeBuilder tb;
    tb.fill_rect(1, 2, 3, 4, 0xFF00FF00u, 0);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size() - 1).status ==
           Rtp2Status::TruncatedOp);
  }
  // Truncated DrawTextRun text payload
  {
    TapeBuilder tb;
    tb.draw_text(1, 2, 0xFFFFFFFFu, 12.0f, "hello");
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size() - 2).status ==
           Rtp2Status::TruncatedOp);
  }
  // Overflowing text_len = 0xFFFFFFFF
  {
    TapeBuilder tb;
    tb.push_u32(5);
    tb.push_f32(0);
    tb.push_f32(0);
    tb.push_u32(0xFFFFFFFFu);
    tb.push_f32(12.0f);
    tb.push_u32(0xFFFFFFFFu);
    tb.set_op_count(1);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::TruncatedOp);
  }
  // Trailing bytes
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    tb.bytes.push_back(0x00);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::TrailingBytes);
  }
  // Unknown opcode
  {
    TapeBuilder tb;
    tb.push_u32(99);
    tb.set_op_count(1);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::UnknownOpcode);
  }
  // NaN in FillRect
  {
    TapeBuilder tb;
    tb.push_u32(3);
    tb.push_f32_raw(0x7fc00000u);  // quiet NaN
    tb.push_f32(0);
    tb.push_f32(10);
    tb.push_f32(10);
    tb.push_u32(0xFFFFFFFFu);
    tb.push_f32(0);
    tb.set_op_count(1);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::NonFiniteGeometry);
  }
  // +Inf in PushTransform
  {
    TapeBuilder tb;
    tb.push_u32(8);
    tb.push_f32_raw(0x7f800000u);  // +Inf
    tb.push_f32(0);
    tb.push_f32(1);
    tb.push_f32(1);
    tb.set_op_count(1);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::NonFiniteGeometry);
  }
  // Negative width
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, -5.0f, 10.0f, 0xFFFFFFFFu, 0);
    assert(validate_rtp2(tb.bytes.data(), tb.bytes.size()).status ==
           Rtp2Status::NegativeDimension);
  }
  // Invalid opacity > 1.0 and < 0.0
  {
    TapeBuilder tb1;
    tb1.push_opacity(1.5f);
    tb1.pop_opacity();
    assert(validate_rtp2(tb1.bytes.data(), tb1.bytes.size()).status ==
           Rtp2Status::InvalidOpacity);

    TapeBuilder tb2;
    tb2.push_opacity(-0.1f);
    tb2.pop_opacity();
    assert(validate_rtp2(tb2.bytes.data(), tb2.bytes.size()).status ==
           Rtp2Status::InvalidOpacity);
  }
}

void test_nested_depth_tracking() {
  TapeBuilder tb;
  tb.push_clip(0, 0, 100, 100, 0);
  tb.push_clip(5, 5, 50, 50, 2);
  tb.push_opacity(0.8f);
  tb.push_opacity(0.5f);
  tb.push_transform(1, 2, 1, 1);
  tb.push_transform(3, 4, 2, 2);
  tb.fill_rect(0, 0, 10, 10, 0xFF0000FFu, 0);
  tb.pop_transform();
  tb.pop_transform();
  tb.pop_opacity();
  tb.pop_opacity();
  tb.pop_clip();
  tb.pop_clip();

  const auto s = validate_rtp2(tb.bytes.data(), tb.bytes.size());
  assert(s.ok());
  assert(s.max_clip_depth == 2);
  assert(s.max_opacity_depth == 2);
  assert(s.max_transform_depth == 2);
  assert(std::string(status_name(s.status)) == "Ok");
}

void test_reject_interleaved_gstate_stack_order() {
  assert(std::string(status_name(Rtp2Status::StackOrderMismatch)) ==
         "StackOrderMismatch");

  auto expect_mismatch = [](const TapeBuilder& tb) {
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) { ++visited; });
    assert(s.status == Rtp2Status::StackOrderMismatch);
    assert(visited == 0);
  };

  // PushClip -> PushTransform -> PopClip -> PopTransform (with valid prefix draw)
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    tb.push_clip(0, 0, 100, 100, 0);
    tb.push_transform(1, 2, 1, 1);
    tb.pop_clip();
    tb.pop_transform();
    expect_mismatch(tb);
  }
  // PushClip -> PushOpacity -> PopClip -> PopOpacity
  {
    TapeBuilder tb;
    tb.push_clip(0, 0, 50, 50, 0);
    tb.push_opacity(0.5f);
    tb.pop_clip();
    tb.pop_opacity();
    expect_mismatch(tb);
  }
  // PushOpacity -> PushTransform -> PopOpacity -> PopTransform
  {
    TapeBuilder tb;
    tb.push_opacity(0.5f);
    tb.push_transform(2, 3, 1, 1);
    tb.pop_opacity();
    tb.pop_transform();
    expect_mismatch(tb);
  }
  // PushTransform -> PushClip -> PopTransform -> PopClip
  {
    TapeBuilder tb;
    tb.push_transform(2, 3, 1, 1);
    tb.push_clip(0, 0, 50, 50, 0);
    tb.pop_transform();
    tb.pop_clip();
    expect_mismatch(tb);
  }
  // Single mismatched pops on non-empty stack
  {
    TapeBuilder tb;
    tb.push_clip(0, 0, 10, 10, 0);
    tb.pop_transform();
    expect_mismatch(tb);
  }
  {
    TapeBuilder tb;
    tb.push_opacity(0.5f);
    tb.pop_clip();
    expect_mismatch(tb);
  }
  {
    TapeBuilder tb;
    tb.push_transform(1, 1, 1, 1);
    tb.pop_opacity();
    expect_mismatch(tb);
  }
}

void test_opacity_depth_limit_and_fail_closed() {
  assert(std::string(status_name(Rtp2Status::OpacityStackOverflow)) ==
         "OpacityStackOverflow");

  // Exactly kRtp2MaxOpacityDepth (128) nested opacity pushes must succeed.
  {
    TapeBuilder tb;
    for (uint32_t i = 0; i < kRtp2MaxOpacityDepth; ++i) {
      tb.push_opacity(0.99f);
    }
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    for (uint32_t i = 0; i < kRtp2MaxOpacityDepth; ++i) {
      tb.pop_opacity();
    }
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) { ++visited; });
    assert(s.ok());
    assert(s.max_opacity_depth == kRtp2MaxOpacityDepth);
    assert(s.push_opacity_count == kRtp2MaxOpacityDepth);
    assert(visited == kRtp2MaxOpacityDepth * 2u + 1u);
  }

  // 129 nested opacity pushes must fail closed with zero visitor calls.
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    for (uint32_t i = 0; i < kRtp2MaxOpacityDepth + 1u; ++i) {
      tb.push_opacity(0.99f);
    }
    for (uint32_t i = 0; i < kRtp2MaxOpacityDepth + 1u; ++i) {
      tb.pop_opacity();
    }
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) { ++visited; });
    assert(s.status == Rtp2Status::OpacityStackOverflow);
    assert(visited == 0);
  }

  // >128 sequential (non-nested) opacity scopes remain valid.
  {
    TapeBuilder tb;
    for (uint32_t i = 0; i < 200; ++i) {
      tb.push_opacity(0.5f);
      tb.pop_opacity();
    }
    const auto s = validate_rtp2(tb.bytes.data(), tb.bytes.size());
    assert(s.ok());
    assert(s.push_opacity_count == 200);
    assert(s.max_opacity_depth == 1);
  }
}

void test_valid_mixed_lifo_and_unclosed_top() {
  // Valid interleaved LIFO nesting matches CGContext's single GState stack.
  {
    TapeBuilder tb;
    tb.push_clip(0, 0, 200, 200, 0);
    tb.push_transform(10, 20, 1, 1);
    tb.push_opacity(0.75f);
    tb.push_clip(5, 5, 50, 50, 4);
    tb.fill_rect(0, 0, 20, 20, 0x00FF00FFu, 0);
    tb.pop_clip();
    tb.pop_opacity();
    tb.pop_transform();
    tb.pop_clip();

    std::vector<Rtp2Opcode> ops;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command& c) { ops.push_back(c.opcode); });
    assert(s.ok());
    assert(s.max_clip_depth == 2);
    assert(s.max_opacity_depth == 1);
    assert(s.max_transform_depth == 1);
    assert(ops.size() == 9);
    assert(ops[0] == Rtp2Opcode::PushClip && ops[1] == Rtp2Opcode::PushTransform &&
           ops[2] == Rtp2Opcode::PushOpacity && ops[3] == Rtp2Opcode::PushClip &&
           ops[4] == Rtp2Opcode::FillRect && ops[5] == Rtp2Opcode::PopClip &&
           ops[6] == Rtp2Opcode::PopOpacity && ops[7] == Rtp2Opcode::PopTransform &&
           ops[8] == Rtp2Opcode::PopClip);
  }
  // Unclosed mixed stack reports innermost unclosed state with zero visitor calls.
  {
    TapeBuilder tb;
    tb.push_clip(0, 0, 100, 100, 0);
    tb.push_transform(1, 2, 1, 1);
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) { ++visited; });
    assert(s.status == Rtp2Status::UnclosedTransformStack);
    assert(visited == 0);
  }
}

void test_deep_sbo_spill_valid_and_mismatch() {
  assert(std::string(status_name(Rtp2Status::OutOfMemory)) == "OutOfMemory");
  static_assert(noexcept(validate_rtp2(nullptr, 0)));
  constexpr uint32_t kPairs = 150;  // 300 deep (> 256 inline SBO cap)
  {
    TapeBuilder tb;
    for (uint32_t i = 0; i < kPairs; ++i) {
      tb.push_clip(0, 0, 100, 100, 0);
      tb.push_transform(1, 2, 1, 1);
    }
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    for (uint32_t i = 0; i < kPairs; ++i) {
      tb.pop_transform();
      tb.pop_clip();
    }
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) noexcept { ++visited; });
    assert(s.ok());
    assert(s.max_clip_depth == kPairs && s.max_transform_depth == kPairs);
    assert(visited == kPairs * 4u + 1u);
  }
  {
    TapeBuilder tb;
    tb.fill_rect(0, 0, 10, 10, 0xFFFFFFFFu, 0);
    for (uint32_t i = 0; i < kPairs; ++i) {
      tb.push_clip(0, 0, 100, 100, 0);
      tb.push_transform(1, 2, 1, 1);
    }
    tb.pop_clip();  // Mismatch at depth 300 (top is Transform)
    size_t visited = 0;
    const auto s = decode_rtp2(tb.bytes.data(), tb.bytes.size(),
                               [&](const Rtp2Command&) noexcept { ++visited; });
    assert(s.status == Rtp2Status::StackOrderMismatch);
    assert(visited == 0);
  }
}

}  // namespace

int main() {
  test_empty_tape();
  test_golden_fixture_a_scene_v2_parity();
  test_golden_fixture_b_all_nine_opcodes();
  test_negative_zero_canonical_digest();
  test_reject_header_and_magic_errors();
  test_reject_stack_imbalances_and_fail_closed();
  test_reject_malformed_payloads_and_non_finite();
  test_nested_depth_tracking();
  test_reject_interleaved_gstate_stack_order();
  test_opacity_depth_limit_and_fail_closed();
  test_valid_mixed_lifo_and_unclosed_top();
  test_deep_sbo_spill_valid_and_mismatch();
  std::cout << "test_rtp2_decoder: all 12 test groups passed\n";
  return 0;
}
