import assert from "node:assert/strict";
import test from "node:test";

import { counterFixture } from "../fixtures/counter.js";
import {
  PreviewPatchError,
  PreviewTreeError,
  applyPreviewPatch,
  renderPreviewDocument,
  validateRenderTree,
} from "../preview.js";

function findKey(node, key) {
  if (node.type !== "element") {
    return null;
  }
  if (node.key === key) {
    return node;
  }
  for (const child of node.children) {
    const found = findKey(child, key);
    if (found) {
      return found;
    }
  }
  return null;
}

test("replacement and incremental preview patches update matching trees", () => {
  const firstPatch = counterFixture.previewPatches[0];
  const initial = applyPreviewPatch(null, firstPatch);
  assert.equal(initial.version, 1);
  assert.equal(
    findKey(initial.tree.root, "runtime-status").children[0].text,
    "Booting guest",
  );

  const secondPatch = counterFixture.previewPatches[1];
  const updated = applyPreviewPatch(initial, secondPatch);
  assert.equal(updated.version, 2);
  assert.equal(
    findKey(updated.tree.root, "runtime-status").children[0].text,
    "Guest mounted",
  );
  assert.equal(
    findKey(initial.tree.root, "runtime-status").children[0].text,
    "Booting guest",
  );
});

test("preview renderer is deterministic, sandbox-safe, and revision stamped", () => {
  const initial = applyPreviewPatch(
    null,
    counterFixture.previewPatches[0],
  );
  const html = renderPreviewDocument(initial.tree, {
    revision: 9,
    title: "Revision 9",
  });

  assert.match(html, /^<!doctype html>/);
  assert.match(html, /data-preview-revision="9"/);
  assert.match(html, /Reactive count/);
  assert.match(html, /data-preview-key="counter-value"/);
  assert.match(html, /Content-Security-Policy/);
  assert.doesNotMatch(html, /<script/i);
  assert.doesNotMatch(html, /https?:\/\//i);
});

test("preview text and attributes are escaped", () => {
  const tree = {
    version: 1,
    root: {
      type: "element",
      tag: "section",
      attrs: {
        class: "\"><script>alert(1)</script>",
        "aria-label": "quoted \" label",
      },
      children: [
        {
          type: "text",
          text: "<script>alert('text')</script>",
        },
      ],
    },
  };
  const html = renderPreviewDocument(tree, { revision: 2 });
  assert.doesNotMatch(html, /<script>/i);
  assert.match(html, /&lt;script&gt;alert\(&#39;text&#39;\)&lt;\/script&gt;/);
});

test("preview patches reject stale bases and unsafe trees", () => {
  const first = applyPreviewPatch(null, counterFixture.previewPatches[0]);
  assert.throws(
    () =>
      applyPreviewPatch(first, {
        ...counterFixture.previewPatches[1],
        baseVersion: 0,
      }),
    PreviewPatchError,
  );

  assert.throws(
    () =>
      validateRenderTree({
        version: 1,
        root: {
          type: "element",
          tag: "script",
          attrs: {},
          children: [],
        },
      }),
    PreviewTreeError,
  );

  assert.throws(
    () =>
      validateRenderTree({
        version: 1,
        root: {
          type: "element",
          tag: "div",
          attrs: { onclick: "alert(1)" },
          children: [],
        },
      }),
    PreviewTreeError,
  );

  for (const name of [
    'data-note" onload="alert(1)',
    "aria-label><script>alert(1)</script>",
    "data-",
    "aria- uppercase",
  ]) {
    assert.throws(
      () =>
        validateRenderTree({
          version: 1,
          root: {
            type: "element",
            tag: "div",
            attrs: { [name]: "value" },
            children: [],
          },
        }),
      PreviewTreeError,
    );
  }

  assert.doesNotThrow(() =>
    validateRenderTree({
      version: 1,
      root: {
        type: "element",
        tag: "div",
        attrs: { "data-safe-name": "value", "aria-describedby": "help" },
        children: [],
      },
    }),
  );

  assert.throws(
    () =>
      applyPreviewPatch(first, {
        mode: "patch",
        baseVersion: 1,
        treeVersion: 2,
        operations: [
          {
            op: "set-attribute",
            key: "counter-value",
            name: 'data-note" onload="alert(1)',
            value: "value",
          },
        ],
      }),
    PreviewPatchError,
  );
});
