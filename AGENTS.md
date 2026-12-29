# AGENTS.md — kimv (`kbit` Rust Wayland App)

Zero-crates.io-dependency, single-threaded (`Threads=1`), ultra-low-RAM native Wayland image viewer rewritten in Rust (edition 2024) on **kbit** (Mode 2 zero-CPU-rasterize subsurface + `wp_viewporter` + overlay stack).

## Architecture
- `src/lib.rs`, `src/main.rs` — `#![forbid(unsafe_code)]` application crate built 100% on `kbit` (`WlWindow` Mode 2, `EventLoop`, `IpcServer`, `Picker`, `FileWatch`, `font::draw_bar`, `toml`).
- `src/image.rs` — safe Rust EXIF orientation parser and QOI/BMP/Farbfeld/PNM decoders writing into `kbit::wl::ShmBuffer`, plus codec dispatch.
- `src/render.rs` — viewport & D4 transform planner (`View::wl_transform`, `View::calc_viewport`) for compositor-side `wp_viewporter` scaling, plus safe CPU fallback (`render_frame`).
- `src/list.rs` — playlist navigation, symlink-cycle-safe directory & sibling discovery, glob expansion, and DnD `text/uri-list` parsing.
- `src/config.rs` — `kbit_core::toml` config parser/bootstrap, `kbit::wl::keysym_name` keybind engine, aliases, command splitter, and `$imv_*`/`$kimv_*` variable expansion.
- `kimv-codecs/` — minimal RAII FFI crate wrapping `libturbojpeg`, `libpng`, `libwebpdecoder`, `libwebpdemux`, and `libnsgif` (single-threaded `use_threads = 0`, writing directly into `kbit::wl::ShmBuffer`).
- `tests/kimv_tests.rs`, `tests/props_and_invariants.rs` — unit tests, randomized property/fuzz tests, and invariant counterexample checks.

## Build, Test & Verify
```bash
cargo clippy --all-targets -- -D warnings
cargo test
cargo build --release
python3 ../kbit/tools/kbit-verify.py . target/release/kimv --idle-ms 500
```

## Non-Negotiable Invariants
1. **Zero `unsafe` in app crate**: keep `#![forbid(unsafe_code)]` in `src/lib.rs` and `src/main.rs`; all C codec FFI stays isolated inside `kimv-codecs/` and all Wayland/OS FFI stays inside `kbit`.
2. **Zero crates.io dependencies & `Threads=1`**: `kbit`/`kbit-core` from `https://github.com/1kaye/kbit.git` + local `kimv-codecs`, release profile `opt-level=3`, `lto="fat"`, `codegen-units=1`, `panic="abort"`, `strip="symbols"`, never link Mesa/GL/Cairo/Pango/GLib/ICU/C++/systemd/pthread.
3. **Zero idle CPU & zero-copy Mode 2**: preserve `WlWindow` Mode 2 (`subsurface_mode: true`) + `EventLoop` timers/fd watches (`0` idle ticks over 500 ms).
