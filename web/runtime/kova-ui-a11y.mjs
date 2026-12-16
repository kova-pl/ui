// The browser owns the platform accessibility connection. A renderer or its
// inspection UI can enable this window's provider explicitly via setActive.
export const MAX_VIRTUAL_AX_NODES = 256
export const VAX_FLAG_CLICKABLE = 1
export const VAX_FLAG_FOCUSED = 2
export const VAX_FLAG_SELECTED = 4
export const VAX_FLAG_DISABLED = 8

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

export function encodeBackendNodeId(nodeId = 0, virtualId = 0) {
  return (BigInt(nodeId >>> 0) << 32n) | BigInt(virtualId >>> 0)
}

export function decodeBackendNodeId(backendNodeId) {
  const id = typeof backendNodeId === "bigint" ? backendNodeId : BigInt(backendNodeId ?? 0)
  return {
    node_id: Number((id >> 32n) & 0xffffffffn),
    virtual_id: Number(id & 0xffffffffn),
  }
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

function project(surface, read, win, budget) {
  if (budget <= 0) return []
  const transform = geometry(surface, win)
  if (!transform) return []
  const result = [], keys = new Set()
  const items = read()
  if (!items || typeof items[Symbol.iterator] !== "function") return []
  for (const descriptor of items) {
    const {
      stable_key, role, heading_level, label = "", value = "", role_description = "",
      bounds_in_surface, node_id, virtual_id, backend_node_id,
      flags = 0, clickable, focused, selected, disabled, focusable,
      policy = "Allow", confirmation_prompt,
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
    if (![label, value, role_description].every(text => typeof text === "string"))
      throw new TypeError("kova: invalid virtual accessibility text")
    if (policy === "Hidden" || role === "None") continue
    const bounds = transform(bounds_in_surface)
    if (!bounds) continue
    const isClickable = Boolean(clickable ?? (flags & VAX_FLAG_CLICKABLE))
    const isFocused = Boolean(focused ?? (flags & VAX_FLAG_FOCUSED))
    const isSelected = Boolean(selected ?? (flags & VAX_FLAG_SELECTED))
    const isDisabled = Boolean(disabled ?? (flags & VAX_FLAG_DISABLED))
    const isFocusable = Boolean(focusable ?? (isClickable || focusableRoles.has(role)))
    const bid = backend_node_id != null
      ? BigInt(backend_node_id)
      : (node_id != null || virtual_id != null ? encodeBackendNodeId(node_id ?? 0, virtual_id ?? 0) : null)
    result.push({
      stable_key, role, heading_level, label, value, role_description, bounds,
      node_id: node_id ?? (bid != null ? decodeBackendNodeId(bid).node_id : null),
      virtual_id: virtual_id ?? (bid != null ? decodeBackendNodeId(bid).virtual_id : null),
      backend_node_id: bid,
      clickable: isClickable, focused: isFocused, selected: isSelected, disabled: isDisabled,
      focusable: isFocusable, policy, confirmation_prompt,
    })
    if (result.length >= budget) break
  }
  return result
}

function setAttrIfChanged(node, attr, next, prev, stats) {
  if (next === prev) return
  if (next == null) node.removeAttribute(attr)
  else node.setAttribute(attr, next)
  stats.domWrites++
}

function updateElement(node, fragment, prev, stats) {
  const {
    stable_key, role, heading_level, label, value, role_description, bounds,
    node_id, virtual_id, backend_node_id, selected, disabled, focusable,
  } = fragment
  const ariaRole = roles.get(role) || null
  const ariaLevel = role === "Heading" ? String(heading_level ?? 2) : null
  const ariaRoleDesc = role_description || null
  const isText = role === "Text" || role === "Paragraph"
  const ariaLabel = isText ? null : (label || value || null)
  const ariaDesc = isText ? null : (value && label ? value : null)
  const textContent = isText ? [label, value].filter(Boolean).join(" ") : ""
  const ariaSelected = selected ? "true" : null
  const ariaDisabled = disabled ? "true" : null
  const tabIndex = focusable ? (disabled ? "-1" : "0") : null
  const bidStr = backend_node_id != null ? backend_node_id.toString() : null
  const hostStr = node_id != null ? String(node_id) : null
  const vidStr = virtual_id != null ? String(virtual_id) : null

  setAttrIfChanged(node, "data-kova-virtual-key", stable_key, prev?.stable_key ?? null, stats)
  setAttrIfChanged(node, "data-kova-backend-id", bidStr, prev?.bidStr ?? null, stats)
  setAttrIfChanged(node, "data-kova-host-id", hostStr, prev?.hostStr ?? null, stats)
  setAttrIfChanged(node, "data-kova-virtual-id", vidStr, prev?.vidStr ?? null, stats)
  setAttrIfChanged(node, "role", ariaRole, prev?.ariaRole ?? null, stats)
  setAttrIfChanged(node, "aria-level", ariaLevel, prev?.ariaLevel ?? null, stats)
  setAttrIfChanged(node, "aria-roledescription", ariaRoleDesc, prev?.ariaRoleDesc ?? null, stats)
  setAttrIfChanged(node, "aria-label", ariaLabel, prev?.ariaLabel ?? null, stats)
  setAttrIfChanged(node, "aria-description", ariaDesc, prev?.ariaDesc ?? null, stats)
  setAttrIfChanged(node, "aria-selected", ariaSelected, prev?.ariaSelected ?? null, stats)
  setAttrIfChanged(node, "aria-disabled", ariaDisabled, prev?.ariaDisabled ?? null, stats)
  setAttrIfChanged(node, "tabindex", tabIndex, prev?.tabIndex ?? null, stats)

  if (!prev || prev.textContent !== textContent) {
    node.textContent = textContent
    stats.domWrites++
  }

  const left = `${bounds.x}px`, top = `${bounds.y}px`, width = `${bounds.w}px`, height = `${bounds.h}px`
  if (!prev) {
    Object.assign(node.style, {position: "absolute", left, top, width, height})
    stats.domWrites++
  } else {
    if (prev.left !== left) { node.style.left = left; stats.domWrites++ }
    if (prev.top !== top) { node.style.top = top; stats.domWrites++ }
    if (prev.width !== width) { node.style.width = width; stats.domWrites++ }
    if (prev.height !== height) { node.style.height = height; stats.domWrites++ }
  }

  return {
    stable_key, bidStr, hostStr, vidStr, ariaRole, ariaLevel, ariaRoleDesc,
    ariaLabel, ariaDesc, ariaSelected, ariaDisabled, tabIndex, textContent,
    left, top, width, height,
  }
}

export function createAccessibilityOverlay(state, options = {}) {
  const root = state.root, document = root.ownerDocument, win = document.defaultView
  const providers = new Map(), elements = new Map(), metaByNode = new WeakMap(), prevByNode = new WeakMap()
  const maxNodes = Math.min(MAX_VIRTUAL_AX_NODES, Math.max(0, Number(options.maxNodes ?? MAX_VIRTUAL_AX_NODES)))
  const stats = {nodeCount: 0, maxNodes, refreshCount: 0, domWrites: 0, skippedRefreshes: 0}
  let active = false, overlay = null, liveRegion = null, frame = null, disposed = false
  let dirty = true, focusedBackendId = null, focusedKey = null
  const rendered = surface => surface === root || root.contains(surface)
  const remove = node => node?.parentNode?.removeChild(node)

  const emitAction = (entry, action) => {
    if (!entry) return false
    const {fragment, surface} = entry
    const bid = fragment.backend_node_id ?? encodeBackendNodeId(fragment.node_id ?? 0, fragment.virtual_id ?? 0)
    options.onAction?.({
      action,
      backend_node_id: bid,
      node_id: fragment.node_id ?? 0,
      virtual_id: fragment.virtual_id ?? 0,
      stable_key: fragment.stable_key,
      fragment,
      surface,
    })
    return true
  }

  const onOverlayClick = event => {
    const entry = metaByNode.get(event.target)
    if (entry && !entry.fragment.disabled) emitAction(entry, "click")
  }

  const onOverlayFocus = event => {
    const entry = metaByNode.get(event.target)
    if (!entry) return
    focusedKey = entry.fragment.stable_key
    focusedBackendId = entry.fragment.backend_node_id
    emitAction(entry, "focus")
    options.onFocusChange?.({
      node: event.target,
      fragment: entry.fragment,
      surface: entry.surface,
      bounds: entry.fragment.bounds,
      backend_node_id: entry.fragment.backend_node_id ?? 0n,
    })
  }

  const schedule = (dirtyTier = 1) => {
    if (!active || disposed) return
    if (dirtyTier === 0 && !dirty) {
      stats.skippedRefreshes++
      return
    }
    dirty = true
    if (frame !== null) return
    frame = win.requestAnimationFrame(() => {
      frame = null
      try { refresh() } catch (error) { state.lastError = error }
    })
  }

  function bindOverlayNode(node) {
    node.scrollIntoView = () => {
      const entry = metaByNode.get(node)
      if (entry) emitAction(entry, "scrollIntoView")
    }
    return node
  }

  function refresh() {
    if (!active || disposed) return []
    dirty = false
    stats.refreshCount++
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
    ordered.sort(([a], [b]) => {
      if (a === b) return 0
      return a.compareDocumentPosition(b) & win.Node.DOCUMENT_POSITION_FOLLOWING ? -1 : 1
    })
    let remaining = maxNodes
    for (const [surface, read] of ordered) {
      const frags = project(surface, read, win, remaining)
      projected.set(surface, frags)
      remaining = Math.max(0, remaining - frags.length)
    }
    if (!overlay) {
      overlay = document.createElement("div")
      overlay.setAttribute("data-kova-accessibility-overlay", "")
      Object.assign(overlay.style, {
        position: "fixed", left: "0", top: "0", width: "0", height: "0",
        pointerEvents: "none", opacity: "0", contain: "layout style size",
      })
      overlay.addEventListener?.("click", onOverlayClick, true)
      overlay.addEventListener?.("focus", onOverlayFocus, true)
      document.body.appendChild(overlay)
    }
    for (const [surface, nodes] of elements) {
      if (projected.has(surface)) continue
      for (const node of nodes.values()) remove(node)
      elements.delete(surface)
    }
    const snapshot = []
    let previous = null
    for (const [surface, fragments] of projected) {
      const old = elements.get(surface) ?? new Map(), next = new Map()
      for (const fragment of fragments) {
        const node = old.get(fragment.stable_key) ?? bindOverlayNode(document.createElement("div"))
        old.delete(fragment.stable_key)
        prevByNode.set(node, updateElement(node, fragment, prevByNode.get(node), stats))
        metaByNode.set(node, {fragment, surface})
        const position = previous ? previous.nextSibling : overlay.firstChild
        if (position !== node) overlay.insertBefore(node, position)
        previous = node
        next.set(fragment.stable_key, node)
        snapshot.push({...fragment, surface_slot: surface.getAttribute("data-kova-node")})
      }
      for (const node of old.values()) remove(node)
      elements.set(surface, next)
    }
    stats.nodeCount = snapshot.length
    return snapshot
  }

  function focusables() {
    const out = []
    for (const [surface, nodes] of elements) {
      for (const node of nodes.values()) {
        const entry = metaByNode.get(node)
        if (entry?.fragment.focusable && !entry.fragment.disabled) {
          out.push({node, fragment: entry.fragment, surface})
        }
      }
    }
    return out
  }

  function findEntry(targetOrKey) {
    for (const [surface, nodes] of elements) {
      if (typeof targetOrKey === "string") {
        const node = nodes.get(targetOrKey)
        if (node) return {node, ...metaByNode.get(node)}
      } else if (typeof targetOrKey === "bigint" || typeof targetOrKey === "number") {
        const bid = BigInt(targetOrKey)
        for (const node of nodes.values()) {
          const entry = metaByNode.get(node)
          if (entry?.fragment.backend_node_id === bid) return {node, ...entry}
        }
      } else if (targetOrKey && metaByNode.has(targetOrKey)) {
        return {node: targetOrKey, ...metaByNode.get(targetOrKey)}
      }
    }
    return null
  }

  function stepFocus(backward = false, {wrap = false, externalBefore = null, externalAfter = null} = {}) {
    if (!active) setActive(true)
    if (dirty || stats.nodeCount === 0) refresh()
    const list = focusables()
    const direction = backward ? "backward" : "forward"
    const exitTo = target => {
      focusedKey = null
      focusedBackendId = null
      target?.focus?.({preventScroll: true})
      return {exited: true, direction, target, backend_node_id: 0n}
    }
    if (list.length === 0) return exitTo(backward ? externalBefore : externalAfter)

    let chosen = null
    if (typeof options.tabStep === "function") {
      const nextId = options.tabStep(backward, wrap)
      if (!nextId || nextId === 0n) return exitTo(backward ? externalBefore : externalAfter)
      chosen = findEntry(BigInt(nextId))
      if (!chosen) return exitTo(backward ? externalBefore : externalAfter)
    } else {
      const activeEl = document.activeElement
      let curIdx = list.findIndex(item => item.node === activeEl || item.fragment.stable_key === focusedKey)
      if (curIdx < 0) {
        chosen = backward ? list[list.length - 1] : list[0]
      } else if (backward) {
        if (curIdx === 0) {
          if (!wrap) return exitTo(externalBefore)
          chosen = list[list.length - 1]
        } else {
          chosen = list[curIdx - 1]
        }
      } else {
        if (curIdx + 1 >= list.length) {
          if (!wrap) return exitTo(externalAfter)
          chosen = list[0]
        } else {
          chosen = list[curIdx + 1]
        }
      }
    }
    focusedKey = chosen.fragment.stable_key
    focusedBackendId = chosen.fragment.backend_node_id ?? 0n
    chosen.node.focus?.({preventScroll: true})
    emitAction(chosen, "focus")
    options.onFocusChange?.({
      node: chosen.node,
      fragment: chosen.fragment,
      surface: chosen.surface,
      bounds: chosen.fragment.bounds,
      backend_node_id: focusedBackendId,
    })
    return {
      exited: false,
      direction,
      node: chosen.node,
      fragment: chosen.fragment,
      bounds: chosen.fragment.bounds,
      backend_node_id: focusedBackendId,
    }
  }

  function handleKeyDown(event, navOptions = {}) {
    if (event?.key !== "Tab") return null
    const res = stepFocus(Boolean(event.shiftKey), navOptions)
    event.preventDefault?.()
    return res
  }

  function announce(message, politeness = "polite") {
    if (!active || disposed || typeof message !== "string" || !message) return false
    if (!overlay) refresh()
    if (!overlay) return false
    if (!liveRegion) {
      liveRegion = document.createElement("div")
      liveRegion.setAttribute("data-kova-aria-live", "")
      liveRegion.setAttribute("aria-atomic", "true")
      overlay.appendChild(liveRegion)
    }
    liveRegion.setAttribute("aria-live", politeness === "assertive" ? "assertive" : "polite")
    liveRegion.textContent = message
    return true
  }

  function setActive(value) {
    if (disposed || active === Boolean(value)) return
    active = Boolean(value)
    if (active) {
      dirty = true
      win.addEventListener("scroll", schedule, true)
      win.addEventListener("resize", schedule)
    } else {
      win.removeEventListener("scroll", schedule, true)
      win.removeEventListener("resize", schedule)
      if (frame !== null) win.cancelAnimationFrame(frame)
      frame = null
      overlay?.removeEventListener?.("click", onOverlayClick, true)
      overlay?.removeEventListener?.("focus", onOverlayFocus, true)
      remove(overlay)
      overlay = null
      liveRegion = null
      elements.clear()
      stats.nodeCount = 0
      focusedKey = null
      focusedBackendId = null
    }
    options.onActivity?.(active)
  }

  const manager = {
    get active() { return active },
    get overlay() { return overlay },
    get stats() { return {...stats} },
    attach(surface, read) {
      if (disposed || !rendered(surface) || !["A", "CANVAS", "DIV"].includes(surface.tagName) ||
          typeof read !== "function") throw new TypeError("kova: virtual accessibility requires a Canvas or View")
      providers.set(surface, read)
      schedule(1)
      return () => {
        if (providers.get(surface) !== read) return
        providers.delete(surface)
        schedule(1)
      }
    },
    setActive(value) {
      setActive(value)
      if (active) refresh()
    },
    snapshot() {
      setActive(true)
      dirty = true
      return refresh()
    },
    markDirty(tier = 1) { schedule(tier) },
    focusables,
    stepFocus,
    handleKeyDown,
    dispatchAction(targetOrKey, action) {
      const entry = findEntry(targetOrKey)
      return entry ? emitAction(entry, action) : false
    },
    announce,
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

export function createDrawnAgentAdapter({
  getNodes,
  dispatch,
  isHumanEditing = () => false,
  commands = () => ({commands: []}),
} = {}) {
  if (typeof getNodes !== "function" || typeof dispatch !== "function") {
    throw new TypeError("kova: drawn agent adapter requires getNodes and dispatch functions")
  }
  const visibleNodes = () => getNodes().filter(n => (n.policy ?? n.policy_kind ?? "Allow") !== "Hidden")
  const allNodes = () => getNodes()
  const refOf = n => n.ref ?? n.stable_key
  const byRef = ref => allNodes().find(n => refOf(n) === ref || n.stable_key === ref)

  return {
    isHumanEditing,
    commands,
    isLive(ref) {
      const node = byRef(ref)
      return Boolean(node && (node.policy ?? node.policy_kind ?? "Allow") !== "Hidden")
    },
    snapshot() {
      return visibleNodes().map(n => ({
        ref: refOf(n),
        stable_key: n.stable_key,
        node_id: n.node_id ?? 0,
        virtual_id: n.virtual_id ?? 0,
        backend_node_id: n.backend_node_id != null
          ? n.backend_node_id.toString()
          : encodeBackendNodeId(n.node_id ?? 0, n.virtual_id ?? 0).toString(),
        role: n.role,
        label: n.label ?? "",
        value: n.value ?? "",
        policy: n.policy ?? n.policy_kind ?? "Allow",
        bounds: n.bounds ?? n.bounds_in_surface,
      }))
    },
    query(request = {}) {
      const text = (request.text ?? "").toLowerCase()
      const kind = (request.kind ?? "").toLowerCase()
      const within = (request.within ?? "").toLowerCase()
      const from = Number.isInteger(request.from) && request.from > 0 ? request.from : 0
      const matched = visibleNodes().filter(n => {
        if (text) {
          const hay = `${n.label ?? ""} ${n.value ?? ""} ${n.stable_key ?? ""}`.toLowerCase()
          if (!hay.includes(text)) return false
        }
        if (kind && (n.role ?? "").toLowerCase() !== kind) return false
        if (within && !(n.within ?? n.surface_slot ?? "").toLowerCase().includes(within)) return false
        return true
      })
      return {
        ok: true,
        entries: matched.slice(from).map(n => ({
          ref: refOf(n),
          stable_key: n.stable_key,
          role: n.role,
          label: n.label ?? "",
          value: n.value ?? "",
          backend_node_id: n.backend_node_id != null
            ? n.backend_node_id.toString()
            : encodeBackendNodeId(n.node_id ?? 0, n.virtual_id ?? 0).toString(),
          bounds: n.bounds ?? n.bounds_in_surface,
        })),
      }
    },
    prepareAct(request) {
      const steps = []
      for (const [index, step] of request.steps.entries()) {
        const node = byRef(step.ref)
        if (!node) return {failed_step: {index, code: "stale_ref"}}
        const policy_kind = node.policy ?? node.policy_kind ?? "Allow"
        const backend_node_id = node.backend_node_id != null
          ? BigInt(node.backend_node_id)
          : encodeBackendNodeId(node.node_id ?? 0, node.virtual_id ?? 0)
        steps.push({
          ref: refOf(node),
          policy_kind,
          confirmation_prompt: node.confirmation_prompt,
          commit(meta) {
            const live = byRef(step.ref)
            if (!live) return {code: "stale_ref"}
            if ((live.policy ?? live.policy_kind ?? "Allow") === "Hidden") return {code: "target_not_found"}
            if ((live.policy ?? live.policy_kind ?? "Allow") === "Deny") return {code: "policy_denied"}
            return dispatch({
              ref: refOf(live),
              action: step.action,
              args: step.args,
              backend_node_id,
              node_id: live.node_id ?? 0,
              virtual_id: live.virtual_id ?? 0,
              node: live,
              meta,
            }) ?? {}
          },
        })
      }
      return {steps}
    },
  }
}

