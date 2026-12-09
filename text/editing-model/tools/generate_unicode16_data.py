#!/usr/bin/env python3
"""Generate the pinned Unicode 16 property tables used by the editing model.

The generator consumes files from the Unicode Character Database release
16.0.0 and writes a compact, dependency-free Python module. The generated
module is checked in so the test gate never needs network access.
"""

from __future__ import annotations

import argparse
from itertools import groupby
from pathlib import Path


UNICODE_VERSION = "16.0.0"
UNICODE_LICENSE_HEADER = """\
# SPDX-License-Identifier: Unicode-3.0
#
# UNICODE LICENSE V3
#
# COPYRIGHT AND PERMISSION NOTICE
#
# Copyright © 1991-2026 Unicode, Inc.
#
# NOTICE TO USER: Carefully read the following legal agreement. BY
# DOWNLOADING, INSTALLING, COPYING OR OTHERWISE USING DATA FILES, AND/OR
# SOFTWARE, YOU UNEQUIVOCALLY ACCEPT, AND AGREE TO BE BOUND BY, ALL OF THE
# TERMS AND CONDITIONS OF THIS AGREEMENT. IF YOU DO NOT AGREE, DO NOT
# DOWNLOAD, INSTALL, COPY, DISTRIBUTE OR USE THE DATA FILES OR SOFTWARE.
#
# Permission is hereby granted, free of charge, to any person obtaining a
# copy of data files and any associated documentation (the "Data Files") or
# software and any associated documentation (the "Software") to deal in the
# Data Files or Software without restriction, including without limitation
# the rights to use, copy, modify, merge, publish, distribute, and/or sell
# copies of the Data Files or Software, and to permit persons to whom the
# Data Files or Software are furnished to do so, provided that either (a)
# this copyright and permission notice appear with all copies of the Data
# Files or Software, or (b) this copyright and permission notice appear in
# associated Documentation.
#
# THE DATA FILES AND SOFTWARE ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
# KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
# THIRD PARTY RIGHTS.
#
# IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS INCLUDED IN THIS NOTICE
# BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT OR CONSEQUENTIAL DAMAGES,
# OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
# WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
# ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THE DATA
# FILES OR SOFTWARE.
#
# Except as contained in this notice, the name of a copyright holder shall
# not be used in advertising or otherwise to promote the sale, use or other
# dealings in these Data Files or Software without prior written
# authorization of the copyright holder.
#
"""
_BIDI_CLASS_ALIASES = {
    "Arabic_Letter": "AL",
    "European_Terminator": "ET",
    "Left_To_Right": "L",
    "Right_To_Left": "R",
}


def _merge(ranges):
    merged = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(end, merged[-1][1]))
        else:
            merged.append((start, end))
    return merged


def _parse_bounds(field):
    start, _, end = field.partition("..")
    return int(start, 16), int(end or start, 16)


def _read_ranges(path, kind):
    values = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        fields = [field.strip() for field in line.split(";")]
        if kind == "grapheme":
            name = fields[1]
        elif kind == "emoji":
            if fields[1] != "Extended_Pictographic":
                continue
            name = "Extended_Pictographic"
        elif kind == "incb":
            if len(fields) < 3 or fields[1] != "InCB":
                continue
            name = fields[2]
        else:
            raise ValueError(f"unknown property kind {kind!r}")
        values.setdefault(name, []).append(_parse_bounds(fields[0]))
    return {name: tuple(_merge(items)) for name, items in sorted(values.items())}


def _read_bidi_ranges(path):
    defaults = []
    explicit = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        raw = raw.lstrip()
        if raw.startswith("# @missing:"):
            records = defaults
            raw = raw.removeprefix("# @missing:")
        else:
            records = explicit
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        bounds, name = (field.strip() for field in line.split(";"))
        start, end = _parse_bounds(bounds)
        records.append((start, end, _BIDI_CLASS_ALIASES.get(name, name)))

    # Later @missing ranges override earlier defaults. Explicit values win last.
    codepoints = ["L"] * 0x110000
    for start, end, name in defaults + explicit:
        codepoints[start : end + 1] = [name] * (end - start + 1)

    values = {}
    start = 0
    for name, group in groupby(codepoints):
        end = start + sum(1 for _ in group)
        values.setdefault(name, []).append((start, end - 1))
        start = end
    return {name: tuple(items) for name, items in sorted(values.items())}


def _format_mapping(name, ranges):
    lines = [f"{name} = {{"]
    for key, values in ranges.items():
        encoded = ", ".join(f"(0x{start:X}, 0x{end:X})" for start, end in values)
        lines.append(f'    "{key}": ({encoded},),')
    lines.append("}")
    return "\n".join(lines)


def generate(ucd_dir):
    grapheme = _read_ranges(ucd_dir / "auxiliary" / "GraphemeBreakProperty.txt", "grapheme")
    emoji = _read_ranges(ucd_dir / "emoji" / "emoji-data.txt", "emoji")
    incb = _read_ranges(ucd_dir / "DerivedCoreProperties.txt", "incb")
    bidi = _read_bidi_ranges(ucd_dir / "extracted" / "DerivedBidiClass.txt")
    grapheme_table = _format_mapping("GRAPHEME_CLUSTER_BREAK", grapheme)
    incb_table = _format_mapping("INDIC_CONJUNCT_BREAK", incb)
    bidi_table = _format_mapping("BIDI_CLASS", bidi)
    return f'''{UNICODE_LICENSE_HEADER}# Generated by tools/generate_unicode16_data.py from Unicode 16.0.0.
# Do not edit by hand.

UNICODE_VERSION = "{UNICODE_VERSION}"

{grapheme_table}

EXTENDED_PICTOGRAPHIC = (
{", ".join(f"(0x{start:X}, 0x{end:X})" for start, end in emoji["Extended_Pictographic"])},
)

{incb_table}

{bidi_table}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--ucd",
        type=Path,
        default=Path("/tmp/ucd16"),
        help="Directory containing UCD 16.0.0 text files",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "editing_model" / "unicode16.py",
    )
    args = parser.parse_args()
    args.output.write_text(generate(args.ucd), encoding="utf-8")
    print(f"wrote {args.output}")


if __name__ == "__main__":
    main()
