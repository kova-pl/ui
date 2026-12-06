# Showcase

`main.kova` defines the reactive controls and visual surfaces. `style.kova`
defines the card, control, and preview styles.

```sh
# Live preview server
KOVA_BIN=/path/to/kova ./build/kova-ui dev examples/showcase

# Static SSR/Web bundle
./build/kova-ui build examples/showcase/main.kova --target=web \
  -o examples/showcase/dist

# Headless source and SSR checks
./build/kova-ui check examples/showcase/main.kova

# Exercise the mounted controls and print their rendered values
/path/to/kova run examples/showcase/main.kova
```

The native command mounts a reactive graph and dispatches the controls against
it. The dev preview and web bundle render the initial state and expose event
bindings for a host. The three labeled surfaces demonstrate Canvas, a WGSL
shader, and `GpuView`.
