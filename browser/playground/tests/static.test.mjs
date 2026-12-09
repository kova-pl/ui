import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import {
  existsSync,
  readFileSync,
  readdirSync,
  statSync,
} from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const VOID_ELEMENTS = new Set([
  "area",
  "base",
  "br",
  "col",
  "embed",
  "hr",
  "img",
  "input",
  "link",
  "meta",
  "param",
  "source",
  "track",
  "wbr",
]);

function walk(directory) {
  const files = [];
  for (const entry of readdirSync(directory, { withFileTypes: true })) {
    const absolute = path.join(directory, entry.name);
    if (entry.isDirectory()) {
      files.push(...walk(absolute));
    } else if (entry.isFile()) {
      files.push(absolute);
    }
  }
  return files;
}

function relative(file) {
  return path.relative(ROOT, file).split(path.sep).join("/");
}

function read(file) {
  return readFileSync(file, "utf8");
}

function parseAttributes(source) {
  const attrs = {};
  const attributePattern =
    /([^\s=/>]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s"'=<>`]+)))?/g;
  let match;
  while ((match = attributePattern.exec(source)) !== null) {
    attrs[match[1].toLowerCase()] = match[2] ?? match[3] ?? match[4] ?? "";
  }
  return attrs;
}

function parseHtml(source) {
  const tags = [];
  const ids = [];
  const errors = [];
  const stack = [];
  let doctypeCount = 0;
  const tokenPattern =
    /<!--[\s\S]*?-->|<!doctype[^>]*>|<\/?[a-zA-Z][^<>]*?>/gi;
  let match;

  while ((match = tokenPattern.exec(source)) !== null) {
    const token = match[0];
    if (token.startsWith("<!--")) {
      continue;
    }
    if (/^<!doctype/i.test(token)) {
      doctypeCount += 1;
      if (!/^<!doctype html>$/i.test(token)) {
        errors.push(`unexpected doctype: ${token}`);
      }
      continue;
    }
    if (/^<\//.test(token)) {
      const name = /^<\/([a-zA-Z][\w:-]*)/.exec(token)?.[1].toLowerCase();
      if (!name) {
        errors.push(`invalid closing tag: ${token}`);
        continue;
      }
      const actual = stack.pop();
      if (actual !== name) {
        errors.push(`closing ${name} does not match ${actual ?? "nothing"}`);
      }
      continue;
    }

    const start = /^<([a-zA-Z][\w:-]*)([\s\S]*?)(\/?)>$/.exec(token);
    if (!start) {
      errors.push(`invalid start tag: ${token}`);
      continue;
    }
    const name = start[1].toLowerCase();
    const attrs = parseAttributes(start[2]);
    tags.push({ name, attrs });
    if (Object.hasOwn(attrs, "id")) {
      ids.push(attrs.id);
    }
    const selfClosing = start[3] === "/";
    if (!selfClosing && !VOID_ELEMENTS.has(name)) {
      stack.push(name);
    }
  }

  if (stack.length > 0) {
    errors.push(`unclosed tags: ${stack.join(", ")}`);
  }
  const duplicateIds = ids.filter(
    (id, index) => ids.indexOf(id) !== index,
  );
  if (duplicateIds.length > 0) {
    errors.push(`duplicate ids: ${[...new Set(duplicateIds)].join(", ")}`);
  }

  return { tags, ids, errors, doctypeCount };
}

function localPath(reference, sourceFile, { allowDirectory = false } = {}) {
  if (reference.startsWith("#")) {
    return null;
  }
  assert.doesNotMatch(
    reference,
    /^(?:[a-z][a-z0-9+.-]*:|\/\/)/i,
    `remote asset reference ${reference} in ${relative(sourceFile)}`,
  );
  const clean = reference.split(/[?#]/, 1)[0];
  assert.notEqual(clean, "", `empty asset reference in ${relative(sourceFile)}`);
  const resolved = path.resolve(path.dirname(sourceFile), clean);
  assert.ok(
    resolved === ROOT || resolved.startsWith(`${ROOT}${path.sep}`),
    `asset escapes playground root: ${reference}`,
  );
  assert.ok(
    existsSync(resolved),
    `missing asset ${reference} referenced by ${relative(sourceFile)}`,
  );
  const stats = statSync(resolved);
  assert.ok(
    stats.isFile() || (allowDirectory && stats.isDirectory()),
    `asset is not a file: ${reference}`,
  );
  return resolved;
}

function stripCssComments(source) {
  return source.replace(/\/\*[\s\S]*?\*\//g, "");
}

function bracesAreBalanced(source) {
  let depth = 0;
  let quote = null;
  let escaped = false;
  for (const character of stripCssComments(source)) {
    if (quote) {
      if (escaped) {
        escaped = false;
      } else if (character === "\\") {
        escaped = true;
      } else if (character === quote) {
        quote = null;
      }
      continue;
    }
    if (character === '"' || character === "'") {
      quote = character;
    } else if (character === "{") {
      depth += 1;
    } else if (character === "}") {
      depth -= 1;
      if (depth < 0) {
        return false;
      }
    }
  }
  return depth === 0 && quote === null;
}

const files = walk(ROOT);
const htmlFiles = files.filter((file) => file.endsWith(".html"));
const cssFiles = files.filter((file) => file.endsWith(".css"));
const scriptFiles = files.filter(
  (file) => file.endsWith(".js") || file.endsWith(".mjs"),
);
const runtimeScripts = scriptFiles.filter(
  (file) => !relative(file).startsWith("tests/"),
);
const indexFile = path.join(ROOT, "index.html");
const indexHtml = read(indexFile);

test("HTML is structurally valid and required controls are unique", () => {
  assert.equal(htmlFiles.length, 1);
  const parsed = parseHtml(indexHtml);
  assert.deepEqual(parsed.errors, []);
  assert.equal(parsed.doctypeCount, 1);
  assert.match(indexHtml, /<html lang="en">/);
  assert.ok(parsed.tags.some((tag) => tag.name === "main"));
  assert.ok(parsed.tags.some((tag) => tag.name === "noscript"));

  for (const requiredId of [
    "fixture-select",
    "watchdog-input",
    "run-button",
    "stop-button",
    "source-editor",
    "line-numbers",
    "preview-frame",
    "preview-stage",
    "diagnostics-panel",
    "diagnostics-list",
    "activity-list",
  ]) {
    assert.ok(
      parsed.ids.includes(requiredId),
      `missing required control #${requiredId}`,
    );
  }

  const scripts = parsed.tags.filter((tag) => tag.name === "script");
  assert.equal(scripts.length, 1);
  assert.equal(scripts[0].attrs.type, "module");
  assert.equal(scripts[0].attrs.src, "./app.js");
  assert.equal(Object.hasOwn(scripts[0].attrs, "defer"), false);

  const buttons = parsed.tags.filter((tag) => tag.name === "button");
  assert.ok(buttons.length >= 2);
  for (const button of buttons) {
    assert.equal(button.attrs.type, "button");
  }

  const appIds = new Set(
    [...read(path.join(ROOT, "app.js")).matchAll(/getElementById\("([^"]+)"\)/g)]
      .map((match) => match[1]),
  );
  for (const id of appIds) {
    assert.ok(
      parsed.ids.includes(id),
      `app.js references missing element #${id}`,
    );
  }
});

test("preview iframe is isolated and scriptless", () => {
  const parsed = parseHtml(indexHtml);
  const iframe = parsed.tags.find(
    (tag) => tag.name === "iframe" && tag.attrs.id === "preview-frame",
  );
  assert.ok(iframe);
  assert.equal(iframe.attrs.sandbox, "");
  assert.ok(Object.hasOwn(iframe.attrs, "title"));
  assert.equal(iframe.attrs["aria-hidden"], "true");
  assert.equal(iframe.attrs.tabindex, "-1");
  assert.equal(iframe.attrs.src, undefined);
  assert.doesNotMatch(indexHtml, /allow-scripts|allow-same-origin/);
  assert.doesNotMatch(indexHtml, /\son[a-z]+\s*=/i);
});

test("all HTML, CSS, and module references are relative and present", () => {
  const parsed = parseHtml(indexHtml);
  for (const tag of parsed.tags) {
    for (const attribute of ["href", "src"]) {
      if (Object.hasOwn(tag.attrs, attribute)) {
        localPath(tag.attrs[attribute], indexFile, {
          allowDirectory: attribute === "href",
        });
      }
    }
  }

  for (const cssFile of cssFiles) {
    const css = stripCssComments(read(cssFile));
    assert.equal(bracesAreBalanced(css), true, `unbalanced CSS in ${relative(cssFile)}`);
    assert.doesNotMatch(css, /@import\b/i, `remote CSS import in ${relative(cssFile)}`);
    for (const match of css.matchAll(/url\(\s*(['"]?)(.*?)\1\s*\)/gi)) {
      localPath(match[2], cssFile);
    }
  }

  for (const scriptFile of runtimeScripts) {
    const source = read(scriptFile);
    for (const match of source.matchAll(
      /(?:\bfrom\s*|\bimport\s*)["']([^"']+)["']/g,
    )) {
      const specifier = match[1];
      assert.match(
        specifier,
        /^\.\.?\//,
        `non-relative import ${specifier} in ${relative(scriptFile)}`,
      );
      localPath(specifier, scriptFile);
    }
  }
});

test("editor gutter and source textarea share an explicit line height", () => {
  const css = read(path.join(ROOT, "styles.css"));
  assert.match(css, /--editor-line-height:\s*\d+px;/);
  for (const selector of [".line-numbers", ".source-editor"]) {
    const escaped = selector.replace(".", "\\.");
    const block = new RegExp(`${escaped}\\s*\\{([\\s\\S]*?)\\}`).exec(css);
    assert.ok(block, `missing ${selector} rule`);
    assert.match(
      block[1],
      /line-height:\s*var\(--editor-line-height\);/,
      `${selector} must use the shared explicit line height`,
    );
  }
});

test("runtime assets contain no remote URLs or network APIs", () => {
  const textAssets = [
    indexFile,
    ...cssFiles,
    ...runtimeScripts,
    path.join(ROOT, "package.json"),
    path.join(ROOT, "README.md"),
  ];
  for (const file of textAssets) {
    const source = read(file);
    assert.doesNotMatch(
      source,
      /https?:\/\//i,
      `remote URL found in ${relative(file)}`,
    );
    assert.doesNotMatch(
      source,
      /\b(?:fetch|XMLHttpRequest|WebSocket|EventSource)\s*\(/,
      `network API found in ${relative(file)}`,
    );
    assert.doesNotMatch(
      source,
      /\bimportScripts\s*\(/,
      `remote script loader found in ${relative(file)}`,
    );
  }

  for (const scriptFile of runtimeScripts) {
    assert.doesNotMatch(
      read(scriptFile),
      /\binnerHTML\b|\bouterHTML\s*=/,
      `untrusted HTML assignment found in ${relative(scriptFile)}`,
    );
  }
});

test("all JavaScript files pass the Node syntax parser", () => {
  const failures = [];
  for (const scriptFile of scriptFiles) {
    const result = spawnSync(process.execPath, ["--check", scriptFile], {
      encoding: "utf8",
    });
    if (result.status !== 0) {
      failures.push(
        `${relative(scriptFile)}:\n${result.stderr || result.stdout}`,
      );
    }
  }
  assert.deepEqual(failures, []);
});
