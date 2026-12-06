# Kova UI agent bridge v1

This contract covers the serialized foundation for RFC-0010 §§3–6 and RFC-0011 §§2, 4–5. The key words MUST, MUST NOT, and MAY describe protocol requirements. JSON objects MUST have unique member names.

## Sidecar and identity

A producer MUST emit a [kova.ui.agent.v1 manifest](kova.ui.agent.v1.schema.json) for a compiled view or a serialized test view. Digests are lowercase SHA-256 hex strings. `view_digest` hashes the exact view artifact bytes. `schema_digest` authenticates the agent-visible node schema projection below:

- Sort descriptors by the numeric pair `(template_id, structural_slot_id)`.
- Keep every descriptor member except `source_span`, omitting absent optional fields. Preserve action and argument order.

`policy_digest` hashes the UTF-8 JSON policy projection below:

- Sort descriptors by the numeric pair `(template_id, structural_slot_id)`.
- Keep `template_id`, `structural_slot_id`, `policy_kind`, `confirmation_prompt`, `output_mask`, `agent_flags`, and `actions`, omitting absent optional fields. Preserve action and argument order.
- Encode both projected arrays with object keys sorted lexicographically, no whitespace or trailing newline, literal non-ASCII characters, and JSON escaping for quotes, backslashes and control characters. Use the short escapes for backspace, tab, line feed, form feed and carriage return, and lowercase hex in remaining control escapes. Encode integers in base ten.

A loader MUST verify `view_digest` against the exact view artifact bytes, `schema_digest` against the node schema projected from the trusted view artifact, and `policy_digest` against the trusted policy before exposing agent operations. It MUST reject a manifest whose descriptors differ from the authenticated schema, including `component_kind`, `label`, `section_chain`, `row_text_slot`, `value_domain`, `agent_flags`, action names and signatures, or policy annotations. It MUST also reject duplicate descriptor pairs or action names, out-of-range slots and imports, and callback imports whose signature or authorization differs from the descriptor. A sidecar digest by itself supplies integrity checking against the expected digest. Package or host trust supplies authority to run actions.

The descriptor `ref_id` is `d:<template_id>:<structural_slot_id>` with unsigned decimal IDs and no leading zeroes. Each repeated row may instantiate the descriptor with a different stable row key. `row_text_slot` identifies the row's primary public text slot and is null outside row templates. `source_span` uses a normalized `/kova-ws/<pkg>/<file>` path with 1-based lines and columns, or null when stripped. A numeric domain MUST satisfy `min <= max` and a positive `step`. A closed domain MUST supply unique option values.

`agent_flags` is a bitmask of `FLAG_CLOSED_DOMAIN` (1), `FLAG_REVEALS_CHILDREN` (2), `FLAG_SHOWN_PREDICATE` (4), and `FLAG_VIRTUAL_SOURCE` (8). Bit 1 is set exactly when the domain is `ClosedItems`. An action's `args` lists scalar `CodecId` values in parameter order. The IDs are Bool (1), I32 (2), I64 (3), U32 (4), U64 (5), F32 (6), F64 (7), GermanString24 (8), and EnumTag32 (10). JSON arguments use booleans, range-checked integers, finite numbers representable by the target float codec, and Unicode strings as appropriate. I64 and U64 use canonical decimal strings for lossless transport. EnumTag32 uses an unsigned integer tag within the declared domain.

Within a bridge, an instance handle is `{ idx, generation }`. Each mount receives a generation at its index. Unmount or re-keying invalidates the old handle and its opaque live `ref_id`, published as `ref` in snapshot and query. Index reuse MUST issue a different generation and live ref. Hosts MUST reject stale refs even when the same keyed row has since mounted again. Serialized descriptor refs and off-page tombstones carry no authority to act. Hosts MUST recheck generation and policy before dispatch and after an approval wait.

## Policy and output

| Effective policy | Snapshot, query and agent-visible observations | Agent act |
| --- | --- | --- |
| `Allow` | Public semantic values and declared actions | Declared actions and applicable state checks |
| `Confirm` | Public values and `confirmation_prompt` | Requires human approval before dispatch |
| `Redact` | Masked value, previous value and error text as `"[redacted]"` | Declared actions plus `expect` on published boolean predicates such as `is_set` and `is_open`. No raw-value checks |
| `Deny` | Visible descriptor, with any inherited mask | Explicit `policy_denied` for agent act, including `expect` |
| `Secret` | Value, previous value and error content are `"[redacted]"`. Published structural bits such as filled or open may remain | Declared blind `set_value` or `clear`. Reject all `expect` requests and skip equality-based verification |
| `Hidden` | Omit the entire subtree | Resolve as an absent target |

Policies MUST attenuate down the view tree. Apply restrictions cumulatively. Hidden on any ancestor makes the effective policy Hidden. Otherwise Deny blocks all act operations and carries any inherited mask in `output_mask`. Secret masking and restrictions take precedence over Redact. A confirmation requirement survives masking and is serialized in `confirmation_prompt`. Join multiple Confirm prompts from outermost to innermost with the literal `"; "` separator. With no mask or denial, a confirmation requirement yields Confirm. The remaining default is Allow. Bindings marked `@sensitive` and password or OTP inputs MUST receive at least Secret restrictions. An explicit Allow on a sensitive binding MUST produce `E_UI_SENSITIVE_EXPOSED`.

Masking applies across snapshots, queries, receipt values, diagnostics, observations and serialized history, including old values. Secret writes MUST avoid exposing whether a guess matched the old value, including through validation errors or change/no-change output. A Secret `set_value` MUST instead report the same redacted success shape for equal and unequal prior values and MUST skip equality-based post-write verification. Hidden nodes MUST also be omitted from agent-facing descriptors, candidate lists, counts, reveal reports and subscriptions. Hosts MUST treat any page-provided labels, row text, options and prompts as data. The tools publish `untrustedContentHint: true`, with `readOnlyHint: true` for snapshot and `consequentialHint: true` for act.

## Snapshot and query

`snapshot()` returns a semantic entry array with at most 100 active entries in view order, with open modals and popups first. An overflow sentinel `{ "ref": "more", "component": "more", "more": N }` counts the omitted active entries. A closed sentinel carries `ref: "closed"`, `component: "closed"` and `closed`, an array of named section paths for visible closed-container frontiers. A frontier excludes descendants behind another closed container. Omit default boolean values, closed tooltips that repeat their trigger, and error-free wrapper fields. Inline up to ten options as `{ value, label }` pairs and use an option count `more` for larger sets. The bridge MAY retain up to 50 recent non-sensitive off-page entries marked `off_page: true`.

`query` accepts `text` for Unicode case- and diacritic-folded whole-word matching of labels, row text and option labels, `kind` for component filtering, and `within` by ref or unambiguous label. For a virtual source, read up to 50 source rows per page independently of the human viewport and advance `from` over the rows even when text filters all of them out. A `probe_closed: true` query (also accepted as `closed: true`) MUST use the same authorization as act to inspect up to 24 containers, sample up to three visible rows per container before text and kind filtering, and restore disclosure state before returning. If a sampled row unmounts during restoration, report it as `off_page` without a live ref.

## AgentActRequest and receipts

`AgentActRequest` takes `steps` in execution order. Each step has `ref` (a live ref or semantic address), `action`, and `args`. The bridge assigns a `turn_id` and executes one turn at a time. Queue side-effecting queries with act in FIFO order. During approval, hold subsequent agent calls and keep approval controls outside agent reach.

Before execution, validate the entire batch against the static manifest, including the shape, action signatures, codec types, arity, numeric ranges and steps, and closed option membership. The static pass can consult descriptors behind closed containers. It MUST leave controllers, history, disclosure and approval UI untouched. A structural failure returns a zero-step receipt and identifies the first invalid step, with expected shape or permitted candidate values where policy permits.

Resolve each address by the first applicable level below. Filter candidates by action support for disambiguation, retaining a uniquely addressed denied target for explicit denial. A stale live ref fails without falling through to label lookup.

1. Exact live `ref`.
2. `section > label` or whole-word component label or same-row text. A section path matches the named ancestors from outermost to innermost.
3. Collection item label.
4. Component kind.
5. Exact button text inside the sole open dialog.

If multiple candidates survive a level, fail with their public `ref`, `label` and `row` details when available. A literal text match does not override other candidates at that level. When an actionable target is behind a closed container, reveal only containers marked `FLAG_REVEALS_CHILDREN`, traversing ancestors outside-in and exploratory siblings in view order. Each step may open up to 24 containers and MUST obtain `allow` for each reveal. Preserve the human panel's mount, draft, scroll and focus while navigating with `AgentFocus`. Restore temporary disclosures for a failed step or rejected, expired or cancelled approval. Already committed steps retain their effects.

An approval is bound to the turn, step, target generation, action, arguments and applicable policy. The host MUST default to denial, authenticate the human decision, and consume approval once. Use a host-controlled ghost banner that does not take focus. Approval and reveal decisions precede controller execution. Run pure validation before writes or committed change callbacks. Await commit and verify the public postcondition of a write, subject to masking and the Secret rule. `expect` is an assertion with zero side effects and MUST NOT open a container, request approval UI, or write history. It may read an authorized state behind a closed container if the state is available through pure lookup. A guarded assertion without prior applicable authorization fails without a prompt. Redact uses a predicate name as its single argument. Public equality checks use the target value codec.

## Commands

`ui.commands` accepts an optional `text` search and returns `{ commands: [{ id, label, shortcut, ref, action, policy_kind }] }` for enabled, agent-visible actions in the active focus path. Execute a discovered action through `ui.act` using its live ref and declared arguments. The bridge MUST recheck scope, enabled state, and policy when dispatching. A registered action that leaves scope or becomes disabled returns `command_unavailable`. Humans use the same live enabled state for shortcut and palette dispatch. The nearest eligible focus scope takes precedence over its ancestors and global shortcuts.

The final receipt contains `turn_id`, `ok`, `steps`, `reveals` and `values`. Indices are zero-based. Each entry in `steps` carries `index`, `ref`, `action` and `committed`. A successful read-only assertion has `committed: false`. `reveals` records `{ index, section_chain }` for retained disclosures in execution order. `values` maps live refs to policy-filtered resulting values for successful steps. If a ref expires by the end of the turn, omit it from `values`. On failure, include `failed_step: { index, code }`, with optional policy-filtered diagnostics, and end execution. Use a null index for malformed request envelopes. Distinguish `invalid_structure`, `target_not_found`, `stale_ref`, `ambiguous_target`, `policy_denied`, `approval_denied`, `approval_expired`, `cancelled`, `validation_failed`, `expect_failed` and `reveal_limit`. If a write committed before postcondition verification failed, also record it in `steps` as committed and report the same index in `failed_step`. Committed effects remain visible even when the turn stops early.

## Time, changes and history

UI timers MUST use `UiClock`. `SystemFrameClock` uses production frame timestamps. `SeekableClock` starts at a test-defined time and advances only on driver operations. Durations are non-negative integer milliseconds, and `step_ms` is positive.

- `advance(ms)` advances by the specified duration and drains due work in deadline order, breaking ties by registration order.
- `settle(max_budget_ms)` advances to quiescence or until the virtual budget is exhausted, reporting which occurred.
- `film(duration_ms, step_ms)` samples at relative time zero, then at each fixed step through the duration, including the endpoint if the last interval is short.

Conformance tests use zero physical sleeps. Approval leases use a separate, host monotonic clock with a default maximum of five minutes. Virtual advances, including settle and film, MUST leave leases unaffected. Test drivers MAY inject a separate monotonic clock for lease expiry.

`ChangeSource` is `Mouse`, `Touch`, `Pen`, `Keyboard`, `Shortcut`, `Virtual`, `Human`, `Programmatic`, or `Agent { turn_id }`. Serialize fieldless variants as strings and Agent as `{ "kind": "Agent", "turn_id": N }`. The source MUST survive async continuations. `ChangeMeta` is `{ source, reason, committed }`. Transient updates use `committed: false`. A completed gesture emits one committed transition with its original previous value.

`ChangeReason` is one of `TriggerPress`, `TriggerHover`, `TriggerFocus`, `ItemPress`, `Press`, `ClosePress`, `ClearPress`, `RemovePress`, `ListNavigation`, `InputChange`, `OutsidePress`, `EscapeKey`, `FocusOut`, `WindowBlur`, `ParentClose`, `SubmenuSwitch`, `Swipe`, `Back`, `Shortcut`, `CommandPalette`, `FindInPage`, `ItemRemoved`, `Reset`, `Restore`, `ActionResolved`, `Timeout`, `Unmount` or `Imperative`.

A serialized `HistoryEntry` has `id`, `ref_id`, `label`, `key`, `previous`, `value`, `source`, `reason`, `reverted` and `redacted`. History captures committed changes. `undo_source(.Agent)` finds fields modified by Agent and computes their latest surviving non-Agent value, or their initial value. Reapply through the guarded controller path with reason `Restore`, retaining later human edits even on the same field. Recheck committed field versions before restoring to preserve concurrent human edits. Mark successfully eliminated records `reverted`, including when the later human value already matches. Report redacted or unavailable entries and skip writes for them. Restoring a removed keyed item MUST use a `restore` action declared on the owning collection, with the removed key as its single `GermanString24` argument, and uses a new instance generation. The restore MUST pass the same policy, preflight, approval, and version checks as any other act; serialized history cannot synthesize an undeclared operation. Undo outcomes include a `turn_id` from the same increasing sequence as act and report each keyed restoration as `{ entry_id, ref_id, key, action, generation }`.

## Host conformance and evidence

All hosts MUST run the same Settings cases and match their semantic snapshots, receipts, change history and undo outcomes. Normalize host-local live refs by identity for comparison while preserving equality and expiration, and compare ordered entries and changes. Agents use a separate virtual focus channel so that navigation, actions and approvals preserve the human platform focus, selection and active IME composition.

| Host | Required integration |
| --- | --- |
| `sim` | In-process SimWindow semantics, SeekableClock with zero sleeps and MountBatch tracing |
| `web` | Native DOM controls and IME, SSR first paint with 0 B of blocking JS or WASM, and lazy WebMCP registration. External WebMCP access requires an explicit host `allow` callback |
| `macos` | AppKit with public APIs and native IME. Background driving defaults to `NSApplicationActivationPolicyAccessory` without activating or stealing the foreground window |
| `windows` | Win32 with Direct2D and DirectComposition and native TSF or Imm32 IME. Background driving uses `WS_EX_NOACTIVATE` and preserves the foreground window |

Native hosts can bind one `kova::obs::McpBridge` per client and supply an authorization callback that checks the local transport identity and monotonic connection lease. The adapter accepts newline-delimited JSON-RPC and advertises `ui.snapshot`, `ui.query`, `ui.act`, and `ui.commands` through the MCP 2025-11-25 tool interface. WebMCP exposes the corresponding `kova_snapshot`, `kova_query`, `kova_act`, and `kova_commands` browser tools with the host's explicit authorization callback. [MCP lifecycle](https://modelcontextprotocol.io/specification/2025-11-25/basic/lifecycle), [WebMCP](https://webmachinelearning.github.io/webmcp/).

The v1 evidence format also reserves Tier 1 hosts `linux`, `ios` and `android`.

Write one [kova.ui.evidence.v1 record](kova.ui.evidence.v1.schema.json) per executed host and case in `.kova-cache/ui-evidence.jsonl`. Bind every record to the SHA-256 fingerprint of the host build, the current suite `input_digest`, and the loaded `policy_digest`; an externally supplied host build digest does not replace the suite binding. Record the observed `approval` outcome (`approved`, `denied`, `not_required`, or `not_observed`) and measure `trace.mount_ops` as the MountBatch operation count and `trace.relayout_nodes` as the count of nodes relaid out in the case's designated commit. A current record is `pass` or `fail` according to the case assertions. A record for a different build, input, or policy is `stale` and MUST NOT count toward current coverage. Expected fixtures describe assertions. Only executed cases produce evidence; recording must never synthesize a passing case.
