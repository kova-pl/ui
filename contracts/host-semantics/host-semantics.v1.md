# Kova UI host semantics v1

Status: normative contract for Kova UI v0.5.0.

Contract identifier: `kova.ui.host-semantics.v1`.

The key words MUST, MUST NOT, REQUIRED, SHOULD, SHOULD NOT and MAY are to be
interpreted as described in RFC 2119 and RFC 8174.

## 1. Scope

A Kova UI host adapter MUST preserve the following semantic model across
macOS/AppKit, Windows/Win32, Linux/GTK 4, iOS/UIKit and Android/Views:

1. focus ownership, focus scopes and keyboard traversal;
2. accessibility tree shape, roles, states and actions;
3. text positions based on extended grapheme clusters, selections, BiDi/RTL
   caret mapping, and IME composition, commit and cancellation;
4. scoped file grants produced by Open/Save dialogs, drag-and-drop and the
   clipboard;
5. window identity, lifetime transitions and teardown.

Core owns semantic identity and policy. An adapter owns native translation. An
adapter MUST NOT invent a second focus order, accessibility action, text
position unit, grant authority or window lifetime model.

All persistent data exchange described here is JSON. Objects MUST NOT contain
duplicate member names. Durations are integer milliseconds. Pixel-like values
are logical, host-independent units; an adapter converts them to physical
pixels.

## 2. Shared model

### 2.1 Semantic identity

- A `window_id`, `node_id`, `scope_id`, `grant_id`, `composition_id` and
  `window_instance_id` are opaque, non-empty strings.
- A live semantic node ID is unique within a mounted semantic tree. A node ID
  MUST NOT be reused for a different retained node while its previous
  incarnation is still observable.
- A window ID MUST NOT be reused after that window is destroyed. A host may
  reuse its native handle internally, but the semantic ID and generation must
  remain distinct.
- A destroyed window retains its ID only in history. Any operation against a
  destroyed window fails rather than selecting a replacement.

### 2.2 Host roles

| Host ID | Family | Native presentation | Native input | Native accessibility |
| --- | --- | --- | --- | --- |
| `macos` | desktop | AppKit / Core Animation | `NSTextInputClient` | `NSAccessibility` |
| `windows` | desktop | Win32 / DirectComposition | TSF or IMM32 | UI Automation |
| `linux` | desktop | GTK 4 / GSK | `GtkIMContext` | GTK accessible / AT-SPI |
| `ios` | mobile | UIKit / Core Animation | `UITextInput` | `UIAccessibility` |
| `android` | mobile | Android Views | `InputConnection` | `AccessibilityNodeInfo` |

The `linux` ID denotes the GTK 4 desktop adapter and matches the corresponding
`kova.ui.evidence.v1` host identifier.

Every host MUST provide a complete adapter descriptor. Missing role, state,
action, text, grant-source or lifecycle-event mappings are conformance failures.

## 3. Focus

### 3.1 Channels

There are two independent focus channels:

- `human` focus is owned by the user and the native window;
- `agent` focus is virtual and is used only for agent navigation, disclosure and
  action dispatch.

An agent operation MUST NOT move human focus, change the human selection, or
cancel an active human IME composition. A confirmation panel, notification,
ghost overlay or background-driving window MUST NOT steal human key focus.

The human focus state MAY remain remembered while a window is inactive. It is
reported as active only when the window/app is focused. Deactivation MUST NOT
erase the remembered target; destruction MUST erase it.

### 3.2 Scopes and traversal

Focus scopes form a tree. Each scope has an optional parent, an optional restore
target, and a `trap` flag. A modal dialog is a focus scope with `trap: true`.
Opening a modal scope remembers the prior target. Closing it restores that
target if it is still focusable; otherwise the host MUST choose the nearest
focusable ancestor or report no focus.

The semantic tab order is preorder over the live tree, filtered as follows:

- hidden, inert, unreachable or disabled nodes are skipped;
- a roving group contributes exactly one tab stop, normally its selected/active
  member;
- a dialog contributes only its own modal subtree while open;
- Tab and Shift+Tab move to the next/previous tab stop and wrap inside the
  current window;
- Left/Right or Up/Down move within a roving group according to its declared
  orientation;
- Home/End select the first/last member of a roving group;
- Escape dismisses the innermost dismissible modal scope;
- Enter or Space dispatches the focused node's `press` action once.

Native traversal MUST be normalized to that sequence. Platform-specific spatial
navigation MAY exist in addition, but it MUST NOT change the semantic Tab
sequence used for conformance.

### 3.3 Focus result

A focus operation succeeds only for a live, focusable, non-disabled,
non-hidden node in a reachable scope. Failure does not change focus. Rejected
targets report `not_focusable` or `not_in_tree`.

## 4. Accessibility

### 4.1 Tree

The accessibility tree is projected from the same retained semantic nodes used
for layout and input. It has exactly one root. Each exposed node has:

- a unique `id`;
- a canonical `role`;
- a localized user-facing `name` where the role is interactive;
- logical `bounds`;
- optional `description` and textual `value`;
- optional semantic states;
- an ordered list of supported semantic actions;
- ordered child nodes.

Hidden nodes and their subtrees MUST be absent. Disabled nodes MAY be present
with `disabled: true`; their effective action list MUST be empty. Selected,
checked, expanded, busy, required, readonly, invalid, modal, pressed and live
states are reported only when meaningful. Default false/off values are omitted
from canonical serialization.

The preorder of exposed nodes is stable between mutations that do not change
semantics. Parent/child links MUST be acyclic and consistent. Anonymous
interactive nodes MUST NOT be exposed.

### 4.2 Canonical roles

The v1 role vocabulary is:

`None`, `Group`, `Heading`, `Text`, `Button`, `Link`, `Image`, `List`,
`ListItem`, `Option`, `TextBox`, `Dialog`, `Status`, `Menu`, `MenuItem`,
`TabList`, `Tab`, `TabPanel`, `Tree`, `TreeItem`, `Table`, `Row`, `Cell`,
`ColumnHeader`, `Separator`.

The adapter descriptor MUST map every role to a native role, control type,
accessibility trait/property, or an explicit platform composition that produces
the corresponding semantics.

### 4.3 States and actions

The canonical states are:

`disabled`, `focused`, `selected`, `checked`, `expanded`, `busy`, `required`,
`readonly`, `invalid`, `modal`, `pressed`, `live`.

`checked` is boolean or `"mixed"`. `live` is `off`, `polite` or `assertive`.
Other states are boolean.

The canonical actions are:

`focus`, `press`, `set_value`, `dismiss`, `expand`, `collapse`, `show_menu`,
`scroll_into_view`.

Role constraints:

| Role | Permitted semantic actions |
| --- | --- |
| `Button`, `Link`, `MenuItem` | `focus`, `press`, `show_menu`, `scroll_into_view` |
| `Tab`, `Option`, `ListItem` | `focus`, `press`, `scroll_into_view` |
| `TextBox` | `focus`, `set_value`, `scroll_into_view` |
| `Dialog` | `focus`, `dismiss` |
| `TreeItem` | `focus`, `press`, `expand`, `collapse`, `scroll_into_view` |
| `Menu` | `focus`, `show_menu`, `scroll_into_view` |
| other roles | `focus`, `scroll_into_view` where focusable |

An adapter MUST route an accessibility action to the same core action dispatcher
used by pointer and keyboard input. It MUST NOT synthesize a second state
transition or duplicate a committed change. Unsupported, disabled, readonly,
stale or hidden targets are rejected without mutation.

### 4.4 Notifications

Changes to focus, value, selection, expansion, checked state or tree structure
MUST produce the host's native accessibility notification/invalidation. The
notification MUST describe the changed semantic node, not an unrelated native
container. Replacing a focused native control MUST preserve or restore semantic
focus and MUST NOT announce the confirmation/agent overlay as part of the page.

## 5. Text position model

### 5.1 Grapheme-cluster coordinates

Core text offsets count extended grapheme clusters in logical order, starting at
zero. A position is always a cluster boundary. A selection is:

The reference boundary model is UAX #29 Extended Grapheme Clusters pinned to
Unicode 16.0.0.

```json
{"anchor": 3, "focus": 5}
```

`anchor` is where the selection began; `focus` is the active end. A collapsed
selection has `anchor == focus`. A normalized range is
`[min(anchor, focus), max(anchor, focus))`.

Adapters MUST NOT expose UTF-8 byte, UTF-16 code-unit or scalar indices as core
positions. They convert at the boundary:

| Host | Native unit |
| --- | --- |
| `macos`, `windows`, `ios`, `android` | UTF-16 code units |
| `linux` | Unicode scalar values (GTK editable character positions) |
| reference/debug projection | UTF-8 bytes, Unicode scalars and UTF-16 units |

Conversion MUST preserve cluster boundaries and round-trip exactly. A cluster
containing a surrogate pair, combining marks, an emoji modifier, a ZWJ sequence
or a regional-indicator pair counts once.

### 5.2 BiDi and RTL

Logical text remains in storage order. A shaped line exposes contiguous runs:

```json
{"start": 1, "end": 3, "level": 1, "direction": "rtl"}
```

`start`/`end` are grapheme offsets and the runs partition the line. Even levels
are LTR; odd levels are RTL. The visual order is the permutation produced by
applying the Unicode Bidirectional Algorithm's L2 reordering to those levels.

A caret stop binds a logical boundary to a visual position:

```json
{"visual_index": 3, "logical_offset": 1, "x": 30, "affinity": "upstream"}
```

`affinity` is `upstream` or `downstream`. One logical boundary MAY have multiple
visual stops at a directional boundary; a visual position MAY be shared by
multiple logical stops. A client selecting a caret by logical position MUST
also supply affinity when more than one stop exists. Arrow-key movement follows
visual stops, not numeric logical increments.

A selection maps to one or more line-local rectangles. The rectangles MUST be
produced from caret stops and MUST NOT split a grapheme cluster.

### 5.3 IME

An editable control has one composition state:

```json
{
  "preedit": "にほん",
  "selection": {"anchor": 3, "focus": 3}
}
```

The composition selection is relative to `preedit` in grapheme clusters. The
lifecycle is:

1. `start` captures the current text selection and creates an empty or initial
   preedit. Text is unchanged.
2. `update` replaces the preedit and composition selection. Text is unchanged.
3. `commit` replaces the captured selection with committed text, removes the
   preedit, collapses the selection after the inserted text and emits exactly
   one committed change.
4. `cancel` removes the preedit, restores the captured selection and leaves text
   unchanged.

Exactly one of `commit` or `cancel` terminates a composition. A duplicate start,
update/commit/cancel without a composition, or an invalid cluster boundary is
rejected without changing text or selection.

Host API mapping:

- macOS: `NSTextInputClient` marked text, selected range and replacement range;
- Windows: TSF composition or the selected IMM32 fallback;
- GTK: `GtkIMContext` preedit/commit signals and `GtkEditable` replacement;
- iOS: `UITextInput` marked text and `insertText:replacementRange:`;
- Android: `InputConnection.setComposingText`, `commitText` and
  `finishComposingText`.

While a human control is composing, a host MUST defer or reject direct text
replacement of that control. Changes to other controls, agent focus, selection
queries and window updates MUST NOT cancel the composition. A focus change alone
does not release a composition; commit or cancel remains explicit.

## 6. Scoped file grants

### 6.1 Authority vocabulary

File grants use the core `kova.authority` capability atom:

```text
Capability = (domain, action, scoped-resource)
```

Kova authority has four domains: `fs`, `net`, `proc` and `env`. File dialogs,
drag-and-drop and clipboard file transfer issue only `fs` capabilities at the
`native_ui` boundary. A file grant can never authorize another domain.

The `fs` actions are exactly `read` and `write`. They are atomic:

- `read` covers opening a file or enumerating an authorized directory subtree;
- `write` covers create, truncate, overwrite, delete and rename at an
  authorized path;
- `write` does not imply `read`.

Resources are canonical absolute POSIX paths. A directory grant uses the
terminal `/**` subtree selector from the authority contract. A file grant names
one exact path.

```json
{
  "domain": "fs",
  "boundary": "native_ui",
  "state": "active",
  "source": "drag-drop",
  "path": "/home/ada/project/**",
  "actions": ["read", "write"],
  "lifetime": "window"
}
```

### 6.2 Sources and least privilege

| Source | Scope | Rights |
| --- | --- | --- |
| Open dialog, file | selected file | `read` |
| Open dialog, folder | selected folder `/**` subtree | `read` |
| Save dialog, existing target | selected file | `write` |
| Save dialog, new target | selected file | `write` |
| Drag-and-drop, copy | dragged file/folder | `read` |
| Drag-and-drop, move | dragged file/folder | `read`, `write` |
| Clipboard, file URL | referenced file/folder | `read` |

Clipboard text, HTML, images and arbitrary bytes produce content, not a file
grant. A file grant MUST originate from an explicit user gesture. A caller MUST
NOT synthesize a grant by supplying a path.

### 6.3 Scope and lifetime

A grant scope is a canonical absolute file or terminal `/**` directory pattern.
Directory scope covers the directory and descendants at path-component
boundaries. `..` is normalized before matching. Symbolic links are resolved
before authorization. A path that resolves outside the selected scope is denied
as `scope_not_granted`.

Lifetimes are:

- `operation`: ends when the drop/paste/open-save operation completes;
- `window`: ends when the issuing window is destroyed;
- `session`: ends at explicit revocation, session teardown, or an optional
  expiry.

No implicit file grant survives session teardown. A persisted bookmark, security
scope, document-portal handle, SAF URI permission or equivalent is only a way
to reacquire a grant; it is not itself authority until the host revalidates it.

### 6.4 Delegation and denial

Delegation can only narrow. A child grant MUST have a subset of the parent's
rights and a scope equal to or contained by the parent's scope. Rights or scope
widening is rejected with `delegation_escalation`; it MUST NOT be silently
clamped into a grant with different meaning.

Authorization returns `allow` or a stable denial. Denials map to the core
authority vocabulary:

| UI grant result | Core authority meaning |
| --- | --- |
| `scope_not_granted` | resource is outside the selected path pattern |
| `action_not_granted` | resource is covered but `fs.read`/`fs.write` is absent |
| `host_grant_missing` | no applicable `fs` grant, wrong domain, or no file URL |
| `delegation_escalation` | the child widens actions or scope |
| `expired` | the UI grant lifetime ended |
| `revoked` | the host or window revoked the grant |
| `unknown_grant` | no such live UI grant exists |
| `grant_id_reused` | a grant identifier is already live |

The last three are UI broker lifecycle results; they are returned before a
generic authority evaluation and never widen authority.

Revocation is immediate and transitive. Destroying a window revokes its
`window` grants. Ending an operation expires its `operation` grants. Closing a
dialog without selecting a file issues no grant.

### 6.5 Native mappings

| Host | Open/Save | Drag-and-drop | Clipboard |
| --- | --- | --- | --- |
| macOS | `NSOpenPanel` / `NSSavePanel`, security-scoped URL | `NSDraggingInfo`, pasteboard file URLs | `NSPasteboard` `.fileURL` |
| Windows | `IFileOpenDialog` / `IFileSaveDialog`, broker handle | `IDropTarget`, `CF_HDROP` | `CF_HDROP` / `IStorageItem` |
| GTK | `org.freedesktop.portal.FileChooser` document portal | `GdkDrop`, `GdkFileList` | `text/uri-list` |
| iOS | `UIDocumentPickerViewController`, security-scoped URL | `UIDropSession`, `NSItemProvider` | `UIPasteboard` URLs |
| Android | Storage Access Framework `ACTION_OPEN_DOCUMENT` / `ACTION_CREATE_DOCUMENT` | `DragEvent` / `ClipData` | `ClipboardManager` content URIs |

The adapter maps the native selection to a canonical path or opaque broker
handle. The core remains the enforcement point on platforms without an
OS-enforced per-file sandbox.

## 7. Window lifetime

### 7.1 State model

The shared observable states are:

`created`, `shown`, `active`, `inactive`, `minimized`, `background`,
`suspended`, `close_pending`, `closing`, `destroyed`.

An implementation may retain additional private states, but conformance output
uses only this vocabulary.

The core lifecycle events are:

`created`, `shown`, `activated`, `deactivated`, `resized`, `moved`,
`close_requested`, `close_cancelled`, `closing`, `destroyed`.

Desktop hosts additionally expose `minimized` and `restored`. Mobile hosts
additionally expose `backgrounded`, `suspended`, `foregrounded`, `resumed` and
`state_restored`.

### 7.2 Rules

- `created` allocates a fresh semantic window ID and restoration identity.
- `shown` makes a created window visible.
- At most one window is active/key in the semantic model at a time.
- Activating one window deactivates the previous active window.
- `close_requested` enters `close_pending`; it does not destroy the window.
- `close_cancelled` restores the previous visible state and preserves focus and
  grants.
- `closing` is entered only after a close request is accepted.
- `destroyed` clears active/key ownership, remembered focus, transient native
  resources and all `window`/`operation` grants owned by that window.
- Mobile background/suspend transitions preserve the window and remembered
  focus. They MUST NOT be reported as destruction.
- An operating system may destroy a backgrounded mobile scene without an
  application close request. Such forced destruction still emits exactly one
  `destroyed` event and allows state restoration on the next launch.
- A second `destroyed` event is an error. No other event is valid after
  destruction. A destroyed ID cannot be recreated.
- Closing one window does not destroy another window. The application remains
  alive while at least one live window exists.
- Dialogs, popovers and transient grants are children of their issuing window
  and are torn down with it.

### 7.3 Host sources

Adapters translate native notifications into the semantic event stream. They
must suppress native duplicate callbacks, preserve ordering, and retain enough
state to distinguish close request, cancellation and destruction.

## 8. Conformance

The reference verifier MUST validate:

1. every JSON document and all canonical schemas;
2. the exact five-host adapter set and complete mapping tables;
3. focus order, roving groups, modal traps, restoration and agent/human channel
   isolation;
4. accessibility tree projection, role/state/action validity, dispatch parity,
   modal dismissal and rejection behavior;
5. grapheme offsets, UTF-8/UTF-16/scalar conversion, BiDi visual order and caret
   affinity, and CJK IME commit/cancel/selection replacement;
6. least-privilege Open/Save/DnD/clipboard grants, lifetime expiry, delegation
   attenuation, symlink escape, revocation, `fs.read`/`fs.write` vocabulary and
   cross-domain isolation;
7. window lifecycle ordering, cancellation, multi-window teardown, mobile
   background/suspend, forced destruction, idempotence and ID non-reuse;
8. semantic parity for every shared case across all applicable hosts.

Native screen-reader, hardware IME, system file-picker and app-lifecycle
qualification remain separate integration gates.

## 9. Versioning

`kova.ui.host-semantics.v1` is frozen at the `1.x` document version. Additive
roles, states, actions or events require a minor version and corresponding host
mapping updates. Removing or reinterpreting a field, changing a text unit, or
weakening authority requires a new major contract identifier.
