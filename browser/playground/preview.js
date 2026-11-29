const ALLOWED_TAGS = new Set([
  "section",
  "main",
  "header",
  "footer",
  "div",
  "span",
  "p",
  "h1",
  "h2",
  "h3",
  "strong",
  "em",
  "code",
  "ul",
  "ol",
  "li",
  "button",
  "label",
  "small",
]);

const ALLOWED_ATTRIBUTES = new Set([
  "class",
  "id",
  "role",
  "title",
  "disabled",
  "type",
  "aria-label",
  "aria-live",
  "aria-hidden",
]);

const SAFE_EXTENDED_ATTRIBUTE =
  /^(?:aria|data)-[a-z0-9]+(?:-[a-z0-9]+)*$/;

const ALLOWED_PATCH_OPERATIONS = new Set([
  "set-text",
  "set-attribute",
  "replace-node",
]);

export class PreviewTreeError extends Error {
  constructor(message) {
    super(message);
    this.name = "PreviewTreeError";
  }
}

export class PreviewPatchError extends Error {
  constructor(message) {
    super(message);
    this.name = "PreviewPatchError";
  }
}

function isRecord(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function isAllowedAttribute(name) {
  return (
    ALLOWED_ATTRIBUTES.has(name) ||
    SAFE_EXTENDED_ATTRIBUTE.test(name)
  );
}

function validateNode(node, path, keys) {
  if (!isRecord(node)) {
    throw new PreviewTreeError(`${path}: node must be an object`);
  }
  if (node.type === "text") {
    if (typeof node.text !== "string") {
      throw new PreviewTreeError(`${path}.text: must be a string`);
    }
    return;
  }
  if (node.type !== "element") {
    throw new PreviewTreeError(`${path}.type: unsupported node type`);
  }
  if (!ALLOWED_TAGS.has(node.tag)) {
    throw new PreviewTreeError(`${path}.tag: unsupported element ${node.tag}`);
  }
  if (node.attrs !== undefined && !isRecord(node.attrs)) {
    throw new PreviewTreeError(`${path}.attrs: must be an object`);
  }
  for (const [name, value] of Object.entries(node.attrs ?? {})) {
    if (!isAllowedAttribute(name)) {
      throw new PreviewTreeError(`${path}.attrs: forbidden attribute ${name}`);
    }
    if (
      value !== null &&
      typeof value !== "string" &&
      typeof value !== "boolean"
    ) {
      throw new PreviewTreeError(
        `${path}.attrs.${name}: must be a string, boolean, or null`,
      );
    }
  }
  if (node.key !== undefined) {
    if (typeof node.key !== "string" || node.key.trim() === "") {
      throw new PreviewTreeError(`${path}.key: must be a non-empty string`);
    }
    if (keys.has(node.key)) {
      throw new PreviewTreeError(`${path}.key: duplicate key ${node.key}`);
    }
    keys.add(node.key);
  }
  if (!Array.isArray(node.children)) {
    throw new PreviewTreeError(`${path}.children: must be an array`);
  }
  node.children.forEach((child, index) => {
    validateNode(child, `${path}.children[${index}]`, keys);
  });
}

export function validateRenderTree(tree) {
  if (!isRecord(tree)) {
    throw new PreviewTreeError("render tree must be an object");
  }
  if (!Number.isInteger(tree.version) || tree.version < 1) {
    throw new PreviewTreeError("render tree version must be a positive integer");
  }
  validateNode(tree.root, "tree.root", new Set());
  return tree;
}

function cloneNode(node) {
  if (node.type === "text") {
    return { ...node };
  }
  return {
    ...node,
    attrs: { ...(node.attrs ?? {}) },
    children: node.children.map(cloneNode),
  };
}

function cloneRenderTree(tree) {
  return {
    version: tree.version,
    root: cloneNode(tree.root),
  };
}

function findNode(node, key) {
  if (node.type !== "element") {
    return null;
  }
  if (node.key === key) {
    return node;
  }
  for (const child of node.children) {
    const found = findNode(child, key);
    if (found) {
      return found;
    }
  }
  return null;
}

function findParent(node, key) {
  if (node.type !== "element") {
    return null;
  }
  for (const child of node.children) {
    if (child.type === "element" && child.key === key) {
      return { parent: node, index: node.children.indexOf(child) };
    }
    const nested = findParent(child, key);
    if (nested) {
      return nested;
    }
  }
  return null;
}

function applyOperation(tree, operation) {
  if (!isRecord(operation) || !ALLOWED_PATCH_OPERATIONS.has(operation.op)) {
    throw new PreviewPatchError("preview patch contains an unknown operation");
  }
  if (typeof operation.key !== "string" || operation.key.trim() === "") {
    throw new PreviewPatchError("preview operation requires a node key");
  }

  if (operation.op === "set-text") {
    if (typeof operation.text !== "string") {
      throw new PreviewPatchError("set-text requires text");
    }
    const node = findNode(tree.root, operation.key);
    if (!node) {
      throw new PreviewPatchError(
        `set-text could not find node ${operation.key}`,
      );
    }
    node.children = [{ type: "text", text: operation.text }];
    return;
  }

  if (operation.op === "set-attribute") {
    if (
      typeof operation.name !== "string" ||
      !isAllowedAttribute(operation.name)
    ) {
      throw new PreviewPatchError("set-attribute has an invalid name");
    }
    if (
      operation.value !== null &&
      typeof operation.value !== "string" &&
      typeof operation.value !== "boolean"
    ) {
      throw new PreviewPatchError("set-attribute has an invalid value");
    }
    const node = findNode(tree.root, operation.key);
    if (!node) {
      throw new PreviewPatchError(
        `set-attribute could not find node ${operation.key}`,
      );
    }
    node.attrs ??= {};
    if (operation.value === null) {
      delete node.attrs[operation.name];
    } else {
      node.attrs[operation.name] = operation.value;
    }
    return;
  }

  if (!isRecord(operation.node)) {
    throw new PreviewPatchError("replace-node requires a node");
  }
  const replacement = cloneNode(operation.node);
  validateNode(replacement, "patch.node", new Set());
  if (tree.root.type === "element" && tree.root.key === operation.key) {
    tree.root = replacement;
    return;
  }
  const location = findParent(tree.root, operation.key);
  if (!location) {
    throw new PreviewPatchError(
      `replace-node could not find node ${operation.key}`,
    );
  }
  location.parent.children[location.index] = replacement;
}

export function applyPreviewPatch(current, patch) {
  if (!isRecord(patch)) {
    throw new PreviewPatchError("preview patch must be an object");
  }
  const currentVersion = current?.version ?? 0;
  if (patch.baseVersion !== currentVersion) {
    throw new PreviewPatchError(
      `preview base version ${patch.baseVersion} does not match ${currentVersion}`,
    );
  }
  if (patch.treeVersion !== currentVersion + 1) {
    throw new PreviewPatchError(
      `preview tree version must advance to ${currentVersion + 1}`,
    );
  }

  if (patch.mode === "replace") {
    validateRenderTree(patch.tree);
    if (patch.tree.version !== patch.treeVersion) {
      throw new PreviewPatchError("replacement tree version does not match");
    }
    return {
      version: patch.treeVersion,
      tree: cloneRenderTree(patch.tree),
    };
  }

  if (patch.mode !== "patch") {
    throw new PreviewPatchError("preview patch mode must be replace or patch");
  }
  if (!current) {
    throw new PreviewPatchError("cannot apply an incremental preview patch first");
  }
  if (!Array.isArray(patch.operations)) {
    throw new PreviewPatchError("incremental preview patch needs operations");
  }

  const tree = cloneRenderTree(current.tree);
  tree.version = patch.treeVersion;
  for (const operation of patch.operations) {
    applyOperation(tree, operation);
  }
  validateRenderTree(tree);
  return {
    version: patch.treeVersion,
    tree,
  };
}

function escapeHtml(value) {
  return String(value)
    .replaceAll("&", "&amp;")
    .replaceAll("<", "&lt;")
    .replaceAll(">", "&gt;")
    .replaceAll('"', "&quot;")
    .replaceAll("'", "&#39;");
}

function renderAttributes(node) {
  const attributes = [];
  for (const [name, value] of Object.entries(node.attrs ?? {})) {
    if (!isAllowedAttribute(name)) {
      throw new PreviewTreeError(`forbidden attribute ${name}`);
    }
    if (value === null || value === false) {
      continue;
    }
    if (value === true) {
      attributes.push(` ${name}`);
      continue;
    }
    attributes.push(` ${name}="${escapeHtml(value)}"`);
  }
  if (node.key !== undefined) {
    attributes.push(` data-preview-key="${escapeHtml(node.key)}"`);
  }
  return attributes.join("");
}

function renderNode(node) {
  if (node.type === "text") {
    return escapeHtml(node.text);
  }
  const children = node.children.map(renderNode).join("");
  return `<${node.tag}${renderAttributes(node)}>${children}</${node.tag}>`;
}

const PREVIEW_STYLES = `
  :root {
    color-scheme: light;
    font-family: "Avenir Next", "Segoe UI", system-ui, sans-serif;
    background: #f4f1e8;
    color: #1e2522;
  }
  * { box-sizing: border-box; }
  html, body { min-height: 100%; margin: 0; }
  body {
    display: grid;
    place-items: center;
    padding: 22px;
    background:
      radial-gradient(circle at 14% 8%, rgba(244, 171, 76, 0.18), transparent 34%),
      linear-gradient(145deg, #f8f5ec 0%, #ece8dc 100%);
  }
  .preview-frame { width: min(100%, 520px); }
  .preview-card {
    display: grid;
    gap: 20px;
    padding: 26px;
    border: 1px solid rgba(30, 37, 34, 0.13);
    border-radius: 22px;
    background: rgba(255, 253, 247, 0.94);
    box-shadow: 0 22px 55px rgba(65, 54, 35, 0.14);
  }
  .preview-heading { display: grid; gap: 7px; }
  .eyebrow {
    margin: 0;
    color: #b45f24;
    font-size: 0.7rem;
    font-weight: 800;
    letter-spacing: 0.13em;
    text-transform: uppercase;
  }
  h1 { margin: 0; font-size: clamp(1.6rem, 5vw, 2.25rem); line-height: 1.05; }
  .lede { margin: 0; color: #66706b; font-size: 0.88rem; line-height: 1.55; }
  .metric-grid {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 10px;
  }
  .metric {
    display: grid;
    gap: 7px;
    min-width: 0;
    padding: 15px;
    border: 1px solid rgba(30, 37, 34, 0.1);
    border-radius: 14px;
    background: #f7f4eb;
  }
  .metric-label {
    color: #707771;
    font-size: 0.66rem;
    font-weight: 700;
    letter-spacing: 0.09em;
    text-transform: uppercase;
  }
  .metric-value {
    color: #a34d17;
    font-size: 2rem;
    line-height: 1;
  }
  .metric-value-small { font-size: 1.03rem; line-height: 1.2; }
  .preview-footer {
    display: flex;
    align-items: center;
    gap: 8px;
    color: #59625d;
    font-size: 0.72rem;
    font-weight: 700;
  }
  .runtime-dot {
    width: 8px;
    height: 8px;
    border-radius: 999px;
    background: #2f8b61;
    box-shadow: 0 0 0 4px rgba(47, 139, 97, 0.12);
  }
  button {
    min-height: 38px;
    padding: 8px 14px;
    border: 1px solid #b45f24;
    border-radius: 10px;
    background: #b45f24;
    color: #fffdf7;
    font: inherit;
    font-weight: 700;
  }
  @media (max-width: 460px) {
    body { padding: 12px; }
    .preview-card { padding: 20px; border-radius: 18px; }
    .metric-grid { grid-template-columns: 1fr; }
  }
`;

export function renderPreviewDocument(
  tree,
  { revision = 0, title = "Kovar UI preview" } = {},
) {
  validateRenderTree(tree);
  return `<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'">
  <title>${escapeHtml(title)}</title>
  <style>${PREVIEW_STYLES}</style>
</head>
<body data-preview-revision="${escapeHtml(revision)}">
  <main class="preview-frame">${renderNode(tree.root)}</main>
</body>
</html>`;
}
