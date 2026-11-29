import { getFixtureById } from "./fixtures/index.js";
import {
  MESSAGE_KIND,
  createCompileResult,
  createDiagnosticsMessage,
  createHeartbeat,
  createPreviewPatch,
  createTerminated,
  inspectMessage,
  isHostMessage,
} from "./worker_protocol.js";

const CANCELLATION_REASONS = new Set(["manual", "superseded", "watchdog"]);
const FIXTURE_SOURCE_MISMATCH_SUMMARY =
  "Edited source is not supported by the mock compiler. Restore the fixture source before running this preset.";

function defaultScheduler() {
  return {
    setTimeout: globalThis.setTimeout.bind(globalThis),
    clearTimeout: globalThis.clearTimeout.bind(globalThis),
  };
}

/**
 * A deterministic stand-in for the future compiler worker.
 *
 * It accepts the same protocol, emits heartbeats during runaway runs, and can
 * only be stopped through a revision-exact cancel message. The class uses the
 * Worker event surface (`addEventListener` and `postMessage`) so the controller
 * can later switch to a real browser Worker without changing its logic.
 */
export class MockWorker {
  #listeners = new Set();
  #runTimers = new Set();
  #active = null;
  #scheduler;
  #compileDelayMs;
  #stepDelayMs;
  #heartbeatMs;
  #terminationDelayMs;
  #stats;

  constructor({
    scheduler = defaultScheduler(),
    compileDelayMs = 35,
    stepDelayMs = 28,
    heartbeatMs = 40,
    terminationDelayMs = 0,
  } = {}) {
    this.#scheduler = scheduler;
    this.#compileDelayMs = compileDelayMs;
    this.#stepDelayMs = stepDelayMs;
    this.#heartbeatMs = heartbeatMs;
    this.#terminationDelayMs = terminationDelayMs;
    this.#stats = {
      compileRequests: 0,
      heartbeats: 0,
      cancelled: {
        manual: 0,
        superseded: 0,
        watchdog: 0,
      },
      terminated: 0,
      rejectedHostMessages: 0,
      staleCancellations: 0,
    };
  }

  get stats() {
    return {
      ...this.#stats,
      cancelled: { ...this.#stats.cancelled },
      activeRequestId: this.#active?.requestId ?? null,
      activeRevision: this.#active?.revision ?? null,
    };
  }

  addEventListener(type, listener) {
    if (type === "message" && typeof listener === "function") {
      this.#listeners.add(listener);
    }
  }

  removeEventListener(type, listener) {
    if (type === "message") {
      this.#listeners.delete(listener);
    }
  }

  postMessage(message) {
    const inspection = inspectMessage(message);
    if (!inspection.valid || !isHostMessage(message.kind)) {
      this.#stats.rejectedHostMessages += 1;
      return;
    }
    if (message.kind === MESSAGE_KIND.COMPILE_REQUEST) {
      this.#startCompile(message);
      return;
    }
    if (message.kind === MESSAGE_KIND.CANCEL) {
      this.#cancel(message);
    }
  }

  dispose() {
    this.#clearRunTimers();
    this.#active = null;
    this.#listeners.clear();
  }

  #emit(message) {
    const event = { data: message };
    for (const listener of [...this.#listeners]) {
      listener(event);
    }
  }

  #scheduleRun(callback, delay) {
    let timer = null;
    timer = this.#scheduler.setTimeout(() => {
      this.#runTimers.delete(timer);
      callback();
    }, delay);
    this.#runTimers.add(timer);
    return timer;
  }

  #clearRunTimers() {
    for (const timer of this.#runTimers) {
      this.#scheduler.clearTimeout(timer);
    }
    this.#runTimers.clear();
  }

  #emitIfActive(active, buildMessage) {
    if (this.#active !== active) {
      return false;
    }
    this.#emit(buildMessage());
    return true;
  }

  #startCompile(message) {
    const { presetId } = message.payload;
    const fixture = getFixtureById(presetId);
    if (!fixture) {
      this.#stats.rejectedHostMessages += 1;
      this.#emit(
        createCompileResult({
          revision: message.revision,
          requestId: message.requestId,
          status: "failure",
          summary: `Unknown preset "${presetId}".`,
        }),
      );
      return;
    }

    this.#clearRunTimers();
    this.#stats.compileRequests += 1;
    const active = {
      revision: message.revision,
      requestId: message.requestId,
      fixture,
      heartbeatSequence: 0,
    };
    this.#active = active;

    this.#emit(
      createHeartbeat({
        revision: active.revision,
        requestId: active.requestId,
        phase: "compiling",
        sequence: active.heartbeatSequence,
      }),
    );

    if (message.payload.source !== fixture.source) {
      this.#scheduleRun(() => {
        if (this.#active !== active) {
          return;
        }
        this.#emit(
          createCompileResult({
            revision: active.revision,
            requestId: active.requestId,
            status: "failure",
            summary: FIXTURE_SOURCE_MISMATCH_SUMMARY,
          }),
        );
        if (this.#active === active) {
          this.#active = null;
        }
      }, this.#compileDelayMs);
      return;
    }

    if (fixture.behavior === "runaway") {
      this.#scheduleHeartbeat(active);
      return;
    }

    let delay = this.#compileDelayMs;
    this.#scheduleRun(() => {
      this.#emitIfActive(active, () =>
        createDiagnosticsMessage({
          revision: active.revision,
          requestId: active.requestId,
          diagnostics: fixture.diagnostics,
        }),
      );
    }, delay);

    for (const patch of fixture.previewPatches) {
      delay += this.#stepDelayMs;
      this.#scheduleRun(() => {
        this.#emitIfActive(active, () =>
          createPreviewPatch({
            revision: active.revision,
            requestId: active.requestId,
            ...patch,
          }),
        );
      }, delay);
    }

    delay += this.#stepDelayMs;
    this.#scheduleRun(() => {
      if (this.#active !== active) {
        return;
      }
      this.#emit(
        createCompileResult({
          revision: active.revision,
          requestId: active.requestId,
          ...fixture.compileResult,
        }),
      );
      if (this.#active === active) {
        this.#active = null;
      }
    }, delay);
  }

  #scheduleHeartbeat(active) {
    this.#scheduleRun(() => {
      if (this.#active !== active) {
        return;
      }
      active.heartbeatSequence += 1;
      this.#stats.heartbeats += 1;
      this.#emit(
        createHeartbeat({
          revision: active.revision,
          requestId: active.requestId,
          phase: "guest-running",
          sequence: active.heartbeatSequence,
        }),
      );
      this.#scheduleHeartbeat(active);
    }, this.#heartbeatMs);
  }

  #cancel(message) {
    const reason = message.payload.reason;
    if (!CANCELLATION_REASONS.has(reason)) {
      this.#stats.rejectedHostMessages += 1;
      return;
    }
    const active = this.#active;
    if (
      !active ||
      active.revision !== message.revision ||
      active.requestId !== message.requestId
    ) {
      this.#stats.staleCancellations += 1;
      return;
    }

    this.#clearRunTimers();
    this.#active = null;
    this.#stats.cancelled[reason] += 1;

    const terminate = () => {
      this.#stats.terminated += 1;
      this.#emit(
        createTerminated({
          revision: message.revision,
          requestId: message.requestId,
          reason,
          acknowledged: true,
        }),
      );
    };

    if (this.#terminationDelayMs > 0) {
      this.#scheduler.setTimeout(terminate, this.#terminationDelayMs);
    } else {
      terminate();
    }
  }
}
