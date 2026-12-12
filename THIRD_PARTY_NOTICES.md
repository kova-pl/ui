# Third-Party Notices

This file documents third-party components and data included in or optionally used by `kova-pl/ui`.

## Unicode Character Database (Unicode 15.1.0 & 16.0.0)

SPDX-License-Identifier: Unicode-3.0

- `x/infra/text/unicode_grapheme.kova`, `x/infra/text/unicode_linebreak.kova`, and `x/infra/text/unicode_bidi.kova` implement Pure-Kova Unicode UAX #29, UAX #14, and UAX #9 character property ranges derived from the Unicode Character Database (`Copyright © 1991-2026 Unicode, Inc.`).

The complete Unicode License V3 follows:

```text
UNICODE LICENSE V3

COPYRIGHT AND PERMISSION NOTICE

Copyright © 1991-2026 Unicode, Inc.

NOTICE TO USER: Carefully read the following legal agreement. BY
DOWNLOADING, INSTALLING, COPYING OR OTHERWISE USING DATA FILES, AND/OR
SOFTWARE, YOU UNEQUIVOCALLY ACCEPT, AND AGREE TO BE BOUND BY, ALL OF THE
TERMS AND CONDITIONS OF THIS AGREEMENT. IF YOU DO NOT AGREE, DO NOT
DOWNLOAD, INSTALL, COPY, DISTRIBUTE OR USE THE DATA FILES OR SOFTWARE.

Permission is hereby granted, free of charge, to any person obtaining a
copy of data files and any associated documentation (the "Data Files") or
software and any associated documentation (the "Software") to deal in the
Data Files or Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, and to sell
copies of the Data Files or Software, and to permit persons to whom the
Data Files or Software are furnished to do so, provided that either (a)
this copyright and permission notice appear with all copies of the Data
Files or Software, or (b) this copyright and permission notice appear in
associated Documentation.

THE DATA FILES AND SOFTWARE ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
THIRD PARTY RIGHTS.

IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS INCLUDED IN THIS NOTICE
BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT OR CONSEQUENTIAL DAMAGES,
OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THE DATA
FILES OR SOFTWARE.

Except as contained in this notice, the name of a copyright holder shall
not be used in advertising or otherwise to promote the sale, use or other
dealings in these Data Files or Software without prior written
authorization of the copyright holder.
```

## Optional Dynamically-Linked Host Dependencies (Not Vendored)

- **GTK 4 / PangoCairo**: `LGPL-2.1-or-later`. GTK 4 widget hosting is optional and disabled by default (`-DKOVA_UI_ENABLE_GTK4=OFF`). On Linux, PangoCairo and optional `libwebp` (`BSD-3-Clause`) are dynamically linked via `pkg-config` and are never vendored or statically bundled.

## Monocypher (v4.0.2)

- Path: `third_party/monocypher/`
- Copyright: Copyright (c) 2017-2023 Loup Vaillant
- License: Dual-licensed under `BSD-2-Clause OR CC0-1.0`
