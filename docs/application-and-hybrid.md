# Scope-bound hybrid components

The experimental API separates application and presentation lifetimes.
[Application scopes](../x/app/scope.kova) depend only on the standard library.
[Hybrid components](../x/ui/hybrid.kova) use application scopes, existing
reactive owners, ordinary UI nodes and RenderTape.

## Application scopes

The composition root creates one `AppScopes` with positive limits for live
scopes (including the root) and unfinished jobs. Both limits are global to
that instance. Choose realistic capacities at startup. Backing allocation
uses the standard library's infallible constructor. The limits bound item
counts, not payload bytes. A full table returns `ScopeError.Full` without
changing the current publication ticket.

| Child | Allowed parents |
| --- | --- |
| Connection | Application |
| Session | Application, Connection |
| Component | Application, Session, Component |
| Request | Application, Connection, Session |
| Operation | Application, Connection, Session, Component, Request |
| Transaction | Request, Operation |

Bundle injectable dependencies in `Scoped[Services]` at construction. Pass
domain code only the services it uses. Business IDs and transaction receipts
belong to the domain. A scope ID identifies a live registry entry.

**Keep one writer.** Serialize transitions on the owner loop. Copies of the
registry share storage. Send owned DTOs and tickets across task boundaries.
Never retain a graph or registry in a worker after teardown.

1. Open the smallest appropriate scope. Admit work before initiating it.
   Use `admit` for independent work and `admit_latest` for a single stream
   such as an autocomplete query. Give separate streams separate scopes.
2. When a result arrives, call `claim(destination, ticket)`. Publish once,
   synchronously, on success. Never suspend between claim and publication.
   A late reply still needs cleanup. Do not retry a committed command.
3. Call `finish(ticket)` once external access has ended, including after a
   failed spawn, error or cancellation. A worker may produce a result long
   before it finishes using its buffers. Retain the ticket through that gap.
4. `close` blocks admission and publication throughout the subtree.
   Linked supervisors receive runtime cancellation once. Detach event
   sources and signal any work managed outside the registry.
   Wait for children and external cleanup, then `retire` from leaves to root.
   `snapshot` reports direct children, linked groups, local work and phase.
   Ancestor checks take time proportional to nesting depth.
5. Drop all callbacks and handles before the owner calls `destroy` exactly
   once. Never use copies afterwards.

See [the executable scope tests](../tests/pure_kova/test_app_scopes.kova)
for typed services, a suspended task, request and connection lifecycles,
reordered results and capacity reuse. No SSH or HTTP service is required.

## Building a component

[The meter example](../tests/pure_kova/test_hybrid.kova) combines an editable
threshold with a drawn bar. A component author supplies typed callbacks.

```kova
let component = HybridComponent[Meter] {
    measure: size_hint,
    surface: layer,
    paint: paint_meter,
    island: Some(editor),
    alternative: Some(editor),
}
```

- Attach a `HybridMount` inside `ReactiveGraph.with_write` and keep the
  graph and application alive until teardown. Parent scope and reactive
  parent are explicit and ambient respectively. Keep their nesting aligned.
- Ask `preferred` for the constrained size. Pass the final positive logical
  bounds from parent layout into `place`. Keep measure and node factories
  synchronous and side-effect free. Provide stable props for each placement.
- Insert `placement.node` into the normal tree. A leaf produces a Canvas.
  An island produces an Overlay with the Canvas followed by the native
  subtree. CanvasProps forwards the standard event and accessibility hooks.
- Advertise native overlay support only if the host can maintain clipping,
  input order, transforms and z-order at the current placement. Otherwise
  the host gets a complete alternative subtree or an explicit error.
  Re-evaluate placement on capability or geometry changes.
- On either drawing path, `record()` produces an owned RenderTape for the
  host to replay and destroy. Retire old placements before replacement.
  Alternative subtrees never record hidden paint. Host capabilities select
  the path, they do not initialize a GPU device or install a native view.
- Supply revisions to `changes` to separate paint, layout and semantics
  updates. A placement change invalidates all three. The host owns scheduling.
- Call `refresh` and `claim` for asynchronous updates. Send final receipts
  to `AppScopes.finish`. On close, revoke IME, capture and event routing.
  Key, pointer, wheel, click, input, menu, drop and accessibility reads at
  layer roots are guarded.
  Descendant routing and other callback kinds still require host checks.
  Once quiet, use `detach` to release the reactive owner and retire the
  component scope. Never retire its scope directly.

## Moving results and draining work

Use [OwnedReply](../x/app/handoff.kova) for byte results. Construct an
independent buffer with `from_text`, or call `OwnedReply.copy_from(bytes.as_slice(), budget)` while the source
Arena is still live. Pass an ancestor as the destination of `transfer`.
The call consumes its input on success and failure. Destroy the successful
reply once. The per-transfer limit covers that payload only. The producer
still owes a final receipt. See [the Arena test](../tests/pure_kova/test_handoff.kova).

Use [Supervisor](../x/app/supervisor.kova) for batches attached to a
TaskMgr. Give each independently drained group its own scope. Implement
`SupervisorJob` with `@io fn run(move self) -> void` on a `Send` record.
Call `supervisor.spawn(bytes, external, move job)`. Admission consumes the
job even on failure, so cleanup cannot depend on `run` being called.
Keep borrowed synchronization handles valid through join. Perform all
scope transitions on the owner loop. See the [headless example](../examples/desktop_sdk/headless_app_sdk_consumer.kova).
Reserve slots
and estimated bytes before spawning. A failed spawn releases both. Inspect
job state by handle and read group totals through `usage()`. Publish through
`claim` before joining. A join closes the owner and waits for the batch.
For external work, the provider must call `external_final` after its last
access. The budget is released when both events have occurred. Do not
manually finish a supervised job. Drive a local manager before joining. On disconnect call
`app.close(connection)` once. The registry scans linked groups and sends
cancellation through their TaskScopes, including nested sessions. A normal
join unlinks its own handle first, so it can drain without self-canceling.
The group count is bounded by `max_scopes`. Destroy every supervisor before
destroying its registry or manager. An empty group still pins its owner
until join or destruction.

## Writing a component

[The executable duration chart](../examples/hybrid_chart/main.kova) is a
standalone consumer of the public packages. It uses no FFI or GPU handles.

1. Choose a typed value and explicit event callbacks. Return an intrinsic
   `Extent` from `measure`. Use final layout bounds for painting and
   `VirtualAccessNode.bounds_in_surface`.
2. Build a [RectComponent](../x/ui/hybrid_shapes.kova) for solid geometry.
   `draw` returns a finite, indexed list of fills in logical pixels. Coordinates
   must be finite, sizes nonnegative and RGBA channels in the unit interval.
   Set `max_shapes` to bound work per recording. A rejected frame returns
   `PaintFailed` and releases any partial tape. For other primitives provide
   a `HybridComponent.paint` function that produces an owned RenderTape.
3. Use ordinary `CanvasProps` for events and lazy accessibility. Give each
   semantic item a stable key. Keep snapshots alive for the duration of a
   read. A query after owner close returns an empty list.
4. Supply `island` and `alternative` with complete actions. The sample shares
   its value with the terminal diff encoder. Terminal input mapping belongs
   to the host. A missing required alternative fails placement.

| Host capability | Result |
| --- | --- |
| Accelerated or software painting, native overlap supported | Canvas below native subtree |
| Painting available, no island requested | Canvas only |
| Overlap unavailable for a required island, or no painter | Alternative tree or explicit error |
| Shader unavailable | Background with the same foreground |

### Integrating a host

Call `Placement.decorated` for an optional background program. The wrapper
keeps the Canvas and input children in front. Shader support must be checked
for the current device and program. Keep the placement to record its tape.

For axis-aligned placements use [HitRegion](../x/ui/hybrid_input.kova).
Supply the window clip, origin, scroll offsets and measured island rectangle.
The host owns capture per pointer and routes `Native` to native hit testing.
Release capture on `Release`, host cancellation, replacement or removal.
Pass the resolved editor and its current target ID to `edit`. Observe IME
updates on the shared DualFocusChannel. Agent edits return false during
preedit. Retry only if the target and edit are still current.

On the Web, import `bindHybrid` from `@kova-pl/ui-web-runtime/hybrid` or
from the bundle's `kova-ui-hybrid.mjs`. Bind the foreground canvas after
resume. Return true synchronously to consume an event and capture a pressed
pointer. Call the returned disposer before removing the node. The adapter
uses CSS pixels and preserves native wheel units. Leave transforms, native
input and shader replay to their respective hosts.

## Incremental updates

[ViewPlan](../x/view_backend/incremental.kova) inspects a verified native
KVW1 artifact in the compiler arena. Provide the props schema revision and
the same host registry used during verification. At replacement, compare
the new plan with `reusable`. Reject reuse if the digest, schema, UiKey
or owner generation changed. Never retain a site past the module lifetime.

Pass changed field import indices to `visit`. The synchronous consumer gets
each affected site once, in program order. The counters describe selected
bindings by dirty tier. Measure actual paint separately in the renderer.
Unknown imports, structural changes, child invocation or instance replacement
request a full rebuild before any callback. Web builds compare KVW1 bytes
before writing. This preserves identical files but still runs lowering.

## Running the checks

Use the development SDK described in AGENTS.md and configure the desktop build.
The browser test requires Playwright and a local Chromium executable.

```sh
kova build --release
ctest --test-dir build --output-on-failure -R '^kova_((app_scopes|handoff|supervisor|hybrid_component|hybrid_sdk|pure_view_backend|pure_tui_workbench)_tests|handoff_rejections)$'
KOVA_CHROMIUM=/path/to/chromium KOVA_HYBRID_SCREENSHOT=/tmp/hybrid.png node --test tests/wasm/*.mjs
```

The browser fixture exercises a DOM chart. Platform-specific window stacking,
OS IME, screen readers, hardware WebGPU and Relay integration need separate
platform runs.
