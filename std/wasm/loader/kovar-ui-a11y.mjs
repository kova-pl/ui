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

function project(surface, read, win) {
  const transform = geometry(surface, win)
  if (!transform) return []
  const result = [], keys = new Set()
  for (const descriptor of read()) {
    const {stable_key, role, heading_level, label = "", value = "", role_description = "", bounds_in_surface} = descriptor
    if (typeof stable_key !== "string" || !stable_key || keys.has(stable_key) || !roles.has(role))
      throw new TypeError("kovar: invalid virtual accessibility key or role")
    keys.add(stable_key)
    if (heading_level != null && (role !== "Heading" || !Number.isInteger(heading_level) ||
        heading_level < 1 || heading_level > 6))
      throw new TypeError("kovar: invalid virtual accessibility heading level")
    const {x, y, w, h} = bounds_in_surface
    if (![x, y, w, h].every(Number.isFinite) || w < 0 || h < 0)
      throw new TypeError("kovar: invalid virtual accessibility bounds")
    if (![label, value, role_description].every(text => typeof text === "string"))
      throw new TypeError("kovar: invalid virtual accessibility text")
    const bounds = transform(bounds_in_surface)
    if (bounds && role !== "None") result.push({stable_key, role, heading_level, label, value, role_description, bounds})
  }
  return result
}

function updateElement(node, fragment) {
  const {stable_key, role, heading_level, label, value, role_description, bounds} = fragment
  node.setAttribute("data-kovar-virtual-key", stable_key)
  const ariaRole = roles.get(role)
  if (ariaRole) node.setAttribute("role", ariaRole)
  else node.removeAttribute("role")
  if (role === "Heading") node.setAttribute("aria-level", String(heading_level ?? 2))
  else node.removeAttribute("aria-level")
  if (role_description) node.setAttribute("aria-roledescription", role_description)
  else node.removeAttribute("aria-roledescription")
  if (role === "Text" || role === "Paragraph") {
    node.removeAttribute("aria-label")
    node.removeAttribute("aria-description")
    node.textContent = [label, value].filter(Boolean).join(" ")
  } else {
    if (label || value) node.setAttribute("aria-label", label || value)
    else node.removeAttribute("aria-label")
    if (value && label) node.setAttribute("aria-description", value)
    else node.removeAttribute("aria-description")
    node.textContent = ""
  }
  Object.assign(node.style, {
    position: "absolute", left: `${bounds.x}px`, top: `${bounds.y}px`,
    width: `${bounds.w}px`, height: `${bounds.h}px`,
  })
}

export function createAccessibilityOverlay(state, options = {}) {
  const root = state.root, document = root.ownerDocument, win = document.defaultView
  const providers = new Map(), elements = new Map()
  let active = false, overlay = null, frame = null, disposed = false
  const rendered = surface => surface === root || root.contains(surface)
  const remove = node => node?.parentNode?.removeChild(node)
  const schedule = () => {
    if (!active || frame !== null) return
    frame = win.requestAnimationFrame(() => {
      frame = null
      try { refresh() } catch (error) { state.lastError = error }
    })
  }

  function refresh() {
    if (!active || disposed) return []
    const sources = new Map(providers)
    if (typeof options.readSurface === "function") {
      const selector = "[data-kovar-virtual-accessibility]"
      const add = surface => {
        if (!sources.has(surface)) sources.set(surface,
          () => options.readSurface(surface, surface.getAttribute("data-kovar-node")))
      }
      if (root.hasAttribute("data-kovar-virtual-accessibility")) add(root)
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
    for (const [surface, read] of ordered) projected.set(surface, project(surface, read, win))
    if (!overlay) {
      overlay = document.createElement("div")
      overlay.setAttribute("data-kovar-accessibility-overlay", "")
      Object.assign(overlay.style, {position: "fixed", left: "0", top: "0", width: "0", height: "0",
        pointerEvents: "none", opacity: "0"})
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
        const node = old.get(fragment.stable_key) ?? document.createElement("div")
        old.delete(fragment.stable_key)
        updateElement(node, fragment)
        const position = previous ? previous.nextSibling : overlay.firstChild
        if (position !== node) overlay.insertBefore(node, position)
        previous = node
        next.set(fragment.stable_key, node)
        snapshot.push({...fragment, surface_slot: surface.getAttribute("data-kovar-node")})
      }
      for (const node of old.values()) remove(node)
      elements.set(surface, next)
    }
    return snapshot
  }

  function setActive(value) {
    if (disposed || active === Boolean(value)) return
    active = Boolean(value)
    if (active) {
      win.addEventListener("scroll", schedule, true)
      win.addEventListener("resize", schedule)
    } else {
      win.removeEventListener("scroll", schedule, true)
      win.removeEventListener("resize", schedule)
      if (frame !== null) win.cancelAnimationFrame(frame)
      frame = null
      remove(overlay)
      overlay = null
      elements.clear()
    }
    options.onActivity?.(active)
  }

  const manager = {
    get active() { return active },
    attach(surface, read) {
      if (disposed || !rendered(surface) || !["A", "CANVAS", "DIV"].includes(surface.tagName) ||
          typeof read !== "function") throw new TypeError("kovar: virtual accessibility requires a Canvas or View")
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
