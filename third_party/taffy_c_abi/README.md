# `kova_taffy_c_abi`

Panic-safe C ABI static library wrapping [Taffy](https://github.com/DioxusLabs/taffy) (`taffy 0.17`, MIT) for Kova UI (`x/ui/layout/taffy_bridge.kova`).

## License

- Crate wrapper: dual-licensed under MIT OR Apache-2.0.
- Upstream dependency `taffy`: MIT License.

## Build & Test

Run from the repository root:

```sh
cargo test --manifest-path third_party/taffy_c_abi/Cargo.toml
cargo build --release --manifest-path third_party/taffy_c_abi/Cargo.toml
```

The release static library is written to:

```text
third_party/taffy_c_abi/target/release/libkova_taffy_c_abi.a
```

Link it into Kova tests or binaries via:

```sh
kova test tests/pure_kova/test_ui_taffy_layout.kova \
  --link-lib=third_party/taffy_c_abi/target/release/libkova_taffy_c_abi.a
```
