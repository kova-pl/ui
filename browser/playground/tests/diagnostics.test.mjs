import assert from "node:assert/strict";
import test from "node:test";

import {
  createCancellationDiagnostic,
  diagnosticsViewChanged,
  formatDiagnosticMode,
  formatDiagnosticSeverity,
  formatModalState,
  formatSpan,
  formatSpanRange,
  normalizeDiagnostic,
  normalizeDiagnostics,
  summarizeDiagnostics,
} from "../diagnostics.js";
import { modalDiagnosticFixture } from "../fixtures/modal_diagnostic.js";

test("modal diagnostics normalize revision, span, code, and modal state", () => {
  const diagnostic = normalizeDiagnostic(
    modalDiagnosticFixture.diagnostics[0],
    17,
  );

  assert.equal(diagnostic.revision, 17);
  assert.equal(diagnostic.code, "KUI-2104");
  assert.equal(diagnostic.severity, "error");
  assert.equal(diagnostic.mode, "modal");
  assert.equal(diagnostic.spanLabel, "12:12");
  assert.equal(diagnostic.rangeLabel, "12:12\u201312:28");
  assert.equal(diagnostic.modal.state, "open");
  assert.equal(diagnostic.modal.blocking, true);
  assert.equal(diagnostic.modal.dismissible, false);
  assert.equal(formatModalState(diagnostic), "Open / blocking");
});

test("diagnostic formatting covers modal, linear, and lifetime modes", () => {
  assert.deepEqual(
    normalizeDiagnostics(
      [
        modalDiagnosticFixture.diagnostics[0],
        {
          code: "KUI-1102",
          severity: "warning",
          mode: "linear",
          message: "Expected a Column child.",
          span: { line: 9, column: 5, endLine: 9, endColumn: 11 },
        },
        {
          code: "KUI-5101",
          severity: "info",
          mode: "lifetime",
          message: "Signal storage lasts for the view lifetime.",
          span: { line: 3, column: 1, endLine: 3, endColumn: 8 },
        },
      ],
      4,
    ).map((diagnostic) => ({
      mode: formatDiagnosticMode(diagnostic.mode),
      severity: formatDiagnosticSeverity(diagnostic.severity),
      revision: diagnostic.revision,
    })),
    [
      { mode: "Modal", severity: "Error", revision: 4 },
      { mode: "Linear", severity: "Warning", revision: 4 },
      { mode: "Lifetime", severity: "Info", revision: 4 },
    ],
  );

  const linearOnly = normalizeDiagnostic(
    {
      code: "KUI-1102",
      severity: "warning",
      mode: "linear",
      message: "Expected a Column child.",
      span: { line: 9, column: 5, endLine: 9, endColumn: 11 },
    },
    2,
  );
  assert.equal(formatModalState(linearOnly), "Not modal");
  assert.equal(formatSpan(linearOnly.span), "9:5");
  assert.equal(formatSpanRange(linearOnly.span), "9:5\u20139:11");
});

test("diagnostic summaries prioritize errors and count modal entries", () => {
  const diagnostics = normalizeDiagnostics(
    [
      modalDiagnosticFixture.diagnostics[0],
      {
        code: "KUI-1102",
        severity: "warning",
        mode: "linear",
        message: "A warning.",
        span: { line: 2, column: 1, endLine: 2, endColumn: 2 },
      },
      {
        code: "KUI-5101",
        severity: "info",
        mode: "lifetime",
        message: "An informational note.",
        span: { line: 1, column: 1, endLine: 1, endColumn: 2 },
      },
    ],
    8,
  );
  const summary = summarizeDiagnostics(diagnostics);
  assert.equal(summary.total, 3);
  assert.equal(summary.errors, 1);
  assert.equal(summary.warnings, 1);
  assert.equal(summary.infos, 1);
  assert.equal(summary.modal, 1);
  assert.equal(summary.hasModal, true);
  assert.equal(summary.highestSeverity, "error");
});

test("diagnostic view rebuilds for new arrays and run-state changes", () => {
  const diagnostics = normalizeDiagnostics(
    [modalDiagnosticFixture.diagnostics[0]],
    5,
  );
  const view = {
    status: "diagnostics",
    revision: 5,
    diagnosticsRevision: 5,
    diagnostics,
  };

  assert.equal(diagnosticsViewChanged(null, view), true);
  assert.equal(diagnosticsViewChanged({ ...view }, view), false);

  const corrected = normalizeDiagnostics(
    [
      {
        ...modalDiagnosticFixture.diagnostics[0],
        span: { line: 13, column: 2, endLine: 13, endColumn: 9 },
      },
    ],
    5,
  );
  assert.equal(
    diagnosticsViewChanged({ ...view }, { ...view, diagnostics: corrected }),
    true,
  );
  assert.equal(
    diagnosticsViewChanged({ ...view }, { ...view, status: "success" }),
    true,
  );
});

test("cancellation diagnostics are host lifetime records tied to a revision", () => {
  const watchdog = createCancellationDiagnostic({
    reason: "watchdog",
    revision: 12,
    watchdogMs: 750,
  });
  assert.equal(watchdog.code, "PG-4002");
  assert.equal(watchdog.origin, "host");
  assert.equal(watchdog.mode, "lifetime");
  assert.equal(watchdog.revision, 12);
  assert.match(watchdog.message, /750 ms/);
  assert.equal(watchdog.spanLabel, "1:1");

  const manual = createCancellationDiagnostic({
    reason: "manual",
    revision: 13,
  });
  assert.equal(manual.code, "PG-4001");
  assert.match(manual.message, /cancelled by user/i);
});

test("diagnostics reject missing revisions and invalid modal details", () => {
  assert.throws(
    () => normalizeDiagnostic(modalDiagnosticFixture.diagnostics[0], 0),
    /revision/,
  );
  assert.throws(
    () =>
      normalizeDiagnostic(
        {
          ...modalDiagnosticFixture.diagnostics[0],
          modal: null,
        },
        1,
      ),
    /modal details/,
  );
});
