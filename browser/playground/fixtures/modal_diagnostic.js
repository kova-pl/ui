const modalDiagnosticSource = `//! This fixture deliberately produces a modal diagnostic.
package playground.modal_diagnostic

import x.ui

@x.ui.state
pub struct SettingsState {
    pub open: SignalHandle,
}

@x.ui.view
pub fn settings(state: ref SettingsState) -> UiNode {
    let open = Rx[bool].from_signal(state.open, true)
    return Dialog(DialogProps {
        open: open,
        title: "Preferences",
        modal: true,
        children: [
            Column(ColumnProps {
                gap: 12,
                children: [
                    Text(TextProps {
                        text: Rx.const("Theme controls"),
                    }),
                    Button(ButtonProps {
                        label: "Save",
                        on_click: Some(save_preferences),
                    }),
                ],
            }),
        ],
    })
}

pub fn save_preferences() {
    // The modal has no close path, so the compiler reports it as blocking.
}
`;

const modalDiagnostics = [
  {
    code: "KUI-2104",
    severity: "error",
    mode: "modal",
    title: "Blocking modal has no close path",
    message:
      "The Preferences dialog opens as a blocking modal but cannot request dismissal.",
    span: {
      line: 12,
      column: 12,
      endLine: 12,
      endColumn: 28,
    },
    modal: {
      state: "open",
      title: "Preferences",
      blocking: true,
      dismissible: false,
    },
    hint: "Provide an on_close handler or set modal to false.",
  },
];

export const modalDiagnosticFixture = Object.freeze({
  id: "modal-diagnostic",
  label: "Modal diagnostic",
  summary: "Invalid dialog fixture that reports one revision-bound modal error.",
  behavior: "compile",
  source: modalDiagnosticSource,
  diagnostics: modalDiagnostics,
  compileResult: {
    status: "failure",
    summary: "Compilation stopped on a blocking modal diagnostic.",
  },
  previewPatches: [],
});
