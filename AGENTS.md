# AGENTS.md — kimv (Blood 0.0.26 + `kbit` v0.5.0 Wayland Image Viewer)

Zero-external-dependency, single-threaded (`Threads=1`), zero-alloc-frame native Wayland image viewer written in **Blood 0.0.26** on **[kbit](https://github.com/1kaye/kbit) `v0.5.0`**.

## Architecture

- `workspace.blood` — workspace root (`members: [".", "deps/kbit", "deps/image"]`).
- `package.blood` — binary package (`name: "kimv"`, `version: "0.2.0"`, `entry: "kimv.main"`, zero custom `ffi:`), depending only on vendored `deps/kbit` (`allow_ffi: true`) and pure-Blood `deps/image` (`caps: []`).
- `deps/kbit/` — pure-Blood Wayland wire protocol, AVX2 software rasterizer (`kbit.draw`), 8×16 bitmap font (`kbit.font`), `EventLoop`, `AppCtx`, `toml`, `png`, and `TestHarness`, with all C FFI strictly isolated behind `kbit.wl.WlSys`.
- `deps/image/` — pure-Blood, zero-FFI image codecs (`caps: []`) supporting JPEG (including 1/2/4/8-eighth DCT scaled decode), PNG, WebP, animated GIF, BMP, QOI, PPM, TGA, and TIFF.
- `src/types.blood` — pure shared domain structs, enums (`Scaling`, `Upscaling`, `BgMode`), `ViewState`, `Viewport`, `OverlayStyle`, `VarContext`, `Config`, `DecodedImage`, and limits.
- `src/config.blood` — `kbit.toml`-backed config loader/bootstrapper, default binds & aliases, XKB key formatting/multi-key matching, command splitter, and `$imv_*`/`$kimv_*` template expansion.
- `src/list.blood` — playlist navigation (`i64.MIN`/`MAX`-safe `move_by`), symlink-cycle-safe recursive directory & sibling discovery, glob expansion, stdin list parsing, and strict `text/uri-list` decoding.
- `src/image.blood` — pure-Blood magic-byte codec dispatch, EXIF APP1 orientation parser, JPEG DCT downscale + full-res upgrade, animated GIF frame stepping, Farbfeld & PNM (`P3`/`P5`/`P6`) decoders, and D4 (`0..=7`) pixel orientation cache.
- `src/render.blood` — pure zero-alloc viewport/pan/zoom/D4 math (NaN/Inf-sanitized), AVX2 `kbit.draw.image_scaled` blitting + arbitrary-angle inverse-mapped rasterizer, checkerboard/solid background, translucent overlay bar, command prompt bar, and empty state.
- `src/ipc.blood` — `std.sys.Unix` non-blocking Unix-domain socket IPC server (`$XDG_RUNTIME_DIR/kimv-$PID.sock`) and detached non-blocking `/bin/sh -c` `exec` launcher with `$imv_*`/`$kimv_*` environment injection.
- `src/main.blood` — CLI flag parser, `AppState` with hoisted scratch buffers, command executor, `kbit.app.run_app_with` event loop (`WlSys` isolated here), and end-to-end `TestHarness` + `@budget(max_heap_allocs: 0)` tests.
- `src/*_tests.blood` — unit, malformed-input, invariant, and zero-alloc proof suites.

## Build, Test, Lint & Verify

When system `clang` is `23.1.5` (affected by an LLVM `-O2`/`-O3` loop-vectorization miscompile), export `BLOOD_CC=/usr/lib/llvm22/bin/clang` (or Clang `>= 23.1.8`) before every Blood command:

```bash
export BLOOD_CC=/usr/lib/llvm22/bin/clang

blood check --all-errors
blood lint src
blood test --release
blood build kimv.main -o target/release/kimv

# Full 7-stage verification gate (doctor -> check -> lint -> test --release -> build -> ldd/assets -> live Wayland):
python3 /home/kaye/Projects/kbit/tools/kbit-verify.py . target/release/kimv --idle-ms 500
```

## Non-Negotiable Invariants

1. **Zero custom FFI in `kimv`**: never add an `ffi:` block to `package.blood`; keep `kbit.wl.WlSys` isolated to `src/main.blood` (and FD helpers in `src/ipc.blood`). All image decoding (`src/image.blood` + `deps/image`) and rendering (`src/render.blood`) stay 100% pure Blood.
2. **Strict 4-library `ldd` allowlist & `Threads=1`**: built release binaries must link **only** `libc`, `libxkbcommon`, `libm`, and `ld-linux` (+ `linux-vdso`). Never use `std.tasks`, `fork { ... }`, or background threads (`Threads=1`, `0` idle CPU ticks over 500 ms).
3. **Zero per-frame heap allocations**: never call `Bytes.with_capacity` or `std.text.with_capacity` inside render or frame paths; hoist reusable scratch buffers into `AppState`, `.clear()` per frame, and prove `0` steady-state heap allocations with `@budget(max_heap_allocs: 0)` using dynamic strings `> 23` bytes.
4. **Release-mode trap immunity & clean Blood 0.0.26 surface**: sanitize `NaN`/`Inf`, guard integer overflow and UTF-8 char boundaries (traps stay enabled in `--release`), use Blood 0.0.26 `{ ... => ... }` closures, explicit `pub`/`priv` visibility, no trailing `;`, and zero justifying comments.
