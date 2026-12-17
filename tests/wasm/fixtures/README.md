# Legacy SSR resume compatibility

`resume.html` contains raw stdout from `kova-ui --emit-resume-fixture` at
`0cc7cc62030ddf80051a262c1aa86d3882138876`, the parent of `14e9777` which
removed the DOM emitter. Keep this file byte-for-byte intact. The test checks
how the JS runtime consumes existing markup. It does not test a current CLI
export or a live browser.

SHA-256 of the 720 raw bytes (no trailing newline)
`44d801c4b02261916a857e66dec31e829ba8889949b22ee16b915054cb057f0b`.

## Reproduce on macOS

Use the legacy Kova 0.5.0-breaking stage1 SDK, source checkout
`5a3f8c1e377a8e4a42927c7f8afd4ed8a174d18b`, compiler SHA-256
`a352079dd005ee4c9e9e890816769ac73f4b4f3c163c0e9409aec8485811a01f`.
Set `KOVA_SDK_DIR` to that checkout and run from the UI repository root.
This compiler reports duplicate declarations across packages. The three
substitutions below rename unrelated declarations in the temporary tree.
The CLI entry point, lowerer and HTML emitter remain unmodified.

```sh
set -eu
work=$(mktemp -d)
git archive 0cc7cc62030ddf80051a262c1aa86d3882138876 \
  cmd/kova_ui x include src/pal/sys_pal.c mod.kova | tar xf - -C "$work"
(
  cd "$work"
  export KOVA_SDK_DIR KOVA_CACHE_DIR="$work/cache" KEEL_CGU_JOBS=1
  ulimit -s 32768
  sed -i '' 's/ShaderUniform/UiShaderUniform/g' x/ui/shader.kova
  sed -i '' 's/font_token_size_px/diagnostics_font_token_size_px/g' x/ui/kit/diagnostics.kova
  sed -i '' 's/escape_json_ascii/vocab_escape_json_ascii/g' x/ui/vocab.kova
  clang -O2 -Iinclude -c src/pal/sys_pal.c -o sys_pal.o
  ar rcs libsys_pal.a sys_pal.o
  "$KOVA_SDK_DIR/build/kova" build cmd/kova_ui/main.kova \
    --link-lib="$work/libsys_pal.a" -o "$work/kova-ui-ssr"
  "$work/kova-ui-ssr" --emit-resume-fixture > resume.html
)
cmp "$work/resume.html" tests/wasm/fixtures/resume.html
KOVA_SSR_TEST_BINARY="$work/kova-ui-ssr" node tests/wasm/test_wasm_ui_resume.mjs
```
