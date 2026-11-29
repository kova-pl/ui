import {
  DIAGNOSTIC_MODES,
  DIAGNOSTIC_SEVERITIES,
} from "./worker_protocol.js";

const MODE_LABELS = Object.freeze({
  modal: "Modal",
  linear: "Linear",
  lifetime: "Lifetime",
});

const SEVERITY_LABELS = Object.freeze({
  error: "Error",
  warning: "Warning",
  info: "Info",
});

const CANCELLATION_CODES = Object.freeze({
  manual: "PG-4001",
  watchdog: "PG-4002",
  superseded: "PG-4003",
});

function isRecord(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function requirePositiveInteger(value, label) {
  if (!Number.isInteger(value) || value < 1) {
    throw new TypeError(`${label} must be a positive integer`);
  }
}

function normalizeSpan(span) {
  if (!isRecord(span)) {
    throw new TypeError("diagnostic span must be an object");
  }
  requirePositiveInteger(span.line, "span.line");
  requirePositiveInteger(span.column, "span.column");
  const endLine = span.endLine ?? span.line;
  const endColumn = span.endColumn ?? span.column;
  requirePositiveInteger(endLine, "span.endLine");
  requirePositiveInteger(endColumn, "span.endColumn");
  if (endLine < span.line || (endLine === span.line && endColumn < span.column)) {
    throw new RangeError("diagnostic span end must not precede its start");
  }
  return {
    line: span.line,
    column: span.column,
    endLine,
    endColumn,
  };
}

function normalizeModal(modal) {
  if (!isRecord(modal)) {
    throw new TypeError("modal diagnostics require modal details");
  }
  if (typeof modal.state !== "string" || modal.state.trim() === "") {
    throw new TypeError("diagnostic modal state must be a non-empty string");
  }
  return {
    state: modal.state,
    title: typeof modal.title === "string" ? modal.title : "",
    blocking: modal.blocking === true,
    dismissible: modal.dismissible === true,
  };
}

export function formatSpan(span) {
  return `${span.line}:${span.column}`;
}

export function formatSpanRange(span) {
  const start = formatSpan(span);
  const end = `${span.endLine}:${span.endColumn}`;
  return start === end ? start : `${start}\u2013${end}`;
}

export function formatDiagnosticMode(mode) {
  return MODE_LABELS[mode] ?? "Unknown";
}

export function formatDiagnosticSeverity(severity) {
  return SEVERITY_LABELS[severity] ?? "Unknown";
}

export function formatModalState(diagnostic) {
  if (diagnostic.mode !== "modal" || !diagnostic.modal) {
    return "Not modal";
  }
  const state = diagnostic.modal.state;
  if (diagnostic.modal.blocking && state === "open") {
    return "Open / blocking";
  }
  return state.charAt(0).toUpperCase() + state.slice(1);
}

export function normalizeDiagnostic(raw, revision, index = 0) {
  requirePositiveInteger(revision, "diagnostic revision");
  if (!isRecord(raw)) {
    throw new TypeError("diagnostic must be an object");
  }
  if (typeof raw.code !== "string" || raw.code.trim() === "") {
    throw new TypeError("diagnostic code must be a non-empty string");
  }
  if (!DIAGNOSTIC_SEVERITIES.includes(raw.severity)) {
    throw new TypeError(`unsupported diagnostic severity: ${raw.severity}`);
  }
  if (!DIAGNOSTIC_MODES.includes(raw.mode)) {
    throw new TypeError(`unsupported diagnostic mode: ${raw.mode}`);
  }
  if (typeof raw.message !== "string" || raw.message.trim() === "") {
    throw new TypeError("diagnostic message must be a non-empty string");
  }

  const span = normalizeSpan(raw.span);
  const modal = raw.mode === "modal" ? normalizeModal(raw.modal) : null;

  return Object.freeze({
    revision,
    index,
    origin: raw.origin === "host" ? "host" : "compiler",
    code: raw.code,
    severity: raw.severity,
    mode: raw.mode,
    title:
      typeof raw.title === "string" && raw.title.trim() !== ""
        ? raw.title
        : raw.code,
    message: raw.message,
    hint: typeof raw.hint === "string" ? raw.hint : "",
    span,
    spanLabel: formatSpan(span),
    rangeLabel: formatSpanRange(span),
    modal,
  });
}

export function normalizeDiagnostics(diagnostics, revision) {
  if (!Array.isArray(diagnostics)) {
    throw new TypeError("diagnostics must be an array");
  }
  return Object.freeze(
    diagnostics.map((diagnostic, index) =>
      normalizeDiagnostic(diagnostic, revision, index),
    ),
  );
}

export function summarizeDiagnostics(diagnostics) {
  const summary = {
    errors: 0,
    warnings: 0,
    infos: 0,
    modal: 0,
    total: diagnostics.length,
    highestSeverity: "none",
    hasModal: false,
  };

  for (const diagnostic of diagnostics) {
    if (diagnostic.severity === "error") {
      summary.errors += 1;
    } else if (diagnostic.severity === "warning") {
      summary.warnings += 1;
    } else {
      summary.infos += 1;
    }
    if (diagnostic.mode === "modal") {
      summary.modal += 1;
    }
  }

  summary.hasModal = summary.modal > 0;
  if (summary.errors > 0) {
    summary.highestSeverity = "error";
  } else if (summary.warnings > 0) {
    summary.highestSeverity = "warning";
  } else if (summary.infos > 0) {
    summary.highestSeverity = "info";
  }

  return Object.freeze(summary);
}

export function diagnosticsViewChanged(previous, state) {
  if (!previous) {
    return true;
  }
  return (
    previous.status !== state.status ||
    previous.revision !== state.revision ||
    previous.diagnosticsRevision !== state.diagnosticsRevision ||
    previous.diagnostics !== state.diagnostics
  );
}

export function createCancellationDiagnostic({
  reason,
  revision,
  watchdogMs,
  beforeDispatch = false,
}) {
  if (!Object.hasOwn(CANCELLATION_CODES, reason)) {
    throw new TypeError(`unsupported cancellation reason: ${reason}`);
  }
  const messages = {
    manual: "Execution cancelled by user. The guest was terminated safely.",
    watchdog: `Watchdog stopped the guest after ${watchdogMs} ms without a compile result.`,
    superseded: "The previous guest was superseded by a newer revision.",
  };
  const titles = {
    manual: "Guest cancelled",
    watchdog: "Watchdog timeout",
    superseded: "Guest superseded",
  };
  return normalizeDiagnostic(
    {
      code: CANCELLATION_CODES[reason],
      severity: "warning",
      mode: "lifetime",
      title: titles[reason],
      message: beforeDispatch
        ? "Execution cancelled before dispatch."
        : messages[reason],
      span: { line: 1, column: 1, endLine: 1, endColumn: 1 },
      hint:
        reason === "watchdog"
          ? "Review loop termination or raise the watchdog interval."
          : "The playground remains ready for a new run.",
      origin: "host",
    },
    revision,
  );
}
