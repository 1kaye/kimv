<p align="center">
  <img src="assets/kimv.svg" width="96" height="96" alt="kimv logo">
</p>

# kimv

Fast, ultra-low-RAM native Wayland image viewer written in C11, designed as a lightweight drop-in replacement for `imv` on Wayland compositors (including **Umbriel**, Sway, Hyprland, Niri, River, KDE, GNOME).

## Benchmark (`kimv` vs `imv-wayland`)

Measured live on Umbriel Wayland opening the same **4K JPEG (3840×2160)** with overlay (`-d`):

| Metric | `kimv` | `imv-wayland` | Difference |
|---|---:|---:|---|
| **VmRSS** (active RAM) | **17.63 MB** | 182.56 MB | **10.4× lower RAM** |
| **Peak VmHWM** | **19.02 MB** | 182.56 MB | **9.6× lower peak RAM** |
| **Linked shared libraries** | **16** | 81 | Zero Mesa/OpenGL, Cairo, Pango, GLib, ICU, C++ |
| **4K JPEG decode (1280×720)** | **16.1 ms** | — | TurboJPEG DCT downscale (auto-upgrades on zoom) |
| **4K bilinear zoom/pan (1920×1080)** | **4.0 ms (~252 FPS)** | — | 4-thread parallel SWAR bilinear (zero pixelation, 0% idle CPU) |

### Why `kimv` uses ~10× less RAM
- **Pure `wl_shm` + `xdg-shell`** (no OpenGL/EGL/Mesa context overhead) with native `wp_fractional_scale_v1`, `wp_viewporter`, `zxdg_decoration_manager_v1` (SSD), and `wp_cursor_shape_manager_v1`.
- **Embedded 8×16 monospace bitmap font** (no Pango/Cairo/Fontconfig/HarfBuzz/ICU).
- **Direct `mmap`/`munmap` pixel buffers**: switching images returns 100% of freed pixel memory back to the Linux kernel immediately.
- **BGR24 for opaque images** (25% smaller than RGBA), **TurboJPEG DCT downscaling** for huge JPEGs, and **1-frame streaming** for animated GIF/WebP.

## Supported Formats & Features
- **Formats**: JPEG (with EXIF auto-orientation & DCT scaling), PNG, WebP (static & animated), GIF (animated via `libnsgif`), BMP (24/32-bit BI_RGB), QOI, PPM/PGM (`P3`/`P5`/`P6`), Farbfeld.
- **Native Wayland**: drag-and-drop files/folders (`wl_data_device`), non-blocking `Ctrl+O` native file chooser (XDG Desktop Portal / `zenity`/`kdialog`/`yad` fallback), HiDPI fractional scaling, server-side decorations, compositor-native cursor shapes.
- **Workflow**: `imv`-compatible CLI flags, TOML config (`~/.config/kimv/config.toml`), `inotify` auto-reload on file change, stdin path piping, and Unix socket IPC (`$XDG_RUNTIME_DIR/kimv-$PID.sock`).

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
| `Ctrl+o` | Open native file chooser dialog (when `file_dialog = true`) |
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
- **Scroll wheel**: Zoom in/out at cursor
- **Drag & drop**: Drop image files or folders directly onto the `kimv` window

### Commands (`:` prompt or IPC socket)
`quit` (`q`), `next` (`n`), `prev` (`p`), `goto` (`g`), `pan <dx> <dy>`, `zoom <steps|actual>` (`z`), `rotate <by|to> <deg>`, `flip <horizontal|vertical>`, `open [-r] <paths>` (`o`), `open_dialog`, `close [idx|all]`, `fullscreen`, `overlay`, `center`, `reset`, `next_frame`, `toggle_playing`, `scaling <mode|next>`, `upscaling <method|next>`, `slideshow <+N|-N|N>` (`ss`), `background <checks|RRGGBB>` (`bg`), `bind <keys> <cmds>`, `exec <shell cmd>`.

Send commands to a running instance via IPC:
```bash
printf 'next\n' | nc -U "$XDG_RUNTIME_DIR/kimv-$PID.sock"
```

## Configuration

Installation places the commented default TOML config at `/etc/kimv/config.toml`. On first launch, `kimv` automatically copies it to `~/.config/kimv/config.toml` (or `$XDG_CONFIG_HOME/kimv/config.toml`).

```toml
[options]
# Enable Wayland drag-and-drop onto the kimv window (default: true)
drag_and_drop = true

# Enable Ctrl+O native file chooser dialog via XDG Desktop Portal (default: true)
file_dialog = true

# Open Ctrl+O file chooser as a floating modal dialog (false = tiled by compositor, default: true)
file_dialog_floating = true

# When opening a single photo, automatically load sibling images in the same
# folder so Left/Right arrow keys can step to previous/next photos (default: false)
browse_directory = false

background = "000000"       # 6-digit hex or "checks"
scaling_mode = "full"       # "none", "shrink", "full", "crop"
upscaling_method = "linear" # "linear" or "nearest_neighbour"
initial_pan = [50, 50]

[aliases]
# x = "close"

[binds]
# "<Ctrl+r>" = "rotate by 90"
```

## CLI Options
```text
kimv [options] [paths...]
  -b <checks|RRGGBB>  Background color or checkerboard
  -c <command>        Run command on launch (repeatable)
  -d                  Show overlay on launch
  -f                  Start fullscreen
  -i <id>             Wayland app_id (default: kimv)
  -l                  Print remaining open files to stdout on exit
  -n <path|index>     Start at given path or 1-based index
  -r                  Scan directories recursively
  -s <mode>           Scaling mode: none, shrink, full, crop
  -t <seconds>        Slideshow interval
  -u <method>         Upscaling: linear, nearest_neighbour
  -w <title>          Window title template
  -x                  Disable looping at end of file list
  -W <width> -H <h>   Initial window size
```

## Installation

### Dependencies
- `gcc` (or `clang`), `make`, `pkg-config`
- [`kbit`](https://github.com/1kaye/kbit) (either checked out at `../kbit` via `KBIT_DIR=../kbit` or installed system-wide via `pkg-config kbit`)
- `wayland`, `libxkbcommon`
- `libjpeg-turbo`, `libpng`, `libwebp`, `libnsgif`

On Arch Linux:
```bash
sudo pacman -S --needed base-devel wayland libxkbcommon \
  libjpeg-turbo libpng libwebp libnsgif
```

### Build & Install
```bash
git clone https://github.com/1kaye/kbit.git
make -C kbit
git clone https://github.com/1kaye/kimv.git
cd kimv
make            # uses KBIT_DIR=../kbit by default (or pkg-config kbit if installed)
make test
sudo make install
```

Set as default image viewer (optional):
```bash
xdg-mime default kimv.desktop image/jpeg image/png image/webp image/gif image/bmp
```

Uninstall:
```bash
sudo make uninstall
```

## License
MIT — see [LICENSE](LICENSE).
