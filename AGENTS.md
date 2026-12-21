# AGENTS.md — kimv (`kbit` Wayland App)

This project is a pure-C11, single-threaded (`Threads=1`), ultra-low-RAM native Wayland image viewer built on **kbit** (Mode 2 zero-CPU-rasterize subsurface + `wp_viewporter` + overlay stack, targeting `kbit 0.5.0`).

## Discovery & Documentation
- `kbit-info --json` — machine-readable manifest (limits, widgets, paths, constraints)
- `kbit-info --api` — complete widget, layout, systems, and testing API reference
- `kbit-info --invariants` — formal safety and performance invariants
- `kbit-info --doctor .` — project hygiene and invariant audit
- `pkg-config --variable=agent_doc kbit` — path to installed `AGENT.md`
- `pkg-config --variable=invariants_doc kbit` — path to installed `INVARIANTS.md`

## Architecture
- `src/image.h`, `src/image.c` — zero-copy `memfd` image decoders (JPEG via `libturbojpeg` with EXIF orientation & DCT downscaling, PNG, static/animated WebP, animated GIF via `libnsgif`, BMP, QOI, PPM/PGM, Farbfeld).
- `src/render.h`, `src/render.c` — viewport and transform planner (`view_calc_viewport`, `view_wl_transform`) for compositor-side `wp_viewporter` scaling, plus CPU fallback (`render_frame`) for arbitrary rotation angles.
- `src/list.h`, `src/list.c` — playlist navigation, sibling/recursive directory discovery (with symlink-cycle protection), and DnD `text/uri-list` parsing.
- `src/config.h`, `src/config.c` — `kbit_toml` config parser and `imv`-compatible keybind/alias/command/variable engine (`<xkbcommon/xkbcommon.h>` is strictly isolated to `src/config.c` for `xkb_keysym_get_name()`).
- `src/main.c` — thin Mode 2 Wayland shell (`kbit_wl_create` with `.subsurface_mode = true`, `kbit_wl_sub_*`, `kbit_font_draw_bar`, `kbit_ipc_server_*`, `kbit_picker_*`, and `inotify` live reload).
- `tests/test_kimv.c`, `tests/test_props.c` — deterministic headless unit tests and 38 randomized property/invariant suites (91,752 cases).

## Build, Test & Verify
```bash
make clean && make CFLAGS="-O3 -pipe -Werror"
make test && make test-asan
kbit-info --doctor .
kbit-verify . ./kimv
```

## Non-Negotiable Invariants
1. **Pure C11, `Threads=1`**: never add `-pthread`/`-lpthread` or link OpenGL, EGL, Mesa, GTK, Qt, Cairo, Pango, GLib, ICU, C++, or `libsystemd`.
2. **Dead-code stripping**: keep `-ffunction-sections -fdata-sections` and `-Wl,--gc-sections` in `Makefile` so unused `kbit` UI/loop slices cost 0 bytes.
3. **Zero idle CPU & low RSS**: preserve Mode 2 `kbit_wl_sub_*` zero-copy `memfd` presentation and exact `poll()` timeouts (0 idle CPU ticks over 500 ms idle).
4. **Header isolation**: never include `<wayland-*.h>` in `src/` or `tests/`; keep `<xkbcommon/xkbcommon.h>` isolated to `src/config.c` (`xkb_keysym_get_name()`), and use `uint32_t` + `KBIT_KEY_*` everywhere else.
5. **Clean test & sanitizer gates**: `make CFLAGS="-O3 -pipe -Werror"`, `make test`, and `make test-asan` must pass with zero warnings and zero sanitizer errors.
