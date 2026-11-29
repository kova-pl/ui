# Kovar UI Playground

The playground is a dependency-free static shell for compiler experiments. It
uses local ES modules, renders preview trees inside a scriptless sandboxed
iframe, and keeps every compiler result tied to an exact revision.

## Run locally

Serve this directory with any static file server, then open the address printed
by the server. For example:

```sh
python3 -m http.server 8000 --directory browser/playground
```

No build step, package install, CDN, remote font, or network API is required.

## Controls

- **Preset fixture** loads a deterministic counter, modal-diagnostic, or
  infinite-guest source sample.
- **Run revision** dispatches the editor source through the mock worker.
  Running while a revision is active supersedes the old request.
- **Stop / Cancel** terminates a guest immediately. `Escape` triggers the same
  path while work is active.
- **Watchdog timeout** auto-cancels a revision after the configured number of
  milliseconds. Set it to `0` to disable the timer. `Ctrl+Enter` or
  `Cmd+Enter` starts a run.
- Editing source after a result invalidates all displayed diagnostics and
  preview state and advances to a new draft revision.
- The mock compiler accepts only the unmodified fixture source. Other edits
  fail explicitly without inheriting preset diagnostics or preview output.

## Revision invariants

The host accepts `compile_result`, `diagnostics`, `preview_patch`, `heartbeat`,
and `terminated` messages only when all of the following are true:

1. The protocol version is `kovar.playground.worker/1`.
2. The message revision equals the active revision.
3. The message request id equals the active request id.

`RevisionGate` advances monotonically on every run and source invalidation.
Stale diagnostics and preview patches are counted and shown in the activity
trace, but never rendered. Diagnostics are normalized with and displayed
against their message revision.

The mock worker emits diagnostics and preview patches before `compile_result`.
A future browser compiler worker can replace `MockWorker` by implementing the
same `addEventListener("message", ...)` and `postMessage(...)` surface.

## Files

- `worker_protocol.js` defines the versioned envelope, validators, constructors,
  and revision gate.
- `controller.js` owns run states, request matching, watchdog behavior,
  cancellation diagnostics, and recovery.
- `diagnostics.js` normalizes modal, linear, and lifetime records and formats
  source spans and modal state.
- `preview.js` validates and patches render trees and produces the isolated
  preview document.
- `mock_worker.js` simulates compiled, failed, and runaway guest behavior.
- `fixtures/` contains the three deterministic source and output fixtures.

## Verification

From the repository root:

```sh
bash browser/playground/run_tests.sh
```

The suite covers protocol monotonicity, stale result rejection, diagnostic
formatting, live preview patching, manual and watchdog cancellation, recovery,
asset integrity, HTML structure, and JavaScript syntax.
