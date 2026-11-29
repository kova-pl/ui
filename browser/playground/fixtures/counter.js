const counterSource = `//! Valid counter fixture. The mock compiler renders this layout.
package playground.counter

import x.ui

const initial_count = "12"

@x.ui.state
pub struct CounterState {
    pub count: SignalHandle,
}

@pure @no_suspend
fn page_style() -> Style {
    return Style {
        gap: 16,
        padding: Edges.all(24),
        radius: 18,
        bg: ColorToken.Surface,
    }
}

@x.ui.view
pub fn counter(state: ref CounterState) -> UiNode {
    let count = Rx[String].from_signal(state.count, initial_count)
    return Column(ColumnProps {
        style: page_style(),
        children: [
            Text(TextProps {
                text: Rx.const("Reactive counter"),
                font: FontToken.TitleLg,
            }),
            Text(TextProps {
                text: count,
                font: FontToken.TitleXl,
                color: ColorToken.Accent,
            }),
            Row(RowProps {
                gap: 8,
                children: [
                    Button(ButtonProps {
                        label: "Increment",
                        on_click: Some(increment),
                    }),
                    Button(ButtonProps {
                        label: "Reset",
                        on_click: Some(reset),
                    }),
                ],
            }),
        ],
    })
}

pub fn increment() {
    // The mounted guest updates the count signal.
}

pub fn reset() {
    // The mounted guest resets the count signal.
}
`;

const counterPreview = {
  version: 1,
  root: {
    type: "element",
    tag: "section",
    key: "playground-root",
    attrs: {
      class: "preview-card",
      "aria-label": "Reactive counter preview",
    },
    children: [
      {
        type: "element",
        tag: "header",
        attrs: { class: "preview-heading" },
        children: [
          {
            type: "element",
            tag: "p",
            attrs: { class: "eyebrow" },
            children: [{ type: "text", text: "Kovar UI / counter" }],
          },
          {
            type: "element",
            tag: "h1",
            children: [{ type: "text", text: "Reactive count" }],
          },
          {
            type: "element",
            tag: "p",
            attrs: { class: "lede" },
            children: [
              {
                type: "text",
                text: "Deterministic SSR output from the mock compiler guest.",
              },
            ],
          },
        ],
      },
      {
        type: "element",
        tag: "div",
        attrs: { class: "metric-grid" },
        children: [
          {
            type: "element",
            tag: "div",
            attrs: { class: "metric" },
            children: [
              {
                type: "element",
                tag: "span",
                attrs: { class: "metric-label" },
                children: [{ type: "text", text: "Count" }],
              },
              {
                type: "element",
                tag: "strong",
                key: "counter-value",
                attrs: { class: "metric-value" },
                children: [{ type: "text", text: "12" }],
              },
            ],
          },
          {
            type: "element",
            tag: "div",
            attrs: { class: "metric" },
            children: [
              {
                type: "element",
                tag: "span",
                attrs: { class: "metric-label" },
                children: [{ type: "text", text: "Layout" }],
              },
              {
                type: "element",
                tag: "strong",
                key: "layout-value",
                attrs: { class: "metric-value metric-value-small" },
                children: [{ type: "text", text: "Column / Row" }],
              },
            ],
          },
        ],
      },
      {
        type: "element",
        tag: "footer",
        attrs: { class: "preview-footer" },
        children: [
          {
            type: "element",
            tag: "span",
            attrs: { class: "runtime-dot" },
            children: [],
          },
          {
            type: "element",
            tag: "span",
            key: "runtime-status",
            attrs: { class: "runtime-status" },
            children: [{ type: "text", text: "Booting guest" }],
          },
        ],
      },
    ],
  },
};

export const counterFixture = Object.freeze({
  id: "counter-layout",
  label: "Counter / layout",
  summary: "Valid reactive counter with a deterministic layout preview.",
  behavior: "compile",
  source: counterSource,
  diagnostics: [],
  compileResult: {
    status: "success",
    summary: "Counter layout compiled and mounted.",
  },
  previewPatches: [
    {
      mode: "replace",
      baseVersion: 0,
      treeVersion: 1,
      tree: counterPreview,
    },
    {
      mode: "patch",
      baseVersion: 1,
      treeVersion: 2,
      operations: [
        {
          op: "set-text",
          key: "runtime-status",
          text: "Guest mounted",
        },
      ],
    },
  ],
});
