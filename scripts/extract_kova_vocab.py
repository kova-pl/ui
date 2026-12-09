#!/usr/bin/env python3
"""Generate C++ constexpr vocab header from the canonical Pure-Kova x/ui/vocab.kova specification."""
import ast
import pathlib
import re
import sys


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("usage: extract_kova_vocab.py <x/ui/vocab.kova> <generated_vocab.hpp>\n")
        return 2
    src = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
    out_path = pathlib.Path(sys.argv[2])

    m = re.search(r"const\s+VOCAB_LINES:\s*\[\d+\]String\s*=\s*\[(.*?)\n\]", src, re.DOTALL)
    if not m:
        raise RuntimeError("Could not locate VOCAB_LINES in " + sys.argv[1])
    block = m.group(1)
    pieces = []
    for line in block.splitlines():
        s = line.strip()
        if not s or s.startswith("//"):
            continue
        if s.endswith(","):
            s = s[:-1].rstrip()
        pieces.append(ast.literal_eval(s))
    combined = "".join(pieces)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    header = (
        "// Auto-generated from x/ui/vocab.kova — DO NOT EDIT MANUALLY.\n"
        "#pragma once\n"
        "#include <string_view>\n\n"
        "namespace kova::ui_tool::generated {\n"
        'inline constexpr std::string_view kCanonicalVocab = R"KOVA_VOCAB('
        + combined
        + ')KOVA_VOCAB";\n'
        "} // namespace kova::ui_tool::generated\n"
    )
    out_path.write_text(header, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
