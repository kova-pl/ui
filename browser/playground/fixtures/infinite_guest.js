const infiniteGuestSource = `//! Runaway guest fixture. The mock runtime never reaches compile_result.
package playground.infinite_guest

import x.ui

pub fn mount() {
    let mut ticks = 0
    while true {
        ticks = ticks + 1
    }
}

@x.ui.view
pub fn runaway() -> UiNode {
    return Column(ColumnProps {
        children: [
            Text(TextProps {
                text: Rx.const("This guest never yields"),
            }),
        ],
    })
}
`;

export const infiniteGuestFixture = Object.freeze({
  id: "infinite-guest",
  label: "Infinite guest",
  summary:
    "A guest that emits heartbeats forever until cancellation or watchdog expiry.",
  behavior: "runaway",
  source: infiniteGuestSource,
  diagnostics: [],
  compileResult: null,
  previewPatches: [],
});
