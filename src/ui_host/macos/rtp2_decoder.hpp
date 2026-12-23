#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>
#include <new>

namespace kova::ui_host::rtp2 {

// Wire constants matching x/infra/render/tape.kova byte-for-byte.
inline constexpr uint32_t kRtp2Magic = 0x52545032u;  // LE bytes: 32 50 54 52 ("2PTR")
inline constexpr size_t kRtp2HeaderBytes = 8;
inline constexpr uint32_t kRtp2MaxOpacityDepth = 128;
inline constexpr uint64_t kFnv1aOffsetBasis = 14695981039346656037ULL;
inline constexpr uint64_t kFnv1aPrime = 1099511628211ULL;

enum class Rtp2Opcode : uint32_t {
  PushClip = 1,
  PopClip = 2,
  FillRect = 3,
  StrokeRect = 4,
  DrawTextRun = 5,
  PushOpacity = 6,
  PopOpacity = 7,
  PushTransform = 8,
  PopTransform = 9,
};

enum class Rtp2Status : uint32_t {
  Ok = 0,
  NullBuffer = 1,
  TruncatedHeader = 2,
  InvalidMagic = 3,
  TruncatedOp = 4,
  UnknownOpcode = 5,
  NonFiniteGeometry = 6,
  NegativeDimension = 7,
  InvalidOpacity = 8,
  ClipStackUnderflow = 9,
  UnclosedClipStack = 10,
  OpacityStackUnderflow = 11,
  UnclosedOpacityStack = 12,
  TransformStackUnderflow = 13,
  UnclosedTransformStack = 14,
  TrailingBytes = 15,
  StackOrderMismatch = 16,
  OpacityStackOverflow = 17,
  OutOfMemory = 18,
};

[[nodiscard]] constexpr const char* status_name(Rtp2Status status) noexcept {
  switch (status) {
    case Rtp2Status::Ok: return "Ok";
    case Rtp2Status::NullBuffer: return "NullBuffer";
    case Rtp2Status::TruncatedHeader: return "TruncatedHeader";
    case Rtp2Status::InvalidMagic: return "InvalidMagic";
    case Rtp2Status::TruncatedOp: return "TruncatedOp";
    case Rtp2Status::UnknownOpcode: return "UnknownOpcode";
    case Rtp2Status::NonFiniteGeometry: return "NonFiniteGeometry";
    case Rtp2Status::NegativeDimension: return "NegativeDimension";
    case Rtp2Status::InvalidOpacity: return "InvalidOpacity";
    case Rtp2Status::ClipStackUnderflow: return "ClipStackUnderflow";
    case Rtp2Status::UnclosedClipStack: return "UnclosedClipStack";
    case Rtp2Status::OpacityStackUnderflow: return "OpacityStackUnderflow";
    case Rtp2Status::UnclosedOpacityStack: return "UnclosedOpacityStack";
    case Rtp2Status::TransformStackUnderflow: return "TransformStackUnderflow";
    case Rtp2Status::UnclosedTransformStack: return "UnclosedTransformStack";
    case Rtp2Status::TrailingBytes: return "TrailingBytes";
    case Rtp2Status::StackOrderMismatch: return "StackOrderMismatch";
    case Rtp2Status::OpacityStackOverflow: return "OpacityStackOverflow";
    case Rtp2Status::OutOfMemory: return "OutOfMemory";
  }
  return "Unknown";
}

struct Rtp2Rgba8 {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  uint8_t a = 0;
};

[[nodiscard]] constexpr Rtp2Rgba8 unpack_rgba8(uint32_t color_rgba) noexcept {
  return {
      static_cast<uint8_t>((color_rgba >> 24) & 0xffu),
      static_cast<uint8_t>((color_rgba >> 16) & 0xffu),
      static_cast<uint8_t>((color_rgba >> 8) & 0xffu),
      static_cast<uint8_t>(color_rgba & 0xffu),
  };
}

struct Rtp2Clip {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  float corner_radius = 0.0f;
};

struct Rtp2FillRect {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  uint32_t color_rgba = 0;
  float corner_radius = 0.0f;
};

struct Rtp2StrokeRect {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  uint32_t color_rgba = 0;
  float stroke_width = 0.0f;
  float corner_radius = 0.0f;
};

struct Rtp2TextRun {
  float x = 0.0f;
  float y = 0.0f;
  uint32_t color_rgba = 0;
  float font_size = 0.0f;
  std::string_view text{};
};

struct Rtp2Opacity {
  float opacity = 1.0f;
};

struct Rtp2Transform {
  float translate_x = 0.0f;
  float translate_y = 0.0f;
  float scale_x = 1.0f;
  float scale_y = 1.0f;
};

struct Rtp2Command {
  Rtp2Opcode opcode = Rtp2Opcode::PopClip;
  Rtp2Clip clip{};
  Rtp2FillRect fill{};
  Rtp2StrokeRect stroke{};
  Rtp2TextRun text{};
  Rtp2Opacity opacity{};
  Rtp2Transform transform{};
};

struct Rtp2FrameSummary {
  Rtp2Status status = Rtp2Status::Ok;
  uint32_t op_count = 0;
  uint32_t decoded_ops = 0;
  uint32_t push_clip_count = 0;
  uint32_t fill_rect_count = 0;
  uint32_t stroke_rect_count = 0;
  uint32_t draw_text_count = 0;
  uint32_t push_opacity_count = 0;
  uint32_t push_transform_count = 0;
  uint32_t max_clip_depth = 0;
  uint32_t max_opacity_depth = 0;
  uint32_t max_transform_depth = 0;
  size_t bytes_consumed = 0;
  uint64_t digest = 0;

  [[nodiscard]] constexpr bool ok() const noexcept {
    return status == Rtp2Status::Ok;
  }
};

namespace detail {

enum class GStateKind : uint8_t {
  Clip = 0,
  Opacity = 1,
  Transform = 2,
};

struct EmptyStack {};

struct GStateStack {
  static constexpr size_t kInlineCap = 256;
  GStateKind inline_buf[kInlineCap];
  GStateKind* data = inline_buf;
  size_t size = 0;
  size_t cap = kInlineCap;

  GStateStack() noexcept = default;
  GStateStack(const GStateStack&) = delete;
  GStateStack& operator=(const GStateStack&) = delete;
  ~GStateStack() noexcept { if (data != inline_buf) delete[] data; }

  [[nodiscard]] bool empty() const noexcept { return size == 0; }
  [[nodiscard]] GStateKind back() const noexcept { return data[size - 1]; }
  void pop_back() noexcept { --size; }
  [[nodiscard]] bool push_back(GStateKind kind) noexcept {
    if (size == cap) {
      if (cap > SIZE_MAX / 2u) return false;
      auto* next = new (std::nothrow) GStateKind[cap * 2u];
      if (next == nullptr) return false;
      std::memcpy(next, data, size * sizeof(GStateKind));
      if (data != inline_buf) delete[] data;
      data = next;
      cap *= 2u;
    }
    data[size++] = kind;
    return true;
  }
};

[[nodiscard]] inline bool has_bytes(size_t pos, size_t size, size_t need) noexcept {
  return pos <= size && need <= (size - pos);
}

[[nodiscard]] inline uint32_t read_u32_le(const uint8_t* data, size_t pos) noexcept {
  return static_cast<uint32_t>(data[pos]) |
         (static_cast<uint32_t>(data[pos + 1]) << 8) |
         (static_cast<uint32_t>(data[pos + 2]) << 16) |
         (static_cast<uint32_t>(data[pos + 3]) << 24);
}

[[nodiscard]] inline bool is_finite_f32_bits(uint32_t bits) noexcept {
  return (bits & 0x7f800000u) != 0x7f800000u;
}

[[nodiscard]] inline float bits_to_f32(uint32_t bits) noexcept {
  float value = 0.0f;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

[[nodiscard]] inline uint32_t canonical_f32_bits(float value, uint32_t raw_bits) noexcept {
  return (value == 0.0f) ? 0u : raw_bits;
}

[[nodiscard]] inline bool read_finite_f32(const uint8_t* data, size_t pos,
                                          float& out_value,
                                          uint32_t& out_canon_bits) noexcept {
  const uint32_t bits = read_u32_le(data, pos);
  if (!is_finite_f32_bits(bits)) {
    return false;
  }
  const float val = bits_to_f32(bits);
  if (!std::isfinite(val)) {
    return false;
  }
  out_value = val;
  out_canon_bits = canonical_f32_bits(val, bits);
  return true;
}

[[nodiscard]] constexpr uint64_t fnv_u8(uint64_t h, uint8_t b) noexcept {
  return (h ^ static_cast<uint64_t>(b)) * kFnv1aPrime;
}

[[nodiscard]] constexpr uint64_t fnv_u32(uint64_t h, uint32_t v) noexcept {
  h = fnv_u8(h, static_cast<uint8_t>(v & 0xffu));
  h = fnv_u8(h, static_cast<uint8_t>((v >> 8) & 0xffu));
  h = fnv_u8(h, static_cast<uint8_t>((v >> 16) & 0xffu));
  return fnv_u8(h, static_cast<uint8_t>((v >> 24) & 0xffu));
}

template <bool Emit, typename Visitor>
[[nodiscard]] Rtp2FrameSummary parse_rtp2(const uint8_t* data, size_t size,
                                          Visitor&& visitor)
    noexcept(!Emit || noexcept(visitor(std::declval<const Rtp2Command&>()))) {
  Rtp2FrameSummary summary{};
  if (data == nullptr) {
    summary.status = Rtp2Status::NullBuffer;
    return summary;
  }
  if (size < kRtp2HeaderBytes) {
    summary.status = Rtp2Status::TruncatedHeader;
    return summary;
  }

  const uint32_t magic = read_u32_le(data, 0);
  if (magic != kRtp2Magic) {
    summary.status = Rtp2Status::InvalidMagic;
    return summary;
  }

  const uint32_t op_count = read_u32_le(data, 4);
  summary.op_count = op_count;
  if (static_cast<size_t>(op_count) > (size - kRtp2HeaderBytes) / 4u) {
    summary.status = Rtp2Status::TruncatedOp;
    return summary;
  }

  uint64_t hash = fnv_u32(kFnv1aOffsetBasis, op_count);
  [[maybe_unused]] std::conditional_t<!Emit, GStateStack, EmptyStack> state_stack;
  [[maybe_unused]] uint32_t active_depth[3] = {0, 0, 0};
  size_t pos = kRtp2HeaderBytes;

  auto fail = [&](Rtp2Status st) noexcept {
    summary.status = st;
    summary.bytes_consumed = pos;
    return summary;
  };

  for (uint32_t i = 0; i < op_count; ++i) {
    if (!has_bytes(pos, size, 4)) return fail(Rtp2Status::TruncatedOp);
    const uint32_t raw_op = read_u32_le(data, pos);
    Rtp2Command cmd{};

    switch (raw_op) {
      case static_cast<uint32_t>(Rtp2Opcode::PushClip): {
        if (!has_bytes(pos, size, 24)) return fail(Rtp2Status::TruncatedOp);
        uint32_t bx = 0, by = 0, bw = 0, bh = 0, br = 0;
        Rtp2Clip c{};
        if (!read_finite_f32(data, pos + 4, c.x, bx) ||
            !read_finite_f32(data, pos + 8, c.y, by) ||
            !read_finite_f32(data, pos + 12, c.width, bw) ||
            !read_finite_f32(data, pos + 16, c.height, bh) ||
            !read_finite_f32(data, pos + 20, c.corner_radius, br)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        if (c.width < 0.0f || c.height < 0.0f || c.corner_radius < 0.0f) {
          return fail(Rtp2Status::NegativeDimension);
        }
        hash = fnv_u8(hash, 1);
        hash = fnv_u32(hash, bx);
        hash = fnv_u32(hash, by);
        hash = fnv_u32(hash, bw);
        hash = fnv_u32(hash, bh);
        hash = fnv_u32(hash, br);
        if constexpr (!Emit) {
          if (!state_stack.push_back(GStateKind::Clip)) return fail(Rtp2Status::OutOfMemory);
          const uint32_t depth = ++active_depth[0];
          if (depth > summary.max_clip_depth) summary.max_clip_depth = depth;
        }
        ++summary.push_clip_count;
        pos += 24;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PushClip;
          cmd.clip = c;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::PopClip): {
        if constexpr (!Emit) {
          if (state_stack.empty()) return fail(Rtp2Status::ClipStackUnderflow);
          if (state_stack.back() != GStateKind::Clip) return fail(Rtp2Status::StackOrderMismatch);
          state_stack.pop_back();
          --active_depth[0];
        }
        hash = fnv_u8(hash, 2);
        pos += 4;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PopClip;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::FillRect): {
        if (!has_bytes(pos, size, 28)) return fail(Rtp2Status::TruncatedOp);
        uint32_t bx = 0, by = 0, bw = 0, bh = 0, br = 0;
        Rtp2FillRect r{};
        if (!read_finite_f32(data, pos + 4, r.x, bx) ||
            !read_finite_f32(data, pos + 8, r.y, by) ||
            !read_finite_f32(data, pos + 12, r.width, bw) ||
            !read_finite_f32(data, pos + 16, r.height, bh) ||
            !read_finite_f32(data, pos + 24, r.corner_radius, br)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        if (r.width < 0.0f || r.height < 0.0f || r.corner_radius < 0.0f) {
          return fail(Rtp2Status::NegativeDimension);
        }
        r.color_rgba = read_u32_le(data, pos + 20);
        hash = fnv_u8(hash, 3);
        hash = fnv_u32(hash, bx);
        hash = fnv_u32(hash, by);
        hash = fnv_u32(hash, bw);
        hash = fnv_u32(hash, bh);
        hash = fnv_u32(hash, r.color_rgba);
        hash = fnv_u32(hash, br);
        ++summary.fill_rect_count;
        pos += 28;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::FillRect;
          cmd.fill = r;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::StrokeRect): {
        if (!has_bytes(pos, size, 32)) return fail(Rtp2Status::TruncatedOp);
        uint32_t bx = 0, by = 0, bw = 0, bh = 0, bsw = 0, br = 0;
        Rtp2StrokeRect s{};
        if (!read_finite_f32(data, pos + 4, s.x, bx) ||
            !read_finite_f32(data, pos + 8, s.y, by) ||
            !read_finite_f32(data, pos + 12, s.width, bw) ||
            !read_finite_f32(data, pos + 16, s.height, bh) ||
            !read_finite_f32(data, pos + 24, s.stroke_width, bsw) ||
            !read_finite_f32(data, pos + 28, s.corner_radius, br)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        if (s.width < 0.0f || s.height < 0.0f || s.stroke_width < 0.0f ||
            s.corner_radius < 0.0f) {
          return fail(Rtp2Status::NegativeDimension);
        }
        s.color_rgba = read_u32_le(data, pos + 20);
        hash = fnv_u8(hash, 4);
        hash = fnv_u32(hash, bx);
        hash = fnv_u32(hash, by);
        hash = fnv_u32(hash, bw);
        hash = fnv_u32(hash, bh);
        hash = fnv_u32(hash, s.color_rgba);
        hash = fnv_u32(hash, bsw);
        hash = fnv_u32(hash, br);
        ++summary.stroke_rect_count;
        pos += 32;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::StrokeRect;
          cmd.stroke = s;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::DrawTextRun): {
        if (!has_bytes(pos, size, 24)) return fail(Rtp2Status::TruncatedOp);
        uint32_t bx = 0, by = 0, bfs = 0;
        Rtp2TextRun t{};
        if (!read_finite_f32(data, pos + 4, t.x, bx) ||
            !read_finite_f32(data, pos + 8, t.y, by) ||
            !read_finite_f32(data, pos + 16, t.font_size, bfs)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        if (t.font_size < 0.0f) return fail(Rtp2Status::NegativeDimension);
        t.color_rgba = read_u32_le(data, pos + 12);
        const uint32_t text_len = read_u32_le(data, pos + 20);
        if (!has_bytes(pos + 24, size, static_cast<size_t>(text_len))) {
          return fail(Rtp2Status::TruncatedOp);
        }
        const uint8_t* text_ptr = data + pos + 24;
        t.text = std::string_view(reinterpret_cast<const char*>(text_ptr), text_len);
        hash = fnv_u8(hash, 5);
        hash = fnv_u32(hash, bx);
        hash = fnv_u32(hash, by);
        hash = fnv_u32(hash, t.color_rgba);
        hash = fnv_u32(hash, bfs);
        hash = fnv_u32(hash, text_len);
        for (uint32_t j = 0; j < text_len; ++j) {
          hash = fnv_u8(hash, text_ptr[j]);
        }
        ++summary.draw_text_count;
        pos += 24u + static_cast<size_t>(text_len);
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::DrawTextRun;
          cmd.text = t;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::PushOpacity): {
        if (!has_bytes(pos, size, 8)) return fail(Rtp2Status::TruncatedOp);
        uint32_t bop = 0;
        Rtp2Opacity op{};
        if (!read_finite_f32(data, pos + 4, op.opacity, bop)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        if (op.opacity < 0.0f || op.opacity > 1.0f) {
          return fail(Rtp2Status::InvalidOpacity);
        }
        if constexpr (!Emit) {
          if (active_depth[1] >= kRtp2MaxOpacityDepth) return fail(Rtp2Status::OpacityStackOverflow);
          if (!state_stack.push_back(GStateKind::Opacity)) return fail(Rtp2Status::OutOfMemory);
          const uint32_t depth = ++active_depth[1];
          if (depth > summary.max_opacity_depth) summary.max_opacity_depth = depth;
        }
        hash = fnv_u8(hash, 6);
        hash = fnv_u32(hash, bop);
        ++summary.push_opacity_count;
        pos += 8;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PushOpacity;
          cmd.opacity = op;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::PopOpacity): {
        if constexpr (!Emit) {
          if (state_stack.empty()) return fail(Rtp2Status::OpacityStackUnderflow);
          if (state_stack.back() != GStateKind::Opacity) return fail(Rtp2Status::StackOrderMismatch);
          state_stack.pop_back();
          --active_depth[1];
        }
        hash = fnv_u8(hash, 7);
        pos += 4;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PopOpacity;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::PushTransform): {
        if (!has_bytes(pos, size, 20)) return fail(Rtp2Status::TruncatedOp);
        uint32_t btx = 0, bty = 0, bsx = 0, bsy = 0;
        Rtp2Transform tr{};
        if (!read_finite_f32(data, pos + 4, tr.translate_x, btx) ||
            !read_finite_f32(data, pos + 8, tr.translate_y, bty) ||
            !read_finite_f32(data, pos + 12, tr.scale_x, bsx) ||
            !read_finite_f32(data, pos + 16, tr.scale_y, bsy)) {
          return fail(Rtp2Status::NonFiniteGeometry);
        }
        hash = fnv_u8(hash, 8);
        hash = fnv_u32(hash, btx);
        hash = fnv_u32(hash, bty);
        hash = fnv_u32(hash, bsx);
        hash = fnv_u32(hash, bsy);
        if constexpr (!Emit) {
          if (!state_stack.push_back(GStateKind::Transform)) return fail(Rtp2Status::OutOfMemory);
          const uint32_t depth = ++active_depth[2];
          if (depth > summary.max_transform_depth) summary.max_transform_depth = depth;
        }
        ++summary.push_transform_count;
        pos += 20;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PushTransform;
          cmd.transform = tr;
          visitor(cmd);
        }
        break;
      }
      case static_cast<uint32_t>(Rtp2Opcode::PopTransform): {
        if constexpr (!Emit) {
          if (state_stack.empty()) return fail(Rtp2Status::TransformStackUnderflow);
          if (state_stack.back() != GStateKind::Transform) return fail(Rtp2Status::StackOrderMismatch);
          state_stack.pop_back();
          --active_depth[2];
        }
        hash = fnv_u8(hash, 9);
        pos += 4;
        if constexpr (Emit) {
          cmd.opcode = Rtp2Opcode::PopTransform;
          visitor(cmd);
        }
        break;
      }
      default: {
        return fail(Rtp2Status::UnknownOpcode);
      }
    }

    ++summary.decoded_ops;
  }

  summary.bytes_consumed = pos;
  if (pos != size) {
    summary.status = Rtp2Status::TrailingBytes;
    return summary;
  }
  if constexpr (!Emit) {
    if (!state_stack.empty()) {
      switch (state_stack.back()) {
        case GStateKind::Clip: summary.status = Rtp2Status::UnclosedClipStack; break;
        case GStateKind::Opacity: summary.status = Rtp2Status::UnclosedOpacityStack; break;
        case GStateKind::Transform: summary.status = Rtp2Status::UnclosedTransformStack; break;
      }
      return summary;
    }
  }

  summary.digest = hash;
  summary.status = Rtp2Status::Ok;
  return summary;
}

}  // namespace detail

// Validates an RTP2 binary RenderTape without invoking any side effects.
[[nodiscard]] inline Rtp2FrameSummary validate_rtp2(const uint8_t* data,
                                                    size_t size) noexcept {
  auto noop = [](const Rtp2Command&) noexcept {};
  return detail::parse_rtp2<false>(data, size, noop);
}

// Fail-closed decode & dispatch: validates the entire tape first, and ONLY if
// completely valid invokes `visitor(const Rtp2Command&)` in tape order.
template <typename Visitor>
[[nodiscard]] inline Rtp2FrameSummary decode_rtp2(const uint8_t* data,
                                                  size_t size,
                                                  Visitor&& visitor)
    noexcept(noexcept(visitor(std::declval<const Rtp2Command&>()))) {
  const Rtp2FrameSummary precheck = validate_rtp2(data, size);
  if (!precheck.ok()) {
    return precheck;
  }
  (void)detail::parse_rtp2<true>(data, size, std::forward<Visitor>(visitor));
  return precheck;
}

}  // namespace kova::ui_host::rtp2
