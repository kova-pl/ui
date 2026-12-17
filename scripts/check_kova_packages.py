"""Check each UI/App Infra entry and its relative imports, plus public fixtures."""

import re
import subprocess
import sys
from graphlib import TopologicalSorter
from pathlib import Path


def main(compiler: str) -> None:
    sources = {
        path for root in (Path("x/app"), Path("x/ui"), Path("x/infra")) for path in root.rglob("*.kova")
    }
    if not sources:
        raise SystemExit("No UI or App Infra package sources found")

    # Local imports can share symbols defined by the entry file. Checking
    # those fragments directly loses package context (for example x.ui.Role).
    relative_import = re.compile(r"^import\s+(\w+)(?:\.\{|[ \t]*$)", re.MULTILINE)
    imports = {
        source: {
            source.with_name(name + ".kova")
            for name in relative_import.findall(source.read_text(encoding="utf-8"))
        } & sources
        for source in sources
    }
    # Reject cycles so every source is reachable from a checked entry.
    TopologicalSorter(imports).prepare()
    entries = sources - set().union(*imports.values())
    fixtures = {
        Path("examples/showcase/main.kova"),
        Path("benchmarks/bench_ui_reactive_10k.kova"),
        Path("examples/hybrid_chart/test_ui_hybrid_chart_slice.kova"),
        *Path("tests/fixtures").glob("*.kova"),
        *Path("tests/issues").rglob("*.kova"),
        *Path("tests/e2e").rglob("*.kova"),
    }
    print(f"Checking {len(sources)} package sources through {len(entries)} entries", flush=True)
    for source in sorted(entries | fixtures):
        print(f"Checking {source}", flush=True)
        subprocess.run([compiler, "check", source], check=True)


if __name__ == "__main__":
    main(sys.argv[1])
