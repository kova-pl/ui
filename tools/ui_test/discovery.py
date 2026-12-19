"""`@ui_test` annotation decorator and source discovery for Kova and Python test targets."""

from __future__ import annotations

import dataclasses
import inspect
import pathlib
import re
from typing import Any, Callable


@dataclasses.dataclass(frozen=True)
class DiscoveredUiTest:
    name: str
    file_path: str
    line_number: int
    language: str  # "kova" | "python"
    kind: str = "auto"  # "component" | "app" | "auto"
    tags: tuple[str, ...] = ()
    fn: Callable[..., Any] | None = None


def ui_test(
    fn: Callable[..., Any] | None = None,
    *,
    name: str | None = None,
    kind: str = "auto",
    tags: tuple[str, ...] | list[str] = (),
) -> Callable[..., Any]:
    """Marks a function as an executable `@ui_test` test case."""

    def decorator(target: Callable[..., Any]) -> Callable[..., Any]:
        target.__ui_test_meta__ = {
            "name": name or target.__name__,
            "kind": kind,
            "tags": tuple(tags),
        }
        return target

    if fn is not None:
        return decorator(fn)
    return decorator


_KOVA_UI_TEST_RE = re.compile(
    r'^[ \t]*@(?:ui_test(?:\((?P<attrs>[^)]*)\))?|test\("ui:[^"]+"\))[ \t]*\n'
    r"(?:^[ \t]*@[A-Za-z_][A-Za-z0-9_]*(?:\([^)]*\))?[ \t]*\n)*"
    r"^[ \t]*(?:pub[ \t]+)?fn[ \t]+(?P<name>[A-Za-z_][A-Za-z0-9_]*)[ \t]*\(",
    re.MULTILINE,
)


def discover_kova_ui_tests(root: str | pathlib.Path) -> list[DiscoveredUiTest]:
    """Collect UI-prefixed Kova tests and legacy @ui_test declarations."""
    root_path = pathlib.Path(root)
    files = [root_path] if root_path.is_file() else sorted(root_path.rglob("*.kova"))
    discovered: list[DiscoveredUiTest] = []
    for path in files:
        text = path.read_text(encoding="utf-8")
        for match in _KOVA_UI_TEST_RE.finditer(text):
            line_no = text.count("\n", 0, match.start()) + 1
            attrs_raw = (match.group("attrs") or "").strip()
            tags = tuple(t.strip().strip('"').strip("'") for t in attrs_raw.split(",") if t.strip())
            discovered.append(
                DiscoveredUiTest(
                    name=match.group("name"),
                    file_path=str(path),
                    line_number=line_no,
                    language="kova",
                    kind="auto",
                    tags=tags,
                )
            )
    return discovered


def discover_python_ui_tests(namespace_or_module: Any) -> list[DiscoveredUiTest]:
    """Discovers all `@ui_test`-decorated callables in a Python module or dict."""
    items = (
        namespace_or_module.items()
        if isinstance(namespace_or_module, dict)
        else inspect.getmembers(namespace_or_module)
    )
    discovered: list[DiscoveredUiTest] = []
    for _, obj in items:
        meta = getattr(obj, "__ui_test_meta__", None)
        if not isinstance(meta, dict):
            continue
        try:
            src_file = inspect.getsourcefile(obj) or "<memory>"
            _, line_no = inspect.getsourcelines(obj)
        except (OSError, TypeError):
            src_file = "<memory>"
            line_no = 1
        discovered.append(
            DiscoveredUiTest(
                name=str(meta["name"]),
                file_path=src_file,
                line_number=line_no,
                language="python",
                kind=str(meta.get("kind", "auto")),
                tags=tuple(meta.get("tags", ())),
                fn=obj,
            )
        )
    discovered.sort(key=lambda item: (item.file_path, item.line_number, item.name))
    return discovered


def verify_mod_kova_uitest_wiring(repo_root: str | pathlib.Path) -> dict[str, Any]:
    """Verifies that `mod.kova` wires the `uitests` option and references discovered `.kova` test files."""
    repo = pathlib.Path(repo_root)
    mod_path = repo / "mod.kova"
    mod_text = mod_path.read_text(encoding="utf-8")
    has_uitests_option = 'b.option[bool]("uitests"' in mod_text
    kova_tests = discover_kova_ui_tests(repo / "tests" / "ui_test")
    wired_files: list[str] = []
    missing_files: list[str] = []
    seen_files = sorted({str(pathlib.Path(t.file_path).relative_to(repo)) for t in kova_tests})
    for rel in seen_files:
        if f'b.path("{rel}")' in mod_text:
            wired_files.append(rel)
        else:
            missing_files.append(rel)
    return {
        "has_uitests_option": has_uitests_option,
        "discovered_count": len(kova_tests),
        "discovered_tests": [t.name for t in kova_tests],
        "wired_files": wired_files,
        "missing_files": missing_files,
        "ok": has_uitests_option and len(kova_tests) > 0 and len(missing_files) == 0,
    }
