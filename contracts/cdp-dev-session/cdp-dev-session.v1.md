# Kova UI Native CDP Dev Session Contract v1 (`kova.ui.cdp_dev_session.v1`)

> **Linear**: KOV-602 (`[UI N1] 固定开发会话、CDP 能力与坐标合同`)
> **Repository**: `kova-pl/ui` · **Baseline**: `main` (`362c6ca1`) · **Implementation Rule**: Zero C/C++

## 1. Purpose and Scope

This specification freezes the shared identity, capability, coordinate-transform, and four-stage outcome contract consumed by:

- Native development hosts (macOS/AppKit first, plus cross-platform harnesses)
- Worktree/run isolation launcher & instance registry (`KOV-603` / W1)
- `edit-to-image` research measurement harness (`KOV-604` / UIR-01)
- CDP transport, DOM/Accessibility mapping, targeted input, and capture adapters (`KOV-606`–`KOV-615`)

This contract fixes shared schemas and invariants without pre-deciding platform background capture mode, stock CDP client selection, or hot-refresh algorithm (those remain governed by research ADRs).

## 2. Nine-Axis Identity Separation

Every runtime manifest, observation envelope, and trace record MUST distinguish all nine identity axes:

| Field | Semantics | Uniqueness & Lifetime |
| :--- | :--- | :--- |
| `worktree_id` | Deterministic hash of canonical worktree root + repo identity | Stable per worktree checkout |
| `application_run_id` | Unique ID of a single launched host process | Fresh per process launch; **MUST NOT** equal `cdp_session_id` |
| `source_revision` | Immutable snapshot digest of a complete committed edit batch | Advances only on complete edit batch |
| `build_identity` | Content-addressed build output digest (`action_digest` + target/profile) | Immutable per compiled artifact |
| `code_epoch` | Monotonic integer incremented only when new code is applied at a safe event boundary | Starts at `1` per `application_run_id` |
| `state_revision` | Monotonic integer incremented on UI/model state commit | Scoped to `application_run_id` |
| `frame_id` | Monotonic integer incremented only when a capture-ready native frame completes | Never reuses old texture with bumped `frame_id` |
| `target_id` | Unique ID for a native window/webview/canvas target | Fresh per window; invalidated on close or process restart |
| `cdp_session_id` | Unique ID for a single CDP `Target.attachToTarget` attachment | Fresh per attach; **MUST NOT** reuse `application_run_id` |

### Hard Identity Invariants

1. `application_run_id != cdp_session_id` is mandatory on every attached session.
2. Two concurrent instances of the same application in different worktrees (or repeated launches in the same worktree) MUST have distinct `application_run_id`, distinct bound endpoints, and disjoint mutable profile roots.
3. Restarting an application invalidates all prior `target_id`, `cdp_session_id`, `frame_id`, and `backend_node_id` handles.

## 3. CDP Capability Surface & Honest Product Identity

### 3.1 Product Identity

- `/json/version` MUST report real product identity (`Browser: "KovaUI/<semver>"`, `Protocol-Version: "1.3"`).
- Spoofing `Chrome/...` or `HeadlessChrome/...` to bypass client checks is forbidden.

### 3.2 Support Status & Error Enumeration

Every capability and CDP method is explicitly classified into one of four states:

- `supported`: Implemented with real native/host backing and verified by regression fixtures.
- `partial`: Implemented for a bounded subset; missing platform effects (e.g., system menus, IME candidate windows, compositor blur) MUST be declared in `limitations`.
- `unsupported`: Explicitly unavailable; invoking it MUST return protocol error `-32601` (`METHOD_NOT_SUPPORTED`) or domain error `CAPABILITY_UNSUPPORTED`, never an empty `{}` success.
- `unimplemented`: Planned but not yet wired; treated identically to `unsupported` at runtime.

Unknown capabilities queried by clients MUST resolve to `unsupported`. Implementing a subset of method names NEVER implies full Chromium browser compatibility (`full_browser_compatible` MUST be `false`).

### 3.3 Minimal v1 Protocol Surface

- **HTTP Discovery**: `/json/version`, `/json/list`, `/json/protocol`
- **Target**: `Target.setDiscoverTargets`, `Target.getTargets`, `Target.attachToTarget`, `Target.detachFromTarget`, plus lifecycle events (`targetCreated`, `targetDestroyed`, `attachedToTarget`, `detachedFromTarget`)
- **Page**: `Page.captureScreenshot`, `Page.getLayoutMetrics`, `Page.startScreencast`, `Page.stopScreencast`, `Page.screencastFrameAck`
- **Input**: `Input.dispatchMouseEvent`, `Input.dispatchKeyEvent`, `Input.insertText` (explicitly noting targeted instance hit-test vs. semantic invoke)
- **DOM / Accessibility**: `DOM.getDocument`, `DOM.getBoxModel`, `Accessibility.getFullAXTree`

Standard CDP request/response payloads MUST NOT be mutated with non-standard fields; Kova-specific build/frame/worktree metadata travels in the harness manifest or optional `KovaDev.*` extension domain.

## 4. Coordinate, DPI, Scroll, Crop & Downsample Transform Contract

All coordinates use top-left origin (`+x` right, `+y` down):

1. **Logical content to viewport-logical**:
   - `vx = lx - scroll_x`
   - `vy = ly - scroll_y`
2. **Clip bounds check**:
   - A point `(vx, vy)` is visible inside clip `(clip_x, clip_y, clip_w, clip_h)` iff `clip_x <= vx < clip_x + clip_w` and `clip_y <= vy < clip_y + clip_h`.
3. **Viewport-logical to backing-store physical pixels** (with `device_scale_factor > 0`):
   - `px = (vx - clip_x) * device_scale_factor`
   - `py = (vy - clip_y) * device_scale_factor`
4. **Physical pixels to encoded image pixels** (with `output_scale_x > 0`, `output_scale_y > 0`):
   - `ix = px * output_scale_x`
   - `iy = py * output_scale_y`
5. **Inverse transform (encoded image pixel `(ix, iy)` -> logical hit-test `(lx, ly)`)**:
   - `vx = clip_x + (ix / (device_scale_factor * output_scale_x))`
   - `vy = clip_y + (iy / (device_scale_factor * output_scale_y))`
   - `lx = vx + scroll_x`
   - `ly = vy + scroll_y`
6. **Rounding**: Bounding boxes use floor for `(x, y)` and ceil for `(x + w, y + h)` in physical pixels so hit targets are never silently clipped; point transforms retain IEEE-754 double precision within tolerance `<= 1e-6`.

## 5. Four-Stage Outcome Separation

Every development action or refresh cycle MUST report four independent outcome stages:

1. `code_applied`: Whether `build_identity` was loaded and switched to `code_epoch` at a safe event boundary (`pending | applied | failed | superseded`).
2. `frame_capture_ready`: Whether a real native frame corresponding to `(code_epoch, state_revision)` completed layout/draw and became capture-ready (`pending | ready | timeout | unsupported | failed`).
3. `action_delivered`: Whether a targeted input event passed hit-testing and was delivered to the target instance (`accepted | dispatched | occluded | disabled | stale_target | rejected`).
4. `business_outcome`: Whether the application-level domain assertion succeeded (`verified | failed | unknown | not_checked`).

An `action_delivered == "dispatched"` ACK MUST NEVER be treated as `business_outcome == "verified"`.

## 6. Image + DOM/AX Observation Coherence & Source Provenance

- `coherence_mode` MUST be declared as `atomic` (same snapshot barrier) or `non_atomic_verified` (captured separately and verified against identical `(application_run_id, build_identity, code_epoch, state_revision, frame_id)`).
- Source provenance entries bind `(worktree_id, source_revision, build_identity, template_id, instance_id, file, line, column, status)`. When compiler provenance is absent, `status` MUST be `"missing"` with `file = null` — never guessed from current workspace files.
