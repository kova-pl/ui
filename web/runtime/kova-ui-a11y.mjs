// The browser owns the platform accessibility connection. A renderer or its
// inspection UI can enable this window's provider explicitly via setActive.
const roles = new Map(Object.entries({
  None: "", Group: "group", Heading: "heading", Text: "", Button: "button",
  Link: "link", Image: "img", List: "list", ListItem: "listitem", Option: "option",
  TextBox: "textbox", Dialog: "dialog", Status: "status", Menu: "menu", MenuItem: "menuitem",
  TabList: "tablist", Tab: "tab", TabPanel: "tabpanel", Tree: "tree", TreeItem: "treeitem",
  Table: "table", Row: "row", Cell: "cell", ColumnHeader: "columnheader",
  Separator: "separator", Paragraph: "paragraph",
}))

const focusableRoles = new Set([
  "Button", "Link", "ListItem", "Option", "TextBox", "MenuItem", "Tab", "TreeItem",
])

const clickableRoles = new Set([
  "Button", "Link", "ListItem", "Option", "MenuItem", "Tab", "TreeItem",
])

export const MAX_VIRTUAL_AX_NODES = 256
export const DIRTY_NONE = 0
export const DIRTY_COMPOSITE = 1
export const DIRTY_PAINT = 2
export const DIRTY_LAYOUT = 4
export const DIRTY_TREE = 8

export const VAX_FLAG_CLICKABLE = 1
export const VAX_FLAG_FOCUSED = 2
export const VAX_FLAG_SELECTED = 4
export const VAX_FLAG_DISABLED = 8
export const VAX_POLICY_SHIFT = 4
export const VAX_POLICY_MASK = 48

const POLICY_NAMES = ["Allow", "Confirm", "Deny", "Hidden"]

export function encodeVirtualAxBackendId(nodeId, virtualId) {
  const hi = BigInt((Number(nodeId) || 0) >>> 0)
  const lo = BigInt((Number(virtualId) || 0) >>> 0)
  return (hi << 32n) | lo
}

export function decodeVirtualAxBackendId(backendId) {
  const value = typeof backendId === "bigint" ? backendId : BigInt(backendId ?? 0)
  return {
    node_id: Number((value >> 32n) & 0xffffffffn),
    virtual_id: Number(value & 0xffffffffn),
  }
}

export function decodeVirtualAxPolicy(flags) {
  const code = ((Number(flags) || 0) & VAX_POLICY_MASK) >> VAX_POLICY_SHIFT
  return POLICY_NAMES[code] ?? "Allow"
}

function normalizePolicy(descriptor) {
  const raw = descriptor.policy_kind ?? descriptor.policy ?? descriptor.agent_policy
  if (typeof raw === "string" && POLICY_NAMES.includes(raw)) return raw
  if (typeof descriptor.flags === "number") return decodeVirtualAxPolicy(descriptor.flags)
  return "Allow"
}

function makeScopedKey(surfaceId, stableKey) {
  return `${surfaceId}::${stableKey}`
}

function canPerformAction(fragment, action) {
  if (!fragment || typeof action !== "string" || !action) return false
  if (action === "scrollIntoView" || action === "expect") return true
  if (fragment.disabled) return false
  if (action === "focus") return Boolean(fragment.focusable)
  if (action === "click" || action === "activate" || action === "press") {
    return Boolean(fragment.clickable)
  }
  return true
}

function localRect(rect, {a, b, c, d}, tx = 0, ty = 0) {
  const x = a * rect.x + c * rect.y + tx, y = b * rect.x + d * rect.y + ty
  const dx = a * rect.w, dy = c * rect.h, ux = b * rect.w, uy = d * rect.h
  return {
    left: x + Math.min(0, dx, dy, dx + dy), right: x + Math.max(0, dx, dy, dx + dy),
    top: y + Math.min(0, ux, uy, ux + uy), bottom: y + Math.max(0, ux, uy, ux + uy),
  }
}

function clipTo(rect, clip, x = true, y = true) {
  if (x) {
    rect.left = Math.max(rect.left, clip.left)
    rect.right = Math.min(rect.right, clip.right)
  }
  if (y) {
    rect.top = Math.max(rect.top, clip.top)
    rect.bottom = Math.min(rect.bottom, clip.bottom)
  }
  return rect
}

function geometry(surface, win) {
  const surfaceRect = surface.getBoundingClientRect()
  const {left, top, right, bottom} = surfaceRect
  const clip = clipTo({left, top, right, bottom}, {left: 0, top: 0, right: win.innerWidth, bottom: win.innerHeight})
  let matrix = {a: 1, b: 0, c: 0, d: 1}
  for (let node = surface; node; node = node.parentElement) {
    const style = win.getComputedStyle(node)
    if (style.display === "none" || style.visibility === "hidden" || Number(style.opacity) === 0 ||
        node.getAttribute("aria-hidden") === "true" || node.hasAttribute("inert")) return null
    if (style.transform && style.transform !== "none") {
      const {a, b, c, d, is2D} = new win.DOMMatrixReadOnly(style.transform)
      if (!is2D) return null
      matrix = {
        a: a * matrix.a + c * matrix.b, b: b * matrix.a + d * matrix.b,
        c: a * matrix.c + c * matrix.d, d: b * matrix.c + d * matrix.d,
      }
    }
    if (node === surface) continue
    const clipsX = style.overflowX !== "visible", clipsY = style.overflowY !== "visible"
    if (clipsX || clipsY) clipTo(clip, node.getBoundingClientRect(), clipsX, clipsY)
  }
  if (clip.left >= clip.right || clip.top >= clip.bottom) return null
  const local = localRect({x: 0, y: 0, w: surface.offsetWidth, h: surface.offsetHeight}, matrix)
  const tx = surfaceRect.left - local.left, ty = surfaceRect.top - local.top
  return bounds => {
    const {left, top, right, bottom} = clipTo(localRect(bounds, matrix, tx, ty), clip)
    if (right > left && bottom > top) return {x: left, y: top, w: right - left, h: bottom - top}
    return null
  }
}

function project(surface, read, win, remainingBudget) {
  const transform = geometry(surface, win)
  if (!transform || remainingBudget <= 0) return []
  const result = [], keys = new Set()
  for (const descriptor of read()) {
    const {
      stable_key, role, heading_level, label = "", value = "", role_description = "",
      bounds_in_surface, badge = "", flags = 0, confirmation_prompt = "",
    } = descriptor
    if (typeof stable_key !== "string" || !stable_key || keys.has(stable_key) || !roles.has(role))
      throw new TypeError("kova: invalid virtual accessibility key or role")
    keys.add(stable_key)
    if (heading_level != null && (role !== "Heading" || !Number.isInteger(heading_level) ||
        heading_level < 1 || heading_level > 6))
      throw new TypeError("kova: invalid virtual accessibility heading level")
    const {x, y, w, h} = bounds_in_surface
    if (![x, y, w, h].every(Number.isFinite) || w < 0 || h < 0)
      throw new TypeError("kova: invalid virtual accessibility bounds")
    if (![label, value, role_description, badge].every(text => typeof text === "string"))
      throw new TypeError("kova: invalid virtual accessibility text")
    const bounds = transform(bounds_in_surface)
    if (!bounds || role === "None") continue

    let backend_node_id = null
    let node_id = descriptor.node_id ?? null
    let virtual_id = descriptor.virtual_id ?? null
    if (descriptor.backend_node_id != null) {
      backend_node_id = typeof descriptor.backend_node_id === "bigint"
        ? descriptor.backend_node_id
        : BigInt(descriptor.backend_node_id)
      const decoded = decodeVirtualAxBackendId(backend_node_id)
      if (node_id == null) node_id = decoded.node_id
      if (virtual_id == null) virtual_id = decoded.virtual_id
    } else if (node_id != null || virtual_id != null) {
      node_id = (Number(node_id) || 0) >>> 0
      virtual_id = (Number(virtual_id) || 0) >>> 0
      backend_node_id = encodeVirtualAxBackendId(node_id, virtual_id)
    }

    const numFlags = Number(flags) || 0
    const disabled = Boolean(descriptor.disabled || (numFlags & VAX_FLAG_DISABLED))
    const clickable = !disabled && Boolean(
      descriptor.clickable ?? ((numFlags & VAX_FLAG_CLICKABLE) !== 0 || clickableRoles.has(role)),
    )
    const focused = Boolean(descriptor.focused || (numFlags & VAX_FLAG_FOCUSED))
    const selected = Boolean(descriptor.selected || (numFlags & VAX_FLAG_SELECTED))
    const focusable = !disabled && Boolean(
      descriptor.focusable ?? (clickable || focused || focusableRoles.has(role)),
    )
    const policy_kind = normalizePolicy(descriptor)

    result.push({
      stable_key, role, heading_level, label, value, badge, role_description, bounds,
      node_id, virtual_id, backend_node_id, clickable, focused, selected, disabled, focusable,
      policy_kind, confirmation_prompt,
    })
    if (result.length >= remainingBudget) break
  }
  return result
}

function setOrRemoveAttr(node, name, value) {
  if (value === null || value === undefined || value === "") {
    if (node.getAttribute(name) !== null) {
      node.removeAttribute(name)
      return true
    }
    return false
  }
  const str = String(value)
  if (node.getAttribute(name) !== str) {
    node.setAttribute(name, str)
    return true
  }
  return false
}

function updateElement(node, fragment) {
  const {
    stable_key, surface_id, role, heading_level, label, value, badge, role_description, bounds,
    node_id, virtual_id, backend_node_id, selected, disabled, focusable,
  } = fragment
  let mutated = false
  if (setOrRemoveAttr(node, "data-kova-virtual-key", stable_key)) mutated = true
  if (setOrRemoveAttr(node, "data-kova-surface-id", surface_id || null)) mutated = true
  if (setOrRemoveAttr(node, "data-kova-backend-node-id", backend_node_id != null ? backend_node_id.toString() : null)) mutated = true
  if (setOrRemoveAttr(node, "data-kova-node-id", node_id != null ? String(node_id) : null)) mutated = true
  if (setOrRemoveAttr(node, "data-kova-virtual-id", virtual_id != null ? String(virtual_id) : null)) mutated = true
  if (setOrRemoveAttr(node, "data-kova-badge", badge || null)) mutated = true

  const ariaRole = roles.get(role)
  if (setOrRemoveAttr(node, "role", ariaRole || null)) mutated = true
  if (setOrRemoveAttr(node, "aria-level", role === "Heading" ? String(heading_level ?? 2) : null)) mutated = true
  if (setOrRemoveAttr(node, "aria-roledescription", role_description || null)) mutated = true
  if (setOrRemoveAttr(node, "aria-selected", selected ? "true" : null)) mutated = true
  if (setOrRemoveAttr(node, "aria-disabled", disabled ? "true" : null)) mutated = true
  if (setOrRemoveAttr(node, "tabindex", focusable ? "0" : null)) mutated = true

  const desc = [value, badge].filter(Boolean).join(" ")
  if (role === "Text" || role === "Paragraph") {
    if (setOrRemoveAttr(node, "aria-label", null)) mutated = true
    if (setOrRemoveAttr(node, "aria-description", null)) mutated = true
    const text = [label, desc].filter(Boolean).join(" ")
    if (node.textContent !== text) {
      node.textContent = text
      mutated = true
    }
  } else {
    const primaryLabel = label || desc
    const secondaryDesc = label && desc ? desc : null
    if (setOrRemoveAttr(node, "aria-label", primaryLabel || null)) mutated = true
    if (setOrRemoveAttr(node, "aria-description", secondaryDesc)) mutated = true
    if (node.textContent !== "") {
      node.textContent = ""
      mutated = true
    }
  }

  const nextLeft = `${bounds.x}px`, nextTop = `${bounds.y}px`
  const nextWidth = `${bounds.w}px`, nextHeight = `${bounds.h}px`
  if (node.style.position !== "absolute") { node.style.position = "absolute"; mutated = true }
  if (node.style.left !== nextLeft) { node.style.left = nextLeft; mutated = true }
  if (node.style.top !== nextTop) { node.style.top = nextTop; mutated = true }
  if (node.style.width !== nextWidth) { node.style.width = nextWidth; mutated = true }
  if (node.style.height !== nextHeight) { node.style.height = nextHeight; mutated = true }
  return mutated
}

function isNativeFocusable(el, overlay) {
  if (!el || el.nodeType !== 1 || el === overlay) return false
  if (overlay && overlay.contains && overlay.contains(el)) return false
  if (el.hasAttribute?.("disabled") || el.hasAttribute?.("inert") || el.getAttribute?.("aria-hidden") === "true") return false
  const tag = el.tagName
  if (tag === "BUTTON" || tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT") return true
  if (tag === "A" && el.getAttribute?.("href") != null) return true
  const ti = el.getAttribute?.("tabindex")
  if (ti !== null && ti !== undefined && Number(ti) >= 0) return true
  return false
}

function collectOrderedNativeControls(root, overlay) {
  const out = []
  const visit = node => {
    if (!node || node === overlay) return
    if (node.nodeType === 1 && isNativeFocusable(node, overlay)) out.push(node)
    const children = node.childNodes ?? []
    for (const child of children) visit(child)
  }
  visit(root)
  return out
}

function docOrderCompare(a, b, win) {
  if (a === b) return 0
  if (typeof a.compareDocumentPosition === "function") {
    return (a.compareDocumentPosition(b) & (win.Node?.DOCUMENT_POSITION_FOLLOWING ?? 4)) ? -1 : 1
  }
  return 0
}

function isImeProxyElement(el) {
  return Boolean(el?.getAttribute?.("data-kova-ime-proxy") === "true")
}

function focusElement(el, document) {
  if (!el) return
  if (typeof el.focus === "function") el.focus()
  try {
    if (document && document.activeElement !== el) document.activeElement = el
  } catch {
    // Real browser document.activeElement is read-only; el.focus() handles it.
  }
}

export function createAccessibilityOverlay(state, options = {}) {
  const root = state.root, document = root.ownerDocument, win = document.defaultView
  const providers = new Map(), elements = new Map()
  const surfaceIds = new WeakMap()
  const nodeMeta = new WeakMap(), nodeInstanceIds = new WeakMap()
  const scopedEntries = new Map(), byStableKey = new Map()
  const maxNodes = Math.max(1, Math.min(MAX_VIRTUAL_AX_NODES, Number(options.maxNodes) || MAX_VIRTUAL_AX_NODES))
  let nextSurfaceSeq = 0, nextNodeInstanceSeq = 0
  let active = false, overlay = null, frame = null, disposed = false
  let focusedScopedKey = null, focusedDomSynced = false, focusedBySemantic = false
  let lastReportedFocusedKey = null, hasReportedFocusSnapshot = false
  let programmaticFocusNode = null
  let lastViewportSignature = undefined
  let lastSnapshot = []
  const metrics = {
    refreshCount: 0,
    skippedCompositeCount: 0,
    domCreations: 0,
    domMutations: 0,
    domRemovals: 0,
  }

  const getSurfaceId = surface => {
    let id = surfaceIds.get(surface)
    if (!id) {
      id = `s${++nextSurfaceSeq}`
      surfaceIds.set(surface, id)
    }
    return id
  }

  const rendered = surface => surface === root || root.contains(surface)
  const remove = node => {
    if (!node) return
    nodeMeta.delete(node)
    if (document.activeElement === node) {
      programmaticFocusNode = node
      try {
        node.blur?.()
        try {
          if (document.activeElement === node) document.activeElement = document.body ?? null
        } catch {
          // Real browser clears activeElement on DOM removal.
        }
      } finally {
        programmaticFocusNode = null
      }
    }
    node.parentNode?.removeChild(node)
  }
  const schedule = () => {
    if (!active || disposed || frame !== null) return
    frame = win.requestAnimationFrame(() => {
      frame = null
      try { refresh() } catch (error) { state.lastError = error }
    })
  }

  function syncSnapshotFocusedFlags() {
    for (const record of scopedEntries.values()) {
      record.fragment.focused = record.fragment.scoped_key === focusedScopedKey
    }
  }

  function clearVirtualFocus({ notify = true, tabStepBackward = undefined } = {}) {
    const hadFocus = focusedScopedKey !== null
    focusedScopedKey = null
    focusedDomSynced = false
    focusedBySemantic = false
    const activeEl = document.activeElement
    if (overlay && activeEl && overlay.contains?.(activeEl)) {
      programmaticFocusNode = activeEl
      try {
        activeEl.blur?.()
        try {
          if (document.activeElement === activeEl) document.activeElement = document.body ?? null
        } catch {
          // Real browser clears activeElement on blur().
        }
      } finally {
        programmaticFocusNode = null
      }
    }
    syncSnapshotFocusedFlags()
    if (hadFocus && tabStepBackward !== undefined) {
      options.tabStep?.(tabStepBackward, null)
    }
    if (hadFocus && notify) {
      options.onFocusChange?.(null)
    }
    return hadFocus
  }

  function syncFocusWithActiveElement() {
    if (focusedScopedKey === null) return
    const entry = scopedEntries.get(focusedScopedKey)
    if (!entry || !entry.fragment.focusable || entry.fragment.disabled) {
      clearVirtualFocus()
      return
    }
    const activeEl = document.activeElement
    if (!activeEl) {
      if (focusedDomSynced) clearVirtualFocus()
      return
    }
    if (activeEl === entry.node || isImeProxyElement(activeEl)) return
    if (overlay && overlay.contains?.(activeEl)) {
      const otherMeta = nodeMeta.get(activeEl)
      if (otherMeta && otherMeta.focusable && !otherMeta.disabled && scopedEntries.has(otherMeta.scoped_key)) {
        focusedScopedKey = otherMeta.scoped_key
        focusedDomSynced = true
        focusedBySemantic = false
        syncSnapshotFocusedFlags()
        return
      }
    }
    if (focusedDomSynced || activeEl !== document.body) {
      clearVirtualFocus()
    }
  }

  function resolveEntry(target, surface = null) {
    if (target == null) return null
    if (surface) {
      if (typeof target !== "string" || !target) return null
      const sid = surfaceIds.get(surface)
      if (!sid) return null
      return scopedEntries.get(makeScopedKey(sid, target)) ?? null
    }
    if (typeof target === "string") {
      if (!target) return null
      const exact = scopedEntries.get(target)
      if (exact) return exact
      const matches = byStableKey.get(target)
      if (matches && matches.length === 1) return matches[0]
      return null
    }
    if (typeof target === "bigint" || typeof target === "number") {
      const wanted = BigInt(target)
      let match = null
      for (const item of scopedEntries.values()) {
        if (item.fragment.backend_node_id === wanted) {
          if (match) return null
          match = item
        }
      }
      return match
    }
    if (typeof target === "object") {
      if (typeof target.scoped_key === "string") {
        return scopedEntries.get(target.scoped_key) ?? null
      }
      if (target.surface && typeof target.stable_key === "string") {
        return resolveEntry(target.stable_key, target.surface)
      }
    }
    return null
  }

  function emitAction(action, meta, detail = undefined) {
    if (!meta) return false
    const payload = {
      action,
      backend_node_id: meta.backend_node_id,
      node_id: meta.node_id,
      virtual_id: meta.virtual_id,
      stable_key: meta.stable_key,
      scoped_key: meta.scoped_key,
      surface_id: meta.surface_id,
      role: meta.role,
      label: meta.label,
      value: meta.value,
      bounds: meta.bounds,
      surface: meta.surface,
      detail,
    }
    if (typeof options.onAction === "function") options.onAction(payload)
    if (typeof options.dispatchVirtualAction === "function" && meta.backend_node_id != null) {
      return Boolean(options.dispatchVirtualAction(meta.backend_node_id, action, payload))
    }
    return true
  }

  function commitVirtualFocus(entry, { detail = undefined, triggerDomFocus = true, tabStepBackward = undefined } = {}) {
    if (!active || disposed || !entry) return false
    const current = scopedEntries.get(entry.fragment.scoped_key)
    if (!current || current.node !== entry.node) return false
    if (!canPerformAction(current.fragment, "focus")) return false

    const changed = focusedScopedKey !== current.fragment.scoped_key
    focusedScopedKey = current.fragment.scoped_key
    focusedDomSynced = true
    focusedBySemantic = false
    syncSnapshotFocusedFlags()
    if (tabStepBackward !== undefined) {
      options.tabStep?.(tabStepBackward, current.fragment)
    }
    if (triggerDomFocus) {
      programmaticFocusNode = current.node
      try {
        focusElement(current.node, document)
      } finally {
        programmaticFocusNode = null
      }
    }
    if (changed) {
      options.onFocusChange?.(current.fragment)
      return emitAction("focus", current.fragment, detail)
    }
    return true
  }

  function handleExternalFocus(event) {
    if (!active || disposed || focusedScopedKey === null) return
    const target = event?.target ?? document.activeElement
    if (!target) return
    if (programmaticFocusNode && target === programmaticFocusNode) return
    if (isImeProxyElement(target)) return
    if (overlay && overlay.contains?.(target)) return
    clearVirtualFocus()
  }

  function bindOverlayNode(node) {
    node.addEventListener?.("click", () => {
      if (!active || disposed) return
      const meta = nodeMeta.get(node)
      if (!meta || !canPerformAction(meta, "click")) return
      emitAction("click", meta)
    })
    node.addEventListener?.("focus", () => {
      if (!active || disposed || programmaticFocusNode === node) return
      const meta = nodeMeta.get(node)
      if (!meta || !canPerformAction(meta, "focus")) return
      const entry = scopedEntries.get(meta.scoped_key)
      if (!entry || entry.node !== node) return
      commitVirtualFocus(entry, { triggerDomFocus: false })
    })
    node.addEventListener?.("blur", () => {
      if (!active || disposed || programmaticFocusNode) return
      const meta = nodeMeta.get(node)
      if (!meta || focusedScopedKey !== meta.scoped_key) return
      const activeEl = document.activeElement
      if (isImeProxyElement(activeEl)) return
      if (!activeEl || activeEl === node || !overlay || !overlay.contains?.(activeEl)) {
        clearVirtualFocus()
      }
    })
    node.addEventListener?.("kova-scroll-into-view", ev => {
      if (!active || disposed) return
      const meta = nodeMeta.get(node)
      if (!meta || !canPerformAction(meta, "scrollIntoView")) return
      emitAction("scrollIntoView", meta, ev?.detail)
    })
    node.scrollIntoView = arg => {
      if (!active || disposed) return
      const meta = nodeMeta.get(node)
      if (!meta || !canPerformAction(meta, "scrollIntoView")) return
      emitAction("scrollIntoView", meta, arg)
    }
  }

  function refresh() {
    if (!active || disposed) return []
    syncFocusWithActiveElement()
    metrics.refreshCount++
    const sources = new Map(providers)
    if (typeof options.readSurface === "function") {
      const selector = "[data-kova-virtual-accessibility]"
      const add = surface => {
        if (!sources.has(surface)) sources.set(surface,
          () => options.readSurface(surface, surface.getAttribute("data-kova-node")))
      }
      if (root.hasAttribute("data-kova-virtual-accessibility")) add(root)
      for (const surface of root.querySelectorAll(selector)) add(surface)
    }
    const projected = new Map()
    const ordered = [...sources].filter(([surface]) => {
      if (rendered(surface)) return true
      providers.delete(surface)
      return false
    })
    ordered.sort(([a], [b]) => docOrderCompare(a, b, win))
    let remaining = maxNodes
    for (const [surface, read] of ordered) {
      const list = project(surface, read, win, remaining)
      projected.set(surface, list)
      remaining -= list.length
    }
    if (!overlay) {
      overlay = document.createElement("div")
      overlay.setAttribute("data-kova-accessibility-overlay", "")
      Object.assign(overlay.style, {
        position: "fixed", left: "0", top: "0", width: "0", height: "0",
        pointerEvents: "none", opacity: "0", contain: "layout style",
      })
      document.body.appendChild(overlay)
    }
    for (const [surface, nodes] of elements) {
      if (projected.has(surface)) continue
      for (const node of nodes.values()) {
        remove(node)
        metrics.domRemovals++
      }
      elements.delete(surface)
    }
    const snapshot = []
    scopedEntries.clear()
    byStableKey.clear()
    let previous = null
    let reportedFocusedEntry = null
    for (const [surface, fragments] of projected) {
      const surfaceId = getSurfaceId(surface)
      const old = elements.get(surface) ?? new Map(), next = new Map()
      for (const fragment of fragments) {
        let node = old.get(fragment.stable_key)
        let instanceId
        if (!node) {
          node = document.createElement("div")
          instanceId = ++nextNodeInstanceSeq
          nodeInstanceIds.set(node, instanceId)
          bindOverlayNode(node)
          metrics.domCreations++
        } else {
          old.delete(fragment.stable_key)
          instanceId = nodeInstanceIds.get(node)
          if (!instanceId) {
            instanceId = ++nextNodeInstanceSeq
            nodeInstanceIds.set(node, instanceId)
          }
        }
        const scopedKey = makeScopedKey(surfaceId, fragment.stable_key)
        const entry = {
          ...fragment,
          surface_id: surfaceId,
          scoped_key: scopedKey,
          instance_id: instanceId,
          surface_slot: surface.getAttribute("data-kova-node"),
          surface,
        }
        if (updateElement(node, entry)) metrics.domMutations++
        const position = previous ? previous.nextSibling : overlay.firstChild
        if (position !== node) overlay.insertBefore(node, position)
        previous = node
        next.set(fragment.stable_key, node)
        nodeMeta.set(node, entry)
        const record = {node, fragment: entry}
        scopedEntries.set(scopedKey, record)
        let bucket = byStableKey.get(fragment.stable_key)
        if (!bucket) {
          bucket = []
          byStableKey.set(fragment.stable_key, bucket)
        }
        bucket.push(record)
        snapshot.push(entry)
        if (entry.focused && entry.focusable && !entry.disabled && reportedFocusedEntry === null) {
          reportedFocusedEntry = record
        }
      }
      for (const node of old.values()) {
        remove(node)
        metrics.domRemovals++
      }
      elements.set(surface, next)
    }
    const activeEl = document.activeElement
    const isImeProxyFocused = isImeProxyElement(activeEl)
    const isExternalNativeFocused = Boolean(
      activeEl &&
      activeEl !== document.body &&
      activeEl !== document.documentElement &&
      !isImeProxyFocused &&
      !(overlay && overlay.contains?.(activeEl)) &&
      !projected.has(activeEl) &&
      !elements.has(activeEl),
    )
    const nextReportedKey = reportedFocusedEntry ? reportedFocusedEntry.fragment.scoped_key : null
    const semanticFocusChanged = hasReportedFocusSnapshot
      ? (nextReportedKey !== lastReportedFocusedKey)
      : (nextReportedKey !== null && !isExternalNativeFocused)
    lastReportedFocusedKey = nextReportedKey
    hasReportedFocusSnapshot = true

    if (reportedFocusedEntry !== null) {
      if (!(isExternalNativeFocused && !semanticFocusChanged)) {
        const nextKey = reportedFocusedEntry.fragment.scoped_key
        const changed = focusedScopedKey !== nextKey
        const nextDomSynced = !isImeProxyFocused
        const needsDomFocus = nextDomSynced && document.activeElement !== reportedFocusedEntry.node
        if (changed || focusedDomSynced !== nextDomSynced || needsDomFocus) {
          focusedScopedKey = nextKey
          focusedDomSynced = nextDomSynced
          focusedBySemantic = true
          syncSnapshotFocusedFlags()
          if (needsDomFocus) {
            programmaticFocusNode = reportedFocusedEntry.node
            try {
              focusElement(reportedFocusedEntry.node, document)
            } finally {
              programmaticFocusNode = null
            }
          }
          if (changed) {
            options.onFocusChange?.(reportedFocusedEntry.fragment)
          }
        } else {
          focusedBySemantic = true
        }
      }
    } else if (focusedScopedKey !== null && focusedBySemantic) {
      clearVirtualFocus()
    }
    if (focusedScopedKey !== null) {
      const focusedEntry = scopedEntries.get(focusedScopedKey)
      if (!focusedEntry || !focusedEntry.fragment.focusable || focusedEntry.fragment.disabled) {
        clearVirtualFocus()
      }
    }
    syncSnapshotFocusedFlags()
    lastSnapshot = snapshot
    return snapshot
  }

  function buildFocusRing() {
    const scopeRoot = options.focusScopeRoot ?? document.body ?? root
    const natives = collectOrderedNativeControls(scopeRoot, overlay)
    const surfaces = [...elements.keys()].sort((a, b) => docOrderCompare(a, b, win))
    const ring = []
    let ni = 0
    for (const surface of surfaces) {
      while (ni < natives.length && docOrderCompare(natives[ni], surface, win) < 0) {
        ring.push({kind: "native", element: natives[ni]})
        ni++
      }
      if (ni < natives.length && natives[ni] === surface) {
        // The canvas surface itself delegates focus to its virtual focusable children.
        ni++
      }
      const surfaceNodes = elements.get(surface)
      if (surfaceNodes) {
        for (const [key, el] of surfaceNodes) {
          const fragment = nodeMeta.get(el)
          if (fragment && fragment.surface === surface && fragment.focusable && !fragment.disabled) {
            ring.push({kind: "virtual", element: el, fragment, key, scopedKey: fragment.scoped_key})
          }
        }
      }
    }
    while (ni < natives.length) {
      ring.push({kind: "native", element: natives[ni]})
      ni++
    }
    return ring
  }

  function stepFocusWithRing(backward = false, prebuiltRing = null) {
    if (!active || disposed) return null
    syncFocusWithActiveElement()
    const ring = prebuiltRing ?? buildFocusRing()
    if (ring.length === 0) return null
    const activeEl = document.activeElement
    let curIdx = ring.findIndex(item => item.element === activeEl)
    if (curIdx === -1 && focusedScopedKey !== null) {
      curIdx = ring.findIndex(item => item.kind === "virtual" && item.scopedKey === focusedScopedKey)
    }
    if (curIdx === -1 && activeEl && elements.has(activeEl)) {
      // Focus is currently on a canvas element itself; enter its first/last virtual child.
      const surfaceVirtualIndices = []
      for (let i = 0; i < ring.length; i++) {
        if (ring[i].kind === "virtual" && ring[i].fragment.surface === activeEl) surfaceVirtualIndices.push(i)
      }
      if (surfaceVirtualIndices.length > 0) {
        const targetIdx = backward ? surfaceVirtualIndices.at(-1) : surfaceVirtualIndices[0]
        const target = ring[targetIdx]
        const entry = scopedEntries.get(target.scopedKey)
        if (entry && commitVirtualFocus(entry, { triggerDomFocus: true, tabStepBackward: backward })) {
          return target
        }
        return null
      }
    }
    let nextIdx
    if (curIdx === -1) {
      nextIdx = backward ? ring.length - 1 : 0
    } else {
      nextIdx = backward ? curIdx - 1 : curIdx + 1
    }
    // Never trap focus inside the canvas or document boundaries.
    if (nextIdx < 0 || nextIdx >= ring.length) {
      clearVirtualFocus({ tabStepBackward: backward })
      return null
    }
    const target = ring[nextIdx]
    if (target.kind === "virtual") {
      const entry = scopedEntries.get(target.scopedKey)
      if (entry && commitVirtualFocus(entry, { triggerDomFocus: true, tabStepBackward: backward })) {
        return target
      }
      return null
    }
    // Exiting canvas to native DOM control!
    clearVirtualFocus({ tabStepBackward: backward })
    focusElement(target.element, document)
    return target
  }

  function stepFocus(backward = false) {
    return stepFocusWithRing(backward, null)
  }

  function handleKeyDown(event) {
    if (!active || disposed || !event || event.key !== "Tab" ||
        event.altKey || event.ctrlKey || event.metaKey || event.defaultPrevented) return false
    syncFocusWithActiveElement()
    const ring = buildFocusRing()
    if (ring.length === 0) return false
    const activeEl = document.activeElement
    const curIdx = ring.findIndex(item => item.element === activeEl)
    const effectiveIdx = curIdx >= 0
      ? curIdx
      : (focusedScopedKey !== null
          ? ring.findIndex(item => item.kind === "virtual" && item.scopedKey === focusedScopedKey)
          : -1)
    const backward = Boolean(event.shiftKey)
    const onSurfaceWithVirtuals = Boolean(
      activeEl && elements.has(activeEl) &&
      ring.some(item => item.kind === "virtual" && item.fragment.surface === activeEl),
    )
    const inVirtual = effectiveIdx >= 0 && ring[effectiveIdx].kind === "virtual"
    const nextIdx = effectiveIdx >= 0 ? (backward ? effectiveIdx - 1 : effectiveIdx + 1) : -1
    const enteringVirtual = nextIdx >= 0 && nextIdx < ring.length && ring[nextIdx].kind === "virtual"
    if (!onSurfaceWithVirtuals && !inVirtual && !enteringVirtual) return false
    const moved = stepFocusWithRing(backward, ring)
    if (moved) {
      event.preventDefault?.()
      return true
    }
    return false
  }

  function setActive(value) {
    if (disposed || active === Boolean(value)) return
    active = Boolean(value)
    if (active) {
      win.addEventListener("scroll", schedule, true)
      win.addEventListener("resize", schedule)
      win.addEventListener("keydown", handleKeyDown, true)
      win.addEventListener("focus", handleExternalFocus, true)
      document.addEventListener?.("focusin", handleExternalFocus, true)
    } else {
      win.removeEventListener("scroll", schedule, true)
      win.removeEventListener("resize", schedule)
      win.removeEventListener("keydown", handleKeyDown, true)
      win.removeEventListener("focus", handleExternalFocus, true)
      document.removeEventListener?.("focusin", handleExternalFocus, true)
      if (frame !== null) win.cancelAnimationFrame(frame)
      frame = null
      for (const nodes of elements.values()) {
        for (const node of nodes.values()) remove(node)
      }
      remove(overlay)
      overlay = null
      elements.clear()
      scopedEntries.clear()
      byStableKey.clear()
      clearVirtualFocus()
      lastReportedFocusedKey = null
      hasReportedFocusSnapshot = false
      lastViewportSignature = undefined
      lastSnapshot = []
    }
    options.onActivity?.(active)
  }

  const manager = {
    get active() { return active },
    get overlayElement() { return overlay },
    attach(surface, read) {
      if (disposed || !rendered(surface) || !["A", "CANVAS", "DIV"].includes(surface.tagName) ||
          typeof read !== "function") throw new TypeError("kova: virtual accessibility requires a Canvas or View")
      getSurfaceId(surface)
      providers.set(surface, read)
      schedule()
      return () => {
        if (providers.get(surface) !== read) return
        providers.delete(surface)
        schedule()
      }
    },
    setActive(value) {
      setActive(value)
      if (active) refresh()
    },
    snapshot() {
      setActive(true)
      return refresh()
    },
    notifyDirty(dirtyFlags = DIRTY_PAINT, viewportSignature = undefined) {
      if (!active || disposed) return false
      const paintOrHigher = (dirtyFlags & (DIRTY_PAINT | DIRTY_LAYOUT | DIRTY_TREE)) !== 0
      const viewportChanged = viewportSignature !== undefined && viewportSignature !== lastViewportSignature
      if (!paintOrHigher && !viewportChanged) {
        metrics.skippedCompositeCount++
        return false
      }
      if (viewportSignature !== undefined) lastViewportSignature = viewportSignature
      schedule()
      return true
    },
    dispatchSemanticAction(target, action, detail) {
      if (!active || disposed) return false
      const entry = resolveEntry(target)
      if (!entry || !canPerformAction(entry.fragment, action)) return false
      if (action === "focus") {
        return commitVirtualFocus(entry, { detail, triggerDomFocus: true })
      }
      return emitAction(action, entry.fragment, detail)
    },
    getFocusedNode() {
      syncFocusWithActiveElement()
      return focusedScopedKey ? (scopedEntries.get(focusedScopedKey)?.fragment ?? null) : null
    },
    getFocusRect() {
      syncFocusWithActiveElement()
      const focused = focusedScopedKey ? scopedEntries.get(focusedScopedKey)?.fragment : null
      return focused ? {...focused.bounds} : null
    },
    getElementByKey(stableKey, surface = null) {
      return resolveEntry(stableKey, surface)?.node ?? null
    },
    getMetrics() {
      syncFocusWithActiveElement()
      const focused = focusedScopedKey ? (scopedEntries.get(focusedScopedKey)?.fragment ?? null) : null
      return {
        ...metrics,
        nodeCount: scopedEntries.size,
        maxNodes,
        focusedKey: focused?.stable_key ?? null,
        focusedScopedKey,
        focusedSurfaceId: focused?.surface_id ?? null,
      }
    },
    stepFocus,
    handleKeyDown,
    refresh,
    schedule,
    dispose() {
      if (disposed) return
      setActive(false)
      disposed = true
      providers.clear()
    },
  }
  if (options.active) manager.setActive(true)
  return manager
}

function resolveAgentEntry(entries, ref) {
  if (typeof ref !== "string" || !ref) return { entry: null, ambiguous: false }
  for (const item of entries) {
    if (item.scoped_key === ref) return { entry: item, ambiguous: false }
  }
  let match = null
  for (const item of entries) {
    if (item.stable_key === ref) {
      if (match) return { entry: null, ambiguous: true }
      match = item
    }
  }
  return { entry: match, ambiguous: false }
}

function buildConfirmationPrompt(target, action) {
  return target.confirmation_prompt ||
    (target.policy_kind === "Confirm" ? `Confirm ${action} on ${target.label || target.stable_key}` : "")
}

export function createCanvasAgentAdapter(overlayManager, {
  allow,
  isHumanEditing,
  onCommit,
  readValue,
  commands = () => ({commands: []}),
} = {}) {
  const entries = () => overlayManager.snapshot()
  const visibleEntries = () => entries().filter(item => item.policy_kind !== "Hidden")
  const toAgentEntry = item => ({
    ref: item.scoped_key,
    stable_key: item.stable_key,
    surface_id: item.surface_id,
    node_id: item.node_id,
    virtual_id: item.virtual_id,
    backend_node_id: item.backend_node_id != null ? item.backend_node_id.toString() : null,
    role: item.role,
    label: item.label,
    value: item.value,
    badge: item.badge,
    clickable: item.clickable,
    focusable: item.focusable,
    focused: item.focused,
    selected: item.selected,
    disabled: item.disabled,
    policy_kind: item.policy_kind,
    bounds: {...item.bounds},
  })

  return {
    allow,
    isHumanEditing,
    commands,
    isLive(ref) {
      const { entry, ambiguous } = resolveAgentEntry(visibleEntries(), ref)
      return !ambiguous && Boolean(entry)
    },
    snapshot() {
      return {ok: true, entries: visibleEntries().map(toAgentEntry)}
    },
    query(request = {}) {
      const needleText = typeof request.text === "string" ? request.text.toLowerCase() : ""
      const needleKind = typeof request.kind === "string" ? request.kind.toLowerCase() : ""
      const matched = visibleEntries().filter(item => {
        const textOk = !needleText ||
          item.label.toLowerCase().includes(needleText) ||
          item.value.toLowerCase().includes(needleText) ||
          item.badge.toLowerCase().includes(needleText)
        const kindOk = !needleKind || item.role.toLowerCase().includes(needleKind)
        return textOk && kindOk
      })
      return {ok: true, entries: matched.map(toAgentEntry)}
    },
    prepareAct(request) {
      const visible = visibleEntries()
      const steps = []
      for (let i = 0; i < request.steps.length; i++) {
        const step = request.steps[i]
        const { entry: target, ambiguous } = resolveAgentEntry(visible, step.ref)
        if (ambiguous) return {failed_step: {index: i, code: "ambiguous_ref"}}
        if (!target) return {failed_step: {index: i, code: "target_not_found"}}

        const preparedPrompt = buildConfirmationPrompt(target, step.action)
        const prepared = {
          stepRef: step.ref,
          scoped_key: target.scoped_key,
          surface_id: target.surface_id,
          stable_key: target.stable_key,
          instance_id: target.instance_id,
          backend_node_id: target.backend_node_id,
          role: target.role,
          label: target.label,
          policy_kind: target.policy_kind,
          confirmation_prompt: preparedPrompt,
          wasConfirmed: target.policy_kind === "Confirm" || Boolean(target.confirmation_prompt),
        }

        steps.push({
          ref: step.ref,
          policy_kind: target.policy_kind,
          confirmation_prompt: preparedPrompt,
          commit(ctx) {
            const latestAll = entries()
            const latestVisible = latestAll.filter(item => item.policy_kind !== "Hidden")
            const { entry: latest, ambiguous: nowAmbiguous } = resolveAgentEntry(latestVisible, prepared.stepRef)
            if (nowAmbiguous) return {committed: false, code: "ambiguous_ref"}
            if (!latest) {
              const hiddenMatch = latestAll.find(item => item.scoped_key === prepared.scoped_key)
              if (hiddenMatch && hiddenMatch.policy_kind === "Hidden") {
                return {committed: false, code: "target_not_found"}
              }
              return {committed: false, code: "stale_ref"}
            }
            if (
              latest.scoped_key !== prepared.scoped_key ||
              latest.surface_id !== prepared.surface_id ||
              latest.instance_id !== prepared.instance_id ||
              latest.backend_node_id !== prepared.backend_node_id ||
              latest.role !== prepared.role
            ) {
              return {committed: false, code: "stale_ref"}
            }
            if (latest.policy_kind === "Hidden") {
              return {committed: false, code: "target_not_found"}
            }
            if (latest.policy_kind === "Deny") {
              return {committed: false, code: "policy_denied"}
            }
            const latestNeedsConfirm = latest.policy_kind === "Confirm" || Boolean(latest.confirmation_prompt)
            const latestPrompt = buildConfirmationPrompt(latest, step.action)
            if (step.action === "expect") {
              if (latestNeedsConfirm) return {committed: false, code: "approval_denied"}
              const current = typeof readValue === "function"
                ? readValue(latest)
                : (latest.value || latest.badge || latest.label)
              return {committed: false, value: current}
            }
            if (latestNeedsConfirm) {
              if (!prepared.wasConfirmed) {
                return {committed: false, code: "approval_denied"}
              }
              if (latestPrompt !== prepared.confirmation_prompt || latest.label !== prepared.label) {
                return {committed: false, code: "approval_denied"}
              }
            }
            if (!canPerformAction(latest, step.action)) {
              return {committed: false, code: "action_failed"}
            }
            if (typeof onCommit === "function") {
              return onCommit(latest, step, ctx) ?? {committed: true}
            }
            const ok = overlayManager.dispatchSemanticAction(latest.scoped_key, step.action, step.args)
            return ok ? {committed: true} : {committed: false, code: "action_failed"}
          },
        })
      }
      return {steps}
    },
  }
}
