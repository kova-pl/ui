# Scope-bound hybrid components

This experimental API adds two independently importable packages.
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
   Signal cancellation via the existing task manager and detach event sources.
   Wait for children and external cleanup, then `retire` from leaves to root.
   `snapshot` reports direct children, local pending work and effective phase.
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
  Key, pointer, wheel, click and input handlers at layer roots are guarded.
  Descendant routing and other callback kinds still require host checks.
  Once quiet, use `detach` to release the reactive owner and retire the
  component scope. Never retire its scope directly.

The component test verifies composition, dispatch, software raster pixels,
geometric hit testing and cleanup. Native window stacking, system focus,
screen reader behavior, Web/TUI adapters and compiler lowering require
separate host tests.

## Running the checks

Use the compiler and SDK described in the repository README.

```sh
kova run tests/pure_kova/test_app_scopes.kova
kova build --release
ctest --test-dir build --output-on-failure -R '^kova_(app_scopes|hybrid_component)_tests$'
```
