# Migration Guide: Legacy Scene/Paint Trees -> `x/ui/scene/` (v2)

Track 7 converges four overlapping legacy scene and recording abstractions (`x/ui/paint.kova`, `x/ui/retained_recording.kova`, `x/ui/canvas.kova`, and `x/ui/drawn_component.kova`) into one unidirectional rendering pipeline built on Track 4 (`x/ui/frame_arena.kova` and `x/ui/layout/layout_contract.kova`):

```text
RetainedScene (SceneGraph) + LayoutSnapshot
    -> Dirty-Subtree Damage + Viewport/Clip Frustum Culling (SceneRenderer)
    -> Flat Backend-Agnostic DisplayList (RenderTape recorded into FrameScratch)
```

## Module Overview

| Module | Role | Key Types |
| --- | --- | --- |
| `x.ui.scene.display_list` | Backend-agnostic flat command stream, balanced stack enforcement, FNV-1a digest, `FrameScratch` tape serialization | `DisplayOp`, `DisplayList`, `DisplayListError`, `PaintRect`, `PaintClip`, `PaintBorder`, `PaintTextRun`, `PaintLayer` |
| `x.ui.scene.retained_scene` | Single retained scene graph keyed by `node_id: u64`, dirty flags, `LayoutDirtyTracker` sync, previous+current `DamageRect` union | `SceneGraph`, `SceneNode`, `NodePaintStyle`, `SceneDirtyFlags`, `DamageRect` |
| `x.ui.scene.render_pipeline` | Single-pass z-ordered traversal, visibility/opacity skip, frustum culling, nested scroll clipping, full and incremental damage rendering | `SceneRenderer`, `RenderViewport`, `RenderFrameStats`, `RenderFrameResult` |

## Legacy-to-v2 Mapping

### 1. `x/ui/paint.kova` (`Painter`, `PaintRecording`, `PaintSlot`) -> `x/ui/scene/display_list.kova`

| Legacy (`x.ui.paint`) | v2 (`x.ui.scene.display_list`) | Notes |
| --- | --- | --- |
| `Painter` + `PaintRecording` | `DisplayList` | Flat `Vec[DisplayOp]` plus compact binary recording into `FrameScratch` via `finalize_with_scratch`. |
| Ad-hoc clip / layer push-pop | `push_clip`/`pop_clip`, `push_opacity`/`pop_opacity`, `push_transform`/`pop_transform` | Strictly balanced stacks verified on every pop (underflow error) and on `finalize()` (unclosed stack error). |
| Manual recording hashing | `DisplayList.digest() -> u64` | Deterministic 64-bit FNV-1a hash with canonical `-0.0` normalization for golden tests and tile diffing. |
| `PaintSlot` live mutation | `SceneGraph.set_style` / `set_opacity` / `set_scroll_offset` | Mutate retained `SceneNode` state and repaint only the resulting `DamageRect`. |

### 2. `x/ui/retained_recording.kova` (`RetainedRecordingArena`, `SubtreePlacement`, `VersionedPaintSlot`) -> `x/ui/scene/retained_scene.kova`

| Legacy (`x.ui.retained_recording`) | v2 (`x.ui.scene.retained_scene`) | Notes |
| --- | --- | --- |
| `RetainedRecordingArena` + `RetainedSubtreeEntry` | `SceneGraph` + `SceneNode` | Single retained node table keyed by `node_id: u64` with O(1) intrusive parent/sibling links. |
| `SubtreePlacement` + manual dirty rects | `LayoutSnapshot` + `LayoutDirtyTracker` + `DamageRect` | `sync_dirty_from_layout` imports minimal dirty roots; `compute_damage_rect` unions `prev_bounds` and current bounds (plus removed nodes). |
| `RetainedRecordingStats` | `RenderFrameStats` + `FrameScratchStats` | Reports `visited_nodes`, `painted_nodes`, `culled_nodes`, `emitted_ops`, `tape_digest`, and `scratch_bytes`. |

### 3. `x/ui/canvas.kova` (`Canvas`, `CanvasContext2D`, `OffscreenCanvas`) -> `DisplayList` + `SceneRenderer`

| Legacy (`x.ui.canvas`) | v2 (`x.ui.scene`) | Notes |
| --- | --- | --- |
| Immediate-mode `CanvasContext2D` draw calls | `DisplayOp` (`FillRect`, `StrokeRect`, `DrawTextRun`, `PushClip`/`PopClip`, `PushOpacity`/`PopOpacity`, `PushTransform`/`PopTransform`) | Emit commands through `SceneRenderer` or directly onto a `DisplayList` for custom drawing surfaces. |
| Per-frame canvas scratch allocations | `FrameScratch` (`x.ui.frame_arena`) | Reused across frames via `begin_frame()` / `end_frame()` for zero steady-state heap growth. |

### 4. `x/ui/drawn_component.kova` (`DrawnStage`, `DrawnComponentStore`, `DrawnComponentInstance`) -> `SceneGraph` + `SceneRenderer`

| Legacy (`x.ui.drawn_component`) | v2 (`x.ui.scene`) | Notes |
| --- | --- | --- |
| `DrawnComponentStore` lifecycle & invalidation stages | `SceneGraph.insert_node`, `remove_node`, `mark_dirty`, `commit_frame` | Removal records `prev_bounds` into pending damage automatically; `commit_frame` snapshots current screen bounds and clears dirty bits. |
| Custom component paint & viewport culling hooks | `SceneRenderer.render` / `SceneRenderer.render_damage` | Deterministic z-ordered pre-order traversal consistent with `LayoutSnapshot.hit_test` visibility, clip, and z-order rules. |

## Recommended Frame Loop Pattern

1. Apply scene mutations (`insert_node`, `remove_node`, `set_style`, `set_scroll_offset`, `set_visible`) and sync layout dirtiness via `scene.sync_dirty_from_layout(mut dirty_tracker)`.
2. Compute minimal screen damage via `let damage = scene.compute_damage_rect(mut snapshot)`.
3. Render full viewport (`renderer.render(...)`) on initial frame or viewport resize, and partial damage (`renderer.render_damage(..., damage, mut scratch)`) on incremental frames.
4. Commit frame bounds (`scene.commit_frame(mut snapshot)`) and clear `dirty_tracker.clear_all()`.
