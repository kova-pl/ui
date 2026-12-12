<!-- BEGIN KOVA-ORG-GOVERNANCE v1 -->
## Org Governance & Contribution Contract
- **License**: Outbound `Apache-2.0 OR MIT` (inbound `Apache-2.0 AND MIT`); brand assets excluded (`TRADEMARK.md`).
- **IP Hygiene**: Never copy confidential, proprietary, or incompatible copyleft (GPL/AGPL/LGPL/MPL) code; identify permissive third-party material before merge.
- **Accountability & Provenance**: Every PR requires an accountable human submitter/reviewer before merge. Never emit `Signed-off-by:` for any `[bot]` or model; record agent tooling via `Co-authored-by: <agent>[bot] <...>` or `Assisted-by: <tool>`.
- **Canonical Policy**: https://github.com/kova-pl/.github (`GOVERNANCE.md`, `AI_POLICY.md`, `CONTRIBUTING.md`, `TRADEMARK.md`).
<!-- END KOVA-ORG-GOVERNANCE v1 -->

## Toolchain Version
- **Kova compiler / SDK**: This repository targets `kova` branch **`dev/0.4.6`** (`kova 0.5.0-breaking`, RC2 dialect with explicit `builtin.truncate` / `builtin.bitcast` / `builtin.lossy_to` casts and `@io` annotations).
- **Desktop build**: Run `kova build --release` at the repository root with the SDK bin directory first on PATH and KOVA_SDK_DIR set. Edit `mod.kova` for project targets. The native CMake stage consumes the installed tools and object files.
- **Windows builds**: Use the Direct2D, DirectWrite and WIC backend with a compatible C/C++ toolchain.
