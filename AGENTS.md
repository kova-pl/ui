<!-- BEGIN KOVA-ORG-GOVERNANCE v1 -->
## Org Governance & Contribution Contract
- **License**: Outbound `Apache-2.0 OR MIT` (inbound `Apache-2.0 AND MIT`); brand assets excluded (`TRADEMARK.md`).
- **IP Hygiene**: Never copy confidential, proprietary, or incompatible copyleft (GPL/AGPL/LGPL/MPL) code; identify permissive third-party material before merge.
- **Accountability & Provenance**: Every PR requires an accountable human submitter/reviewer before merge. Never emit `Signed-off-by:` for any `[bot]` or model; record agent tooling via `Co-authored-by: <agent>[bot] <...>` or `Assisted-by: <tool>`.
- **Canonical Policy**: https://github.com/kova-pl/.github (`GOVERNANCE.md`, `AI_POLICY.md`, `CONTRIBUTING.md`, `TRADEMARK.md`).
<!-- END KOVA-ORG-GOVERNANCE v1 -->

## Toolchain Version
- **Kova compiler / SDK**: Locked matching toolchain is `kova 0.5.1-dev-u18` (`stage1 self-hosted`, commit `31a509e26ae7907953bf3cd682dd403cb19461b5`, binary SHA-256 `79d3df1b66f4293e012687669249c5650ffdc72eaca8ad90edb863fdd6e70906`, UI baseline `3e60940fa1f2a023e7bfbc8a2f1bee21118a87ac`, frozen Host ABI v1 `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`, explicit `builtin.truncate` / `builtin.bitcast` / `builtin.lossy_to` casts and `@io` annotations). Older `0.4.5` archive `653c414a...` fails on `SlotMap.insert_reserved` / float bitcast; note `main` post-KOV-1729 (`ab4269b`) also adopts v0.5.0 `@unique`/`Drop`/`Bytes` ownership semantics.
- **Desktop build**: Run `kova build --release` at the repository root with the SDK bin directory first on PATH and KOVA_SDK_DIR set. Edit `mod.kova` for project targets. The native CMake stage consumes the installed tools and object files.
- **Windows builds**: Use the Direct2D, DirectWrite and WIC backend with a compatible C/C++ toolchain.

## UI agent changes

Follow [the quick start](README.md#agent-quick-start) from the checkout
root. Keep source builds under `mod.kova`. Use `kova-ui vocab --recipes`
for command examples. Start with `check` and `lint`, inspect the ViewHIR
trace and reproduce the failing business assertion before editing.
Use the native host for input and screenshot checks. For MCP changes run
`kova test tests/pure_kova/test_kov1517_causal_mcp.kova` with the locked
compiler and stdlib. For observation changes run the pure-Kova suites under
the quick start.
Compare hot results against an independent cold start and keep the original
failure when either arm fails. Include source revision, artifact digest,
frame identity and measurement origin in reports. Never substitute a
simulated count for missing runtime evidence.
