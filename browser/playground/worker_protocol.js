/**
 * Versioned message contract shared by the playground host and a future
 * browser compiler worker.
 *
 * Every message is stamped with a positive revision and the request it belongs
 * to. Hosts must reject messages that do not match their active request rather
 * than relying on transport ordering.
 */

export const PROTOCOL_VERSION = "kovar.playground.worker/1";

export const MESSAGE_KIND = Object.freeze({
  COMPILE_REQUEST: "compile_request",
  COMPILE_RESULT: "compile_result",
  DIAGNOSTICS: "diagnostics",
  PREVIEW_PATCH: "preview_patch",
  CANCEL: "cancel",
  TERMINATED: "terminated",
  HEARTBEAT: "heartbeat",
});

export const MESSAGE_KINDS = Object.freeze(Object.values(MESSAGE_KIND));

export const CANCEL_REASONS = Object.freeze([
  "manual",
  "superseded",
  "watchdog",
]);

export const COMPILE_STATUSES = Object.freeze([
  "success",
  "diagnostics",
  "failure",
]);

export const DIAGNOSTIC_SEVERITIES = Object.freeze([
  "error",
  "warning",
  "info",
]);

export const DIAGNOSTIC_MODES = Object.freeze([
  "modal",
  "linear",
  "lifetime",
]);

const WORKER_MESSAGE_KINDS = new Set([
  MESSAGE_KIND.COMPILE_RESULT,
  MESSAGE_KIND.DIAGNOSTICS,
  MESSAGE_KIND.PREVIEW_PATCH,
  MESSAGE_KIND.CANCEL,
  MESSAGE_KIND.TERMINATED,
  MESSAGE_KIND.HEARTBEAT,
]);

const HOST_MESSAGE_KINDS = new Set([
  MESSAGE_KIND.COMPILE_REQUEST,
  MESSAGE_KIND.CANCEL,
]);

export class ProtocolError extends Error {
  constructor(message, issues = []) {
    super(message);
    this.name = "ProtocolError";
    this.issues = issues;
  }
}

function isRecord(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function isPositiveInteger(value) {
  return Number.isInteger(value) && value > 0;
}

function isNonEmptyString(value) {
  return typeof value === "string" && value.trim().length > 0;
}

function validateDiagnostic(issuePrefix, diagnostic, issues) {
  if (!isRecord(diagnostic)) {
    issues.push(`${issuePrefix}: must be an object`);
    return;
  }
  if (!isNonEmptyString(diagnostic.code)) {
    issues.push(`${issuePrefix}.code: must be a non-empty string`);
  }
  if (!DIAGNOSTIC_SEVERITIES.includes(diagnostic.severity)) {
    issues.push(`${issuePrefix}.severity: unsupported severity`);
  }
  if (!DIAGNOSTIC_MODES.includes(diagnostic.mode)) {
    issues.push(`${issuePrefix}.mode: unsupported diagnostic mode`);
  }
  if (!isNonEmptyString(diagnostic.message)) {
    issues.push(`${issuePrefix}.message: must be a non-empty string`);
  }
  if (!isRecord(diagnostic.span)) {
    issues.push(`${issuePrefix}.span: must be an object`);
  } else {
    if (!isPositiveInteger(diagnostic.span.line)) {
      issues.push(`${issuePrefix}.span.line: must be a positive integer`);
    }
    if (!isPositiveInteger(diagnostic.span.column)) {
      issues.push(`${issuePrefix}.span.column: must be a positive integer`);
    }
  }
  if (diagnostic.mode === "modal" && !isRecord(diagnostic.modal)) {
    issues.push(`${issuePrefix}.modal: required for modal diagnostics`);
  }
}

function validatePayload(kind, payload, issues) {
  if (!isRecord(payload)) {
    issues.push("payload: must be an object");
    return;
  }

  switch (kind) {
    case MESSAGE_KIND.COMPILE_REQUEST:
      if (!isNonEmptyString(payload.source)) {
        issues.push("payload.source: must be a non-empty string");
      }
      if (!isNonEmptyString(payload.presetId)) {
        issues.push("payload.presetId: must be a non-empty string");
      }
      if (
        payload.watchdogMs !== undefined &&
        (!Number.isInteger(payload.watchdogMs) || payload.watchdogMs < 0)
      ) {
        issues.push("payload.watchdogMs: must be a non-negative integer");
      }
      break;

    case MESSAGE_KIND.COMPILE_RESULT:
      if (!COMPILE_STATUSES.includes(payload.status)) {
        issues.push("payload.status: unsupported compile status");
      }
      if (
        payload.summary !== undefined &&
        typeof payload.summary !== "string"
      ) {
        issues.push("payload.summary: must be a string");
      }
      break;

    case MESSAGE_KIND.DIAGNOSTICS: {
      const { diagnostics } = payload;
      if (!Array.isArray(diagnostics)) {
        issues.push("payload.diagnostics: must be an array");
        break;
      }
      for (let index = 0; index < diagnostics.length; index += 1) {
        const issuePrefix = `payload.diagnostics[${index}]`;
        if (!Object.hasOwn(diagnostics, index)) {
          issues.push(`${issuePrefix}: missing diagnostic`);
          break;
        }
        validateDiagnostic(issuePrefix, diagnostics[index], issues);
      }
      break;
    }

    case MESSAGE_KIND.PREVIEW_PATCH:
      if (!isPositiveInteger(payload.treeVersion)) {
        issues.push("payload.treeVersion: must be a positive integer");
      }
      if (
        (payload.mode === "replace" || payload.baseVersion !== undefined) &&
        (!Number.isInteger(payload.baseVersion) || payload.baseVersion < 0)
      ) {
        issues.push("payload.baseVersion: must be a non-negative integer");
      }
      if (payload.mode !== "replace" && payload.mode !== "patch") {
        issues.push("payload.mode: must be replace or patch");
      }
      if (payload.mode === "replace" && !isRecord(payload.tree)) {
        issues.push("payload.tree: required for replace patches");
      }
      if (payload.mode === "patch" && !Array.isArray(payload.operations)) {
        issues.push("payload.operations: required for patch operations");
      }
      break;

    case MESSAGE_KIND.CANCEL:
      if (!CANCEL_REASONS.includes(payload.reason)) {
        issues.push("payload.reason: unsupported cancel reason");
      }
      break;

    case MESSAGE_KIND.TERMINATED:
      if (!CANCEL_REASONS.includes(payload.reason)) {
        issues.push("payload.reason: unsupported termination reason");
      }
      if (
        payload.acknowledged !== undefined &&
        typeof payload.acknowledged !== "boolean"
      ) {
        issues.push("payload.acknowledged: must be a boolean");
      }
      break;

    case MESSAGE_KIND.HEARTBEAT:
      if (!isNonEmptyString(payload.phase)) {
        issues.push("payload.phase: must be a non-empty string");
      }
      if (!Number.isInteger(payload.sequence) || payload.sequence < 0) {
        issues.push("payload.sequence: must be a non-negative integer");
      }
      break;

    default:
      issues.push("kind: unsupported message kind");
  }
}

export function inspectMessage(message) {
  const issues = [];
  if (!isRecord(message)) {
    return { valid: false, issues: ["message: must be an object"] };
  }
  if (message.protocol !== PROTOCOL_VERSION) {
    issues.push(`protocol: expected ${PROTOCOL_VERSION}`);
  }
  if (!MESSAGE_KINDS.includes(message.kind)) {
    issues.push("kind: must be a supported message kind");
  }
  if (!isPositiveInteger(message.revision)) {
    issues.push("revision: must be a positive integer");
  }
  if (!isNonEmptyString(message.requestId)) {
    issues.push("requestId: must be a non-empty string");
  }
  if (!isRecord(message.payload)) {
    issues.push("payload: must be an object");
  } else if (MESSAGE_KINDS.includes(message.kind)) {
    validatePayload(message.kind, message.payload, issues);
  }
  return { valid: issues.length === 0, issues };
}

export function validateMessage(message) {
  const inspection = inspectMessage(message);
  if (!inspection.valid) {
    throw new ProtocolError(
      `Invalid ${message?.kind ?? "unknown"} message`,
      inspection.issues,
    );
  }
  return message;
}

export function createMessage(kind, { revision, requestId, payload = {} }) {
  const message = {
    protocol: PROTOCOL_VERSION,
    kind,
    revision,
    requestId,
    payload,
  };
  return validateMessage(message);
}

export function createCompileRequest({
  revision,
  requestId,
  source,
  presetId,
  watchdogMs,
}) {
  return createMessage(MESSAGE_KIND.COMPILE_REQUEST, {
    revision,
    requestId,
    payload: { source, presetId, watchdogMs },
  });
}

export function createCompileResult({
  revision,
  requestId,
  status,
  summary,
}) {
  return createMessage(MESSAGE_KIND.COMPILE_RESULT, {
    revision,
    requestId,
    payload: { status, summary },
  });
}

export function createDiagnosticsMessage({
  revision,
  requestId,
  diagnostics,
}) {
  return createMessage(MESSAGE_KIND.DIAGNOSTICS, {
    revision,
    requestId,
    payload: { diagnostics },
  });
}

export function createPreviewPatch({
  revision,
  requestId,
  treeVersion,
  baseVersion,
  mode,
  tree,
  operations,
}) {
  return createMessage(MESSAGE_KIND.PREVIEW_PATCH, {
    revision,
    requestId,
    payload: { treeVersion, baseVersion, mode, tree, operations },
  });
}

export function createCancel({ revision, requestId, reason }) {
  return createMessage(MESSAGE_KIND.CANCEL, {
    revision,
    requestId,
    payload: { reason },
  });
}

export function createTerminated({
  revision,
  requestId,
  reason,
  acknowledged,
}) {
  return createMessage(MESSAGE_KIND.TERMINATED, {
    revision,
    requestId,
    payload: { reason, acknowledged },
  });
}

export function createHeartbeat({
  revision,
  requestId,
  phase,
  sequence,
}) {
  return createMessage(MESSAGE_KIND.HEARTBEAT, {
    revision,
    requestId,
    payload: { phase, sequence },
  });
}

export function isHostMessage(kind) {
  return HOST_MESSAGE_KINDS.has(kind);
}

export function isWorkerMessage(kind) {
  return WORKER_MESSAGE_KINDS.has(kind);
}

/**
 * Tracks the only request whose output may affect the playground.
 *
 * Beginning a run or invalidating an edited draft always increases the
 * revision. A message is accepted only while the gate is active and both its
 * revision and request id match exactly.
 */
export class RevisionGate {
  #revision;
  #requestId = null;
  #active = false;

  constructor(initialRevision = 0) {
    if (!Number.isInteger(initialRevision) || initialRevision < 0) {
      throw new TypeError("initialRevision must be a non-negative integer");
    }
    this.#revision = initialRevision;
  }

  get revision() {
    return this.#revision;
  }

  get requestId() {
    return this.#requestId;
  }

  get active() {
    return this.#active;
  }

  beginNext(requestId) {
    if (!isNonEmptyString(requestId)) {
      throw new TypeError("requestId must be a non-empty string");
    }
    this.#revision += 1;
    this.#requestId = requestId;
    this.#active = true;
    return {
      revision: this.#revision,
      requestId: this.#requestId,
    };
  }

  invalidateDraft() {
    this.#revision += 1;
    this.#requestId = null;
    this.#active = false;
    return this.#revision;
  }

  settle(requestId) {
    if (this.#active && this.#requestId === requestId) {
      this.#active = false;
    }
  }

  matches(message) {
    return (
      inspectMessage(message).valid &&
      this.#active &&
      message.revision === this.#revision &&
      message.requestId === this.#requestId
    );
  }
}
