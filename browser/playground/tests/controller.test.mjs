import assert from "node:assert/strict";
import test from "node:test";

import { PlaygroundController, RUN_STATUS } from "../controller.js";
import { counterFixture } from "../fixtures/counter.js";
import { infiniteGuestFixture } from "../fixtures/infinite_guest.js";
import { modalDiagnosticFixture } from "../fixtures/modal_diagnostic.js";
import { MockWorker } from "../mock_worker.js";
import { renderPreviewDocument } from "../preview.js";
import {
  MESSAGE_KIND,
  createCompileResult,
  createDiagnosticsMessage,
  createPreviewPatch,
  createTerminated,
} from "../worker_protocol.js";

class ManualWorker {
  constructor() {
    this.listeners = new Set();
    this.messages = [];
  }

  addEventListener(type, listener) {
    if (type === "message") {
      this.listeners.add(listener);
    }
  }

  removeEventListener(type, listener) {
    if (type === "message") {
      this.listeners.delete(listener);
    }
  }

  postMessage(message) {
    this.messages.push(message);
  }

  emit(message) {
    for (const listener of [...this.listeners]) {
      listener({ data: message });
    }
  }

  terminate() {}
}

function waitForState(controller, predicate, timeoutMs = 1500) {
  if (predicate(controller.state)) {
    return Promise.resolve(controller.state);
  }
  return new Promise((resolve, reject) => {
    let unsubscribe = () => {};
    let settled = false;
    const timer = setTimeout(() => {
      settled = true;
      unsubscribe();
      reject(new Error("Timed out waiting for playground state"));
    }, timeoutMs);
    const finish = (state) => {
      if (settled) {
        return;
      }
      settled = true;
      clearTimeout(timer);
      unsubscribe();
      resolve(state);
    };
    unsubscribe = controller.subscribe((state) => {
      if (predicate(state)) {
        finish(state);
      }
    });
  });
}

function runOptions(fixture, watchdogMs = 0) {
  return {
    source: fixture.source,
    presetId: fixture.id,
    watchdogMs,
  };
}

test("revision gate rejects stale diagnostics and previews", (t) => {
  const worker = new ManualWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => controller.dispose());

  const first = controller.run(runOptions(counterFixture));
  assert.equal(first.revision, 1);
  assert.equal(controller.state.status, RUN_STATUS.RUNNING);

  const second = controller.run(runOptions(modalDiagnosticFixture));
  assert.equal(second.revision, 2);
  assert.ok(second.revision > first.revision);
  assert.ok(
    worker.messages.some(
      (message) =>
        message.kind === MESSAGE_KIND.CANCEL &&
        message.revision === 1 &&
        message.payload.reason === "superseded",
    ),
  );

  const staleDiagnostics = createDiagnosticsMessage({
    revision: 1,
    requestId: first.requestId,
    diagnostics: modalDiagnosticFixture.diagnostics,
  });
  assert.equal(controller.handleWorkerMessage(staleDiagnostics), false);
  assert.equal(controller.state.diagnostics.length, 0);
  assert.equal(controller.state.diagnosticsRevision, null);

  const stalePreview = createPreviewPatch({
    revision: 1,
    requestId: first.requestId,
    ...counterFixture.previewPatches[0],
  });
  assert.equal(controller.handleWorkerMessage(stalePreview), false);
  assert.equal(controller.state.preview, null);
  assert.ok(controller.state.ignoredMessages >= 2);

  const validPreview = createPreviewPatch({
    revision: 2,
    requestId: second.requestId,
    ...counterFixture.previewPatches[0],
  });
  assert.equal(controller.handleWorkerMessage(validPreview), true);
  assert.equal(controller.state.preview.revision, 2);
  assert.equal(controller.state.preview.version, 1);

  const staleResult = createCompileResult({
    revision: 1,
    requestId: first.requestId,
    status: "success",
    summary: "stale",
  });
  assert.equal(controller.handleWorkerMessage(staleResult), false);
  assert.equal(controller.state.status, RUN_STATUS.RUNNING);

  const draftRevision = controller.noteSourceChange();
  assert.equal(draftRevision, 3);
  assert.equal(controller.state.status, RUN_STATUS.DRAFT);
  assert.equal(controller.state.diagnostics.length, 0);
  assert.equal(controller.state.preview, null);
});

test("mock counter produces revision-bound diagnostics and live preview patches", async (t) => {
  const worker = new MockWorker({
    compileDelayMs: 1,
    stepDelayMs: 2,
    heartbeatMs: 5,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const { revision } = controller.run(runOptions(counterFixture));
  const state = await waitForState(
    controller,
    (candidate) => candidate.status === RUN_STATUS.SUCCESS,
  );

  assert.equal(state.revision, revision);
  assert.equal(state.compiledRevision, revision);
  assert.equal(state.diagnosticsRevision, revision);
  assert.equal(state.preview.revision, revision);
  assert.equal(state.preview.version, 2);
  assert.equal(worker.stats.compileRequests, 1);

  const html = renderPreviewDocument(state.preview.tree, { revision });
  assert.match(html, /Guest mounted/);
  assert.match(html, /data-preview-revision="1"/);
});

test("modal fixture yields a revision-exact blocking diagnostic", async (t) => {
  const worker = new MockWorker({
    compileDelayMs: 1,
    stepDelayMs: 2,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const { revision } = controller.run(runOptions(modalDiagnosticFixture));
  const state = await waitForState(
    controller,
    (candidate) => candidate.status === RUN_STATUS.DIAGNOSTICS,
  );

  assert.equal(state.revision, revision);
  assert.equal(state.diagnosticsRevision, revision);
  assert.equal(state.diagnostics.length, 1);
  assert.equal(state.diagnostics[0].revision, revision);
  assert.equal(state.diagnostics[0].code, "KUI-2104");
  assert.equal(state.diagnostics[0].modal.state, "open");
  assert.equal(state.preview, null);
});

test("edited source cannot inherit diagnostics from a preset fixture", async (t) => {
  const worker = new MockWorker({
    compileDelayMs: 1,
    stepDelayMs: 2,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const { revision } = controller.run({
    source: "package playground.edited\n\npub fn edited() {}",
    presetId: modalDiagnosticFixture.id,
    watchdogMs: 0,
  });
  const state = await waitForState(
    controller,
    (candidate) => !candidate.active && candidate.revision === revision,
  );

  assert.equal(state.status, RUN_STATUS.ERROR);
  assert.equal(state.diagnostics.length, 0);
  assert.equal(state.diagnosticsRevision, null);
  assert.equal(state.preview, null);
  assert.match(state.summary, /Edited source is not supported/);
  assert.equal(worker.stats.compileRequests, 1);
});

test("an unknown preset fails its run with the watchdog disabled", async (t) => {
  const worker = new MockWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const presetId = "missing-preset";
  const run = controller.run({ ...runOptions(counterFixture), presetId });
  const state = await waitForState(controller, (candidate) => !candidate.active);

  assert.equal(state.status, RUN_STATUS.ERROR);
  assert.equal(state.compiledRevision, run.revision);
  assert.equal(state.requestId, run.requestId);
  assert.equal(state.cancellation, null);
  assert.match(state.summary, /Unknown preset.*missing-preset/);
});

test("cancellation while publishing RUNNING prevents guest dispatch", async (t) => {
  const worker = new MockWorker({
    heartbeatMs: 2,
    compileDelayMs: 1,
    stepDelayMs: 1,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  let requestedStop = false;
  const unsubscribe = controller.subscribe((state) => {
    if (!requestedStop && state.status === RUN_STATUS.RUNNING) {
      requestedStop = true;
      assert.equal(controller.stop("manual"), true);
    }
  });

  const first = controller.run(runOptions(infiniteGuestFixture, 50));
  unsubscribe();

  assert.equal(first.dispatched, false);
  assert.equal(worker.stats.compileRequests, 0);
  assert.equal(worker.stats.activeRequestId, null);
  assert.equal(worker.stats.staleCancellations, 0);
  assert.equal(controller.state.status, RUN_STATUS.CANCELLED);
  assert.equal(controller.state.active, false);
  assert.equal(controller.state.guestState, "terminated");
  assert.deepEqual(controller.state.cancellation, {
    reason: "manual",
    revision: first.revision,
    requestId: first.requestId,
    acknowledged: true,
  });
  assert.equal(controller.state.diagnosticsRevision, first.revision);
  assert.match(controller.state.diagnostics.at(-1).message, /before dispatch/);

  const recovery = controller.run(runOptions(counterFixture, 0));
  assert.ok(recovery.dispatched);
  assert.ok(recovery.revision > first.revision);
  const state = await waitForState(
    controller,
    (candidate) => candidate.status === RUN_STATUS.SUCCESS,
  );
  assert.equal(state.revision, recovery.revision);
});

test("cancellation on the synchronous compile heartbeat reaches the worker", (t) => {
  const worker = new MockWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const unsubscribe = controller.subscribe((state) => {
    if (state.guestState === "compiling") {
      assert.equal(controller.stop(), true);
    }
  });
  const run = controller.run(runOptions(infiniteGuestFixture));
  unsubscribe();

  assert.equal(run.dispatched, true);
  assert.equal(worker.stats.cancelled.manual, 1);
  assert.equal(worker.stats.activeRequestId, null);
  assert.equal(controller.state.guestState, "terminated");
  assert.equal(controller.state.cancellation.acknowledged, true);
});

test("malformed diagnostics use the malformed-message rejection path", (t) => {
  const worker = new ManualWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => controller.dispose());

  const run = controller.run(runOptions(modalDiagnosticFixture));
  const reversedSpan = createDiagnosticsMessage({
    revision: run.revision,
    requestId: run.requestId,
    diagnostics: [
      {
        ...modalDiagnosticFixture.diagnostics[0],
        span: {
          line: 12,
          column: 8,
          endLine: 12,
          endColumn: 3,
        },
      },
    ],
  });
  assert.equal(controller.handleWorkerMessage(reversedSpan), false);
  assert.equal(controller.state.rejectedMessages, 1);
  assert.equal(controller.state.diagnostics.length, 0);
  assert.equal(controller.state.lastEvent.kind, "protocol_reject");

  const emptyModalState = createDiagnosticsMessage({
    revision: run.revision,
    requestId: run.requestId,
    diagnostics: [
      {
        ...modalDiagnosticFixture.diagnostics[0],
        modal: {
          ...modalDiagnosticFixture.diagnostics[0].modal,
          state: "",
        },
      },
    ],
  });
  assert.equal(controller.handleWorkerMessage(emptyModalState), false);
  assert.equal(controller.state.rejectedMessages, 2);
  assert.equal(controller.state.diagnostics.length, 0);
});

test("sparse worker diagnostics are rejected as malformed", (t) => {
  const worker = new ManualWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => controller.dispose());

  const { revision, requestId } = controller.run(runOptions(modalDiagnosticFixture));
  const diagnostics = [...modalDiagnosticFixture.diagnostics];
  const message = createDiagnosticsMessage({ revision, requestId, diagnostics });
  diagnostics.length += 1;

  assert.equal(controller.handleWorkerMessage(message), false);
  assert.equal(controller.state.rejectedMessages, 1);
  assert.equal(controller.state.lastEvent.kind, "protocol_reject");
  assert.match(controller.state.lastEvent.message, /diagnostics\[1\]/);
  assert.equal(controller.state.diagnostics.length, 0);
  assert.equal(controller.state.diagnosticsRevision, null);
  assert.equal(controller.state.status, RUN_STATUS.RUNNING);
});

test("late termination cannot overwrite a completed result", (t) => {
  const worker = new ManualWorker();
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => controller.dispose());

  const run = controller.run(runOptions(counterFixture));
  const result = createCompileResult({
    revision: run.revision,
    requestId: run.requestId,
    status: "success",
    summary: "Completed.",
  });
  assert.equal(controller.handleWorkerMessage(result), true);
  assert.equal(controller.state.status, RUN_STATUS.SUCCESS);

  const lateTermination = createTerminated({
    revision: run.revision,
    requestId: run.requestId,
    reason: "manual",
    acknowledged: true,
  });
  assert.equal(controller.handleWorkerMessage(lateTermination), false);
  assert.equal(controller.state.status, RUN_STATUS.SUCCESS);
  assert.equal(controller.state.compiledRevision, run.revision);
  assert.equal(controller.state.ignoredMessages, 1);
});

test("manual cancellation terminates an infinite guest and recovers", async (t) => {
  const worker = new MockWorker({
    heartbeatMs: 3,
    compileDelayMs: 1,
    stepDelayMs: 1,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 0 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const first = controller.run(runOptions(infiniteGuestFixture));
  await waitForState(
    controller,
    (state) => state.heartbeatSequence >= 1,
  );

  assert.equal(controller.stop("manual"), true);
  let state = controller.state;
  assert.equal(state.status, RUN_STATUS.CANCELLED);
  assert.equal(state.cancellation.reason, "manual");
  assert.equal(state.cancellation.acknowledged, true);
  assert.equal(state.guestState, "terminated");
  assert.equal(state.diagnosticsRevision, first.revision);
  assert.equal(state.diagnostics.at(-1).code, "PG-4001");
  assert.equal(worker.stats.cancelled.manual, 1);

  const recovery = controller.run(runOptions(counterFixture));
  assert.ok(recovery.revision > first.revision);
  state = await waitForState(
    controller,
    (candidate) => candidate.status === RUN_STATUS.SUCCESS,
  );
  assert.equal(state.revision, recovery.revision);
  assert.equal(state.cancellation, null);
  assert.match(
    renderPreviewDocument(state.preview.tree, {
      revision: state.revision,
    }),
    /Guest mounted/,
  );
});

test("watchdog cancels a runaway guest and leaves the host responsive", async (t) => {
  const worker = new MockWorker({
    heartbeatMs: 3,
    compileDelayMs: 1,
    stepDelayMs: 1,
  });
  const controller = new PlaygroundController({ worker, watchdogMs: 40 });
  t.after(() => {
    controller.dispose();
    worker.dispose();
  });

  const first = controller.run(runOptions(infiniteGuestFixture, 40));
  let state = await waitForState(
    controller,
    (candidate) =>
      candidate.status === RUN_STATUS.CANCELLED &&
      candidate.cancellation?.acknowledged === true,
  );
  assert.equal(state.revision, first.revision);
  assert.equal(state.cancellation.reason, "watchdog");
  assert.equal(state.cancellation.acknowledged, true);
  assert.equal(state.guestState, "terminated");
  assert.equal(state.diagnostics.at(-1).code, "PG-4002");
  assert.match(state.diagnostics.at(-1).message, /40 ms/);
  assert.equal(worker.stats.cancelled.watchdog, 1);

  const recovery = controller.run(runOptions(counterFixture, 0));
  assert.ok(recovery.revision > first.revision);
  state = await waitForState(
    controller,
    (candidate) => candidate.status === RUN_STATUS.SUCCESS,
  );
  assert.equal(state.revision, recovery.revision);
  assert.equal(state.diagnostics.length, 0);
});
