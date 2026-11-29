import {
  PlaygroundController,
  RUN_STATUS,
} from "./controller.js";
import {
  diagnosticsViewChanged,
  formatDiagnosticMode,
  formatDiagnosticSeverity,
  formatModalState,
} from "./diagnostics.js";
import {
  DEFAULT_FIXTURE_ID,
  getFixtureById,
  getFixtureOptions,
} from "./fixtures/index.js";
import { MockWorker } from "./mock_worker.js";
import { renderPreviewDocument } from "./preview.js";
import { PROTOCOL_VERSION } from "./worker_protocol.js";

const STATUS_VIEW = Object.freeze({
  [RUN_STATUS.IDLE]: { label: "Idle" },
  [RUN_STATUS.RUNNING]: { label: "Compiling" },
  [RUN_STATUS.SUCCESS]: { label: "Compiled" },
  [RUN_STATUS.DIAGNOSTICS]: { label: "Diagnostics" },
  [RUN_STATUS.CANCELLED]: { label: "Cancelled" },
  [RUN_STATUS.DRAFT]: { label: "Draft" },
  [RUN_STATUS.ERROR]: { label: "Error" },
});

const GUEST_LABELS = Object.freeze({
  idle: "idle",
  booting: "booting",
  compiling: "compiling",
  "guest-running": "running",
  "preview-ready": "preview ready",
  terminating: "terminating",
  terminated: "terminated",
  settled: "settled",
});

function requiredElement(id) {
  const element = document.getElementById(id);
  if (!element) {
    throw new Error(`Playground shell is missing #${id}`);
  }
  return element;
}

const elements = {
  protocolVersion: requiredElement("protocol-version"),
  runStatus: requiredElement("run-status"),
  fixtureSelect: requiredElement("fixture-select"),
  fixtureNote: requiredElement("fixture-note"),
  watchdogInput: requiredElement("watchdog-input"),
  watchdogNote: requiredElement("watchdog-note"),
  runButton: requiredElement("run-button"),
  stopButton: requiredElement("stop-button"),
  notice: requiredElement("playground-notice"),
  activeRevision: requiredElement("active-revision"),
  compiledRevision: requiredElement("compiled-revision"),
  guestState: requiredElement("guest-state"),
  heartbeatCount: requiredElement("heartbeat-count"),
  runSummary: requiredElement("run-summary"),
  sourceEditor: requiredElement("source-editor"),
  lineNumbers: requiredElement("line-numbers"),
  cursorPosition: requiredElement("cursor-position"),
  editorHint: requiredElement("editor-hint"),
  sourceState: requiredElement("source-state"),
  previewFrame: requiredElement("preview-frame"),
  previewStage: requiredElement("preview-stage"),
  previewEmpty: requiredElement("preview-empty"),
  previewEmptyTitle: requiredElement("preview-empty-title"),
  previewEmptyText: requiredElement("preview-empty-text"),
  previewRevision: requiredElement("preview-revision"),
  previewStatus: requiredElement("preview-status"),
  diagnosticsPanel: requiredElement("diagnostics-panel"),
  diagnosticsCount: requiredElement("diagnostics-count"),
  diagnosticsSummary: requiredElement("diagnostics-summary"),
  diagnosticsList: requiredElement("diagnostics-list"),
  diagnosticsRevision: requiredElement("diagnostics-revision"),
  staleCount: requiredElement("stale-count"),
  activityList: requiredElement("activity-list"),
};

const worker = new MockWorker();
const controller = new PlaygroundController({ worker });

let currentFixture = null;
let lastPreviewKey = null;
let lastDiagnosticsRender = null;
let lastActivityKey = null;

function createElement(tag, className, text) {
  const element = document.createElement(tag);
  if (className) {
    element.className = className;
  }
  if (text !== undefined) {
    element.textContent = text;
  }
  return element;
}

function setText(element, text) {
  if (element.textContent !== text) {
    element.textContent = text;
  }
}

function setDataset(element, key, value) {
  if (element.dataset[key] !== String(value)) {
    element.dataset[key] = String(value);
  }
}

function populateFixtures() {
  const options = getFixtureOptions();
  const fragment = document.createDocumentFragment();
  for (const fixture of options) {
    const option = document.createElement("option");
    option.value = fixture.id;
    option.textContent = fixture.label;
    option.title = fixture.summary;
    fragment.append(option);
  }
  elements.fixtureSelect.replaceChildren(fragment);
}

function updateEditorMetrics() {
  const source = elements.sourceEditor.value;
  const lineCount = source.split("\n").length;
  elements.lineNumbers.textContent = Array.from(
    { length: lineCount },
    (_, index) => index + 1,
  ).join("\n");
  elements.lineNumbers.scrollTop = elements.sourceEditor.scrollTop;

  const caret = elements.sourceEditor.selectionStart ?? 0;
  const beforeCaret = source.slice(0, caret).split("\n");
  const line = beforeCaret.length;
  const column = beforeCaret.at(-1).length + 1;
  setText(elements.cursorPosition, `Ln ${line}, Col ${column}`);
}

function loadFixture(id, { invalidate = true } = {}) {
  const fixture =
    getFixtureById(id) ?? getFixtureById(DEFAULT_FIXTURE_ID) ?? null;
  if (!fixture) {
    showNotice("No playground fixtures are available.");
    return;
  }
  if (invalidate) {
    controller.noteSourceChange();
  }
  currentFixture = fixture;
  elements.fixtureSelect.value = fixture.id;
  elements.sourceEditor.value = fixture.source;
  elements.fixtureNote.textContent = fixture.summary;
  updateEditorMetrics();
  renderState(controller.state);
}

function readWatchdogMs() {
  const raw = elements.watchdogInput.value.trim();
  if (raw === "") {
    return controller.state.watchdogMs;
  }
  const value = Number(raw);
  if (!Number.isFinite(value) || value < 0 || value > 60000) {
    throw new Error("Watchdog must be a number from 0 to 60000 ms.");
  }
  return Math.round(value);
}

function updateWatchdogNote() {
  const raw = elements.watchdogInput.value.trim();
  if (raw === "") {
    setText(elements.watchdogNote, "Uses the last configured timeout.");
    return;
  }
  const value = Number(raw);
  if (!Number.isFinite(value) || value < 0 || value > 60000) {
    setText(elements.watchdogNote, "Enter a timeout from 0 to 60000 ms.");
    return;
  }
  setText(
    elements.watchdogNote,
    value === 0
      ? "Timeout disabled; Stop remains available."
      : `Auto-cancel after ${Math.round(value)} ms.`,
  );
}

function showNotice(message) {
  elements.notice.textContent = message;
  elements.notice.hidden = false;
}

function clearNotice() {
  elements.notice.textContent = "";
  elements.notice.hidden = true;
}

function startRun() {
  clearNotice();
  const source = elements.sourceEditor.value;
  if (source.trim() === "") {
    showNotice("Add source before running a revision.");
    elements.sourceEditor.focus();
    return;
  }

  let watchdogMs;
  try {
    watchdogMs = readWatchdogMs();
  } catch (error) {
    showNotice(error.message);
    elements.watchdogInput.focus();
    return;
  }

  try {
    controller.run({
      source,
      presetId: elements.fixtureSelect.value || currentFixture?.id,
      watchdogMs,
    });
  } catch (error) {
    showNotice(`Could not start revision: ${error.message}`);
  }
}

function stopRun() {
  clearNotice();
  controller.stop("manual");
}

function sourceStateCopy(state) {
  const edited =
    currentFixture !== null &&
    elements.sourceEditor.value !== currentFixture.source;
  if (edited) {
    return { label: "Edited draft", tone: "warning" };
  }
  if (state.status === RUN_STATUS.RUNNING) {
    return { label: `Rev #${state.revision} in flight`, tone: "running" };
  }
  if (state.status === RUN_STATUS.DRAFT) {
    return { label: `Draft rev #${state.revision}`, tone: "warning" };
  }
  if (state.status === RUN_STATUS.SUCCESS) {
    return { label: `Rev #${state.revision} compiled`, tone: "success" };
  }
  if (state.status === RUN_STATUS.DIAGNOSTICS) {
    return { label: `Rev #${state.revision} diagnosed`, tone: "error" };
  }
  if (state.status === RUN_STATUS.CANCELLED) {
    return { label: `Rev #${state.revision} cancelled`, tone: "warning" };
  }
  if (state.status === RUN_STATUS.ERROR) {
    return { label: `Rev #${state.revision} failed`, tone: "error" };
  }
  return { label: "Fixture source", tone: "idle" };
}

function updateControls(state) {
  const statusView = STATUS_VIEW[state.status] ?? { label: "Unknown" };
  setText(elements.runStatus, statusView.label);
  setDataset(elements.runStatus, "status", state.status);
  document.body.dataset.status = state.status;

  setText(
    elements.activeRevision,
    state.revision > 0 ? `#${state.revision}` : "\u2014",
  );
  setText(
    elements.compiledRevision,
    state.compiledRevision ? `#${state.compiledRevision}` : "\u2014",
  );
  setText(
    elements.guestState,
    GUEST_LABELS[state.guestState] ?? state.guestState,
  );
  setText(elements.heartbeatCount, String(state.heartbeatSequence));
  setText(elements.runSummary, state.summary);

  elements.stopButton.disabled = !state.active;
  setText(
    elements.runButton,
    state.active ? "Run newer revision" : "Run revision",
  );
  elements.runButton.disabled = elements.sourceEditor.value.trim() === "";
  elements.sourceEditor.setAttribute("aria-busy", String(state.active));

  const sourceState = sourceStateCopy(state);
  setText(elements.sourceState, sourceState.label);
  setDataset(elements.sourceState, "tone", sourceState.tone);
  setText(
    elements.editorHint,
    state.active
      ? `Editing now cancels revision #${state.revision}.`
      : "Edits invalidate compiled output.",
  );
}

function previewEmptyCopy(state) {
  if (state.status === RUN_STATUS.RUNNING) {
    return {
      title: `Compiling revision #${state.revision}`,
      text: "Preview patches appear only when their revision matches the active run.",
    };
  }
  if (state.status === RUN_STATUS.DIAGNOSTICS) {
    return {
      title: `No preview for revision #${state.revision}`,
      text: "The compiler stopped with diagnostics. Fix the source, then run a new revision.",
    };
  }
  if (state.status === RUN_STATUS.CANCELLED) {
    return {
      title: "Guest terminated",
      text: "The revision was cancelled without leaving a preview. A new run can recover immediately.",
    };
  }
  if (state.status === RUN_STATUS.DRAFT) {
    return {
      title: "Preview invalidated",
      text: "The source changed after the last output. Run the draft to receive matching patches.",
    };
  }
  if (state.status === RUN_STATUS.SUCCESS) {
    return {
      title: "No preview emitted",
      text: "The compiler completed this revision without a render tree patch.",
    };
  }
  if (state.status === RUN_STATUS.ERROR) {
    return {
      title: "Preview unavailable",
      text: "The worker could not complete this revision. Check the run summary or activity trace.",
    };
  }
  return {
    title: "Awaiting preview",
    text: "Run the counter fixture to mount a deterministic guest preview.",
  };
}

function renderPreview(state) {
  const preview =
    state.preview && state.preview.revision === state.revision
      ? state.preview
      : null;

  if (!preview) {
    if (lastPreviewKey !== null) {
      elements.previewFrame.srcdoc = "";
      lastPreviewKey = null;
    }
    elements.previewFrame.setAttribute("aria-hidden", "true");
    elements.previewFrame.tabIndex = -1;
    elements.previewEmpty.hidden = false;
    setDataset(elements.previewStage, "state", state.status);
    setText(elements.previewRevision, "rev \u2014");
    setText(elements.previewStatus, "No preview for the active revision.");
    const copy = previewEmptyCopy(state);
    setText(elements.previewEmptyTitle, copy.title);
    setText(elements.previewEmptyText, copy.text);
    return;
  }

  elements.previewFrame.removeAttribute("aria-hidden");
  elements.previewFrame.tabIndex = 0;
  elements.previewEmpty.hidden = true;
  setDataset(elements.previewStage, "state", "ready");
  setText(
    elements.previewRevision,
    `rev #${preview.revision} \u00b7 v${preview.version}`,
  );
  setText(
    elements.previewStatus,
    `Revision #${preview.revision} \u00b7 tree v${preview.version}`,
  );

  const key = `${preview.revision}:${preview.version}`;
  if (key !== lastPreviewKey) {
    lastPreviewKey = key;
    elements.previewFrame.title =
      `Kovar UI preview for revision ${preview.revision}`;
    elements.previewFrame.srcdoc = renderPreviewDocument(preview.tree, {
      revision: preview.revision,
      title: `Kovar UI preview \u00b7 revision ${preview.revision}`,
    });
  }
}

function appendEmptyState(container, { mark, title, text, className = "" }) {
  const wrapper = createElement(
    "div",
    `empty-state diagnostics-empty ${className}`.trim(),
  );
  wrapper.append(
    createElement("span", "empty-mark", mark),
    createElement("h3", "", title),
    createElement("p", "", text),
  );
  container.append(wrapper);
}

function diagnosticEmptyCopy(state) {
  if (state.status === RUN_STATUS.RUNNING) {
    return {
      title: `Watching revision #${state.revision}`,
      text: "Only diagnostics stamped with this exact revision can enter the panel.",
    };
  }
  if (state.status === RUN_STATUS.SUCCESS) {
    return {
      title: `Revision #${state.revision} is clean`,
      text: "The worker completed without emitting diagnostics.",
    };
  }
  if (state.status === RUN_STATUS.DIAGNOSTICS) {
    return {
      title: "No diagnostic details",
      text: "The worker reported a failing revision without diagnostic records.",
    };
  }
  if (state.status === RUN_STATUS.DRAFT) {
    return {
      title: `Revision #${state.revision} is a draft`,
      text: "Run the edited source to compile a fresh diagnostic set.",
    };
  }
  if (state.status === RUN_STATUS.ERROR) {
    return {
      title: "Run failed",
      text: "No revision-bound diagnostics were produced by the worker.",
    };
  }
  return {
    title: "No session diagnostics",
    text: "Compile a fixture to inspect its exact revision.",
  };
}

function summaryLabel(summary) {
  const parts = [];
  if (summary.errors > 0) {
    parts.push(`${summary.errors} error${summary.errors === 1 ? "" : "s"}`);
  }
  if (summary.warnings > 0) {
    parts.push(
      `${summary.warnings} warning${summary.warnings === 1 ? "" : "s"}`,
    );
  }
  if (summary.infos > 0) {
    parts.push(`${summary.infos} info`);
  }
  if (summary.modal > 0) {
    parts.push(`${summary.modal} modal`);
  }
  return parts.join(" \u00b7 ") || "Diagnostics";
}

function buildDiagnosticCard(diagnostic) {
  const card = createElement("article", "diagnostic-card");
  card.dataset.mode = diagnostic.mode;
  card.dataset.severity = diagnostic.severity;
  card.dataset.revision = String(diagnostic.revision);
  card.setAttribute(
    "aria-label",
    `${formatDiagnosticSeverity(diagnostic.severity)} ${diagnostic.code}`,
  );

  const head = createElement("div", "diagnostic-head");
  const severity = createElement(
    "span",
    "severity-chip",
    formatDiagnosticSeverity(diagnostic.severity),
  );
  severity.dataset.severity = diagnostic.severity;
  const code = createElement("code", "", diagnostic.code);
  const mode = createElement(
    "span",
    "mode-chip",
    formatDiagnosticMode(diagnostic.mode),
  );
  mode.dataset.mode = diagnostic.mode;
  const span = createElement("span", "span-chip", diagnostic.rangeLabel);
  span.title = `Source span ${diagnostic.spanLabel}`;
  head.append(severity, code, mode, span);

  const title = createElement("h3", "", diagnostic.title);
  const message = createElement("p", "diagnostic-message", diagnostic.message);

  const facts = createElement("dl", "diagnostic-facts");
  const detailRows = [
    ["Revision", `#${diagnostic.revision}`],
    ["Mode", formatDiagnosticMode(diagnostic.mode)],
    ["Span", diagnostic.rangeLabel],
    ["Modal state", formatModalState(diagnostic)],
    [
      "Dialog",
      diagnostic.modal?.title
        ? diagnostic.modal.title
        : "Not applicable",
    ],
    [
      "Origin",
      diagnostic.origin === "host" ? "Playground host" : "Compiler guest",
    ],
  ];
  for (const [label, value] of detailRows) {
    const row = document.createElement("div");
    const term = createElement("dt", "", label);
    const detail = createElement("dd", "", value);
    detail.title = value;
    row.append(term, detail);
    facts.append(row);
  }

  card.append(head, title, message, facts);
  if (diagnostic.hint) {
    card.append(
      createElement("p", "diagnostic-hint", diagnostic.hint),
    );
  }
  return card;
}

function renderDiagnostics(state) {
  const diagnostics = state.diagnostics;
  const summary = state.diagnosticSummary;
  const hasDiagnostics = diagnostics.length > 0;

  setText(elements.diagnosticsCount, String(diagnostics.length));
  setDataset(
    elements.diagnosticsCount,
    "severity",
    summary.highestSeverity,
  );
  elements.diagnosticsPanel.classList.toggle(
    "has-modal",
    summary.hasModal,
  );
  setText(
    elements.diagnosticsRevision,
    state.diagnosticsRevision
      ? `bound rev #${state.diagnosticsRevision}`
      : "bound rev \u2014",
  );
  setText(
    elements.staleCount,
    `${state.ignoredMessages} stale dropped`,
  );
  elements.staleCount.title =
    `${state.rejectedMessages} malformed worker message` +
    `${state.rejectedMessages === 1 ? "" : "s"} rejected`;

  if (!diagnosticsViewChanged(lastDiagnosticsRender, state)) {
    return;
  }
  lastDiagnosticsRender = {
    status: state.status,
    revision: state.revision,
    diagnosticsRevision: state.diagnosticsRevision,
    diagnostics,
  };

  elements.diagnosticsSummary.hidden = !hasDiagnostics;
  elements.diagnosticsSummary.replaceChildren();
  if (hasDiagnostics) {
    elements.diagnosticsSummary.dataset.severity =
      summary.highestSeverity;
    const copy = document.createElement("div");
    copy.append(
      createElement("strong", "", summaryLabel(summary)),
      createElement(
        "span",
        "",
        `Strictly bound to revision #${state.diagnosticsRevision}`,
      ),
    );
    const revision = createElement(
      "span",
      "",
      `rev #${state.diagnosticsRevision}`,
    );
    elements.diagnosticsSummary.append(copy, revision);
  }

  elements.diagnosticsList.replaceChildren();
  if (!hasDiagnostics) {
    const copy = diagnosticEmptyCopy(state);
    appendEmptyState(elements.diagnosticsList, {
      mark: state.status === RUN_STATUS.SUCCESS ? "\u2713" : "\u2301",
      ...copy,
    });
    return;
  }

  for (const diagnostic of diagnostics) {
    elements.diagnosticsList.append(buildDiagnosticCard(diagnostic));
  }
}

function formatEventTime(timestamp) {
  return new Date(timestamp).toLocaleTimeString(undefined, {
    hour: "2-digit",
    minute: "2-digit",
    second: "2-digit",
    hour12: false,
  });
}

function renderActivity(state) {
  const key = state.events.map((event) => event.id).join(",");
  if (key === lastActivityKey) {
    return;
  }
  lastActivityKey = key;
  elements.activityList.replaceChildren();

  if (state.events.length === 0) {
    const empty = createElement(
      "li",
      "activity-empty",
      "No protocol events yet.",
    );
    elements.activityList.append(empty);
    return;
  }

  for (const event of state.events) {
    const item = createElement("li", "activity-item");
    item.dataset.kind = event.kind;
    item.append(
      createElement("span", "activity-rev", `r${event.revision}`),
      createElement("span", "activity-message", event.message),
      createElement("time", "activity-time", formatEventTime(event.at)),
    );
    item.title = event.message;
    elements.activityList.append(item);
  }
}

function renderState(state) {
  updateControls(state);
  renderPreview(state);
  renderDiagnostics(state);
  renderActivity(state);
}

function initialize() {
  elements.protocolVersion.textContent =
    `v${PROTOCOL_VERSION.split("/").at(-1)}`;
  document.documentElement.dataset.workerProtocol = PROTOCOL_VERSION;
  populateFixtures();
  elements.watchdogInput.value = String(controller.state.watchdogMs);
  updateWatchdogNote();
  loadFixture(DEFAULT_FIXTURE_ID, { invalidate: false });

  elements.fixtureSelect.addEventListener("change", () => {
    clearNotice();
    loadFixture(elements.fixtureSelect.value);
  });
  elements.watchdogInput.addEventListener("input", updateWatchdogNote);
  elements.runButton.addEventListener("click", startRun);
  elements.stopButton.addEventListener("click", stopRun);

  elements.sourceEditor.addEventListener("input", () => {
    updateEditorMetrics();
    controller.noteSourceChange();
    renderState(controller.state);
  });
  elements.sourceEditor.addEventListener("scroll", () => {
    elements.lineNumbers.scrollTop = elements.sourceEditor.scrollTop;
  });
  for (const eventName of ["keyup", "click", "select"]) {
    elements.sourceEditor.addEventListener(eventName, updateEditorMetrics);
  }

  document.addEventListener("keydown", (event) => {
    if ((event.metaKey || event.ctrlKey) && event.key === "Enter") {
      event.preventDefault();
      startRun();
      return;
    }
    if (
      event.key === "Escape" &&
      controller.state.active &&
      !event.defaultPrevented
    ) {
      event.preventDefault();
      stopRun();
    }
  });

  controller.subscribe(renderState);

  window.addEventListener(
    "beforeunload",
    () => {
      controller.dispose();
      worker.dispose();
    },
    { once: true },
  );
}

initialize();
