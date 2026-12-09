#include "ui_vocab.hpp"

#include <iostream>

namespace kova::ui_tool {
namespace {

constexpr std::string_view kVocab = R"VOCAB(# kova-ui vocabulary v1

Views use `@x.ui.view fn name(args) -> UiNode` with one root.
`Props` literals use named fields; handlers return void. Mutate `Rx[T]` via
`Controller[T]`; render its latest snapshot.

## Composition
View(ViewProps {style, role, platform bags, on_click, children}).
Column(ColumnProps {gap, style, role, platform bags, on_click, children}).
Row(RowProps {gap, style, role, platform bags, on_click, children}).
Container(ContainerProps {style, role, platform bags, on_click, children}).
Text(TextProps {text, font, color, style, role, platform bags, on_click}).
Image(ImageProps {src, alt, style, role, platform bags, on_click}).
Scroll(ScrollProps {scroll_x, scroll_y, style, role, platform bags, on_click, children}).
VirtualList(VirtualListProps {items, row_height, overscan, key, render_row, style, role,
platform bags, on_click}).
Input(InputProps {value, placeholder, style, role, platform bags, on_click, on_input}).
Canvas(CanvasProps {style, role, platform bags, on_click}).
ShaderView(wgsl, ShaderProps {style, uniforms, children}); WGSL shade(uv: vec2f) -> vec4f reads
kova.size, kova.time, kova.scale.
GpuView(CanvasProps) from std.ui.gpu_view. Bind a renderer to the mounted surface.
Overlay(OverlayProps {style, role, platform bags, on_click, children}).
When(WhenProps {cond, then_view, else_view}).
Each(EachProps {items, key, render}).

## Controls
Button(ButtonProps {label, disabled, style, role, platform bags, on_click}).
Dialog(DialogProps {open, title, modal, style, platform bags, on_close, children}).
Popover(PopoverProps {open, anchor_id, style, platform bags, on_close, children}).
Menu(MenuProps {items: []MenuItem{id, label, shortcut, disabled, on_select}, selected_index,
style, platform bags, on_select}); MenuKey is Up, Down, Home, End, Activate.
Select(SelectProps {label, open, disabled, options: MenuProps, open_controller, on_open_change}).
RadioList(MenuProps {items, selected_index, on_select}); exclusive options.
Switch(SwitchProps {label, checked, disabled, controller, on_change, style}).
Field(FieldProps {label, input, description, error, disabled, read_only, control, style}).
Tabs(TabsProps {items: []TabItem{id, label, disabled, on_select, children}, active_index,
style, platform bags, on_change}).
Tree(TreeProps {nodes: []TreeNode{id, label, expanded, disabled, on_toggle, children},
selected_id, indent, row_height, style, platform bags, on_select}).
DataTable(DataTableProps {columns: []TableColumn{key, title, width, sortable, style}, rows,
sort, sort_column, sort_ascending, row_height, header_height, style, platform bags, on_sort,
on_row_click}). SortDirection is None, Ascending, Descending; SortState has column and direction.

## Agent surface
AgentPolicy is Allow, Confirm, Secret, Hidden, Redact, Deny. Policy attenuates down the tree:
Hidden wins; Deny blocks actions; Secret masks values. Sensitive fields and PasswordInput or
OtpInput require Secret or Hidden. Explicit `agent: AgentPolicy.Allow` is E_UI_SENSITIVE_EXPOSED
and cannot be waived by `@allow` or `kova.baseline.json`. AgentNodeDescriptor actions:
set_value(value), clear(), press(), open(optional key), restore(key). `expect(value)` is a
side-effect-free bridge assertion. Action names, argument codecs, and controller methods must agree.
A closed domain has a static enum or items reader. Labels come from visible label/title
text, a named Field, or an accessibility name; repeated static labels in one section need a
verb or object qualifier.

## Reactive state
Rx[T].const(value), Rx[T].from_signal(handle, initial), Rx[T].selected(selector, key, initial),
Rx[T].live_composite(handle, initial), Rx[T].live_paint(handle, initial), Rx[T].bind_slot(id,
initial), Rx[T].peek_once(). UiKey is Signed(i64), Unsigned(u64), or Text(String).
Controller[T].create(initial, validate, on_value_change), value(), apply_change(next,
ChangeMeta), unmount(), destroy(). Validate functions are @pure @no_alloc @no_suspend.
ChangeMeta is {reason, source, committed}. ChangeSource is Mouse, Touch, Pen, Keyboard,
Shortcut, Virtual, Human, Programmatic, Agent{turn_id}. ChangeReason includes TriggerPress,
TriggerHover, TriggerFocus, ItemPress, Press, ClosePress, ClearPress, RemovePress,
ListNavigation, InputChange, OutsidePress, EscapeKey, FocusOut, WindowBlur, ParentClose,
SubmenuSwitch, Swipe, Back, Shortcut, CommandPalette, FindInPage, ItemRemoved, Reset, Restore,
ActionResolved, Timeout, Unmount, Imperative.

## Time and behavior
UiClock: now_ms(), schedule(delay_ms, callback), cancel(handle).
SystemFrameClock.create(start_ms), on_frame(timestamp_ms); SeekableClock.create(start_ms),
advance(delta_ms), settle(max_budget_ms), is_quiescent(), film(duration_ms, step_ms, sample).
ApprovalLease.start()/with_max_age(max_age_ms); is_expired(). Tests use virtual time; approval
binds generation, action, arguments, policy.

## Style
Style fields: width, height, min_width, min_height, max_width, max_height, flex, gap,
direction, align, justify, overflow, padding, margin, radius, border_width, opacity, bg,
border_color, shadow, sized_by_parent, repaint_boundary.
Display: Stack, Flex, Grid. FlexDir: Row, Column, RowReverse, ColumnReverse.
FlexWrap: NoWrap, Wrap, WrapReverse. Align: Stretch, Start, Center, End, Baseline, Auto.
Flex: flex_grow, flex_shrink, flex_basis, align_self, align_content, row_gap, column_gap, order.
Grid: grid_template_columns/rows, grid_column/row; use_safe_area, use_keyboard_inset.
FontVariantNumeric: Normal, TabularNums.
Justify: Start, Center, End, SpaceBetween, SpaceAround, SpaceEvenly.
Overflow: Visible, Hidden, Scroll. Edges.all(n), symmetric(vertical, horizontal), zero().
ColorToken: Transparent, FgPrimary, FgSecondary, Surface, SurfaceCard, BorderSubtle, Accent.
FontToken: Body, Caption, TitleMd, TitleLg, Mono, TabularNums.
ShadowToken: None, Sm, Md, Lg.
Role: None, Group, Heading, Text, Button, Link, Image, List, ListItem, Option, TextBox,
Dialog, Status, Menu, MenuItem, TabList, Tab, TabPanel, Tree, TreeItem, Table, Row, Cell.
Platform bags: DesktopProps{window_drag, focusable}; MacOsProps{backdrop, vibrancy};
WinProps{backdrop, mica_alt}; LinuxProps{gtk_css_class}; WebProps{href, rel, aria_label, test_id}.

## Lints
W1220 nesting depth; W1221 inline complex compute; W1222 non-void handler;
W1223 missing list key; W1224 suspending view; W1225 unnamed agent control;
W1226 ambiguous agent label; W1227 invalid AgentSpec; W1228 touch target below 44×44pt.
Enable W1229 via `lint --no-tells` for hardcoded chrome and missing control semantics.
E_UI_SENSITIVE_EXPOSED is non-waivable.
)VOCAB";

} // namespace

std::string_view vocab_text() { return kVocab; }

int run_vocab(const Arguments& args) {
    constexpr auto usage = "usage: kova-ui vocab [--format=json]\n";
    bool json = false;
    for (const auto& arg : args) {
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--format=json" || arg == "--json") {
            json = true;
            continue;
        }
        std::cerr << "kova-ui: unexpected vocab argument '" << arg << "'\n" << usage;
        return 2;
    }
    if (json) {
        std::cout << "{\"schema\":\"kova.ui.vocab.v1\",\"vocab\":";
        const auto escaped = [&] {
            std::string text;
            for (const char ch : std::string(kVocab)) {
                switch (ch) {
                    case '"': text += "\\\""; break;
                    case '\\': text += "\\\\"; break;
                    case '\n': text += "\\n"; break;
                    case '\r': text += "\\r"; break;
                    case '\t': text += "\\t"; break;
                    default: text += ch; break;
                }
            }
            return text;
        }();
        std::cout << '"' << escaped << "\"}\n";
        return 0;
    }
    std::cout << kVocab;
    return 0;
}

} // namespace kova::ui_tool
