import {
  createCancellationDiagnostic,
  normalizeDiagnostics,
  summarizeDiagnostics,
} from "./diagnostics.js";
import { applyPreviewPatch } from "./preview.js";
import {
  MESSAGE_KIND,
  RevisionGate,
  createCancel,
  createCompileRequest,
  inspectMessage,
  isWorkerMessage,
} from "./worker_protocol.js";

export const RUN_STATUS = Object.freeze({
  IDLE: "idle",
  RUNNING: "running",
  SUCCESS: "success",
  DIAGNOSTICS: "diagnostics",
  CANCELLED: "cancelled",
  DRAFT: "draft",
  ERROR: "error",
});

export const DEFAULT_WATCHDOG_MS = 3000;

const MAX_EVENTS = 12;
const ANALYZED_MESSAGE_KINDS = new Set([
  MESSAGE_KIND.COMPILE_RESULT,
  MESSAGE_KIND.DIAGNOSTICS,
  MESSAGE_KIND.PREVIEW_PATCH,
  MESSAGE_KIND.TERMINATED,
  MESSAGE_KIND.HEARTBEAT,
]);

function defaultScheduler() {
  return {
    setTimeout: globalThis.setTimeout.bind(globalThis),
    clearTimeout: globalThis.clearTimeout.bind(globalThis),
  };
}

function validateRunInput({ source, presetId, watchdogMs }) {
  if (typeof source !== "string" || source.trim() === "") {
    throw new TypeError("source must be a non-empty string");
  }
  if (typeof presetId !== "string" || presetId.trim() === "") {
    throw new TypeError("presetId must be a non-empty string");
  }
  if (!Number.isInteger(watchdogMs) || watchdogMs < 0) {
    throw new TypeError("watchdogMs must be a non-negative integer");
  }
}

function runStatusSummary(status, revision) {
  if (status === "success") {
    return `Revision ${revision} compiled successfully.`;
  }
  if (status === "diagnostics") {
    return `Revision ${revision} stopped with diagnostics.`;
  }
  return `Worker returned ${status} for revision ${revision}.`;
}

export class PlaygroundController {
  #worker;
  #scheduler;
  #clock;
  #listeners = new Set();
  #gate = new RevisionGate();
  #dispatchedRequestId = null;
  #watchdogTimer = null;
  #defaultWatchdogMs;
  #requestCounter = 0;
  #eventCounter = 0;
  #requestPrefix;
  #workerListener;

  constructor({
    worker,
    watchdogMs = DEFAULT_WATCHDOG_MS,
    scheduler = defaultScheduler(),
    clock = () => Date.now(),
    requestPrefix = "run",
  } = {}) {
    if (
      !worker ||
      typeof worker.postMessage !== "function" ||
      typeof worker.addEventListener !== "function"
    ) {
      throw new TypeError("worker must expose postMessage and addEventListener");
    }
    if (!Number.isInteger(watchdogMs) || watchdogMs < 0) {
      throw new TypeError("watchdogMs must be a non-negative integer");
    }
    this.#worker = worker;
    this.#scheduler = scheduler;
    this.#clock = clock;
    this.#defaultWatchdogMs = watchdogMs;
    this.#requestPrefix = requestPrefix;

    this.state = Object.freeze({
      status: RUN_STATUS.IDLE,
      revision: 0,
      requestId: null,
      active: false,
      sourceDirty: false,
      compiledRevision: null,
      diagnostics: Object.freeze([]),
      diagnosticsRevision: null,
      diagnosticSummary: summarizeDiagnostics([]),
      preview: null,
      guestState: "idle",
      heartbeatSequence: 0,
      lastHeartbeatAt: null,
      ignoredMessages: 0,
      rejectedMessages: 0,
      cancellation: null,
      watchdogMs,
      summary: "Ready. Choose a fixture and run revision 1.",
      lastEvent: null,
      events: Object.freeze([]),
    });

    this.#workerListener = (event) => {
      const data = event && typeof event === "object" && "data" in event
        ? event.data
        : event;
      this.handleWorkerMessage(data);
    };
    this.#worker.addEventListener("message", this.#workerListener);
  }

  subscribe(listener) {
    if (typeof listener !== "function") {
      throw new TypeError("listener must be a function");
    }
    this.#listeners.add(listener);
    listener(this.state);
    return () => {
      this.#listeners.delete(listener);
    };
  }

  run({ source, presetId, watchdogMs = this.#defaultWatchdogMs }) {
    validateRunInput({ source, presetId, watchdogMs });

    let superseded = null;
    if (this.#gate.active) {
      const { revision, requestId } = this.#gate;
      if (requestId === this.#dispatchedRequestId) {
        superseded = { revision, requestId };
      }
      this.#gate.settle(requestId);
    }
    this.#clearWatchdog();

    this.#requestCounter += 1;
    const requestId = `${this.#requestPrefix}-${this.#requestCounter}`;
    const { revision } = this.#gate.beginNext(requestId);

    this.#transition(
      {
        status: RUN_STATUS.RUNNING,
        revision,
        requestId,
        active: true,
        sourceDirty: false,
        compiledRevision: null,
        diagnostics: Object.freeze([]),
        diagnosticsRevision: null,
        preview: null,
        guestState: "booting",
        heartbeatSequence: 0,
        lastHeartbeatAt: null,
        cancellation: null,
        watchdogMs,
        summary: `Dispatching revision ${revision} to the compiler guest.`,
      },
      {
        kind: "compile_request",
        revision,
        message: `Revision ${revision} prepared for dispatch as ${requestId}.`,
      },
    );

    if (superseded) {
      this.#postCancel(superseded, "superseded");
    }

    if (!this.#isRequestActive(revision, requestId)) {
      return { revision, requestId, dispatched: false };
    }

    try {
      const request = createCompileRequest({
        revision,
        requestId,
        source,
        presetId,
        watchdogMs,
      });
      // The mock worker can publish a heartbeat synchronously in postMessage.
      this.#dispatchedRequestId = requestId;
      this.#worker.postMessage(request);
    } catch (error) {
      this.#gate.settle(requestId);
      this.#transition({
        status: RUN_STATUS.ERROR,
        active: false,
        summary: `Could not dispatch revision ${revision}: ${error.message}`,
      });
      throw error;
    }

    if (
      this.#isRequestActive(revision, requestId) &&
      watchdogMs > 0
    ) {
      this.#watchdogTimer = this.#scheduler.setTimeout(() => {
        this.#watchdogTimer = null;
        if (this.#isRequestActive(revision, requestId)) {
          this.stop("watchdog");
        }
      }, watchdogMs);
    }

    return { revision, requestId, dispatched: true };
  }

  stop(reason = "manual") {
    if (reason !== "manual" && reason !== "watchdog") {
      throw new TypeError("stop reason must be manual or watchdog");
    }
    if (!this.#gate.active) {
      return false;
    }

    const revision = this.#gate.revision;
    const requestId = this.#gate.requestId;
    const dispatched = requestId === this.#dispatchedRequestId;
    const watchdogMs = this.state.watchdogMs;
    this.#clearWatchdog();
    this.#gate.settle(requestId);

    const cancellation = Object.freeze({
      reason,
      revision,
      requestId,
      acknowledged: !dispatched,
    });
    const diagnostic = createCancellationDiagnostic({
      reason,
      revision,
      watchdogMs,
      beforeDispatch: !dispatched,
    });
    const diagnostics = Object.freeze([
      ...this.state.diagnostics,
      diagnostic,
    ]);
    const localSummary = `Revision ${revision} cancelled before dispatch.`;
    const dispatchedSummary = reason === "watchdog"
      ? `Watchdog cancelled revision ${revision} after ${watchdogMs} ms.`
      : `Revision ${revision} cancelled by user.`;
    const cancellationLabel =
      reason === "watchdog" ? "Watchdog cancellation" : "Manual cancellation";
    this.#transition(
      {
        status: RUN_STATUS.CANCELLED,
        active: false,
        guestState: dispatched ? "terminating" : "terminated",
        diagnostics,
        diagnosticsRevision: revision,
        cancellation,
        summary: dispatched ? dispatchedSummary : localSummary,
      },
      {
        kind: "cancel",
        revision,
        message: dispatched
          ? `${cancellationLabel} sent for revision ${revision}.`
          : localSummary,
      },
    );
    if (dispatched) {
      this.#postCancel({ revision, requestId }, reason);
    }
    return true;
  }

  /**
   * Invalidates any in-flight or displayed result after a source edit.
   * The revision still advances monotonically, so late output from the prior
   * request can never be mistaken for the edited draft.
   */
  noteSourceChange() {
    if (
      this.state.status === RUN_STATUS.IDLE ||
      this.state.status === RUN_STATUS.DRAFT
    ) {
      return this.state.revision;
    }

    const oldRevision = this.state.revision;
    const oldRequestId = this.state.requestId;
    const wasActive = this.#gate.active;
    const shouldCancel = wasActive && oldRequestId === this.#dispatchedRequestId;
    this.#clearWatchdog();
    if (wasActive) {
      this.#gate.settle(oldRequestId);
    }
    const revision = this.#gate.invalidateDraft();

    this.#transition(
      {
        status: RUN_STATUS.DRAFT,
        revision,
        requestId: null,
        active: false,
        sourceDirty: true,
        diagnostics: Object.freeze([]),
        diagnosticsRevision: null,
        preview: null,
        guestState: "idle",
        heartbeatSequence: 0,
        lastHeartbeatAt: null,
        cancellation: null,
        summary: `Source changed. Revision ${revision} is a draft; run it to compile.`,
      },
      {
        kind: wasActive ? "supersede" : "draft",
        revision,
        message: wasActive
          ? `Revision ${oldRevision} was superseded by an edit.`
          : `Revision ${oldRevision} was invalidated by an edit.`,
      },
    );

    if (shouldCancel) {
      this.#postCancel(
        { revision: oldRevision, requestId: oldRequestId },
        "superseded",
      );
    }
    return revision;
  }

  handleWorkerMessage(message) {
    const inspection = inspectMessage(message);
    if (!inspection.valid || !isWorkerMessage(message.kind)) {
      return this.#rejectMalformedWorkerMessage(
        message,
        inspection.issues[0] ?? "wrong direction",
      );
    }

    if (!ANALYZED_MESSAGE_KINDS.has(message.kind)) {
      this.#recordIgnored(message, "unsupported worker message");
      return false;
    }

    if (message.kind === MESSAGE_KIND.TERMINATED) {
      return this.#acceptTermination(message);
    }

    if (!this.#gate.matches(message)) {
      this.#recordIgnored(message, "stale revision or request");
      return false;
    }

    if (message.kind === MESSAGE_KIND.HEARTBEAT) {
      this.#transition({
        guestState: message.payload.phase,
        heartbeatSequence: message.payload.sequence,
        lastHeartbeatAt: this.#clock(),
      });
      return true;
    }

    if (message.kind === MESSAGE_KIND.DIAGNOSTICS) {
      let diagnostics;
      try {
        diagnostics = normalizeDiagnostics(
          message.payload.diagnostics,
          message.revision,
        );
      } catch (error) {
        return this.#rejectMalformedWorkerMessage(
          message,
          `diagnostics: ${error.message}`,
        );
      }
      this.#transition(
        {
          diagnostics,
          diagnosticsRevision: message.revision,
        },
        {
          kind: "diagnostics",
          revision: message.revision,
          message: `${diagnostics.length} diagnostic${diagnostics.length === 1 ? "" : "s"} received.`,
        },
      );
      return true;
    }

    if (message.kind === MESSAGE_KIND.PREVIEW_PATCH) {
      let preview;
      try {
        const applied = applyPreviewPatch(this.state.preview, message.payload);
        preview = Object.freeze({
          revision: message.revision,
          version: applied.version,
          tree: applied.tree,
        });
      } catch (error) {
        this.#transition({
          rejectedMessages: this.state.rejectedMessages + 1,
        }, {
          kind: "preview_reject",
          revision: message.revision,
          message: `Preview patch rejected: ${error.message}`,
        });
        return false;
      }
      this.#transition(
        {
          preview,
          guestState: "preview-ready",
        },
        {
          kind: "preview_patch",
          revision: message.revision,
          message: `Preview tree updated to v${preview.version}.`,
        },
      );
      return true;
    }

    if (message.kind === MESSAGE_KIND.COMPILE_RESULT) {
      this.#clearWatchdog();
      this.#gate.settle(message.requestId);
      const status =
        message.payload.status === "success"
          ? RUN_STATUS.SUCCESS
          : this.state.diagnostics.length > 0
            ? RUN_STATUS.DIAGNOSTICS
            : RUN_STATUS.ERROR;
      this.#transition(
        {
          status,
          active: false,
          compiledRevision: message.revision,
          guestState: "settled",
          summary:
            message.payload.summary ||
            runStatusSummary(message.payload.status, message.revision),
        },
        {
          kind: "compile_result",
          revision: message.revision,
          message:
            message.payload.summary ||
            `Worker completed revision ${message.revision}.`,
        },
      );
      return true;
    }

    return false;
  }

  dispose() {
    this.#clearWatchdog();
    this.#worker.removeEventListener("message", this.#workerListener);
    this.#listeners.clear();
    if (typeof this.#worker.terminate === "function") {
      this.#worker.terminate();
    }
  }

  #acceptTermination(message) {
    const active = this.#isRequestActive(
      message.revision,
      message.requestId,
    );
    const awaitingAcknowledgment =
      this.state.status === RUN_STATUS.CANCELLED &&
      this.state.cancellation?.revision === message.revision &&
      this.state.cancellation?.requestId === message.requestId &&
      this.state.cancellation.acknowledged === false;
    if (!active && !awaitingAcknowledgment) {
      this.#recordIgnored(
        message,
        "termination does not match an active or awaited run",
      );
      return false;
    }

    if (active) {
      this.#clearWatchdog();
      this.#gate.settle(message.requestId);
    }
    const cancellation = Object.freeze({
      reason: message.payload.reason,
      revision: message.revision,
      requestId: message.requestId,
      acknowledged: message.payload.acknowledged !== false,
    });
    const diagnostics =
      awaitingAcknowledgment
        ? this.state.diagnostics
        : Object.freeze([
            ...this.state.diagnostics,
            createCancellationDiagnostic({
              reason: message.payload.reason,
              revision: message.revision,
              watchdogMs: this.state.watchdogMs,
            }),
          ]);
    this.#transition(
      {
        status: RUN_STATUS.CANCELLED,
        active: false,
        guestState: "terminated",
        diagnostics,
        diagnosticsRevision: message.revision,
        cancellation,
        summary: `Revision ${message.revision} terminated (${message.payload.reason}).`,
      },
      {
        kind: "terminated",
        revision: message.revision,
        message: `Worker acknowledged termination for revision ${message.revision}.`,
      },
    );
    return true;
  }

  #isRequestActive(revision, requestId) {
    return (
      this.#gate.active &&
      this.#gate.revision === revision &&
      this.#gate.requestId === requestId
    );
  }

  #rejectMalformedWorkerMessage(message, issue) {
    this.#transition({
      rejectedMessages: this.state.rejectedMessages + 1,
    }, {
      kind: "protocol_reject",
      revision: Number.isInteger(message?.revision)
        ? message.revision
        : this.state.revision,
      message: `Rejected malformed worker message (${issue}).`,
    });
    return false;
  }

  #postCancel({ revision, requestId }, reason) {
    this.#worker.postMessage(
      createCancel({ revision, requestId, reason }),
    );
  }

  #clearWatchdog() {
    if (this.#watchdogTimer !== null) {
      this.#scheduler.clearTimeout(this.#watchdogTimer);
      this.#watchdogTimer = null;
    }
  }

  #recordIgnored(message, why) {
    this.#transition(
      {
        ignoredMessages: this.state.ignoredMessages + 1,
      },
      {
        kind: "stale",
        revision: message.revision,
        message: `Ignored ${message.kind}: ${why}.`,
      },
    );
  }

  #transition(patch, event = null) {
    const next = {
      ...this.state,
      ...patch,
    };
    if (Object.hasOwn(patch, "diagnostics")) {
      next.diagnosticSummary = summarizeDiagnostics(next.diagnostics);
    }
    if (event) {
      this.#eventCounter += 1;
      const entry = Object.freeze({
        id: this.#eventCounter,
        at: this.#clock(),
        ...event,
      });
      next.lastEvent = entry;
      next.events = Object.freeze([entry, ...next.events].slice(0, MAX_EVENTS));
    }
    this.state = Object.freeze(next);
    for (const listener of [...this.#listeners]) {
      listener(this.state);
    }
  }
}
