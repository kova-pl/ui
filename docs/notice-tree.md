# Rendering a small notification panel

Implement `NoticeNode` in the application. Each concrete type provides
`@no_suspend fn line(self, count: i64) -> String`. The tree stores a mix
of these implementations as `dyn NoticeNode` and dispatches at render time.
Pass the latest count on each render. Keep jobs, subscriptions and other
resources in the UI owner. The renderer is a synchronous snapshot and
`NoDrop` excludes values that need destruction.

- Use `let mut tree = NoticeTree.new()` and `defer tree.drop()`.
- `mount(0, move node)` appends a root. Pass a live parent ID to append its last
  child. A return value of zero means failure. Check it before adding children.
- `render(count)` visits nodes in preorder, with two spaces per level and no
  trailing separator. Supply one line of text per node.
- `remove(id)` removes the subtree. Repeating the removal returns false.
  IDs are unique only within this tree. Never relay these integers to other
  trees or use them for asynchronous authorization.

See [the complete consumer](../tests/pure_kova/test_notice_tree.kova).
Its first populated frame with count 40 is

```text
Mail
  New 42!
    Today
Done
```

This is a small text renderer. Linear ID lookup, repeated row shifts during
removal and repeated string concatenation make it unsuitable for large
virtualized lists. Its tests cover native execution and exact text, without
desktop input, graphical host rendering or arbitrary owned dyn payloads.

## Reproduction

Use the source-built M11.5 compiler from `dacb4b1f3`. These checks were run
on macOS arm64 with tree code from `2114ac3` and rejections from `549d7b2`.
Set `KOVA_BIN` to the compiler executable. The memory check uses the run
subcommand.

```sh
case_path=tests/pure_kova/test_notice_tree.kova
"$KOVA_BIN" check "$case_path"
"$KOVA_BIN" lint "$case_path"
"$KOVA_BIN" run --verify-llvm --opt=0 "$case_path"
"$KOVA_BIN" run --verify-llvm --opt=2 "$case_path"
"$KOVA_BIN" run --verify-llvm --sanitize=mem "$case_path"
python3 tests/pure_kova/test_notice_tree.kova "$KOVA_BIN"
```

The rejection checks require E0881 for a destructor, E0220 for a wait inside
a synchronous renderer, and E0208 for access after consuming the tree.
