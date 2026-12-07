#pragma once

#include "kova/ui/agent_bridge.hpp"
#include "kova/ui/layout_pipeline.hpp"
#include "kova/ui_host/host_scene_core.hpp"

#include <atomic>
#include <memory>
#include <mutex>

namespace kova::ui_host {

// OR into a Kova font token to enable the OpenType "tnum" feature.
inline constexpr uint32_t kAndroidTabularNums = 0x80000000;
inline constexpr uint32_t kAndroidMountMagic = 0x314d414b; // KAM1

enum class AndroidMountOpcode : uint8_t {
    Create, Remove, Move, Composite, Paint, Bounds, Text, RepaintLayer,
    Scroll, Dialog, GpuSurface, TextSpans,
};

enum class AndroidDialog : uint8_t { Close, Modal, BottomSheet };

struct AndroidScroll {
    ui::NodeId id;
    float x, y;
    bool resync = false;
};

struct AndroidDialogUpdate {
    ui::NodeId id;
    AndroidDialog mode;
    std::string_view title;
};

struct AndroidGpuSurface {
    ui::NodeId id;
    bool attached;
};

using AndroidMountUpdate = std::variant<AndroidScroll, AndroidDialogUpdate, AndroidGpuSurface>;

// The mounter consumes the byte span before returning. On Android, it decodes
// and prepares text on the caller's thread and queues replay on the UI thread.
struct AndroidHostPlatform {
    std::function<void(std::span<const std::byte>)> submit;
    std::function<ui::ShapedText(std::string_view, uint32_t, float, float)> measure;
    std::function<bool()> human_editing;
    std::function<bool()> has_marked_text;
    std::function<ui::AgentDecision(std::string_view, ui::AgentHost::Time, std::stop_token)> confirm;
    std::function<void(const std::function<void()>&)> run_on_ui;
};

class AndroidNativeHost {
public:
    class State {
    public:
        explicit State(AndroidHostPlatform platform);

        [[nodiscard]] ui::ShapedText measure_text(std::string_view text, uint32_t font_token,
                                                  float font_size, float width) const;
        void set_human_editing(bool editing) noexcept;
        [[nodiscard]] bool is_human_editing() const;
        [[nodiscard]] bool has_marked_text() const;
        ui::AgentDecision confirm(std::string_view prompt, ui::AgentHost::Time deadline,
                                  std::stop_token cancel) const;

        AndroidHostPlatform platform;
        std::atomic<bool> human_editing{false};
        mutable std::mutex scene_mutex;
        HostSceneCore scene;
    };

    explicit AndroidNativeHost(AndroidHostPlatform platform);
    AndroidNativeHost(const AndroidNativeHost&) = delete;
    AndroidNativeHost& operator=(const AndroidNativeHost&) = delete;

    // Engine-thread operations. Extensions follow MountBatch operations in the
    // same frame and can refer to nodes created by that batch.
    void apply(ui::MountBatch batch, std::span<const AndroidMountUpdate> updates = {});
    [[nodiscard]] ui::ShapedText measure_text(std::string_view text, uint32_t font_token,
                                              float font_size, float width) const;
    void set_human_editing(bool editing) noexcept;
    [[nodiscard]] bool is_human_editing() const;
    [[nodiscard]] bool has_marked_text() const;
    void flush_deferred_text();
    ui::AgentDecision confirm(std::string_view prompt, ui::AgentHost::Time deadline,
                              std::stop_token cancel) const;
    [[nodiscard]] size_t node_count() const noexcept;
    [[nodiscard]] std::vector<ui::TextSpanRun> text_spans_of(ui::NodeId id) const;
    [[nodiscard]] std::optional<ui::NodeId> hit_test(ui::Viewport viewport, float x, float y) const;
    [[nodiscard]] std::weak_ptr<State> state_handle() const noexcept { return state_; }

private:
    std::shared_ptr<State> state_;
};

// Android uses the same authenticated semantic tree as SimWindow. Mounts
// supply live controllers, while the verified sidecar supplies their policy.
class AndroidAgentBridge {
public:
    AndroidAgentBridge(std::string_view trusted_view_hir, std::string_view sidecar,
                       AndroidNativeHost* host = nullptr, ui::AgentHost options = {});
    AndroidAgentBridge(std::span<const uint8_t> trusted_kview,
                       const view_backend::ViewHostRegistry& registry, bool sandbox_mode,
                       std::string_view sidecar, AndroidNativeHost* host = nullptr,
                       ui::AgentHost options = {});

    ui::AgentHandle mount(ui::AgentMount mount);
    bool unmount(ui::AgentHandle handle);
    [[nodiscard]] std::string snapshot();
    [[nodiscard]] std::string query(std::string_view request, std::stop_token cancel = {});
    [[nodiscard]] std::string act(std::string_view request, std::stop_token cancel = {});

private:
    std::weak_ptr<AndroidNativeHost::State> host_;
    ui::AgentBridge bridge_;
};

} // namespace kova::ui_host
