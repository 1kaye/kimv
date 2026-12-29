<p align="center">
  <img src="assets/kimv.svg" width="96" height="96" alt="kimv logo">
</p>

# kimv

Fast, memory-safe, ultra-low-RAM native Wayland image viewer written in **Rust** on top of **[kbit](https://github.com/1kaye/kbit)** (Mode 2 zero-copy subsurface + `wp_viewporter` + overlay stack), designed as a lightweight drop-in replacement for `imv` on Wayland compositors (Umbriel, Sway, Hyprland, Niri, River, KDE, GNOME).

## Architecture
- **100% `kbit` platform stack**: Wayland (`xdg-shell`, `wp_viewporter`, `wp_fractional_scale_v1`, `zxdg_decoration_manager_v1`, `wp_cursor_shape_manager_v1`, `zxdg_exporter_v2`, `wl_data_device`), `EventLoop`, `IpcServer`, non-blocking XDG Portal `Picker`, `inotify` `FileWatch`, `font::draw_bar`, and `toml` config parser/bootstrap.
- **Zero `unsafe` in application code**: `src/lib.rs` and `src/main.rs` enforce `#![forbid(unsafe_code)]`. Pure-Rust decoders handle EXIF, BMP, QOI, PPM/PGM (`P3`/`P5`/`P6`), and Farbfeld; only `kimv-codecs/` wraps the 4 system image libraries (`libturbojpeg`, `libpng`, `libwebp`, `libnsgif`) via minimal RAII FFI.
- **Zero crates.io dependencies, `Threads=1`, 0% idle CPU**: static images decode straight into zero-copy `memfd` (`kbit::wl::ShmBuffer`) so zoom, pan, and 90°/flip D4 transforms happen compositor-side with zero buffer re-upload and immediate `munmap` RAM release on image switch.

## Supported Formats & Features
- **Formats**: JPEG (with EXIF auto-orientation & TurboJPEG DCT downscaling + automatic full-res upgrade on zoom), PNG, WebP (static & animated), GIF (animated via `libnsgif`), BMP (24/32-bit BI_RGB), QOI, PPM/PGM (`P3`/`P5`/`P6`), Farbfeld.
- **Native Wayland**: drag-and-drop files/folders (`wl_data_device`), non-blocking `Ctrl+O` native file chooser (XDG Desktop Portal / `zenity`/`kdialog`/`yad` fallback), HiDPI fractional scaling, server-side decorations, compositor-native cursor shapes.
- **Workflow**: `imv`-compatible CLI flags, TOML config (`~/.config/kimv/config.toml`), `inotify` auto-reload on file change, stdin path piping, Unix socket IPC (`$XDG_RUNTIME_DIR/kimv-$PID.sock`), and `KBIT_INSPECT=1` runtime inspection.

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

Place the default TOML config at `/etc/kimv/config.toml` (or copy [`assets/config.toml`](assets/config.toml)). On first launch, `kimv` automatically copies it to `~/.config/kimv/config.toml` (or `$XDG_CONFIG_HOME/kimv/config.toml`).

```toml
[options]
drag_and_drop = true
file_dialog = true
file_dialog_floating = true
browse_directory = false
background = "000000"
scaling_mode = "full"
upscaling_method = "linear"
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
- Rust toolchain (edition 2024), `pkg-config`, `wayland-scanner`
- `wayland`, `wayland-protocols`, `libxkbcommon`
- `libjpeg-turbo`, `libpng`, `libwebp`, `libnsgif`
- [`kbit`](https://github.com/1kaye/kbit) is fetched automatically by Cargo from GitHub (`Cargo.toml`)

On Arch Linux:
```bash
sudo pacman -S --needed rust pkgconf wayland wayland-protocols libxkbcommon \
  libjpeg-turbo libpng libwebp libnsgif
```

### Build, Test & Install
```bash
git clone https://github.com/1kaye/kimv.git
cd kimv
cargo test
cargo build --release
sudo install -Dm755 target/release/kimv /usr/local/bin/kimv
sudo install -Dm644 assets/kimv.desktop /usr/local/share/applications/kimv.desktop
sudo install -Dm644 assets/kimv.svg /usr/local/share/icons/hicolor/scalable/apps/kimv.svg
sudo install -Dm644 assets/config.toml /etc/kimv/config.toml
sudo install -Dm644 LICENSE /usr/local/share/licenses/kimv/LICENSE
```

Set as default image viewer (optional):
```bash
xdg-mime default kimv.desktop image/jpeg image/png image/webp image/gif image/bmp
```

## License
MIT — see [LICENSE](LICENSE).
