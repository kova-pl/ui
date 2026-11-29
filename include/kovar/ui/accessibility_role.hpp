#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace kovar::ui {

// Keep the wire tags in declaration order with x/ui/style.kova.
enum class Role : uint8_t {
    None, Group, Heading, Text, Button, Link, Image, List, ListItem, Option,
    TextBox, Dialog, Status, Menu, MenuItem, TabList, Tab, TabPanel, Tree, TreeItem,
    Table, Row, Cell, ColumnHeader, Separator, Paragraph,
};

[[nodiscard]] inline constexpr bool valid_role(Role role) noexcept {
    return role <= Role::Paragraph;
}

[[nodiscard]] inline constexpr std::string_view role_name(Role role) noexcept {
    constexpr std::string_view names[] = {
        "None", "Group", "Heading", "Text", "Button", "Link", "Image", "List",
        "ListItem", "Option", "TextBox", "Dialog", "Status", "Menu", "MenuItem",
        "TabList", "Tab", "TabPanel", "Tree", "TreeItem", "Table", "Row", "Cell",
        "ColumnHeader", "Separator", "Paragraph",
    };
    return names[valid_role(role) ? static_cast<uint8_t>(role) : 0];
}

[[nodiscard]] inline constexpr std::string_view aria_role(Role role) noexcept {
    constexpr std::string_view names[] = {
        "", "group", "heading", "", "button", "link", "img", "list",
        "listitem", "option", "textbox", "dialog", "status", "menu", "menuitem",
        "tablist", "tab", "tabpanel", "tree", "treeitem", "table", "row", "cell",
        "columnheader", "separator", "paragraph",
    };
    return names[valid_role(role) ? static_cast<uint8_t>(role) : 0];
}

struct AccessibilityMetadata {
    std::optional<uint8_t> heading_level;
    std::string role_description;
};

inline void validate_accessibility(Role role, std::optional<uint8_t> heading_level) {
    if (!valid_role(role)) throw std::invalid_argument("invalid accessibility role");
    if (heading_level && (role != Role::Heading || *heading_level < 1 || *heading_level > 6)) {
        throw std::invalid_argument("heading level requires role Heading and a level from 1 to 6");
    }
}

} // namespace kovar::ui
