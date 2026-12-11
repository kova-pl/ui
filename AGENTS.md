<!-- BEGIN KOVA-ORG-GOVERNANCE v1 -->
## Org Governance & Contribution Contract
- **License**: Outbound `Apache-2.0 OR MIT` (inbound `Apache-2.0 AND MIT`); brand assets excluded (`TRADEMARK.md`).
- **IP Hygiene**: Never copy confidential, proprietary, or incompatible copyleft (GPL/AGPL/LGPL/MPL) code; identify permissive third-party material before merge.
- **Accountability & Provenance**: Every PR requires an accountable human submitter/reviewer before merge. Never emit `Signed-off-by:` for any `[bot]` or model; record agent tooling via `Co-authored-by: <agent>[bot] <...>` or `Assisted-by: <tool>`.
- **Canonical Policy**: https://github.com/kova-pl/.github (`GOVERNANCE.md`, `AI_POLICY.md`, `CONTRIBUTING.md`, `TRADEMARK.md`).
<!-- END KOVA-ORG-GOVERNANCE v1 -->

## Toolchain Version
- **Kova compiler / SDK**: This repository targets `kova` branch **`dev/0.4.6`** (`kova 0.5.0-breaking`, RC2 dialect with explicit `builtin.truncate` / `builtin.bitcast` / `builtin.lossy_to` casts and `@io` annotations).
- **Windows builds**: Configure with `-DKOVA_SDK_DIR=<path-to-kova-0.4.6-sdk>` and `-DKOVA_UI_KOVA_BIN=<path-to-kova-0.4.6-sdk>/bin/kova.exe`. Windows uses the native Direct2D 1.1 + DirectWrite + WIC offscreen backend (`KOVA_UI_CANVAS_BACKEND=auto|d2d`) and Windows 10/11 inbox `icu.dll` (`KOVA_UI_WIN32_INBOX_ICU=ON`) by default.
