use std::collections::{HashMap, HashSet};
use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};

use taffy::prelude::*;
use taffy::compute_leaf_layout;

pub const KOVA_TAFFY_OK: i32 = 0;
pub const KOVA_TAFFY_ERR_NULL: i32 = -1;
pub const KOVA_TAFFY_ERR_INVALID_ID: i32 = -2;
pub const KOVA_TAFFY_ERR_NOT_FOUND: i32 = -3;
pub const KOVA_TAFFY_ERR_TAFFY: i32 = -4;
pub const KOVA_TAFFY_ERR_PANIC: i32 = -5;

pub const KOVA_TAFFY_BOX_FLAG_VISIBLE: u32 = 1;
pub const KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN: u32 = 2;

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq)]
pub struct LayoutDimC {
    pub kind: u8,
    pub _pad0: u8,
    pub _pad1: u8,
    pub _pad2: u8,
    pub value: f32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq)]
pub struct LayoutStyleC {
    pub display: u8,
    pub flex_dir: u8,
    pub flex_wrap: u8,
    pub align_items: u8,
    pub justify_content: u8,
    pub _pad0: u8,
    pub _pad1: u8,
    pub _pad2: u8,
    pub width: LayoutDimC,
    pub height: LayoutDimC,
    pub min_width: LayoutDimC,
    pub min_height: LayoutDimC,
    pub max_width: LayoutDimC,
    pub max_height: LayoutDimC,
    pub flex_grow: f32,
    pub flex_shrink: f32,
    pub padding: [f32; 4],
    pub margin: [f32; 4],
    pub gap_x: f32,
    pub gap_y: f32,
    pub grid_cols: u32,
}

impl Default for LayoutStyleC {
    fn default() -> Self {
        Self {
            display: 1,
            flex_dir: 0,
            flex_wrap: 0,
            align_items: 3,
            justify_content: 0,
            _pad0: 0,
            _pad1: 0,
            _pad2: 0,
            width: LayoutDimC::default(),
            height: LayoutDimC::default(),
            min_width: LayoutDimC::default(),
            min_height: LayoutDimC::default(),
            max_width: LayoutDimC::default(),
            max_height: LayoutDimC::default(),
            flex_grow: 0.0,
            flex_shrink: 1.0,
            padding: [0.0; 4],
            margin: [0.0; 4],
            gap_x: 0.0,
            gap_y: 0.0,
            grid_cols: 0,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq)]
pub struct LayoutBoxC {
    pub node_id: u32,
    pub parent_id: u32,
    pub flags: u32,
    pub z_index: i32,
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
    pub content_x: f32,
    pub content_y: f32,
    pub content_width: f32,
    pub content_height: f32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq)]
pub struct MeasureRequestC {
    pub node_id: u32,
    pub known_width: LayoutDimC,
    pub known_height: LayoutDimC,
    pub available_width: LayoutDimC,
    pub available_height: LayoutDimC,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq)]
pub struct MeasureResultC {
    pub width: f32,
    pub height: f32,
}

pub type MeasureCallback =
    extern "C" fn(req: *const MeasureRequestC, user_ctx: *mut c_void) -> MeasureResultC;

#[derive(Copy, Clone, Debug)]
struct NodeMeta {
    flags: u32,
    z_index: i32,
    display_none: bool,
    grid_rows: u32,
}

impl Default for NodeMeta {
    fn default() -> Self {
        Self {
            flags: 1,
            z_index: 0,
            display_none: false,
            grid_rows: 0,
        }
    }
}

pub struct TaffyTreeHandle {
    tree: TaffyTree<u32>,
    id_to_node: HashMap<u64, NodeId>,
    node_to_id: HashMap<NodeId, u64>,
    parent_of: HashMap<u64, u64>,
    meta: HashMap<u64, NodeMeta>,
}

impl TaffyTreeHandle {
    fn new() -> Self {
        Self {
            tree: TaffyTree::new(),
            id_to_node: HashMap::new(),
            node_to_id: HashMap::new(),
            parent_of: HashMap::new(),
            meta: HashMap::new(),
        }
    }

    fn clear(&mut self) {
        self.tree.clear();
        self.id_to_node.clear();
        self.node_to_id.clear();
        self.parent_of.clear();
        self.meta.clear();
    }

    fn validate_id(node_id: u64) -> Result<u32, i32> {
        if node_id == 0 || node_id > u32::MAX as u64 {
            return Err(KOVA_TAFFY_ERR_INVALID_ID);
        }
        Ok(node_id as u32)
    }

    fn detach_old_children(&mut self, parent_id: u64, parent_node: NodeId) {
        if let Ok(old_children) = self.tree.children(parent_node) {
            for child_node in old_children {
                if let Some(&child_id) = self.node_to_id.get(&child_node) {
                    if self.parent_of.get(&child_id) == Some(&parent_id) {
                        self.parent_of.remove(&child_id);
                    }
                }
            }
        }
    }

    fn is_ancestor(&self, ancestor_id: u64, node_id: u64) -> bool {
        if ancestor_id == 0 || node_id == 0 {
            return false;
        }
        let mut cur = node_id;
        let max_steps = self.id_to_node.len();
        let mut steps = 0usize;
        while steps <= max_steps {
            if cur == ancestor_id {
                return true;
            }
            let Some(&parent_id) = self.parent_of.get(&cur) else {
                break;
            };
            cur = parent_id;
            steps += 1;
        }
        false
    }

    fn validate_children(&self, node_id: u64, children_ids: &[u64]) -> Result<Vec<NodeId>, i32> {
        let mut child_nodes = Vec::with_capacity(children_ids.len());
        let mut seen = HashSet::with_capacity(children_ids.len());
        for &cid in children_ids {
            if cid == node_id || !seen.insert(cid) || self.is_ancestor(cid, node_id) {
                return Err(KOVA_TAFFY_ERR_INVALID_ID);
            }
            let Some(&cnode) = self.id_to_node.get(&cid) else {
                return Err(KOVA_TAFFY_ERR_NOT_FOUND);
            };
            child_nodes.push(cnode);
        }
        Ok(child_nodes)
    }

    fn upsert_leaf(&mut self, node_id: u64, style_c: &LayoutStyleC) -> i32 {
        let id_u32 = match Self::validate_id(node_id) {
            Ok(v) => v,
            Err(e) => return e,
        };
        let prev_rows = self.meta.get(&node_id).map(|m| m.grid_rows).unwrap_or(0);
        let style = style_from_c(style_c, prev_rows);
        if let Some(&existing) = self.id_to_node.get(&node_id) {
            self.detach_old_children(node_id, existing);
            if self.tree.set_children(existing, &[]).is_err()
                || self.tree.set_style(existing, style).is_err()
            {
                return KOVA_TAFFY_ERR_TAFFY;
            }
        } else {
            let Ok(node) = self.tree.new_leaf_with_context(style, id_u32) else {
                return KOVA_TAFFY_ERR_TAFFY;
            };
            self.id_to_node.insert(node_id, node);
            self.node_to_id.insert(node, node_id);
        }
        let entry = self.meta.entry(node_id).or_default();
        entry.display_none = style_c.display == 0;
        KOVA_TAFFY_OK
    }

    fn upsert_with_children(
        &mut self,
        node_id: u64,
        style_c: &LayoutStyleC,
        children_ids: &[u64],
    ) -> i32 {
        let id_u32 = match Self::validate_id(node_id) {
            Ok(v) => v,
            Err(e) => return e,
        };
        let child_nodes = match self.validate_children(node_id, children_ids) {
            Ok(v) => v,
            Err(e) => return e,
        };
        let prev_rows = self.meta.get(&node_id).map(|m| m.grid_rows).unwrap_or(0);
        let style = style_from_c(style_c, prev_rows);
        if let Some(&existing) = self.id_to_node.get(&node_id) {
            self.detach_old_children(node_id, existing);
            if self.tree.set_style(existing, style).is_err()
                || self.tree.set_children(existing, &child_nodes).is_err()
            {
                return KOVA_TAFFY_ERR_TAFFY;
            }
        } else {
            let Ok(node) = self.tree.new_with_children(style, &child_nodes) else {
                return KOVA_TAFFY_ERR_TAFFY;
            };
            if self.tree.set_node_context(node, Some(id_u32)).is_err() {
                return KOVA_TAFFY_ERR_TAFFY;
            }
            self.id_to_node.insert(node_id, node);
            self.node_to_id.insert(node, node_id);
        }
        for &cid in children_ids {
            self.parent_of.insert(cid, node_id);
        }
        let entry = self.meta.entry(node_id).or_default();
        entry.display_none = style_c.display == 0;
        KOVA_TAFFY_OK
    }

    fn set_style(&mut self, node_id: u64, style_c: &LayoutStyleC) -> i32 {
        let Some(&node) = self.id_to_node.get(&node_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        let prev_rows = self.meta.get(&node_id).map(|m| m.grid_rows).unwrap_or(0);
        let style = style_from_c(style_c, prev_rows);
        if self.tree.set_style(node, style).is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        let entry = self.meta.entry(node_id).or_default();
        entry.display_none = style_c.display == 0;
        KOVA_TAFFY_OK
    }

    fn set_children(&mut self, node_id: u64, children_ids: &[u64]) -> i32 {
        let Some(&node) = self.id_to_node.get(&node_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        let child_nodes = match self.validate_children(node_id, children_ids) {
            Ok(v) => v,
            Err(e) => return e,
        };
        self.detach_old_children(node_id, node);
        if self.tree.set_children(node, &child_nodes).is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        for &cid in children_ids {
            self.parent_of.insert(cid, node_id);
        }
        KOVA_TAFFY_OK
    }

    fn set_node_meta(&mut self, node_id: u64, flags: u32, z_index: i32) -> i32 {
        if !self.id_to_node.contains_key(&node_id) {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        }
        let entry = self.meta.entry(node_id).or_default();
        entry.flags = flags;
        entry.z_index = z_index;
        KOVA_TAFFY_OK
    }

    fn set_clips_children(&mut self, node_id: u64, clips: bool) -> i32 {
        if !self.id_to_node.contains_key(&node_id) {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        }
        let entry = self.meta.entry(node_id).or_default();
        if clips {
            entry.flags |= KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN;
        } else {
            entry.flags &= !KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN;
        }
        KOVA_TAFFY_OK
    }

    fn set_visible(&mut self, node_id: u64, visible: bool) -> i32 {
        if !self.id_to_node.contains_key(&node_id) {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        }
        let entry = self.meta.entry(node_id).or_default();
        if visible {
            entry.flags |= KOVA_TAFFY_BOX_FLAG_VISIBLE;
        } else {
            entry.flags &= !KOVA_TAFFY_BOX_FLAG_VISIBLE;
        }
        KOVA_TAFFY_OK
    }

    fn set_grid_rows(&mut self, node_id: u64, grid_rows: u32) -> i32 {
        let Some(&node) = self.id_to_node.get(&node_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        let Ok(mut style) = self.tree.style(node).cloned() else {
            return KOVA_TAFFY_ERR_TAFFY;
        };
        if grid_rows > 0 {
            style.grid_template_rows = evenly_sized_tracks(grid_rows.min(u16::MAX as u32) as u16);
        } else {
            style.grid_template_rows.clear();
        }
        if self.tree.set_style(node, style).is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        self.meta.entry(node_id).or_default().grid_rows = grid_rows;
        KOVA_TAFFY_OK
    }

    fn mark_dirty(&mut self, node_id: u64) -> i32 {
        let Some(&node) = self.id_to_node.get(&node_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        if self.tree.mark_dirty(node).is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        KOVA_TAFFY_OK
    }

    fn remove_node(&mut self, node_id: u64) -> i32 {
        let Some(&node) = self.id_to_node.get(&node_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        self.detach_old_children(node_id, node);
        if self.tree.remove(node).is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        self.id_to_node.remove(&node_id);
        self.node_to_id.remove(&node);
        self.parent_of.remove(&node_id);
        self.meta.remove(&node_id);
        KOVA_TAFFY_OK
    }

    fn node_count(&self) -> usize {
        self.tree.total_node_count()
    }

    fn compute_layout(
        &mut self,
        root_id: u64,
        avail_w: f32,
        avail_h: f32,
        measure_cb: Option<MeasureCallback>,
        user_ctx: *mut c_void,
    ) -> i32 {
        let Some(&root_node) = self.id_to_node.get(&root_id) else {
            return KOVA_TAFFY_ERR_NOT_FOUND;
        };
        let avail = Size {
            width: avail_from_f32(avail_w),
            height: avail_from_f32(avail_h),
        };
        let res = match measure_cb {
            Some(cb) => self.tree.compute_layout_with_measure(
                root_node,
                avail,
                |inputs, _node_id, ctx, style| {
                    let nid = ctx.copied().unwrap_or(0);
                    compute_leaf_layout(
                        inputs,
                        style,
                        |_, _| 0.0,
                        |known_dimensions, available_space| {
                            let req = MeasureRequestC {
                                node_id: nid,
                                known_width: opt_f32_to_dim(known_dimensions.width),
                                known_height: opt_f32_to_dim(known_dimensions.height),
                                available_width: avail_to_dim(available_space.width),
                                available_height: avail_to_dim(available_space.height),
                            };
                            let out = cb(&req, user_ctx);
                            Size {
                                width: sanitize_non_neg(out.width),
                                height: sanitize_non_neg(out.height),
                            }
                        },
                    )
                },
            ),
            None => self.tree.compute_layout(root_node, avail),
        };
        if res.is_err() {
            return KOVA_TAFFY_ERR_TAFFY;
        }
        KOVA_TAFFY_OK
    }

    fn build_box(&self, node_id: u64, parent_id: u64, parent_x: f32, parent_y: f32) -> Option<LayoutBoxC> {
        let &node = self.id_to_node.get(&node_id)?;
        let layout = self.tree.layout(node).ok()?;
        let meta = self.meta.get(&node_id).copied().unwrap_or_default();
        let mut flags = meta.flags;
        if meta.display_none {
            flags &= !1;
        }
        let x = sanitize_finite(parent_x + layout.location.x);
        let y = sanitize_finite(parent_y + layout.location.y);
        let width = sanitize_non_neg(layout.size.width);
        let height = sanitize_non_neg(layout.size.height);
        let content_x = sanitize_finite(x + layout.border.left + layout.padding.left);
        let content_y = sanitize_finite(y + layout.border.top + layout.padding.top);
        let content_width = sanitize_non_neg(layout.content_box_width());
        let content_height = sanitize_non_neg(layout.content_box_height());
        Some(LayoutBoxC {
            node_id: node_id as u32,
            parent_id: parent_id as u32,
            flags,
            z_index: meta.z_index,
            x,
            y,
            width,
            height,
            content_x,
            content_y,
            content_width,
            content_height,
        })
    }

    fn get_layout_box(&self, node_id: u64) -> Option<LayoutBoxC> {
        if !self.id_to_node.contains_key(&node_id) {
            return None;
        }
        let mut parent_x = 0.0f32;
        let mut parent_y = 0.0f32;
        let mut cur = self.parent_of.get(&node_id).copied().unwrap_or(0);
        let mut guard = 0usize;
        while cur != 0 && guard <= self.id_to_node.len() {
            if let Some(&pnode) = self.id_to_node.get(&cur) {
                if let Ok(pl) = self.tree.layout(pnode) {
                    parent_x += pl.location.x;
                    parent_y += pl.location.y;
                }
            }
            cur = self.parent_of.get(&cur).copied().unwrap_or(0);
            guard += 1;
        }
        let parent_id = self.parent_of.get(&node_id).copied().unwrap_or(0);
        self.build_box(node_id, parent_id, parent_x, parent_y)
    }

    fn collect_snapshot(&self, root_id: u64, out_boxes: *mut LayoutBoxC, capacity: usize) -> usize {
        if !self.id_to_node.contains_key(&root_id) {
            return 0;
        }
        let mut total = 0usize;
        let mut visited = HashSet::new();
        self.collect_rec(root_id, 0, 0.0, 0.0, out_boxes, capacity, &mut total, &mut visited);
        total
    }

    #[allow(clippy::too_many_arguments)]
    fn collect_rec(
        &self,
        node_id: u64,
        parent_id: u64,
        parent_x: f32,
        parent_y: f32,
        out_boxes: *mut LayoutBoxC,
        capacity: usize,
        total: &mut usize,
        visited: &mut HashSet<u64>,
    ) {
        if !visited.insert(node_id) {
            return;
        }
        let Some(b) = self.build_box(node_id, parent_id, parent_x, parent_y) else {
            return;
        };
        if !out_boxes.is_null() && *total < capacity {
            unsafe {
                out_boxes.add(*total).write(b);
            }
        }
        *total += 1;

        let Some(&node) = self.id_to_node.get(&node_id) else {
            return;
        };
        let Ok(children) = self.tree.children(node) else {
            return;
        };
        for cnode in children {
            if let Some(&cid) = self.node_to_id.get(&cnode) {
                self.collect_rec(cid, node_id, b.x, b.y, out_boxes, capacity, total, visited);
            }
        }
    }
}

fn sanitize_finite(v: f32) -> f32 {
    if v.is_finite() { v } else { 0.0 }
}

fn sanitize_non_neg(v: f32) -> f32 {
    if v.is_finite() && v > 0.0 { v } else { 0.0 }
}

fn dim_from_c(d: LayoutDimC) -> Dimension {
    if !d.value.is_finite() || d.value < 0.0 {
        return Dimension::auto();
    }
    match d.kind {
        1 => Dimension::length(d.value),
        2 => Dimension::percent(d.value),
        _ => Dimension::auto(),
    }
}

fn lpa_from_c(d: LayoutDimC) -> LengthPercentageAuto {
    if !d.value.is_finite() || d.value < 0.0 {
        return LengthPercentageAuto::auto();
    }
    match d.kind {
        1 => LengthPercentageAuto::length(d.value),
        2 => LengthPercentageAuto::percent(d.value),
        _ => LengthPercentageAuto::auto(),
    }
}

fn avail_from_f32(v: f32) -> AvailableSpace {
    if v.is_finite() && v >= 0.0 {
        AvailableSpace::Definite(v)
    } else {
        AvailableSpace::MaxContent
    }
}

fn opt_f32_to_dim(v: Option<f32>) -> LayoutDimC {
    match v {
        Some(x) if x.is_finite() => LayoutDimC {
            kind: 1,
            _pad0: 0,
            _pad1: 0,
            _pad2: 0,
            value: x,
        },
        _ => LayoutDimC::default(),
    }
}

fn avail_to_dim(a: AvailableSpace) -> LayoutDimC {
    match a {
        AvailableSpace::Definite(x) if x.is_finite() => LayoutDimC {
            kind: 1,
            _pad0: 0,
            _pad1: 0,
            _pad2: 0,
            value: x,
        },
        AvailableSpace::MinContent => LayoutDimC {
            kind: 1,
            _pad0: 0,
            _pad1: 0,
            _pad2: 0,
            value: 0.0,
        },
        _ => LayoutDimC::default(),
    }
}

fn style_from_c(s: &LayoutStyleC, grid_rows: u32) -> Style {
    let display = match s.display {
        0 => Display::None,
        1 => Display::Block,
        2 => Display::Flex,
        3 => Display::Grid,
        _ => Display::Block,
    };
    let flex_direction = match s.flex_dir {
        0 => FlexDirection::Row,
        1 => FlexDirection::Column,
        2 => FlexDirection::RowReverse,
        3 => FlexDirection::ColumnReverse,
        _ => FlexDirection::Row,
    };
    let flex_wrap = match s.flex_wrap {
        1 => FlexWrap::Wrap,
        2 => FlexWrap::WrapReverse,
        _ => FlexWrap::NoWrap,
    };
    let align_items = match s.align_items {
        0 => AlignItems::START,
        1 => AlignItems::END,
        2 => AlignItems::CENTER,
        3 => AlignItems::STRETCH,
        4 => AlignItems::BASELINE,
        _ => AlignItems::STRETCH,
    };
    let justify_content = match s.justify_content {
        0 => JustifyContent::START,
        1 => JustifyContent::END,
        2 => JustifyContent::CENTER,
        3 => JustifyContent::SPACE_BETWEEN,
        4 => JustifyContent::SPACE_AROUND,
        5 => JustifyContent::SPACE_EVENLY,
        _ => JustifyContent::START,
    };
    let grid_template_columns = if display == Display::Grid && s.grid_cols > 0 {
        evenly_sized_tracks(s.grid_cols.min(u16::MAX as u32) as u16)
    } else {
        Vec::new()
    };
    let grid_template_rows = if display == Display::Grid && grid_rows > 0 {
        evenly_sized_tracks(grid_rows.min(u16::MAX as u32) as u16)
    } else {
        Vec::new()
    };

    Style {
        display,
        flex_direction,
        flex_wrap,
        align_items,
        justify_content,
        size: Size {
            width: dim_from_c(s.width),
            height: dim_from_c(s.height),
        },
        min_size: Size {
            width: lpa_from_c(s.min_width),
            height: lpa_from_c(s.min_height),
        },
        max_size: Size {
            width: lpa_from_c(s.max_width),
            height: lpa_from_c(s.max_height),
        },
        flex_grow: sanitize_non_neg(s.flex_grow),
        flex_shrink: sanitize_non_neg(s.flex_shrink),
        padding: Rect {
            top: length(sanitize_non_neg(s.padding[0])),
            right: length(sanitize_non_neg(s.padding[1])),
            bottom: length(sanitize_non_neg(s.padding[2])),
            left: length(sanitize_non_neg(s.padding[3])),
        },
        margin: Rect {
            top: length(sanitize_finite(s.margin[0])),
            right: length(sanitize_finite(s.margin[1])),
            bottom: length(sanitize_finite(s.margin[2])),
            left: length(sanitize_finite(s.margin[3])),
        },
        gap: Size {
            width: length(sanitize_non_neg(s.gap_x)),
            height: length(sanitize_non_neg(s.gap_y)),
        },
        grid_template_columns,
        grid_template_rows,
        ..Style::default()
    }
}

#[no_mangle]
pub extern "C" fn kova_taffy_new() -> *mut TaffyTreeHandle {
    catch_unwind(AssertUnwindSafe(|| Box::into_raw(Box::new(TaffyTreeHandle::new()))))
        .unwrap_or(std::ptr::null_mut())
}

#[no_mangle]
pub extern "C" fn kova_taffy_free(h: *mut TaffyTreeHandle) {
    if h.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| unsafe {
        drop(Box::from_raw(h));
    }));
}

#[no_mangle]
pub extern "C" fn kova_taffy_clear(h: *mut TaffyTreeHandle) {
    if h.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).clear();
    }));
}

#[no_mangle]
pub extern "C" fn kova_taffy_new_leaf(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    style: *const LayoutStyleC,
) -> i32 {
    if h.is_null() || style.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).upsert_leaf(node_id, &*style)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_new_with_children(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    style: *const LayoutStyleC,
    children_ptr: *const u64,
    children_len: usize,
) -> i32 {
    if h.is_null() || style.is_null() || (children_len > 0 && children_ptr.is_null()) {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        let children = if children_len == 0 {
            &[]
        } else {
            std::slice::from_raw_parts(children_ptr, children_len)
        };
        (*h).upsert_with_children(node_id, &*style, children)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_style(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    style: *const LayoutStyleC,
) -> i32 {
    if h.is_null() || style.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).set_style(node_id, &*style)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_children(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    children_ptr: *const u64,
    children_len: usize,
) -> i32 {
    if h.is_null() || (children_len > 0 && children_ptr.is_null()) {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        let children = if children_len == 0 {
            &[]
        } else {
            std::slice::from_raw_parts(children_ptr, children_len)
        };
        (*h).set_children(node_id, children)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_node_meta(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    flags: u32,
    z_index: i32,
) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).set_node_meta(node_id, flags, z_index)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_clips_children(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    clips: u8,
) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).set_clips_children(node_id, clips != 0)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_visible(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    visible: u8,
) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).set_visible(node_id, visible != 0)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_set_grid_rows(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    grid_rows: u32,
) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).set_grid_rows(node_id, grid_rows)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_mark_dirty(h: *mut TaffyTreeHandle, node_id: u64) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*h).mark_dirty(node_id) }))
        .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_remove_node(h: *mut TaffyTreeHandle, node_id: u64) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*h).remove_node(node_id) }))
        .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_node_count(h: *mut TaffyTreeHandle) -> usize {
    if h.is_null() {
        return 0;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*h).node_count() })).unwrap_or(0)
}

#[no_mangle]
pub extern "C" fn kova_taffy_compute_layout(
    h: *mut TaffyTreeHandle,
    root_id: u64,
    avail_w: f32,
    avail_h: f32,
    measure_cb: Option<MeasureCallback>,
    user_ctx: *mut c_void,
) -> i32 {
    if h.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).compute_layout(root_id, avail_w, avail_h, measure_cb, user_ctx)
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_get_layout_box(
    h: *mut TaffyTreeHandle,
    node_id: u64,
    out_box: *mut LayoutBoxC,
) -> i32 {
    if h.is_null() || out_box.is_null() {
        return KOVA_TAFFY_ERR_NULL;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        match (*h).get_layout_box(node_id) {
            Some(b) => {
                out_box.write(b);
                KOVA_TAFFY_OK
            }
            None => KOVA_TAFFY_ERR_NOT_FOUND,
        }
    }))
    .unwrap_or(KOVA_TAFFY_ERR_PANIC)
}

#[no_mangle]
pub extern "C" fn kova_taffy_collect_snapshot(
    h: *mut TaffyTreeHandle,
    root_id: u64,
    out_boxes: *mut LayoutBoxC,
    capacity: usize,
) -> usize {
    if h.is_null() {
        return 0;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe {
        (*h).collect_snapshot(root_id, out_boxes, capacity)
    }))
    .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{align_of, offset_of, size_of};

    fn pts(v: f32) -> LayoutDimC {
        LayoutDimC { kind: 1, _pad0: 0, _pad1: 0, _pad2: 0, value: v }
    }

    #[test]
    fn abi_struct_sizes_and_alignments() {
        assert_eq!(size_of::<LayoutDimC>(), 8);
        assert_eq!(align_of::<LayoutDimC>(), 4);
        assert_eq!(offset_of!(LayoutDimC, kind), 0);
        assert_eq!(offset_of!(LayoutDimC, value), 4);

        assert_eq!(size_of::<LayoutStyleC>(), 108);
        assert_eq!(align_of::<LayoutStyleC>(), 4);
        assert_eq!(offset_of!(LayoutStyleC, width), 8);
        assert_eq!(offset_of!(LayoutStyleC, flex_grow), 56);
        assert_eq!(offset_of!(LayoutStyleC, padding), 64);
        assert_eq!(offset_of!(LayoutStyleC, margin), 80);
        assert_eq!(offset_of!(LayoutStyleC, gap_x), 96);
        assert_eq!(offset_of!(LayoutStyleC, grid_cols), 104);

        assert_eq!(size_of::<LayoutBoxC>(), 48);
        assert_eq!(align_of::<LayoutBoxC>(), 4);
        assert_eq!(offset_of!(LayoutBoxC, x), 16);
        assert_eq!(offset_of!(LayoutBoxC, content_x), 32);

        assert_eq!(size_of::<MeasureRequestC>(), 36);
        assert_eq!(align_of::<MeasureRequestC>(), 4);

        assert_eq!(size_of::<MeasureResultC>(), 8);
        assert_eq!(align_of::<MeasureResultC>(), 4);
    }

    #[test]
    fn flex_row_grow_gap_padding_and_snapshot() {
        let h = kova_taffy_new();
        assert!(!h.is_null());

        let c1 = LayoutStyleC { display: 1, width: pts(50.0), height: pts(40.0), ..Default::default() };
        let c2 = LayoutStyleC { display: 1, flex_grow: 1.0, height: pts(40.0), ..Default::default() };
        let c3 = LayoutStyleC { display: 1, flex_grow: 2.0, height: pts(40.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 2, &c1), 0);
        assert_eq!(kova_taffy_new_leaf(h, 3, &c2), 0);
        assert_eq!(kova_taffy_new_leaf(h, 4, &c3), 0);

        let root_style = LayoutStyleC {
            display: 2,
            flex_dir: 0,
            width: pts(390.0),
            height: pts(100.0),
            padding: [10.0, 10.0, 10.0, 10.0],
            gap_x: 10.0,
            ..Default::default()
        };
        let kids = [2u64, 3, 4];
        assert_eq!(kova_taffy_new_with_children(h, 1, &root_style, kids.as_ptr(), kids.len()), 0);
        assert_eq!(kova_taffy_compute_layout(h, 1, 390.0, 100.0, None, std::ptr::null_mut()), 0);

        let count = kova_taffy_collect_snapshot(h, 1, std::ptr::null_mut(), 0);
        assert_eq!(count, 4);
        let mut boxes = vec![LayoutBoxC::default(); count];
        assert_eq!(kova_taffy_collect_snapshot(h, 1, boxes.as_mut_ptr(), boxes.len()), 4);

        // Inner width = 390 - 20 (padding) = 370; minus 20 (2 gaps) - 50 (c1) = 300 split 1:2 => 100 and 200.
        assert_eq!((boxes[0].node_id, boxes[0].parent_id, boxes[0].width, boxes[0].height), (1, 0, 390.0, 100.0));
        assert_eq!((boxes[0].content_x, boxes[0].content_y, boxes[0].content_width, boxes[0].content_height), (10.0, 10.0, 370.0, 80.0));
        assert_eq!((boxes[1].node_id, boxes[1].parent_id, boxes[1].x, boxes[1].y, boxes[1].width), (2, 1, 10.0, 10.0, 50.0));
        assert_eq!((boxes[2].node_id, boxes[2].x, boxes[2].width), (3, 70.0, 100.0));
        assert_eq!((boxes[3].node_id, boxes[3].x, boxes[3].width), (4, 180.0, 200.0));

        kova_taffy_free(h);
    }

    #[test]
    fn grid_and_block_and_display_none_and_measure() {
        extern "C" fn measure_cb(req: *const MeasureRequestC, _ctx: *mut c_void) -> MeasureResultC {
            let r = unsafe { &*req };
            assert_eq!(r.node_id, 10);
            MeasureResultC { width: 88.0, height: 24.0 }
        }

        let h = kova_taffy_new();
        // 2x2 Grid with gap_x = 20, gap_y = 10, width = 220 => col width = 100 each
        let cell = LayoutStyleC { display: 1, height: pts(30.0), ..Default::default() };
        for id in 2u64..=5 {
            assert_eq!(kova_taffy_new_leaf(h, id, &cell), 0);
        }
        let grid_style = LayoutStyleC {
            display: 3,
            width: pts(220.0),
            gap_x: 20.0,
            gap_y: 10.0,
            grid_cols: 2,
            ..Default::default()
        };
        let kids = [2u64, 3, 4, 5];
        assert_eq!(kova_taffy_new_with_children(h, 1, &grid_style, kids.as_ptr(), kids.len()), 0);
        assert_eq!(kova_taffy_compute_layout(h, 1, 220.0, 200.0, None, std::ptr::null_mut()), 0);

        let mut b = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 5, &mut b), 0);
        assert_eq!((b.x, b.y, b.width, b.height), (120.0, 40.0, 100.0, 30.0));

        // Block + Display::None + custom measure leaf
        kova_taffy_clear(h);
        let measured = LayoutStyleC { display: 1, ..Default::default() };
        let hidden = LayoutStyleC { display: 0, width: pts(50.0), height: pts(50.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 10, &measured), 0);
        assert_eq!(kova_taffy_new_leaf(h, 11, &hidden), 0);
        let root_blk = LayoutStyleC { display: 1, width: pts(200.0), ..Default::default() };
        let blk_kids = [10u64, 11];
        assert_eq!(kova_taffy_new_with_children(h, 9, &root_blk, blk_kids.as_ptr(), blk_kids.len()), 0);
        assert_eq!(kova_taffy_compute_layout(h, 9, 200.0, 200.0, Some(measure_cb), std::ptr::null_mut()), 0);

        let mut b10 = LayoutBoxC::default();
        let mut b11 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 10, &mut b10), 0);
        assert_eq!(kova_taffy_get_layout_box(h, 11, &mut b11), 0);
        // Block child stretches width to 200.0, height from measure_cb = 24.0
        assert_eq!((b10.width, b10.height), (200.0, 24.0));
        // Display::None collapses to 0x0 and clears visible bit
        assert_eq!((b11.width, b11.height, b11.flags & 1), (0.0, 0.0, 0));

        kova_taffy_free(h);
    }

    #[test]
    fn set_clips_children_preserves_other_flags_and_z_index() {
        let h = kova_taffy_new();
        assert!(!h.is_null());

        assert_eq!(kova_taffy_set_clips_children(std::ptr::null_mut(), 1, 1), KOVA_TAFFY_ERR_NULL);
        assert_eq!(kova_taffy_set_clips_children(h, 999, 1), KOVA_TAFFY_ERR_NOT_FOUND);

        let leaf = LayoutStyleC { display: 1, width: pts(80.0), height: pts(40.0), ..Default::default() };
        let hidden_leaf = LayoutStyleC { display: 0, width: pts(50.0), height: pts(30.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 2, &leaf), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 3, &leaf), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 4, &hidden_leaf), KOVA_TAFFY_OK);

        let root = LayoutStyleC { display: 1, width: pts(200.0), height: pts(120.0), ..Default::default() };
        let kids = [2u64, 3, 4];
        assert_eq!(kova_taffy_new_with_children(h, 1, &root, kids.as_ptr(), kids.len()), KOVA_TAFFY_OK);

        // Node 2: VISIBLE (1) | POINTER_NONE (4) | future extension bit (1 << 7) + non-zero z_index
        let base_flags: u32 = KOVA_TAFFY_BOX_FLAG_VISIBLE | 4 | (1 << 7);
        assert_eq!(kova_taffy_set_node_meta(h, 2, base_flags, 42), KOVA_TAFFY_OK);
        // Node 3: explicitly hidden (no VISIBLE bit), POINTER_NONE + future bit + negative z_index
        let hidden_flags: u32 = 4 | (1 << 5);
        assert_eq!(kova_taffy_set_node_meta(h, 3, hidden_flags, -9), KOVA_TAFFY_OK);
        // Node 4: Display::None with custom flags + z_index
        assert_eq!(kova_taffy_set_node_meta(h, 4, base_flags, 13), KOVA_TAFFY_OK);

        // Enable clips on all three
        assert_eq!(kova_taffy_set_clips_children(h, 2, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_clips_children(h, 3, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_clips_children(h, 4, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_compute_layout(h, 1, 200.0, 120.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);

        let mut b2 = LayoutBoxC::default();
        let mut b3 = LayoutBoxC::default();
        let mut b4 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 3, &mut b3), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 4, &mut b4), KOVA_TAFFY_OK);

        assert_eq!(b2.flags, base_flags | KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN);
        assert_eq!(b2.z_index, 42);
        assert_eq!(b3.flags, hidden_flags | KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN);
        assert_eq!(b3.flags & KOVA_TAFFY_BOX_FLAG_VISIBLE, 0);
        assert_eq!(b3.z_index, -9);
        assert_eq!(b4.flags, (base_flags & !KOVA_TAFFY_BOX_FLAG_VISIBLE) | KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN);
        assert_eq!(b4.z_index, 13);

        // Disable clips on all three
        assert_eq!(kova_taffy_set_clips_children(h, 2, 0), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_clips_children(h, 3, 0), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_clips_children(h, 4, 0), KOVA_TAFFY_OK);

        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 3, &mut b3), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 4, &mut b4), KOVA_TAFFY_OK);

        assert_eq!(b2.flags, base_flags);
        assert_eq!(b2.z_index, 42);
        assert_eq!(b3.flags, hidden_flags);
        assert_eq!(b3.flags & KOVA_TAFFY_BOX_FLAG_VISIBLE, 0);
        assert_eq!(b3.z_index, -9);
        assert_eq!(b4.flags, base_flags & !KOVA_TAFFY_BOX_FLAG_VISIBLE);
        assert_eq!(b4.z_index, 13);

        // Full set_node_meta still overwrites flags and z_index
        assert_eq!(kova_taffy_set_node_meta(h, 2, KOVA_TAFFY_BOX_FLAG_VISIBLE, 7), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(b2.flags, KOVA_TAFFY_BOX_FLAG_VISIBLE);
        assert_eq!(b2.z_index, 7);

        kova_taffy_free(h);
    }

    fn pct(v: f32) -> LayoutDimC {
        LayoutDimC { kind: 2, _pad0: 0, _pad1: 0, _pad2: 0, value: v }
    }

    #[test]
    fn dim_and_lpa_sanitize_non_finite_and_negative_to_auto() {
        for bad in [f32::NAN, f32::INFINITY, f32::NEG_INFINITY, -0.001, -50.0] {
            assert_eq!(dim_from_c(pts(bad)), Dimension::auto());
            assert_eq!(dim_from_c(pct(bad)), Dimension::auto());
            assert_eq!(lpa_from_c(pts(bad)), LengthPercentageAuto::auto());
            assert_eq!(lpa_from_c(pct(bad)), LengthPercentageAuto::auto());
        }

        // Legal finite non-negative points and percent values stay intact.
        assert_eq!(dim_from_c(pts(0.0)), Dimension::length(0.0));
        assert_eq!(dim_from_c(pts(120.0)), Dimension::length(120.0));
        assert_eq!(dim_from_c(pct(0.0)), Dimension::percent(0.0));
        assert_eq!(dim_from_c(pct(0.5)), Dimension::percent(0.5));
        assert_eq!(lpa_from_c(pts(0.0)), LengthPercentageAuto::length(0.0));
        assert_eq!(lpa_from_c(pts(80.0)), LengthPercentageAuto::length(80.0));
        assert_eq!(lpa_from_c(pct(0.0)), LengthPercentageAuto::percent(0.0));
        assert_eq!(lpa_from_c(pct(0.25)), LengthPercentageAuto::percent(0.25));

        // End-to-end layout check: invalid dimensions fall back to auto() rather than 0.0 or negative.
        let h = kova_taffy_new();
        assert!(!h.is_null());

        let nan_w = LayoutStyleC { display: 1, width: pts(f32::NAN), height: pts(20.0), ..Default::default() };
        let inf_w = LayoutStyleC { display: 1, width: pts(f32::INFINITY), height: pts(20.0), ..Default::default() };
        let neg_pts = LayoutStyleC { display: 1, width: pts(-50.0), height: pts(20.0), ..Default::default() };
        let neg_pct = LayoutStyleC { display: 1, width: pct(-0.25), height: pts(20.0), ..Default::default() };
        let bad_bounds = LayoutStyleC {
            display: 1,
            width: pts(90.0),
            height: pts(20.0),
            min_width: pts(-30.0),
            max_width: pts(f32::NAN),
            min_height: pct(-0.5),
            max_height: pts(f32::INFINITY),
            ..Default::default()
        };
        let valid_pct = LayoutStyleC { display: 1, width: pct(0.5), height: pts(0.0), ..Default::default() };

        assert_eq!(kova_taffy_new_leaf(h, 2, &nan_w), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 3, &inf_w), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 4, &neg_pts), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 5, &neg_pct), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 6, &bad_bounds), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 7, &valid_pct), KOVA_TAFFY_OK);

        let root = LayoutStyleC { display: 1, width: pts(200.0), height: pts(200.0), ..Default::default() };
        let kids = [2u64, 3, 4, 5, 6, 7];
        assert_eq!(kova_taffy_new_with_children(h, 1, &root, kids.as_ptr(), kids.len()), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_compute_layout(h, 1, 200.0, 200.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);

        // Block children with auto width stretch to parent width (200.0).
        for id in 2u64..=5 {
            let mut b = LayoutBoxC::default();
            assert_eq!(kova_taffy_get_layout_box(h, id, &mut b), KOVA_TAFFY_OK);
            assert_eq!((b.width, b.height), (200.0, 20.0));
        }

        // Invalid min/max bounds fall back to auto() instead of clamping to 0.0.
        let mut b6 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 6, &mut b6), KOVA_TAFFY_OK);
        assert_eq!((b6.width, b6.height), (90.0, 20.0));

        // Valid 50% width and 0.0 height remain preserved.
        let mut b7 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 7, &mut b7), KOVA_TAFFY_OK);
        assert_eq!((b7.width, b7.height), (100.0, 0.0));

        kova_taffy_free(h);
    }

    #[test]
    fn set_visible_preserves_other_flags_and_z_index() {
        let h = kova_taffy_new();
        assert!(!h.is_null());

        assert_eq!(kova_taffy_set_visible(std::ptr::null_mut(), 1, 1), KOVA_TAFFY_ERR_NULL);
        assert_eq!(kova_taffy_set_visible(h, 999, 1), KOVA_TAFFY_ERR_NOT_FOUND);

        let leaf = LayoutStyleC { display: 1, width: pts(80.0), height: pts(40.0), ..Default::default() };
        let hidden_leaf = LayoutStyleC { display: 0, width: pts(50.0), height: pts(30.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 2, &leaf), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_new_leaf(h, 3, &hidden_leaf), KOVA_TAFFY_OK);

        let root = LayoutStyleC { display: 1, width: pts(200.0), height: pts(120.0), ..Default::default() };
        let kids = [2u64, 3];
        assert_eq!(kova_taffy_new_with_children(h, 1, &root, kids.as_ptr(), kids.len()), KOVA_TAFFY_OK);

        let extra_flags: u32 = KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN | 4 | (1 << 8);
        assert_eq!(
            kova_taffy_set_node_meta(h, 2, KOVA_TAFFY_BOX_FLAG_VISIBLE | extra_flags, 33),
            KOVA_TAFFY_OK
        );
        assert_eq!(kova_taffy_set_node_meta(h, 3, extra_flags, -12), KOVA_TAFFY_OK);

        // Hide node 2: only VISIBLE bit should be cleared.
        assert_eq!(kova_taffy_set_visible(h, 2, 0), KOVA_TAFFY_OK);
        // Attempt to show Display::None node 3: build_box must still clear VISIBLE.
        assert_eq!(kova_taffy_set_visible(h, 3, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_compute_layout(h, 1, 200.0, 120.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);

        let mut b2 = LayoutBoxC::default();
        let mut b3 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 3, &mut b3), KOVA_TAFFY_OK);
        assert_eq!(b2.flags, extra_flags);
        assert_eq!(b2.flags & KOVA_TAFFY_BOX_FLAG_VISIBLE, 0);
        assert_eq!(b2.z_index, 33);
        assert_eq!(b3.flags, extra_flags);
        assert_eq!(b3.flags & KOVA_TAFFY_BOX_FLAG_VISIBLE, 0);
        assert_eq!(b3.z_index, -12);

        // Show node 2 again: only VISIBLE bit is set; all other flags and z_index preserved.
        assert_eq!(kova_taffy_set_visible(h, 2, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(b2.flags, KOVA_TAFFY_BOX_FLAG_VISIBLE | extra_flags);
        assert_eq!(b2.z_index, 33);

        // Full set_node_meta still overwrites flags and z_index.
        assert_eq!(kova_taffy_set_node_meta(h, 2, KOVA_TAFFY_BOX_FLAG_VISIBLE, -4), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b2), KOVA_TAFFY_OK);
        assert_eq!(b2.flags, KOVA_TAFFY_BOX_FLAG_VISIBLE);
        assert_eq!(b2.z_index, -4);

        kova_taffy_free(h);
    }

    #[test]
    fn remove_node_cleans_all_maps_and_allows_clean_reinsertion() {
        assert_eq!(kova_taffy_remove_node(std::ptr::null_mut(), 1), KOVA_TAFFY_ERR_NULL);
        assert_eq!(kova_taffy_node_count(std::ptr::null_mut()), 0);

        let h = kova_taffy_new();
        assert!(!h.is_null());
        assert_eq!(kova_taffy_node_count(h), 0);
        assert_eq!(kova_taffy_remove_node(h, 42), KOVA_TAFFY_ERR_NOT_FOUND);

        let leaf = LayoutStyleC { display: 1, width: pts(60.0), height: pts(30.0), ..Default::default() };
        let container = LayoutStyleC { display: 2, width: pts(200.0), height: pts(100.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 3, &leaf), KOVA_TAFFY_OK);
        let c2 = [3u64];
        assert_eq!(kova_taffy_new_with_children(h, 2, &container, c2.as_ptr(), c2.len()), KOVA_TAFFY_OK);
        let c1 = [2u64];
        assert_eq!(kova_taffy_new_with_children(h, 1, &container, c1.as_ptr(), c1.len()), KOVA_TAFFY_OK);

        assert_eq!(
            kova_taffy_set_node_meta(h, 2, KOVA_TAFFY_BOX_FLAG_CLIPS_CHILDREN | 4, 77),
            KOVA_TAFFY_OK
        );
        assert_eq!(kova_taffy_set_grid_rows(h, 2, 3), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_node_meta(h, 3, KOVA_TAFFY_BOX_FLAG_VISIBLE, 15), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_compute_layout(h, 1, 200.0, 100.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_node_count(h), 3);

        // Removing parent 2 while child 3 still exists detaches 3's parent_of entry and cleans 2's maps.
        assert_eq!(kova_taffy_remove_node(h, 2), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_node_count(h), 2);
        assert_eq!(kova_taffy_remove_node(h, 2), KOVA_TAFFY_ERR_NOT_FOUND);
        assert_eq!(kova_taffy_mark_dirty(h, 2), KOVA_TAFFY_ERR_NOT_FOUND);
        let mut b = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b), KOVA_TAFFY_ERR_NOT_FOUND);
        assert_eq!(kova_taffy_compute_layout(h, 2, 200.0, 100.0, None, std::ptr::null_mut()), KOVA_TAFFY_ERR_NOT_FOUND);

        unsafe {
            let handle = &*h;
            assert!(!handle.id_to_node.contains_key(&2));
            assert_eq!(handle.id_to_node.len(), 2);
            assert_eq!(handle.node_to_id.len(), 2);
            assert!(!handle.parent_of.contains_key(&2));
            assert!(!handle.parent_of.contains_key(&3));
            assert!(!handle.meta.contains_key(&2));
        }

        // Remove remaining child 3.
        assert_eq!(kova_taffy_remove_node(h, 3), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_node_count(h), 1);
        assert_eq!(kova_taffy_get_layout_box(h, 3, &mut b), KOVA_TAFFY_ERR_NOT_FOUND);

        unsafe {
            let handle = &*h;
            assert_eq!(handle.id_to_node.len(), 1);
            assert_eq!(handle.node_to_id.len(), 1);
            assert!(handle.parent_of.is_empty());
            assert_eq!(handle.meta.len(), 1);
        }

        // Re-inserting node 2 must start with fresh default metadata (no stale flags/z_index).
        assert_eq!(kova_taffy_new_leaf(h, 2, &leaf), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_set_children(h, 1, c1.as_ptr(), c1.len()), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_compute_layout(h, 1, 200.0, 100.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_get_layout_box(h, 2, &mut b), KOVA_TAFFY_OK);
        assert_eq!(b.flags, KOVA_TAFFY_BOX_FLAG_VISIBLE);
        assert_eq!(b.z_index, 0);

        // Removing root and remaining node leaves the handle completely empty.
        assert_eq!(kova_taffy_remove_node(h, 2), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_remove_node(h, 1), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_node_count(h), 0);
        assert_eq!(kova_taffy_collect_snapshot(h, 1, std::ptr::null_mut(), 0), 0);
        unsafe {
            let handle = &*h;
            assert!(handle.id_to_node.is_empty());
            assert!(handle.node_to_id.is_empty());
            assert!(handle.parent_of.is_empty());
            assert!(handle.meta.is_empty());
        }

        kova_taffy_free(h);
    }

    #[test]
    fn remove_node_dynamic_list_churn_keeps_node_count_bounded() {
        let h = kova_taffy_new();
        assert!(!h.is_null());

        let root = LayoutStyleC { display: 2, flex_dir: 1, width: pts(300.0), height: pts(400.0), ..Default::default() };
        let item = LayoutStyleC { display: 1, width: pts(280.0), height: pts(24.0), ..Default::default() };
        assert_eq!(kova_taffy_new_leaf(h, 1, &root), KOVA_TAFFY_OK);
        assert_eq!(kova_taffy_node_count(h), 1);

        for round in 0u64..10 {
            let base = 100 + round * 10;
            let mut kids = Vec::new();
            for i in 0u64..5 {
                let id = base + i;
                assert_eq!(kova_taffy_new_leaf(h, id, &item), KOVA_TAFFY_OK);
                kids.push(id);
            }
            assert_eq!(kova_taffy_set_children(h, 1, kids.as_ptr(), kids.len()), KOVA_TAFFY_OK);
            assert_eq!(kova_taffy_node_count(h), 6);
            assert_eq!(kova_taffy_compute_layout(h, 1, 300.0, 400.0, None, std::ptr::null_mut()), KOVA_TAFFY_OK);

            // Empty children list + remove all dynamic items.
            assert_eq!(kova_taffy_set_children(h, 1, std::ptr::null(), 0), KOVA_TAFFY_OK);
            for id in kids {
                assert_eq!(kova_taffy_remove_node(h, id), KOVA_TAFFY_OK);
            }
            assert_eq!(kova_taffy_node_count(h), 1);
        }

        kova_taffy_free(h);
    }

    #[test]
    fn set_children_and_upsert_reject_duplicates_and_cycles_atomically() {
        let h = kova_taffy_new();
        assert!(!h.is_null());

        let container = LayoutStyleC {
            display: 2,
            flex_dir: 0,
            width: pts(240.0),
            height: pts(100.0),
            ..Default::default()
        };
        let leaf = LayoutStyleC {
            display: 1,
            width: pts(80.0),
            height: pts(40.0),
            ..Default::default()
        };

        assert_eq!(kova_taffy_new_leaf(h, 3, &leaf), KOVA_TAFFY_OK);
        let c2 = [3u64];
        assert_eq!(
            kova_taffy_new_with_children(h, 2, &container, c2.as_ptr(), c2.len()),
            KOVA_TAFFY_OK
        );
        let c1 = [2u64];
        assert_eq!(
            kova_taffy_new_with_children(h, 1, &container, c1.as_ptr(), c1.len()),
            KOVA_TAFFY_OK
        );
        assert_eq!(kova_taffy_new_leaf(h, 4, &leaf), KOVA_TAFFY_OK);

        // Duplicate child IDs (especially for a node not yet under parent) must fail
        // atomically without triggering Taffy panic or partial mutation.
        let dup = [4u64, 4u64];
        assert_eq!(
            kova_taffy_set_children(h, 1, dup.as_ptr(), dup.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );
        assert_eq!(
            kova_taffy_new_with_children(h, 1, &container, dup.as_ptr(), dup.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );
        assert_eq!(
            kova_taffy_new_with_children(h, 5, &container, dup.as_ptr(), dup.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );
        assert_eq!(kova_taffy_node_count(h), 4);

        // Direct and transitive ancestor cycles must be rejected atomically.
        let cyc_direct = [1u64];
        assert_eq!(
            kova_taffy_set_children(h, 2, cyc_direct.as_ptr(), cyc_direct.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );
        assert_eq!(
            kova_taffy_set_children(h, 3, cyc_direct.as_ptr(), cyc_direct.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );
        assert_eq!(
            kova_taffy_new_with_children(h, 3, &container, cyc_direct.as_ptr(), cyc_direct.len()),
            KOVA_TAFFY_ERR_INVALID_ID
        );

        // Handle remains completely healthy and layout still succeeds with intact parent_of.
        assert_eq!(
            kova_taffy_compute_layout(h, 1, 240.0, 100.0, None, std::ptr::null_mut()),
            KOVA_TAFFY_OK
        );
        let mut b3 = LayoutBoxC::default();
        assert_eq!(kova_taffy_get_layout_box(h, 3, &mut b3), KOVA_TAFFY_OK);
        assert_eq!(b3.parent_id, 2);
        assert!((b3.width - 80.0).abs() < 0.05);
        unsafe {
            let handle = &*h;
            assert_eq!(handle.parent_of.get(&2), Some(&1));
            assert_eq!(handle.parent_of.get(&3), Some(&2));
            assert!(!handle.parent_of.contains_key(&1));
            assert!(!handle.parent_of.contains_key(&4));
        }

        kova_taffy_free(h);
    }
}
