#pragma once
#include "kova/pal/kova_scene_pal.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <variant>
namespace kova::ui_host {
inline constexpr uint32_t kAndroidTabularNums = 0x80000000;
inline constexpr uint32_t kAndroidMountMagic = 0x314d414b; // KAM1
enum class AndroidMountOpcode : uint8_t {
    Create, Remove, Move, Composite, Paint, Bounds, Text, RepaintLayer,
    Scroll, Dialog, GpuSurface, TextSpans,
};
enum class AndroidDialog : uint8_t { Close, Modal, BottomSheet };
struct AndroidScroll { ui::NodeId id; float x, y; bool resync = false; };
struct AndroidDialogUpdate { ui::NodeId id; AndroidDialog mode; std::string_view title; };
struct AndroidGpuSurface { ui::NodeId id; bool attached; };
using AndroidMountUpdate = std::variant<AndroidScroll, AndroidDialogUpdate, AndroidGpuSurface>;
struct AndroidHostPlatform {
    std::function<void(std::span<const std::byte>)> submit;
    std::function<ui::ShapedText(std::string_view, uint32_t, float, float)> measure;
    std::function<bool()> human_editing;
    std::function<bool()> has_marked_text;
    std::function<ui::AgentDecision(std::string_view, ui::AgentDeadline, std::stop_token)> confirm;
    std::function<void(const std::function<void()>&)> run_on_ui;
};
class AndroidNativeHost {
public:
    class State {
    public:
        explicit State(AndroidHostPlatform platform);
        ~State();
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        [[nodiscard]] ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width) const;
        void set_human_editing(bool editing) noexcept;
        [[nodiscard]] bool is_human_editing() const;
        [[nodiscard]] bool has_marked_text() const;
        ui::AgentDecision confirm(std::string_view prompt, ui::AgentDeadline deadline, std::stop_token cancel) const;
        AndroidHostPlatform platform;
        std::atomic<bool> human_editing{false};
        mutable std::mutex scene_mutex;
        KovaScene* scene = nullptr;
    };
    explicit AndroidNativeHost(AndroidHostPlatform platform);
    AndroidNativeHost(const AndroidNativeHost&) = delete;
    AndroidNativeHost& operator=(const AndroidNativeHost&) = delete;
    void apply(ui::MountBatch batch, std::span<const AndroidMountUpdate> updates = {});
    [[nodiscard]] ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width) const;
    void set_human_editing(bool editing) noexcept;
    [[nodiscard]] bool is_human_editing() const;
    [[nodiscard]] bool has_marked_text() const;
    void flush_deferred_text();
    ui::AgentDecision confirm(std::string_view prompt, ui::AgentDeadline deadline, std::stop_token cancel) const;
    [[nodiscard]] size_t node_count() const noexcept;
    [[nodiscard]] std::vector<ui::TextSpanRun> text_spans_of(ui::NodeId id) const;
    [[nodiscard]] std::optional<ui::NodeId> hit_test(ui::Viewport viewport, float x, float y) const;
    [[nodiscard]] std::string accessibility_tree_json() const;
    [[nodiscard]] std::string agent_snapshot() const;
    [[nodiscard]] std::string agent_query(std::string_view request) const;
    [[nodiscard]] std::string agent_act(std::string_view request);
    [[nodiscard]] std::weak_ptr<State> state_handle() const noexcept { return state_; }
private:
    std::shared_ptr<State> state_;
};
} // namespace kova::ui_host
