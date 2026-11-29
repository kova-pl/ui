#pragma once

#include "kovar/ui_host/win32_host.hpp"

#include <atomic>
#include <mutex>
#include <windows.h>

namespace kovar::ui_host::detail {

struct UiaNode {
    NodeId surface = ui::kNoNode;
    std::string key; // Empty for material nodes.
    Role role = Role::None;
    ui::AccessibilityMetadata metadata;
    std::string name, value;
    Rect bounds{}; // Physical pixels relative to the client area.
    size_t parent = 0;
    std::vector<size_t> children;
};

struct UiaTree {
    std::vector<UiaNode> nodes;
    NodeId focus = ui::kNoNode;
};

// UI Automation can call COM providers off-thread. Only the window procedure
// reads the renderer and publishes the immutable tree.
class UiaWindow {
public:
    static constexpr UINT query_message = WM_APP + 0x1a1;
    explicit UiaWindow(HWND hwnd) : hwnd_(hwnd) {}
    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_.load(); }
    [[nodiscard]] std::shared_ptr<const UiaTree> read() const;
    void publish(std::shared_ptr<const UiaTree> tree);
    void disconnect();

private:
    std::atomic<HWND> hwnd_;
    mutable std::mutex mutex_;
    std::shared_ptr<const UiaTree> tree_;
};

bool is_uia_root_request(LPARAM object_id) noexcept;
LRESULT uia_window_provider(const std::shared_ptr<UiaWindow>& window, WPARAM wparam, LPARAM lparam);

} // namespace kovar::ui_host::detail
