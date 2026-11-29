#include "workbench_layout.hpp"

#include <array>
#include <exception>
#include <list>
#include <memory>
#include <unordered_map>
#include <variant>

namespace kovar::ui {
namespace {
using namespace workbench;

constexpr float tab_height = 28, tab_width = 120, close_width = 24, sash_width = 6;

struct Group {
    NodeId node = kNoNode, bar = kNoNode, body = kNoNode;
    std::list<DockTabId> tabs;
    std::optional<DockTabId> active;
    Viewport content{};
};

struct Split {
    NodeId sash;
    DockPaneId first, second;
    Direction axis;
    float fraction, usable = 0;
};

struct Pane {
    DockPaneId parent;
    std::variant<Group, Split> data;
};

struct TabPlacement {
    NodeId button = kNoNode, panel = kNoNode, remembered = kNoNode;
};

struct Tab {
    DockPaneId group;
    std::string title;
    DockContent content;
    std::list<DockTabId>::iterator position;
    TabPlacement mount;
};

bool valid_fraction(float fraction) {
    return std::isfinite(fraction) && fraction > 0 && fraction < 1;
}
}

struct DockArea::Impl {
    SimWindow& window;
    DockArea& dock;
    DockFocusHooks focus;
    Viewport viewport;
    NodeId root = kNoNode;
    DockPaneId tree = 0;
    uint64_t next_id = 1;
    std::unordered_map<DockPaneId, Pane> panes;
    std::unordered_map<DockTabId, Tab> tabs;
    std::optional<DockTabId> dragged;
    bool mounting_content = false;

    Impl(SimWindow& window, DockArea& dock, Viewport viewport, DockFocusHooks focus)
        : window(window), dock(dock), focus(std::move(focus)), viewport(viewport) {}
    ~Impl() { unmount(window, root); }

    Group* group(DockPaneId id) {
        const auto it = panes.find(id);
        return it == panes.end() ? nullptr : std::get_if<Group>(&it->second.data);
    }

    Split* split(DockPaneId id) {
        const auto it = panes.find(id);
        return it == panes.end() ? nullptr : std::get_if<Split>(&it->second.data);
    }

    DockPaneId make_group(DockPaneId parent);
    void replace_child(DockPaneId parent, DockPaneId old, DockPaneId replacement);
    void prune(DockPaneId group);
    void layout(DockPaneId id, Rect rect);
    void layout() {
        patch(window, root, box(viewport.w, viewport.h));
        layout(tree, {0, 0, viewport.w, viewport.h});
    }
    TabPlacement mount_tab(DockTabId id, Group& group, const Tab& tab, NodeId before = kNoNode);
    void set_active(Tab& tab, bool active);
    bool in_scope(NodeId node, NodeId panel) const;
    bool holds_focus(const Tab& tab, NodeId node) const;
    NodeId current_focus() const { return focus.current ? focus.current() : kNoNode; }
    void remember(Tab& tab, NodeId node);
    void restore(const Tab& tab) const;
    std::optional<DockTabId> first_active(DockPaneId id);
    void recover_focus(std::optional<DockTabId> preferred);
    std::optional<DockTabId> next(const Group& group, const Tab& tab) const;
};

DockPaneId DockArea::Impl::make_group(DockPaneId parent) {
    const auto id = next_id++;
    const auto node = mount(window, root, PrimitiveKind::Overlay, Role::Group, {});
    try {
        const auto bar = mount(window, node, PrimitiveKind::Scroll, Role::TabList, {});
        const auto body = mount(window, node, PrimitiveKind::Scroll, Role::Group, {});
        Group group;
        group.node = node;
        group.bar = bar;
        group.body = body;
        panes.emplace(id, Pane{parent, std::move(group)});
    } catch (...) {
        unmount(window, node);
        throw;
    }
    return id;
}

void DockArea::Impl::replace_child(DockPaneId parent, DockPaneId old, DockPaneId replacement) {
    if (auto* p = split(parent)) {
        (p->first == old ? p->first : p->second) = replacement;
    } else {
        tree = replacement;
    }
    panes.at(replacement).parent = parent;
}

void DockArea::Impl::prune(DockPaneId id) {
    const auto it = panes.find(id);
    if (it == panes.end()) return;
    const auto parent = it->second.parent;
    if (!parent) return;
    const auto* g = std::get_if<Group>(&it->second.data);
    const auto parent_it = panes.find(parent);
    if (!g || parent_it == panes.end()) return;
    const auto branch = std::get<Split>(parent_it->second.data);
    std::array nodes{g->node, branch.sash};
    const auto end = std::remove_if(nodes.begin(), nodes.end(), [&](NodeId node) {
        return !window.layout().contains(node);
    });
    window.detach_nodes({nodes.begin(), end});

    replace_child(parent_it->second.parent, parent, branch.first == id ? branch.second : branch.first);
    for (const auto tab : g->tabs) {
        if (dragged == tab) dragged.reset();
        tabs.erase(tab);
    }
    // Publish the new tree before blur handlers can reenter or destroy the dock.
    panes.erase(it);
    panes.erase(parent_it);
    if (end != nodes.begin()) window.flush_input_events();
}

void DockArea::Impl::layout(DockPaneId id, Rect rect) {
    if (auto* g = group(id)) {
        patch(window, g->node, positioned(rect));
        const auto height = std::min(tab_height, rect.h);
        auto bar_style = box(rect.w, height, Direction::Row);
        bar_style.paint.bg = 0xe2e8f0ff;
        const auto current = window.layout().node(g->bar).style.composite.scroll_x;
        bar_style.composite.scroll_x = static_cast<float>(
            scroll_offset(current, double(g->tabs.size()) * tab_width, rect.w));
        patch(window, g->bar, bar_style);
        g->content = {rect.w, rect.h - height};
        patch(window, g->body, box(g->content.w, g->content.h));
        for (auto tab : g->tabs) {
            auto& mounted = tabs.at(tab).mount;
            auto style = window.layout().node(mounted.panel).style;
            style.width = g->content.w;
            style.height = g->content.h;
            patch(window, mounted.panel, style);
        }
        return;
    }
    auto& s = *split(id);
    const bool horizontal = s.axis == Direction::Row;
    const float total = horizontal ? rect.w : rect.h;
    const float gap = std::min(total, sash_width);
    s.usable = total - gap;
    const float first = s.usable * s.fraction;
    Rect a = rect, b = rect, sash = rect;
    if (horizontal) {
        a.w = first;
        sash.x += first;
        sash.w = gap;
        b.x += first + gap;
        b.w = s.usable - first;
    } else {
        a.h = first;
        sash.y += first;
        sash.h = gap;
        b.y += first + gap;
        b.h = s.usable - first;
    }
    auto style = positioned(sash);
    style.paint.bg = 0x94a3b8ff;
    patch(window, s.sash, style);
    layout(s.first, a);
    layout(s.second, b);
}

TabPlacement DockArea::Impl::mount_tab(DockTabId id, Group& g, const Tab& tab, NodeId before) {
    TabPlacement result;
    result.button = window.create_node(g.bar, {.style = box(tab_width, tab_height, Direction::Row)}, before);
    try {
        auto title_style = box(tab_width - close_width, tab_height);
        title_style.paint.color = 0x172033ff;
        const auto title = mount(window, result.button, PrimitiveKind::Text, Role::Tab,
                                 title_style, tab.title, tab.title);
        window.on(title, EventKind::Click, [this, id](SimWindow&, const SimEvent&) { dock.activate(id); });
        auto close_style = box(close_width, tab_height);
        close_style.paint.color = title_style.paint.color;
        const auto close = mount(window, result.button, PrimitiveKind::Text, Role::Button,
                                 close_style, "×", "Close " + tab.title);
        window.on(close, EventKind::Click, [this, id](SimWindow&, const SimEvent&) { dock.close(id); });
        auto panel_style = box(g.content.w, g.content.h);
        panel_style.composite.opacity = 0;
        result.panel = mount(window, g.body, PrimitiveKind::Overlay, Role::TabPanel,
                             panel_style, {}, tab.title);
        window.set_subtree_inactive(result.panel, true);
        if (tab.content) {
            mounting_content = true;
            tab.content(window, result.panel);
            mounting_content = false;
        }
    } catch (...) {
        mounting_content = false;
        unmount(window, result.button);
        unmount(window, result.panel);
        throw;
    }
    return result;
}

void DockArea::Impl::set_active(Tab& tab, bool active) {
    const auto panel = tab.mount.panel;
    window.set_subtree_inactive(panel, !active);
    auto style = window.layout().node(panel).style;
    style.composite.opacity = active ? 1 : 0;
    patch(window, panel, style);
    auto button = window.layout().node(tab.mount.button).style;
    button.paint.bg = active ? 0xbfdbfeff : 0;
    patch(window, tab.mount.button, button);
}

bool DockArea::Impl::in_scope(NodeId node, NodeId panel) const {
    if (!window.layout().contains(node)) return false;
    for (; node != kNoNode; node = window.layout().node(node).parent) {
        if (node == panel) return true;
    }
    return false;
}

bool DockArea::Impl::holds_focus(const Tab& tab, NodeId node) const {
    return in_scope(node, tab.mount.panel) || in_scope(node, tab.mount.button);
}

void DockArea::Impl::remember(Tab& tab, NodeId node) {
    if (in_scope(node, tab.mount.panel)) tab.mount.remembered = node;
}

void DockArea::Impl::restore(const Tab& tab) const {
    if (!focus.request) return;
    const auto& mounted = tab.mount;
    focus.request(window.is_interactive(mounted.remembered) ? mounted.remembered : mounted.panel);
}

std::optional<DockTabId> DockArea::Impl::first_active(DockPaneId id) {
    if (const auto* g = group(id)) return g->active;
    const auto& branch = *split(id);
    const auto first = first_active(branch.first);
    return first ? first : first_active(branch.second);
}

void DockArea::Impl::recover_focus(std::optional<DockTabId> preferred) {
    if (!focus.request) return;
    if (!preferred) preferred = first_active(tree);
    if (preferred) restore(tabs.at(*preferred));
    else focus.request(kNoNode);
}

std::optional<DockTabId> DockArea::Impl::next(const Group& group, const Tab& tab) const {
    if (const auto following = std::next(tab.position); following != group.tabs.end()) return *following;
    if (tab.position != group.tabs.begin()) return *std::prev(tab.position);
    return {};
}

DockArea::DockArea(SimWindow& window, NodeId parent, Viewport viewport, DockFocusHooks focus)
    : impl_(std::make_shared<Impl>(window, *this, viewport, std::move(focus))) {
    validate_viewport(viewport);
    auto& d = *impl_;
    d.root = mount(window, parent, PrimitiveKind::View, Role::Group, box(viewport.w, viewport.h));
    d.tree = d.make_group(0);
    d.layout();
}

DockArea::~DockArea() = default;

void DockArea::resize(Viewport viewport) {
    if (impl_->mounting_content) return;
    validate_viewport(viewport);
    impl_->viewport = viewport;
    impl_->layout();
}

DockPaneId DockArea::root_group() const noexcept {
    auto& d = *impl_;
    auto id = d.tree;
    while (const auto* s = d.split(id)) id = s->first;
    return id;
}

std::optional<DockSplit> DockArea::split(DockPaneId group, Direction axis, bool before, float fraction) {
    auto& d = *impl_;
    if (d.mounting_content) return {};
    if (!d.group(group) || !valid_fraction(fraction)) return {};
    const auto parent = d.panes.at(group).parent;
    const auto id = d.next_id++;
    const auto fresh = d.make_group(id);
    NodeId sash = kNoNode;
    try {
        sash = mount(d.window, d.root, PrimitiveKind::Overlay, Role::Separator, {});
        d.panes.emplace(id, Pane{parent, Split{sash, before ? fresh : group,
                                             before ? group : fresh, axis, fraction}});
    } catch (...) {
        unmount(d.window, sash);
        unmount(d.window, d.group(fresh)->node);
        d.panes.erase(fresh);
        throw;
    }
    d.replace_child(parent, group, id);
    d.panes.at(group).parent = id;
    d.layout();
    return DockSplit{id, fresh};
}

bool DockArea::resize_sash(DockPaneId sash, float fraction) {
    if (impl_->mounting_content) return false;
    auto* s = impl_->split(sash);
    if (!s || !valid_fraction(fraction)) return false;
    s->fraction = fraction;
    impl_->layout();
    return true;
}

bool DockArea::drag_sash(DockPaneId sash, float delta) {
    const auto* s = impl_->split(sash);
    if (!s || s->usable <= 0 || !std::isfinite(delta)) return false;
    return resize_sash(sash, std::clamp(s->fraction + delta / s->usable, 0.05f, 0.95f));
}

DockTabId DockArea::add_tab(DockPaneId group, std::string title, DockContent content) {
    auto& d = *impl_;
    if (d.mounting_content) return 0;
    auto* g = d.group(group);
    if (!g) return 0;
    const auto id = d.next_id++;
    const auto position = g->tabs.insert(g->tabs.end(), id);
    try {
        auto& tab = d.tabs.emplace(id, Tab{group, std::move(title), std::move(content), position, {}}).first->second;
        tab.mount = d.mount_tab(id, *g, tab);
    } catch (...) {
        d.tabs.erase(id);
        g->tabs.erase(position);
        throw;
    }
    if (!g->active) activate(id, false);
    return id;
}

bool DockArea::activate(DockTabId id, bool restore_focus) {
    auto& d = *impl_;
    if (d.mounting_content) return false;
    const auto it = d.tabs.find(id);
    if (it == d.tabs.end()) return false;
    auto& tab = it->second;
    auto& group = *d.group(tab.group);
    bool hid_focused_panel = false;
    if (group.active != id) {
        if (group.active) {
            auto& old = d.tabs.at(*group.active);
            const auto current = d.current_focus();
            d.remember(old, current);
            hid_focused_panel = d.in_scope(current, old.mount.panel);
            d.set_active(old, false);
        }
        group.active = id;
        d.set_active(tab, true);
    }
    if (restore_focus) d.restore(tab);
    else if (hid_focused_panel && d.focus.request) d.focus.request(kNoNode);
    return true;
}

bool DockArea::close(DockTabId id) {
    auto& d = *impl_;
    if (d.mounting_content) return false;
    const auto it = d.tabs.find(id);
    if (it == d.tabs.end()) return false;
    auto& tab = it->second;
    const auto group_id = tab.group;
    auto& group = *d.group(group_id);
    const bool held_focus = d.holds_focus(tab, d.current_focus());
    if (group.active == id) {
        group.active = d.next(group, tab);
        if (group.active) d.set_active(d.tabs.at(*group.active), true);
    }
    group.tabs.erase(tab.position);
    if (d.dragged == id) d.dragged.reset();
    // Unregister before unmount can dispatch blur, while keeping the content alive.
    const auto closing = d.tabs.extract(it);
    // Input handlers can destroy this dock or throw after a node has been removed.
    const std::weak_ptr<Impl> alive = impl_;
    SimWindow* const window = &d.window;
    std::exception_ptr unmount_error;
    const auto remove_tab_node = [&](NodeId node) {
        try {
            unmount(*window, node);
        } catch (...) {
            if (!unmount_error) unmount_error = std::current_exception();
        }
    };
    const auto finish_if_destroyed = [&] {
        if (!alive.expired()) return false;
        if (unmount_error) std::rethrow_exception(unmount_error);
        return true;
    };
    remove_tab_node(closing.mapped().mount.button);
    if (finish_if_destroyed()) return true;
    remove_tab_node(closing.mapped().mount.panel);
    if (finish_if_destroyed()) return true;
    if (const auto* remaining = d.group(group_id); remaining && remaining->tabs.empty()) {
        try {
            d.prune(group_id);
        } catch (...) {
            if (!unmount_error) unmount_error = std::current_exception();
        }
    }
    if (finish_if_destroyed()) return true;
    d.layout();
    if (unmount_error) std::rethrow_exception(unmount_error);
    if (held_focus) d.recover_focus(active_tab(group_id));
    return true;
}

bool DockArea::close_group(DockPaneId group) {
    auto& d = *impl_;
    if (d.mounting_content) return false;
    auto* g = d.group(group);
    if (!g) return false;
    const bool held_focus = d.in_scope(d.current_focus(), g->node);
    if (d.panes.at(group).parent != 0) {
        const std::weak_ptr<Impl> alive = impl_;
        d.prune(group);
        if (alive.expired()) return true;
    } else {
        for (const auto id : g->tabs) {
            const auto& tab = d.tabs.at(id);
            unmount(d.window, tab.mount.button);
            unmount(d.window, tab.mount.panel);
            if (d.dragged == id) d.dragged.reset();
            d.tabs.erase(id);
        }
        g->tabs.clear();
        g->active.reset();
    }
    d.layout();
    if (held_focus) d.recover_focus({});
    return true;
}

bool DockArea::move(DockTabId id, DockPaneId target, std::optional<DockTabId> before) {
    auto& d = *impl_;
    if (d.mounting_content) return false;
    const auto it = d.tabs.find(id);
    auto* destination = d.group(target);
    if (it == d.tabs.end() || !destination) return false;
    auto& tab = it->second;
    if (before && group_of(*before) != target) return false;
    const auto position = before ? d.tabs.at(*before).position : destination->tabs.end();
    const auto source_id = tab.group;
    if (source_id == target) {
        if (before == id) return true;
        destination->tabs.splice(position, destination->tabs, tab.position);
        std::vector<NodeId> buttons;
        buttons.reserve(destination->tabs.size());
        for (auto t : destination->tabs) buttons.push_back(d.tabs.at(t).mount.button);
        d.window.reorder_children(destination->bar, buttons);
        return true;
    }
    auto& source = *d.group(source_id);
    const auto replacement = d.mount_tab(id, *destination, tab,
                                         before ? d.tabs.at(*before).mount.button : kNoNode);
    const auto old = tab.mount;
    const auto current = d.current_focus();
    const bool restore_focus = d.holds_focus(tab, current) ||
        (destination->active && d.in_scope(current, d.tabs.at(*destination->active).mount.panel));
    if (source.active == id) {
        source.active = d.next(source, tab);
        if (source.active) d.set_active(d.tabs.at(*source.active), true);
    }
    destination->tabs.splice(position, source.tabs, tab.position);
    tab.group = target;
    tab.mount = replacement;
    unmount(d.window, old.button);
    unmount(d.window, old.panel);
    if (source.tabs.empty()) d.prune(source_id);
    d.layout();
    activate(id, restore_focus);
    return true;
}

bool DockArea::begin_drag(DockTabId tab) {
    if (impl_->mounting_content || !impl_->tabs.contains(tab)) return false;
    impl_->dragged = tab;
    return true;
}

void DockArea::cancel_drag() noexcept {
    if (!impl_->mounting_content) impl_->dragged.reset();
}

bool DockArea::drop(DockPaneId group, DockDrop target) {
    auto& d = *impl_;
    if (d.mounting_content || !d.dragged || !d.group(group)) return false;
    const auto id = *d.dragged;
    if (target == DockDrop::Into) {
        const bool moved = move(id, group);
        if (moved) cancel_drag();
        return moved;
    }
    if (group_of(id) == group && d.group(group)->tabs.size() == 1) {
        cancel_drag();
        return true;
    }
    const bool horizontal = target == DockDrop::Left || target == DockDrop::Right;
    const auto split_pane = split(group, horizontal ? Direction::Row : Direction::Column,
                                  target == DockDrop::Left || target == DockDrop::Top);
    try {
        if (move(id, split_pane->group)) {
            cancel_drag();
            return true;
        }
    } catch (...) {
        close_group(split_pane->group);
        throw;
    }
    close_group(split_pane->group);
    return false;
}

std::optional<DockTabId> DockArea::active_tab(DockPaneId id) const {
    const auto* g = impl_->group(id);
    return g ? g->active : std::nullopt;
}

std::optional<DockPaneId> DockArea::group_of(DockTabId id) const {
    const auto it = impl_->tabs.find(id);
    if (it == impl_->tabs.end()) return {};
    return it->second.group;
}

NodeId DockArea::tab_panel(DockTabId id) const {
    const auto it = impl_->tabs.find(id);
    return it == impl_->tabs.end() ? kNoNode : it->second.mount.panel;
}

NodeId DockArea::sash_node(DockPaneId id) const {
    const auto* s = impl_->split(id);
    return s ? s->sash : kNoNode;
}

NodeId DockArea::node() const noexcept { return impl_->root; }
size_t DockArea::pane_count() const noexcept { return impl_->panes.size(); }
size_t DockArea::tab_count() const noexcept { return impl_->tabs.size(); }

} // namespace kovar::ui
