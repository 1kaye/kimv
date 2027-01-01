<p align="center">
  <img src="assets/kimv.svg" width="96" height="96" alt="kimv logo">
</p>

# kimv

Fast, single-threaded (`Threads=1`), ultra-low-RAM native Wayland image viewer written in **Blood 0.0.26** on **[kbit](https://github.com/1kaye/kbit) `v0.5.0`**, designed as a lightweight drop-in replacement for `imv` on Wayland compositors (Umbriel, Sway, Hyprland, Niri, River, KDE, GNOME).

## Architecture

- **Pure-Blood native Wayland stack (`kbit` `v0.5.0`)**: speaks the Wayland binary wire protocol directly in pure Blood (`xdg-shell`, `wp_viewporter`, `wp_fractional_scale_v1`, `zxdg_decoration_manager_v1` with automatic CSD fallback, `zxdg_exporter_v2` for floating modal portal dialogs, `wp_cursor_shape_v1`, `wl_data_device` clipboard, `xkbcommon` keymap & repeat, race-free `signalfd`) with direct zero-copy `memfd` SHM rendering and AVX2 software blitting.
- **100% pure-Blood image decoding**: zero external image C libraries. Links **only** `libc`, `libxkbcommon`, `libm`, and `ld-linux` (`Threads=1`, `0` idle CPU ticks, zero steady-state frame allocations).
- **Deterministic headless testability**: all UI, config, playlist, image decoding, and rendering logic stays pure and verified offscreen via `kbit.test_harness.TestHarness` and `@budget(max_heap_allocs: 0)`.

## Supported Formats & Features

- **Formats (magic-byte dispatched, 100% pure Blood)**:
  - **JPEG**: sequential & progressive Huffman, YCbCr/CMYK/YCCK, EXIF APP1 auto-orientation (all 8 orientations, LE/BE), DCT 1/2/4/8-eighth downscaled decode with automatic full-resolution upgrade on zoom
  - **PNG**: 1/2/4/8/16-bit grayscale, RGB, RGBA, indexed palette, `tRNS`, Adam7 interlacing
  - **WebP**: VP8, VP8L, and `ALPH`
  - **GIF**: static and animated (`GIF87a`/`GIF89a`) with frame timing, disposal compositing, pause/play, and single-frame stepping
  - **BMP**: indexed, RLE4/8, RGB, bitfields, top-down/bottom-up
  - **QOI**: RGB/RGBA
  - **Farbfeld**: 16-bit big-endian RGBA
  - **PNM**: `P3` (ASCII PPM), `P5` (binary PGM), `P6` (binary PPM) with `#` comments and maxval scaling
  - **TGA**: Truevision TGA 1.0/2.0 (uncompressed & RLE, color-mapped/grayscale/true-color)
  - **TIFF**: TIFF 6.0 (8/16-bit, Uncompressed, PackBits, LZW, Deflate)
- **Workflow**: `imv`-compatible CLI flags, TOML config (`~/.config/kimv/config.toml`) with automatic first-run bootstrap, directory & sibling browsing, glob expansion, stdin path piping, `Ctrl+O` file chooser, Unix-domain socket IPC (`$XDG_RUNTIME_DIR/kimv-$PID.sock`), and non-blocking shell `exec` with `$imv_*`/`$kimv_*` environment variables.

## Shortcuts & Controls

### Keyboard (default `imv` binds)

| Key | Action |
|---|---|
| `q` | Quit |
| `Left` / `[` | Previous image |
| `Right` / `]` | Next image |
| `gg` / `G` | First / last image |
| `h` / `j` / `k` / `l` | Pan left / down / up / right |
| `Up` / `i` / `+` / `=` | Zoom in |
| `Down` / `o` / `-` | Zoom out |
| `a` | Actual size (`100%`) |
| `c` | Center image |
| `r` | Reset zoom, pan, rotation, flip |
| `Ctrl+o` | Open file chooser dialog (when `file_dialog = true`) |
| `Ctrl+r` | Rotate clockwise 90° |
| `s` / `S` | Cycle scaling mode (`none`/`shrink`/`full`/`crop`) / upscaling (`linear`/`nearest_neighbour`) |
| `f` | Toggle fullscreen |
| `d` | Toggle overlay bar |
| `x` | Close current image from list |
| `p` | Print current file path to stdout |
| `Space` / `.` | Play/pause animation / step next frame |
| `t` / `T` | Increase / decrease slideshow interval by 1s |
| `:` | Open command prompt (`Esc` to cancel) |

### Mouse

- **Left-click + drag**: Pan image
- **Scroll wheel**: Zoom in/out anchored at cursor

### Commands (`:` prompt, binds, `-c`, or IPC socket)

All 22 commands:
`quit`, `next`, `prev`, `goto`, `pan <dx> <dy>`, `zoom <steps|actual>`, `rotate <by|to> <deg>`, `flip <horizontal|vertical>`, `open [-r] <paths...>`, `open_dialog`, `close [idx|all]`, `fullscreen`, `overlay`, `center`, `reset`, `next_frame`, `toggle_playing`, `scaling <none|shrink|full|crop|next>`, `upscaling <linear|nearest_neighbour|next>`, `slideshow <+N|-N|N>`, `background <checks|RRGGBB>`, `bind <keys> <cmds>`, `exec <shell cmd>`.

Default aliases (8):
`q = "quit"`, `n = "next"`, `p = "prev"`, `g = "goto"`, `z = "zoom"`, `o = "open"`, `ss = "slideshow"`, `bg = "background"`.

Send commands to a running instance over its Unix socket:
```bash
printf 'next\n' | nc -U "$XDG_RUNTIME_DIR/kimv-$PID.sock"
```

## Template Variables (`$imv_*` / `$kimv_*`)

Available in `title_text`, `overlay_text`, and exported to `exec` child processes (both `$imv_*` and `$kimv_*` prefixes, with `$var` and `${var}` forms; unknown names fall back to OS environment variables):

| Variable | Description |
|---|---|
| `imv_pid` / `kimv_pid` | Current `kimv` process ID |
| `imv_current_file` / `kimv_current_file` | Path of the currently displayed image |
| `imv_scaling_mode` / `kimv_scaling_mode` | Active scaling mode (`none`, `shrink`, `full`, `crop`) |
| `imv_loading` / `kimv_loading` | `1` while loading, `0` otherwise |
| `imv_current_index` / `kimv_current_index` | 1-based index of the current image |
| `imv_file_count` / `kimv_file_count` | Total number of open images in the playlist |
| `imv_width` / `kimv_width` | Original image width in pixels |
| `imv_height` / `kimv_height` | Original image height in pixels |
| `imv_scale` / `kimv_scale` | Current zoom percentage (integer) |
| `imv_slideshow_duration` / `kimv_slideshow_duration` | Slideshow interval in seconds |
| `imv_slideshow_elapsed` / `kimv_slideshow_elapsed` | Seconds elapsed since last slideshow advance |

## Configuration

Config load order:
1. `$kimv_config` (if set)
2. `$XDG_CONFIG_HOME/kimv/config.toml` or `~/.config/kimv/config.toml` (auto-bootstrapped on first launch from `/etc/kimv/config.toml` or built-in defaults)
3. `/etc/kimv/config.toml`

See [`assets/config.toml`](assets/config.toml) for all documented `[options]`, `[aliases]`, and `[binds]` keys.

```toml
[options]
drag_and_drop = true
file_dialog = true
file_dialog_floating = true
browse_directory = true
background = "000000"
scaling_mode = "full"
upscaling_method = "linear"
initial_pan = [50, 50]

[aliases]
# bye = "quit"

[binds]
# "<Ctrl+r>" = "rotate by 90"
```

## CLI Options

```text
kimv [options] [paths...]
  -h                  Show help and exit
  -v                  Print version (kimv 0.2.0) and exit
  -b <checks|RRGGBB>  Background color or checkerboard
  -c <command>        Run command on launch (repeatable, up to 32)
  -d                  Show overlay on launch
  -f                  Start fullscreen
  -i <id>             Wayland app_id (default: kimv)
  -l                  Print remaining open files to stdout on exit
  -n <path|index>     Start at given path or 1-based / negative index
  -r                  Scan directories recursively
  -s <mode>           Scaling mode: none, shrink, full, crop
  -t <seconds>        Slideshow interval (0..86400)
  -u <method>         Upscaling: linear, nearest_neighbour
  -w <title>          Window title template
  -x                  Disable looping at end of file list
  -W <width> -H <h>   Initial logical window size (1..16384)
```

Pass `-` (or pipe newline-delimited paths to stdin) to load file lists from standard input.

## Build, Test & Install

### Prerequisites
- Linux x86-64-v3 or arm64
- **Blood `0.0.26`** (`blood --version`)
- **Clang 16–22** or **Clang >= 23.1.8** (`$BLOOD_CC`; avoid Clang `23.1.5` — set `export BLOOD_CC=/usr/lib/llvm22/bin/clang` if side-by-side LLVM 22 is installed)
- **`libxkbcommon`** development headers & shared library

### Build & Test
```bash
git clone https://github.com/1kaye/kimv.git
cd kimv
export BLOOD_CC=/usr/lib/llvm22/bin/clang   # when system clang is 23.1.5

blood check --all-errors
blood lint src
blood test --release
mkdir -p target/release
blood build kimv.main -o target/release/kimv
```

### Install

Automatic install (detects Omarchy and installs theme-aware Papercraft/Arcade icons with `original` fallback; installs the standard `assets/kimv.svg` icon on all other Linux distros):
```bash
# User-local (~/.local)
./scripts/install.sh --user

# System-wide (/usr/local + /etc/kimv)
./scripts/install.sh --system
```

Manual install (non-Omarchy):
```bash
sudo install -Dm755 target/release/kimv /usr/local/bin/kimv
sudo install -Dm644 assets/kimv.desktop /usr/local/share/applications/kimv.desktop
sudo install -Dm644 assets/kimv.svg /usr/local/share/icons/hicolor/scalable/apps/kimv.svg
sudo install -Dm644 assets/config.toml /etc/kimv/config.toml
sudo install -Dm644 LICENSE /usr/local/share/licenses/kimv/LICENSE
```

Set as default image viewer (optional):
```bash
xdg-mime default kimv.desktop image/jpeg image/png image/webp image/gif image/bmp image/tiff
```

## License

MIT — see [LICENSE](LICENSE).
