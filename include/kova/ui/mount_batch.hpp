#pragma once

#include <stdint.h>

/*
 * MountBatch v1 uses little-endian integers and IEEE-754 binary32 floats.
 * The header is followed by op_count fixed-size records and the string table.
 * Read structures with memcpy when the message address is unaligned.
 * IDs are frame-independent. Zero means no node. 'before' is a sibling ID
 * (zero appends). MoveNode reorders within its given parent. RemoveNode
 * removes a subtree. Coordinates in SetBounds are parent-local.
 */
enum {
    KOVA_MOUNT_MAGIC = 0x31424d4b, /* KMB1 */
    KOVA_MOUNT_VERSION = 1,
    KOVA_MOUNT_CREATE_NODE = 0,
    KOVA_MOUNT_REMOVE_NODE = 1,
    KOVA_MOUNT_MOVE_NODE = 2,
    KOVA_MOUNT_SET_COMPOSITE = 3,
    KOVA_MOUNT_SET_PAINT = 4,
    KOVA_MOUNT_SET_BOUNDS = 5,
    KOVA_MOUNT_SET_TEXT = 6,
    KOVA_MOUNT_SET_REPAINT_LAYER = 7,
    KOVA_MOUNT_SET_NAME = 8,
    KOVA_MOUNT_SET_TEXT_SPANS = 9
};

/* Optional SetComposite metadata in reserved[0]. For hosts handling native
 * scroll input, the CHANGED bits mark explicit scroll writes when
 * HAS_SCROLL_FLAGS is set. The payload always contains both offsets. */
enum {
    KOVA_MOUNT_SCROLL_X_CHANGED = 1 << 0,
    KOVA_MOUNT_SCROLL_Y_CHANGED = 1 << 1,
    KOVA_MOUNT_HAS_SCROLL_FLAGS = 1 << 2
};

typedef struct KovaMountBatchHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t byte_size;
    uint32_t op_count;
} KovaMountBatchHeader;

typedef struct KovaMountString {
    uint32_t end_offset; /* byte_size minus the start of this slice */
    uint32_t length;     /* UTF-8 bytes, without a terminator */
} KovaMountString;

typedef struct KovaUiRect {
    float x, y, w, h;
#ifdef __cplusplus
    bool operator==(const KovaUiRect&) const = default;
#endif
} KovaUiRect;

typedef struct KovaMountPlacement {
    uint32_t parent;
    uint32_t before;
} KovaMountPlacement;

typedef struct KovaMountCreate {
    KovaMountPlacement placement;
    uint32_t structural_slot_id;
    uint8_t primitive;
    uint8_t role;
    uint8_t boundary_flags;
    uint8_t heading_level; /* Zero is absent. */
    KovaMountString name;
    KovaMountString role_description;
} KovaMountCreate;

typedef struct KovaMountComposite {
    /* Local affine matrix: x' = a*x + c*y + tx, y' = b*x + d*y + ty. */
    float a, b, c, d, tx, ty;
    float opacity, scroll_x, scroll_y;
#ifdef __cplusplus
    bool operator==(const KovaMountComposite&) const = default;
#endif
} KovaMountComposite;

typedef struct KovaMountPaint {
    uint32_t bg, color, border_color, shadow, backdrop;
    float radius;
#ifdef __cplusplus
    bool operator==(const KovaMountPaint&) const = default;
#endif
} KovaMountPaint;

typedef struct KovaMountBounds {
    KovaUiRect rect;
    float border_width;
    uint32_t paint_order; /* One-based sibling paint rank when CSS order is active. */
} KovaMountBounds;

typedef struct KovaMountText {
    KovaMountString text;
    uint32_t font_token;
    float font_size;
    uint32_t prepared_index; /* One-based index in the in-process text sidecar, 0 if absent. */
    float origin_x, origin_y;
    uint32_t tabular_nums;
} KovaMountText;

typedef struct KovaMountTextSpanRun {
    uint32_t byte_begin;
    uint32_t byte_end;
    uint32_t color; /* 0 = inherit node paint.color */
    uint32_t bg;    /* 0 = transparent / inherit node paint.bg */
    uint32_t flags; /* bit 0 = preedit, reserved */
#ifdef __cplusplus
    bool operator==(const KovaMountTextSpanRun&) const noexcept = default;
#endif
} KovaMountTextSpanRun;

typedef struct KovaMountTextSpans {
    uint32_t end_offset; /* byte_size minus the start of this span array */
    uint32_t count;      /* number of KovaMountTextSpanRun records */
} KovaMountTextSpans;

typedef struct KovaMountOp {
    uint8_t opcode;
    uint8_t reserved[3];
    uint32_t node_id;
    union {
        KovaMountPlacement move;
        KovaMountCreate create;
        KovaMountComposite composite;
        KovaMountPaint paint;
        KovaMountBounds bounds;
        KovaMountText text;
        KovaMountString name;
        KovaMountTextSpans text_spans;
        uint32_t repaint_layer; /* 0 = disabled, 1 = enabled */
        uint8_t bytes[36];
    } payload;
} KovaMountOp;

#ifdef __cplusplus
#include "kova/ui/prepared_text.hpp"
#include "kova/ui/accessibility_role.hpp"

#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace kova::ui {

using NodeId = uint32_t;
inline constexpr NodeId kNoNode = 0;
using Rect = KovaUiRect;
using Composite = KovaMountComposite;
using TextSpanRun = KovaMountTextSpanRun;

class VirtualAccessibilityScene;

enum class MountOpcode : uint8_t {
    CreateNode = KOVA_MOUNT_CREATE_NODE, RemoveNode = KOVA_MOUNT_REMOVE_NODE,
    MoveNode = KOVA_MOUNT_MOVE_NODE, SetComposite = KOVA_MOUNT_SET_COMPOSITE,
    SetPaint = KOVA_MOUNT_SET_PAINT, SetBounds = KOVA_MOUNT_SET_BOUNDS,
    SetText = KOVA_MOUNT_SET_TEXT, SetRepaintLayer = KOVA_MOUNT_SET_REPAINT_LAYER,
    SetName = KOVA_MOUNT_SET_NAME,
    SetTextSpans = KOVA_MOUNT_SET_TEXT_SPANS,
};

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(KovaMountBatchHeader) == 16);
static_assert(offsetof(KovaMountCreate, name) == 16 && sizeof(KovaMountCreate) == 32);
static_assert(sizeof(KovaMountOp) == 44 && offsetof(KovaMountOp, payload) == 8);
static_assert(sizeof(KovaMountTextSpanRun) == 20 && sizeof(KovaMountTextSpans) == 8);

// A borrowed view of a sealed message. The bytes can be copied as a single
// block for a host on another thread. Use an empty view before the first frame.
class MountBatch {
public:
    MountBatch() = default;
    explicit MountBatch(std::span<const std::byte> bytes,
                        std::span<const PreparedTextHandle> prepared = {},
                        std::shared_ptr<VirtualAccessibilityScene> accessibility = {})
        : bytes_(bytes), prepared_(prepared), accessibility_(std::move(accessibility)) {
        const auto h = header();
        if (h.magic != KOVA_MOUNT_MAGIC || h.version != KOVA_MOUNT_VERSION ||
            h.reserved != 0 || h.byte_size != bytes_.size() ||
            h.op_count > (bytes_.size() - sizeof(h)) / sizeof(KovaMountOp)) {
            throw std::invalid_argument("invalid MountBatch header");
        }
        op_count_ = h.op_count;
    }

    [[nodiscard]] KovaMountBatchHeader header() const {
        KovaMountBatchHeader value{};
        if (bytes_.size() >= sizeof(value)) std::memcpy(&value, bytes_.data(), sizeof(value));
        return value;
    }

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; }
    [[nodiscard]] uint32_t size() const noexcept { return op_count_; }
    [[nodiscard]] std::span<const PreparedTextHandle> prepared_texts() const noexcept { return prepared_; }
    [[nodiscard]] const std::shared_ptr<VirtualAccessibilityScene>& virtual_accessibility() const noexcept {
        return accessibility_;
    }
    [[nodiscard]] PreparedTextHandle prepared_text(const KovaMountText& text) const noexcept {
        return text.prepared_index > 0 && text.prepared_index <= prepared_.size()
            ? prepared_[text.prepared_index - 1] : PreparedTextHandle{};
    }

    [[nodiscard]] KovaMountOp op(uint32_t index) const {
        if (index >= size()) throw std::out_of_range("MountBatch operation index");
        KovaMountOp value{};
        const size_t offset = sizeof(KovaMountBatchHeader) + size_t{index} * sizeof(value);
        std::memcpy(&value, bytes_.data() + offset, sizeof(value));
        return value;
    }

    [[nodiscard]] std::string_view string(KovaMountString slice) const {
        const size_t table = sizeof(KovaMountBatchHeader) + size_t{size()} * sizeof(KovaMountOp);
        if (bytes_.size() < table || slice.end_offset > bytes_.size() - table ||
            slice.length > slice.end_offset) {
            throw std::out_of_range("MountBatch string slice");
        }
        return {reinterpret_cast<const char*>(bytes_.data() + bytes_.size() - slice.end_offset),
                slice.length};
    }

    [[nodiscard]] std::vector<KovaMountTextSpanRun> text_spans(KovaMountTextSpans slice) const {
        if (slice.count == 0) return {};
        const size_t table = sizeof(KovaMountBatchHeader) + size_t{size()} * sizeof(KovaMountOp);
        if (bytes_.size() < table || slice.end_offset > bytes_.size() - table ||
            slice.count > slice.end_offset / sizeof(KovaMountTextSpanRun)) {
            throw std::out_of_range("MountBatch text spans slice");
        }
        std::vector<KovaMountTextSpanRun> out(slice.count);
        std::memcpy(out.data(), bytes_.data() + bytes_.size() - slice.end_offset,
                    size_t{slice.count} * sizeof(KovaMountTextSpanRun));
        return out;
    }

private:
    std::span<const std::byte> bytes_;
    std::span<const PreparedTextHandle> prepared_;
    std::shared_ptr<VirtualAccessibilityScene> accessibility_;
    uint32_t op_count_ = 0;
};

[[nodiscard]] inline AccessibilityMetadata mount_accessibility(const MountBatch& batch,
                                                               const KovaMountCreate& create) {
    const auto level = create.heading_level
        ? std::optional<uint8_t>{create.heading_level} : std::nullopt;
    validate_accessibility(static_cast<Role>(create.role), level);
    return {level, std::string(batch.string(create.role_description))};
}

// Copy a sealed frame across threads while retaining its immutable render data
// and committed virtual accessibility geometry.
class OwnedMountBatch {
public:
    explicit OwnedMountBatch(const MountBatch& batch)
        : bytes_(batch.bytes().begin(), batch.bytes().end()),
          prepared_(batch.prepared_texts().begin(), batch.prepared_texts().end()),
          accessibility_(batch.virtual_accessibility()) {}

    [[nodiscard]] MountBatch view() const {
        return bytes_.empty() ? MountBatch{} : MountBatch{bytes_, prepared_, accessibility_};
    }

private:
    std::vector<std::byte> bytes_;
    std::vector<PreparedTextHandle> prepared_;
    std::shared_ptr<VirtualAccessibilityScene> accessibility_;
};

// Ops bump from the front and strings from the back. Sealing makes the two
// regions adjacent with one copy. Reset rewinds both cursors in O(1).
class FrameArena {
public:
    explicit FrameArena(size_t byte_capacity = 4096,
                        std::pmr::memory_resource* memory = std::pmr::get_default_resource())
        : storage_(memory), prepared_(memory) {
        reserve(byte_capacity < front_ ? front_ : byte_capacity);
        reset();
    }

    // Grow between batches. Growth invalidates borrowed messages.
    void reserve(size_t byte_capacity) {
        if (byte_capacity <= storage_.size()) return;
        if (byte_capacity > std::numeric_limits<uint32_t>::max()) {
            throw std::length_error("MountBatch capacity exceeds ABI");
        }
        if (front_ != sizeof(KovaMountBatchHeader) || back_ != storage_.size()) {
            throw std::logic_error("cannot grow an active FrameArena");
        }
        storage_.resize(byte_capacity);
        back_ = storage_.size();
    }

    [[nodiscard]] size_t capacity() const noexcept { return storage_.size(); }

    void reset() noexcept {
        if (!sealed_size_) prepared_.clear();
        front_ = sizeof(KovaMountBatchHeader);
        back_ = storage_.size();
    }

    [[nodiscard]] KovaMountString copy_string(std::string_view text) {
        if (text.empty()) return {};
        require_space(text.size());
        begin_write();
        back_ -= text.size();
        std::memcpy(storage_.data() + back_, text.data(), text.size());
        return {static_cast<uint32_t>(storage_.size() - back_), static_cast<uint32_t>(text.size())};
    }

    [[nodiscard]] KovaMountTextSpans copy_text_spans(std::span<const KovaMountTextSpanRun> spans) {
        if (spans.empty()) return {};
        const size_t nbytes = spans.size() * sizeof(KovaMountTextSpanRun);
        require_space(nbytes);
        begin_write();
        back_ -= nbytes;
        std::memcpy(storage_.data() + back_, spans.data(), nbytes);
        return {static_cast<uint32_t>(storage_.size() - back_), static_cast<uint32_t>(spans.size())};
    }

    [[nodiscard]] uint32_t add_prepared_text(const PreparedTextHandle& prepared) {
        if (!prepared) return 0;
        begin_write();
        prepared_.push_back(prepared);
        return static_cast<uint32_t>(prepared_.size());
    }

    void push(const KovaMountOp& op) {
        require_space(sizeof(op));
        begin_write();
        std::memcpy(storage_.data() + front_, &op, sizeof(op));
        front_ += sizeof(op);
    }

    // The view remains valid after reset, until the next write or growth.
    [[nodiscard]] MountBatch seal() {
        begin_write();
        const size_t strings = storage_.size() - back_;
        std::memmove(storage_.data() + front_, storage_.data() + back_, strings);
        const KovaMountBatchHeader header{
            KOVA_MOUNT_MAGIC, KOVA_MOUNT_VERSION, 0, static_cast<uint32_t>(front_ + strings),
            static_cast<uint32_t>((front_ - sizeof(KovaMountBatchHeader)) / sizeof(KovaMountOp)),
        };
        std::memcpy(storage_.data(), &header, sizeof(header));
        sealed_size_ = header.byte_size;
        reset();
        return last_batch();
    }

    // The view is rebased if reserve() has relocated the sealed bytes.
    [[nodiscard]] MountBatch last_batch() const {
        if (sealed_size_ == 0 || front_ != sizeof(KovaMountBatchHeader) || back_ != storage_.size()) return {};
        return MountBatch{{storage_.data(), sealed_size_}, prepared_};
    }

private:
    void begin_write() {
        if (sealed_size_) {
            prepared_.clear();
            sealed_size_ = 0;
        }
    }

    void require_space(size_t size) const {
        if (size > back_ - front_) throw std::length_error("FrameArena exhausted");
    }

    std::pmr::vector<std::byte> storage_;
    std::pmr::vector<PreparedTextHandle> prepared_;
    size_t front_ = sizeof(KovaMountBatchHeader);
    size_t back_ = 0;
    uint32_t sealed_size_ = 0;
};

} // namespace kova::ui
#endif
