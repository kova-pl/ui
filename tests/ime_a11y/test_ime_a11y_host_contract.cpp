#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/win32_host.hpp"
#ifdef __APPLE__
#include "kova/ui_host/apple_common.hpp"
#endif
#include <cstdio>
#include <memory>

using namespace kova::ui;
namespace host = kova::ui_host;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (false)

struct Projection {
    Role role;
    std::string_view ax;
    int uia;
    std::string_view atspi, aria;
};

constexpr Projection roles[] = {
    {Role::None, "", 50033, "unknown", ""},
    {Role::Group, "AXGroup", 50026, "grouping", "group"},
    {Role::Heading, "AXHeading", 50020, "heading", "heading"},
    {Role::Text, "AXStaticText", 50020, "label", ""},
    {Role::Button, "AXButton", 50000, "push button", "button"},
    {Role::Link, "AXLink", 50005, "link", "link"},
    {Role::Image, "AXImage", 50006, "image", "img"},
    {Role::List, "AXList", 50008, "list", "list"},
    {Role::ListItem, "AXRow", 50007, "list item", "listitem"},
    {Role::Option, "AXRow", 50007, "option", "option"},
    {Role::TextBox, "AXTextField", 50004, "text", "textbox"},
    {Role::Dialog, "AXGroup", 50032, "dialog", "dialog"},
    {Role::Status, "AXStaticText", 50017, "status bar", "status"},
    {Role::Menu, "AXMenu", 50009, "menu", "menu"},
    {Role::MenuItem, "AXMenuItem", 50011, "menu item", "menuitem"},
    {Role::TabList, "AXTabGroup", 50018, "page tab list", "tablist"},
    {Role::Tab, "AXRadioButton", 50019, "page tab", "tab"},
    {Role::TabPanel, "AXGroup", 50033, "panel", "tabpanel"},
    {Role::Tree, "AXOutline", 50023, "tree", "tree"},
    {Role::TreeItem, "AXRow", 50024, "tree item", "treeitem"},
    {Role::Table, "AXTable", 50036, "table", "table"},
    {Role::Row, "AXRow", 50029, "table row", "row"},
    {Role::Cell, "AXCell", 50029, "table cell", "cell"},
    {Role::ColumnHeader, "AXColumn", 50035, "column header", "columnheader"},
    {Role::Separator, "AXSplitter", 50038, "separator", "separator"},
    {Role::Paragraph, "AXStaticText", 50020, "paragraph", "paragraph"},
};
static_assert(std::size(roles) == 26 && sizeof(KovaVirtualAxItemC::flags) == 2);
static_assert(offsetof(KovaVirtualAxItemC, flags) == 6 && sizeof(Utf16Range) == 8);
static_assert(KOVA_APP_INFRA_ABI_VERSION == 1 && KOVA_MOUNT_VERSION == 1);

int main() {
    for (size_t i = 0; i < std::size(roles); ++i) {
        const auto& r = roles[i];
        CHECK(static_cast<size_t>(r.role) == i && aria_role(r.role) == r.aria);
        CHECK(host::win32_uia_role(r.role).control_type_id == r.uia);
        CHECK(host::atspi_role_name(r.role) == r.atspi);
#ifdef __APPLE__
        CHECK(host::apple_common::accessibility_role(r.role) == r.ax);
#endif
    }

    std::unique_ptr<KovaScene, decltype(&kova_scene_destroy)> scene(kova_scene_create(0), kova_scene_destroy);
    FrameArena arena;
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_CREATE_NODE;
    op.node_id = 1;
    op.payload.create = {};
    arena.push(op);
    auto bytes = arena.seal().bytes();
    KovaSceneApplyStatsC stats{};
    CHECK(kova_scene_apply_mount_batch(scene.get(), reinterpret_cast<const uint8_t*>(bytes.data()),
                                       bytes.size(), &stats) == KOVA_SCENE_OK);
    constexpr uint16_t clickable = 1, focused = 2, selected = 4, disabled = 8;
    KovaVirtualAxItemC item{}, read{};
    item.virtual_id = 2;
    item.role = static_cast<uint8_t>(Role::Button);
    item.stable_key_utf8 = "b";
    item.stable_key_len = 1;
    for (auto flag : {clickable, focused, selected, disabled}) {
        item.flags = flag;
        CHECK(kova_scene_set_virtual_ax_subtree(scene.get(), 1, &item, 1));
        CHECK(kova_scene_get_virtual_ax_item(scene.get(), 1, 2, &read));
        CHECK(read.flags == flag && read.role == item.role);
        constexpr uint64_t target = (uint64_t{1} << 32) | 2;
        CHECK(kova_scene_dispatch_virtual_ax_action(scene.get(), target, "press", 5) == (flag != disabled));
    }

    TextInputClient client;
    std::optional<Utf16Range> mark = Utf16Range{0, 2};
    client.marked_range = [&] { return mark; };
    client.set_marked_text = [&](auto, auto text, Utf16Range range) {
        if (text.empty() && range == Utf16Range{}) mark.reset();
    };
    CHECK(client.composing() && client.cancel_composition() && !client.cancel_composition());
    client.selection = [] { return TextSelection{0, 2}; };
    client.bounds_for_range = [](Utf16Range range) -> std::optional<Rect> {
        if (range != Utf16Range{2, 2}) return std::nullopt;
        return Rect{20, 30, 1, 16};
    };
    CHECK(client.caret_bounds().has_value());

    std::unique_ptr<kova_text_layout_engine_t, decltype(&kova_text_layout_engine_destroy)> engine(
        kova_text_layout_engine_create(), kova_text_layout_engine_destroy);
    CHECK(engine);
    constexpr std::string_view text = "日本";
    for (float scroll : {-500.f, 500.f}) {
        kova_text_ime_geometry_c_t g{};
        CHECK(kova_text_layout_compute_ime_geometry(engine.get(), text.data(), text.size(), 16, 2, "ja",
            200, 2, 0, 2, scroll, scroll, {0, 0, 200, 100}, {5, 10, 100, 60}, &g));
        CHECK(g.ime_candidate_anchor.x == (scroll > 0 ? 5 : 103));
        CHECK(g.ime_candidate_anchor.y == (scroll > 0 ? 10 : 68));
    }
}
