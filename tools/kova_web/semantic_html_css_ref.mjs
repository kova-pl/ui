// Executable reference mirror of x/ui/web/{control_matrix,css_scope,html_emitter}.kova
// for browser DOM + Accessibility tree verification (KOV-702 / Web U1).

import { createHash } from "node:crypto";

const NATIVE_ONLY_KINDS = new Set(["NativeDesktopDragRegion", "NativeMacVibrancyHud"]);

export function escapeHtmlText(text) {
  return String(text)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

export function escapeHtmlAttr(value) {
  return escapeHtmlText(value)
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

export function isSafeWebUrl(raw) {
  if (!raw) return true;
  const trimmed = String(raw).trim().toLowerCase();
  return (
    trimmed.startsWith("/") ||
    trimmed.startsWith("#") ||
    trimmed.startsWith("https://") ||
    trimmed.startsWith("http://") ||
    trimmed.startsWith("mailto:")
  );
}

export function scopedStyleClass(canonicalDecl) {
  if (!canonicalDecl) return "";
  const digest = createHash("sha256").update(canonicalDecl, "utf8").digest("hex").slice(0, 10);
  return `kv-${digest}`;
}

export function emitSemanticHtmlAndCss(rootSpec) {
  const cssMap = new Map();
  const chunks = [];

  function walk(node, inKeyedCollection = false) {
    if (NATIVE_ONLY_KINDS.has(node.kind)) {
      const err = new Error(
        `[KU1_001] Native-only control ${node.kind} at ${node.origin_span} (schema=${node.agent_schema_ref})`
      );
      err.code = "KU1_001";
      err.originSpan = node.origin_span;
      err.agentSchemaRef = node.agent_schema_ref;
      throw err;
    }
    if (node.kind === "CanvasSurface" && node.is_lcp_candidate && node.text) {
      const err = new Error(`[KU1_004] LCP text forbidden inside CanvasSurface at ${node.stable_node_id}`);
      err.code = "KU1_004";
      throw err;
    }
    if (!isSafeWebUrl(node.href_or_src) || !isSafeWebUrl(node.form_action)) {
      const err = new Error(`[KU1_002] Unsafe URL scheme on ${node.stable_node_id}`);
      err.code = "KU1_002";
      throw err;
    }
    if (inKeyedCollection && !node.row_key_hex) {
      const err = new Error(`[KU1_003] Keyed collection item missing stable row_key_hex on ${node.stable_node_id}`);
      err.code = "KU1_003";
      throw err;
    }

    const tagMap = {
      MainLandmark: "main",
      NavLandmark: "nav",
      SectionLandmark: "section",
      Heading: `h${Math.min(6, Math.max(1, node.heading_level || 2))}`,
      Paragraph: "p",
      Link: "a",
      Button: "button",
      Form: "form",
      TextInput: "input",
      ListContainer: "ul",
      ListItem: "li",
      DataTable: "table",
      TableRow: "tr",
      TableCell: "td",
      ImageMedia: "img",
      CanvasSurface: "canvas",
    };
    const tag = tagMap[node.kind];
    if (!tag) throw new Error(`Unknown control kind: ${node.kind}`);

    const attrs = [`data-kova-id="${escapeHtmlAttr(node.stable_node_id)}"`];
    if (node.style_signature) {
      const cls = scopedStyleClass(node.style_signature);
      cssMap.set(cls, `.${cls}{${node.style_signature}}`);
      attrs.push(`class="${cls}"`);
    }
    if (node.origin_span) attrs.push(`data-kova-origin="${escapeHtmlAttr(node.origin_span)}"`);
    if (node.agent_schema_ref) attrs.push(`data-kova-agent-ref="${escapeHtmlAttr(node.agent_schema_ref)}"`);
    if (node.aria_label) attrs.push(`aria-label="${escapeHtmlAttr(node.aria_label)}"`);
    if (tag === "a" && node.href_or_src) attrs.push(`href="${escapeHtmlAttr(node.href_or_src)}"`);
    if (tag === "button") attrs.push(`type="${escapeHtmlAttr(node.button_type || "button")}"`);
    if (tag === "form") {
      attrs.push(`action="${escapeHtmlAttr(node.form_action || "/submit")}"`);
      attrs.push(`method="${escapeHtmlAttr(node.form_method || "post")}"`);
    }
    if (tag === "input") {
      attrs.push(`type="text"`);
      if (node.input_name) attrs.push(`name="${escapeHtmlAttr(node.input_name)}"`);
      if (node.input_value !== undefined) attrs.push(`value="${escapeHtmlAttr(node.input_value)}"`);
      if (node.placeholder) attrs.push(`placeholder="${escapeHtmlAttr(node.placeholder)}"`);
    }
    if (tag === "img") {
      attrs.push(`src="${escapeHtmlAttr(node.href_or_src)}"`);
      attrs.push(`alt="${escapeHtmlAttr(node.text || "")}"`);
      if (node.intrinsic_width) attrs.push(`width="${Number(node.intrinsic_width)}"`);
      if (node.intrinsic_height) attrs.push(`height="${Number(node.intrinsic_height)}"`);
      if (node.is_lcp_candidate) attrs.push(`fetchpriority="high"`);
    }
    if (node.event_click_handler) {
      attrs.push(`data-kova-on-click="${escapeHtmlAttr(node.event_click_handler)}"`);
    }

    if (node.row_key_hex) chunks.push(`<!--kova-row:${node.row_key_hex}-->`);
    if (tag === "input" || tag === "img") {
      chunks.push(`<${tag} ${attrs.join(" ")}>`);
    } else {
      chunks.push(`<${tag} ${attrs.join(" ")}>`);
      if (node.text) chunks.push(escapeHtmlText(node.text));
      const keyedChildren = Boolean(node.keyed_children);
      for (const child of node.children || []) {
        walk(child, keyedChildren);
      }
      chunks.push(`</${tag}>`);
    }
    if (node.row_key_hex) chunks.push(`<!--/kova-row-->`);
  }

  walk(rootSpec, false);
  const css = Array.from(cssMap.entries())
    .sort(([a], [b]) => a.localeCompare(b))
    .map(([, rule]) => rule)
    .join("\n");
  return { html: chunks.join(""), css };
}
