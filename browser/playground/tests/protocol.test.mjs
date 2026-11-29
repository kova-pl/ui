import assert from "node:assert/strict";
import test from "node:test";

import {
  MESSAGE_KIND,
  PROTOCOL_VERSION,
  ProtocolError,
  RevisionGate,
  createCancel,
  createCompileRequest,
  createDiagnosticsMessage,
  createMessage,
  createPreviewPatch,
  createTerminated,
  inspectMessage,
} from "../worker_protocol.js";
import {
  DEFAULT_FIXTURE_ID,
  PLAYGROUND_FIXTURES,
  getFixtureById,
} from "../fixtures/index.js";

test("protocol stamps version, revision, request id, and kind", () => {
  const message = createCompileRequest({
    revision: 7,
    requestId: "request-7",
    source: "pub fn main() {}",
    presetId: "counter-layout",
  });

  assert.equal(message.protocol, PROTOCOL_VERSION);
  assert.equal(message.kind, MESSAGE_KIND.COMPILE_REQUEST);
  assert.equal(message.revision, 7);
  assert.equal(message.requestId, "request-7");
  assert.deepEqual(inspectMessage(message), { valid: true, issues: [] });
});

test("protocol rejects invalid revisions, versions, and payloads", () => {
  assert.throws(
    () =>
      createMessage(MESSAGE_KIND.HEARTBEAT, {
        revision: 0,
        requestId: "request-1",
        payload: { phase: "running", sequence: 0 },
      }),
    (error) =>
      error instanceof ProtocolError &&
      error.issues.some((issue) => issue.startsWith("revision:")),
  );

  const wrongVersion = {
    ...createCancel({ revision: 1, requestId: "r1", reason: "manual" }),
    protocol: "kovar.playground.worker/0",
  };
  assert.equal(inspectMessage(wrongVersion).valid, false);

  assert.throws(
    () =>
      createCompileRequest({
        revision: 1,
        requestId: "r1",
        source: "",
        presetId: "counter-layout",
      }),
    (error) =>
      error instanceof ProtocolError &&
      error.issues.includes("payload.source: must be a non-empty string"),
  );
});

test("protocol requires a base version for replacement preview patches", () => {
  assert.throws(
    () =>
      createPreviewPatch({
        revision: 1,
        requestId: "r1",
        treeVersion: 1,
        mode: "replace",
        tree: { version: 1, root: { type: "text", text: "first preview" } },
      }),
    (error) =>
      error instanceof ProtocolError &&
      error.issues.includes("payload.baseVersion: must be a non-negative integer"),
  );
});

test("revision gate increments monotonically and rejects stale output", () => {
  const gate = new RevisionGate();
  const first = gate.beginNext("request-one");
  assert.deepEqual(first, { revision: 1, requestId: "request-one" });

  const staleDiagnostics = createDiagnosticsMessage({
    revision: 1,
    requestId: "request-one",
    diagnostics: [],
  });
  assert.equal(gate.matches(staleDiagnostics), true);

  const second = gate.beginNext("request-two");
  assert.deepEqual(second, { revision: 2, requestId: "request-two" });
  assert.equal(gate.matches(staleDiagnostics), false);

  const stalePreview = createPreviewPatch({
    revision: 1,
    requestId: "request-one",
    treeVersion: 1,
    baseVersion: 0,
    mode: "replace",
    tree: { version: 1, root: { type: "text", text: "stale" } },
  });
  assert.equal(gate.matches(stalePreview), false);

  const matchingPreview = createPreviewPatch({
    revision: 2,
    requestId: "request-two",
    treeVersion: 1,
    baseVersion: 0,
    mode: "replace",
    tree: { version: 1, root: { type: "text", text: "current" } },
  });
  assert.equal(gate.matches(matchingPreview), true);

  gate.settle("request-two");
  assert.equal(gate.matches(matchingPreview), false);
  assert.equal(gate.invalidateDraft(), 3);
  assert.equal(gate.active, false);
});

test("termination messages remain revision and request exact", () => {
  const gate = new RevisionGate(4);
  gate.beginNext("request-5");
  const terminated = createTerminated({
    revision: 5,
    requestId: "request-5",
    reason: "manual",
    acknowledged: true,
  });
  assert.equal(gate.matches(terminated), true);
  assert.equal(
    gate.matches({ ...terminated, revision: 4 }),
    false,
  );
});

test("fixtures expose stable ids and the required behaviors", () => {
  assert.equal(getFixtureById(DEFAULT_FIXTURE_ID)?.behavior, "compile");
  assert.ok(getFixtureById("modal-diagnostic"));
  assert.ok(getFixtureById("infinite-guest"));
  assert.equal(PLAYGROUND_FIXTURES.length, 3);
  assert.equal(new Set(PLAYGROUND_FIXTURES.map(({ id }) => id)).size, 3);
});

test("fixture payloads satisfy the versioned protocol", () => {
  for (const fixture of PLAYGROUND_FIXTURES) {
    const revision = 3;
    const requestId = `fixture-${fixture.id}`;

    assert.ok(fixture.source.includes("package playground."));
    const diagnostics = createDiagnosticsMessage({
      revision,
      requestId,
      diagnostics: fixture.diagnostics,
    });
    assert.equal(inspectMessage(diagnostics).valid, true);

    if (fixture.compileResult) {
      assert.equal(
        inspectMessage(
          createMessage(MESSAGE_KIND.COMPILE_RESULT, {
            revision,
            requestId,
            payload: fixture.compileResult,
          }),
        ).valid,
        true,
      );
    }

    for (const patch of fixture.previewPatches) {
      assert.equal(
        inspectMessage(
          createPreviewPatch({ revision, requestId, ...patch }),
        ).valid,
        true,
      );
    }
  }
});
