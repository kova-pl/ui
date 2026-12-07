#pragma once

#include "kova/ui/mount_batch.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kova::ui_host {

// Header-only O(1) paged flat node map indexed directly by NodeId for IDs below
// kFastIdLimit, with a cold sparse map fallback for synthetic extreme IDs.
// Stores std::optional<value_type> per slot so page allocation constructs zero
// Value objects up front, erase() runs ~Value() immediately, and iterators yield
// true value_type& lvalues satisfying C++20 std::forward_iterator / std::ranges.
template <class Value>
class HostPagedNodeMap {
public:
    static constexpr uint32_t kPageShift = 10;
    static constexpr uint32_t kPageSize = 1u << kPageShift; // 1024 slots/page
    static constexpr uint32_t kPageMask = kPageSize - 1u;
    static constexpr uint32_t kFastIdLimit = 1u << 20;      // 1,048,576 direct IDs

    using EntryPair = std::pair<const ui::NodeId, Value>;
    using key_type = ui::NodeId;
    using mapped_type = Value;
    using value_type = EntryPair;

private:
    struct Page {
        std::array<std::optional<EntryPair>, kPageSize> slots{};
        uint32_t live_count = 0;
    };
    using SparseMap = std::unordered_map<ui::NodeId, Value>;

public:
    template <bool IsConst>
    class Iterator {
        using MapPtr = std::conditional_t<IsConst, const HostPagedNodeMap*, HostPagedNodeMap*>;
        using PairType = std::conditional_t<IsConst, const EntryPair, EntryPair>;
        using SparseIter = std::conditional_t<IsConst, typename SparseMap::const_iterator,
                                              typename SparseMap::iterator>;

    public:
        using iterator_category = std::forward_iterator_tag;
        using iterator_concept = std::forward_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = EntryPair;
        using pointer = PairType*;
        using reference = PairType&;

        Iterator() = default;

        template <bool OtherConst>
            requires (IsConst && !OtherConst)
        Iterator(const Iterator<OtherConst>& other) noexcept
            : map_(other.map_), ptr_(other.ptr_), page_idx_(other.page_idx_),
              slot_idx_(other.slot_idx_), in_sparse_(other.in_sparse_), sparse_it_(other.sparse_it_) {}

        [[nodiscard]] reference operator*() const noexcept { return *ptr_; }
        [[nodiscard]] pointer operator->() const noexcept { return ptr_; }

        Iterator& operator++() noexcept {
            if (!map_ || !ptr_) return *this;
            if (!in_sparse_) {
                ++slot_idx_;
                advance_from_pages();
                return *this;
            }
            ++sparse_it_;
            if (sparse_it_ != map_->sparse_.end()) {
                ptr_ = &(*sparse_it_);
            } else {
                *this = Iterator{};
            }
            return *this;
        }

        Iterator operator++(int) noexcept {
            Iterator copy = *this;
            ++(*this);
            return copy;
        }

        friend bool operator==(const Iterator& a, const Iterator& b) noexcept {
            return a.ptr_ == b.ptr_;
        }

    private:
        friend class HostPagedNodeMap;
        template <bool> friend class Iterator;

        static Iterator make_page(MapPtr map, PairType* ptr, uint32_t page_idx, uint32_t slot_idx) noexcept {
            Iterator it;
            it.map_ = map;
            it.ptr_ = ptr;
            it.page_idx_ = page_idx;
            it.slot_idx_ = slot_idx;
            it.in_sparse_ = false;
            return it;
        }

        static Iterator make_sparse(MapPtr map, SparseIter sparse_it) noexcept {
            Iterator it;
            it.map_ = map;
            it.ptr_ = &(*sparse_it);
            it.in_sparse_ = true;
            it.sparse_it_ = sparse_it;
            return it;
        }

        static Iterator make_begin(MapPtr map) noexcept {
            if (!map || map->count_ == 0) return {};
            Iterator it;
            it.map_ = map;
            it.page_idx_ = 0;
            it.slot_idx_ = 0;
            it.in_sparse_ = false;
            it.advance_from_pages();
            return it;
        }

        void advance_from_pages() noexcept {
            const uint32_t num_pages = static_cast<uint32_t>(map_->pages_.size());
            while (page_idx_ < num_pages) {
                auto* page = map_->pages_[page_idx_].get();
                if (page && page->live_count > 0) {
                    while (slot_idx_ < kPageSize) {
                        auto& slot = page->slots[slot_idx_];
                        if (slot.has_value()) {
                            ptr_ = &(*slot);
                            return;
                        }
                        ++slot_idx_;
                    }
                }
                ++page_idx_;
                slot_idx_ = 0;
            }
            if (!map_->sparse_.empty()) {
                in_sparse_ = true;
                sparse_it_ = map_->sparse_.begin();
                ptr_ = &(*sparse_it_);
                return;
            }
            *this = Iterator{};
        }

        MapPtr map_ = nullptr;
        PairType* ptr_ = nullptr;
        uint32_t page_idx_ = 0;
        uint32_t slot_idx_ = 0;
        bool in_sparse_ = false;
        SparseIter sparse_it_{};
    };

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    [[nodiscard]] size_t size() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    void clear() noexcept {
        pages_.clear();
        sparse_.clear();
        count_ = 0;
    }

    [[nodiscard]] iterator begin() noexcept { return iterator::make_begin(this); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator::make_begin(this); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }
    [[nodiscard]] iterator end() noexcept { return {}; }
    [[nodiscard]] const_iterator end() const noexcept { return {}; }
    [[nodiscard]] const_iterator cend() const noexcept { return {}; }

    [[nodiscard]] Value* find_ptr(ui::NodeId id) noexcept {
        if (id == ui::kNoNode) return nullptr;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return nullptr;
            auto& slot = pages_[page_idx]->slots[id & kPageMask];
            return slot.has_value() ? &slot->second : nullptr;
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] const Value* find_ptr(ui::NodeId id) const noexcept {
        if (id == ui::kNoNode) return nullptr;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return nullptr;
            const auto& slot = pages_[page_idx]->slots[id & kPageMask];
            return slot.has_value() ? &slot->second : nullptr;
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] iterator find(ui::NodeId id) noexcept {
        if (id == ui::kNoNode) return end();
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return end();
            const uint32_t slot_idx = id & kPageMask;
            auto& slot = pages_[page_idx]->slots[slot_idx];
            return slot.has_value() ? iterator::make_page(this, &(*slot), page_idx, slot_idx) : end();
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? end() : iterator::make_sparse(this, it);
    }

    [[nodiscard]] const_iterator find(ui::NodeId id) const noexcept {
        if (id == ui::kNoNode) return end();
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return end();
            const uint32_t slot_idx = id & kPageMask;
            const auto& slot = pages_[page_idx]->slots[slot_idx];
            return slot.has_value() ? const_iterator::make_page(this, &(*slot), page_idx, slot_idx) : end();
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? end() : const_iterator::make_sparse(this, it);
    }

    [[nodiscard]] bool contains(ui::NodeId id) const noexcept { return find_ptr(id) != nullptr; }

    [[nodiscard]] Value& at(ui::NodeId id) {
        auto* ptr = find_ptr(id);
        if (!ptr) throw std::out_of_range("HostPagedNodeMap::at: unknown node");
        return *ptr;
    }

    [[nodiscard]] const Value& at(ui::NodeId id) const {
        const auto* ptr = find_ptr(id);
        if (!ptr) throw std::out_of_range("HostPagedNodeMap::at: unknown node");
        return *ptr;
    }

    template <class... Args>
    std::pair<iterator, bool> emplace(ui::NodeId id, Args&&... args) {
        if (id == ui::kNoNode) throw std::invalid_argument("HostPagedNodeMap::emplace: zero NodeId");
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            if (!pages_[page_idx]) pages_[page_idx] = std::make_unique<Page>();
            auto& page = *pages_[page_idx];
            const uint32_t slot_idx = id & kPageMask;
            auto& slot = page.slots[slot_idx];
            if (slot.has_value()) return {iterator::make_page(this, &(*slot), page_idx, slot_idx), false};
            auto& ref = slot.emplace(std::piecewise_construct, std::forward_as_tuple(id),
                                     std::forward_as_tuple(std::forward<Args>(args)...));
            ++page.live_count;
            ++count_;
            return {iterator::make_page(this, &ref, page_idx, slot_idx), true};
        }
        auto [it, inserted] = sparse_.try_emplace(id, std::forward<Args>(args)...);
        if (inserted) ++count_;
        return {iterator::make_sparse(this, it), inserted};
    }

    template <class V>
    std::pair<iterator, bool> insert_or_assign(ui::NodeId id, V&& value) {
        if (id == ui::kNoNode) throw std::invalid_argument("HostPagedNodeMap::insert_or_assign: zero NodeId");
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            if (!pages_[page_idx]) pages_[page_idx] = std::make_unique<Page>();
            auto& page = *pages_[page_idx];
            const uint32_t slot_idx = id & kPageMask;
            auto& slot = page.slots[slot_idx];
            const bool inserted = !slot.has_value();
            if (inserted) {
                slot.emplace(std::piecewise_construct, std::forward_as_tuple(id),
                             std::forward_as_tuple(std::forward<V>(value)));
                ++page.live_count;
                ++count_;
            } else {
                slot->second = std::forward<V>(value);
            }
            return {iterator::make_page(this, &(*slot), page_idx, slot_idx), inserted};
        }
        auto [it, inserted] = sparse_.insert_or_assign(id, std::forward<V>(value));
        if (inserted) ++count_;
        return {iterator::make_sparse(this, it), inserted};
    }

    bool erase(ui::NodeId id) noexcept {
        if (id == ui::kNoNode) return false;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return false;
            auto& page = *pages_[page_idx];
            auto& slot = page.slots[id & kPageMask];
            if (!slot.has_value()) return false;
            slot.reset();
            --page.live_count;
            --count_;
            return true;
        }
        if (sparse_.erase(id)) {
            --count_;
            return true;
        }
        return false;
    }

    bool erase(iterator it) noexcept { return it == end() ? false : erase(it->first); }

private:
    std::vector<std::unique_ptr<Page>> pages_;
    SparseMap sparse_;
    size_t count_ = 0;
};

} // namespace kova::ui_host
