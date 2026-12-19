# `x/app` package boundary

`x/app` is an independent application-services package. It owns:

- application lifecycle and cancellation scopes;
- service contracts, compatibility checks, generators, and HTTP adapters;
- MCP protocol, registry, stdio, and host adapters;
- plugin discovery, permissions, lifecycle, and MCP gating;
- supervisor and cross-domain handoff primitives.

It has deliberately no dependency on `x/ui`. Application, service, MCP, and
plugin code can be linked and tested headlessly, and the package can be moved
into a standalone repository without pulling in a UI runtime or host backend.

## Dependency direction

```text
x/app/*  ->  std/*, x/app/*
x/ui/*   ->  std/*, x/ui/* (including x/ui/lifecycle_scope)
```

UI lifecycle coordination lives in `x/ui/lifecycle_scope.kova`. UI code must
not import `x/app/*`, and application code must not import `x/ui/*`.
`scripts/check_ui_layer_boundaries.py` enforces both directions on every Kova
source file.

## Extraction checklist

1. Keep public application APIs rooted in `x.app.*` packages.
2. Keep host, rendering, and widget concerns behind adapters supplied by the
   consumer rather than imported from `x/ui`.
3. Run `python3 scripts/check_ui_layer_boundaries.py` after changing imports.
4. Link application-only tests without a UI backend to catch accidental
   coupling.
