use crate::render::{OverlayStyle, Scaling, Upscaling};
use kbit::wl::keysym_name;
use kbit_core::toml;
use std::env;
use std::fmt::Write as _;
use std::path::Path;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeyMatch {
    None,
    Prefix,
    Exact,
}

#[derive(Clone, Debug)]
pub struct Config {
    pub width: i32,
    pub height: i32,
    pub fullscreen: bool,
    pub list_files_at_exit: bool,
    pub loop_input: bool,
    pub recursive: bool,
    pub suppress_default_binds: bool,
    pub drag_and_drop: bool,
    pub file_dialog: bool,
    pub file_dialog_floating: bool,
    pub browse_directory: bool,
    pub slideshow_duration: f64,
    pub scaling: Scaling,
    pub upscaling: Upscaling,
    pub bg_checks: bool,
    pub bg_rgb: u32,
    pub init_pan_x: f64,
    pub init_pan_y: f64,
    pub overlay: OverlayStyle,
    pub title_text: String,
    pub overlay_text: String,
    pub app_id: String,
    pub binds: Vec<(String, String)>,
    pub aliases: Vec<(String, String)>,
}

#[derive(Clone, Debug, Default)]
pub struct Vars<'a> {
    pub pid: i32,
    pub current_file: Option<&'a str>,
    pub scaling_mode: &'a str,
    pub loading: bool,
    pub current_index: usize,
    pub file_count: usize,
    pub width: i32,
    pub height: i32,
    pub scale_pct: i32,
    pub slideshow_duration: f64,
    pub slideshow_elapsed: f64,
}

pub fn parse_hex_rgb(s: &str) -> Option<u32> {
    toml::parse_hex_rgb(s)
}

pub fn parse_hex_byte(s: &str) -> Option<u8> {
    toml::parse_hex_byte(s)
}

pub fn parse_bg(s: &str) -> Option<(bool, u32)> {
    if s == "checks" {
        Some((true, 0))
    } else {
        toml::parse_hex_rgb(s).map(|rgb| (false, rgb))
    }
}

pub fn parse_scaling_mode(s: &str) -> Option<Scaling> {
    match s {
        "none" => Some(Scaling::None),
        "shrink" => Some(Scaling::Shrink),
        "full" => Some(Scaling::Full),
        "crop" => Some(Scaling::Crop),
        _ => None,
    }
}

pub fn parse_upscaling_mode(s: &str) -> Option<Upscaling> {
    match s {
        "linear" => Some(Upscaling::Linear),
        "nearest_neighbour" => Some(Upscaling::Nearest),
        _ => None,
    }
}

fn kv_set(list: &mut Vec<(String, String)>, k: &str, v: &str, overwrite: bool) {
    if k.is_empty() {
        return;
    }
    if let Some((_, val)) = list.iter_mut().find(|(ek, _)| ek == k) {
        if overwrite {
            val.clear();
            val.push_str(v);
        }
        return;
    }
    list.push((k.to_owned(), v.to_owned()));
}

impl Default for Config {
    fn default() -> Self {
        Self::new()
    }
}

impl Config {
    pub fn new() -> Self {
        let aliases = [
            ("q", "quit"),
            ("n", "next"),
            ("p", "prev"),
            ("g", "goto"),
            ("z", "zoom"),
            ("o", "open"),
            ("ss", "slideshow"),
            ("bg", "background"),
        ]
        .into_iter()
        .map(|(k, v)| (k.to_owned(), v.to_owned()))
        .collect();

        Self {
            width: 1280,
            height: 720,
            fullscreen: false,
            list_files_at_exit: false,
            loop_input: true,
            recursive: false,
            suppress_default_binds: false,
            drag_and_drop: true,
            file_dialog: true,
            file_dialog_floating: true,
            browse_directory: false,
            slideshow_duration: 0.0,
            scaling: Scaling::Full,
            upscaling: Upscaling::Linear,
            bg_checks: false,
            bg_rgb: 0,
            init_pan_x: 0.5,
            init_pan_y: 0.5,
            overlay: OverlayStyle::default(),
            title_text: "kimv - [${imv_current_index}/${imv_file_count}] [${imv_width}x${imv_height}] ${imv_current_file} [${imv_scale}%]".to_owned(),
            overlay_text: "[${imv_current_index}/${imv_file_count}] ${imv_width}x${imv_height} [${imv_scale}%] ${imv_current_file}".to_owned(),
            app_id: "kimv".to_owned(),
            binds: Vec::new(),
            aliases,
        }
    }

    pub fn set_bind(&mut self, keys: &str, cmd: &str) {
        kv_set(&mut self.binds, keys, cmd, true);
    }

    pub fn set_alias(&mut self, name: &str, target: &str) {
        kv_set(&mut self.aliases, name, target, true);
    }

    pub fn resolve_alias(&self, name: &str) -> Option<&str> {
        self.aliases
            .iter()
            .find(|(k, _)| k == name)
            .map(|(_, v)| v.as_str())
    }

    fn add_default_binds_inner(&mut self, overwrite: bool) {
        const DEFAULTS: [(&str, &str); 33] = [
            ("q", "quit"),
            ("<Left>", "prev"),
            ("<bracketleft>", "prev"),
            ("<Right>", "next"),
            ("<bracketright>", "next"),
            ("gg", "goto 1"),
            ("<Shift+G>", "goto -1"),
            ("j", "pan 0 -50"),
            ("k", "pan 0 50"),
            ("h", "pan 50 0"),
            ("l", "pan -50 0"),
            ("<Up>", "zoom 1"),
            ("<Shift+plus>", "zoom 1"),
            ("<plus>", "zoom 1"),
            ("<equal>", "zoom 1"),
            ("i", "zoom 1"),
            ("<Down>", "zoom -1"),
            ("<minus>", "zoom -1"),
            ("o", "zoom -1"),
            ("<Ctrl+r>", "rotate by 90"),
            ("x", "close"),
            ("f", "fullscreen"),
            ("d", "overlay"),
            ("p", "exec echo \"$imv_current_file\""),
            ("c", "center"),
            ("s", "scaling next"),
            ("<Shift+S>", "upscaling next"),
            ("a", "zoom actual"),
            ("r", "reset"),
            ("<period>", "next_frame"),
            ("<space>", "toggle_playing"),
            ("t", "slideshow +1"),
            ("<Shift+T>", "slideshow -1"),
        ];
        for (k, v) in DEFAULTS {
            kv_set(&mut self.binds, k, v, overwrite);
        }
        if self.file_dialog && !self.suppress_default_binds {
            kv_set(&mut self.binds, "<Ctrl+o>", "open_dialog", overwrite);
        }
    }

    pub fn add_default_binds(&mut self) {
        self.add_default_binds_inner(true);
    }

    fn apply_option(&mut self, name: &str, val: &str) {
        match name {
            "fullscreen" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.fullscreen = b;
                }
            }
            "list_files_at_exit" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.list_files_at_exit = b;
                }
            }
            "loop_input" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.loop_input = b;
                }
            }
            "recursively" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.recursive = b;
                }
            }
            "suppress_default_binds" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.suppress_default_binds = b;
                }
            }
            "drag_and_drop" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.drag_and_drop = b;
                }
            }
            "file_dialog" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.file_dialog = b;
                }
            }
            "file_dialog_floating" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.file_dialog_floating = b;
                }
            }
            "browse_directory" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.browse_directory = b;
                }
            }
            "overlay" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.overlay.visible = b;
                }
            }
            "overlay_position_bottom" => {
                if let Some(b) = toml::parse_bool(val) {
                    self.overlay.position_bottom = b;
                }
            }
            "width" => {
                if let Some(v) = parse_dim_val(val) {
                    self.width = v;
                }
            }
            "height" => {
                if let Some(v) = parse_dim_val(val) {
                    self.height = v;
                }
            }
            "overlay_text_color" => {
                if let Some(rgb) = toml::parse_hex_rgb(val) {
                    self.overlay.text_rgb = rgb;
                }
            }
            "overlay_background_color" => {
                if let Some(rgb) = toml::parse_hex_rgb(val) {
                    self.overlay.bg_rgb = rgb;
                }
            }
            "overlay_text_alpha" => {
                if let Some(a) = toml::parse_hex_byte(val) {
                    self.overlay.text_alpha = a;
                }
            }
            "overlay_background_alpha" => {
                if let Some(a) = toml::parse_hex_byte(val) {
                    self.overlay.bg_alpha = a;
                }
            }
            "overlay_text" => {
                self.overlay_text = val.chars().take(255).collect();
            }
            "title_text" => {
                self.title_text = val.chars().take(255).collect();
            }
            "scaling_mode" => {
                if let Some(m) = parse_scaling_mode(val) {
                    self.scaling = m;
                }
            }
            "upscaling_method" => {
                if let Some(m) = parse_upscaling_mode(val) {
                    self.upscaling = m;
                }
            }
            "slideshow_duration" => {
                if let Ok(d) = val.trim().parse::<f64>()
                    && d.is_finite()
                    && d >= 0.0
                {
                    self.slideshow_duration = d.clamp(0.0, 86400.0);
                }
            }
            "background" => {
                if let Some((checks, rgb)) = parse_bg(val) {
                    self.bg_checks = checks;
                    if !checks {
                        self.bg_rgb = rgb;
                    }
                }
            }
            "initial_pan" => {
                if let Some((px, py)) = parse_pan_pair(val) {
                    self.init_pan_x = (px / 100.0).clamp(0.0, 1.0);
                    self.init_pan_y = (py / 100.0).clamp(0.0, 1.0);
                }
            }
            "overlay_font" => {
                if let Some((_, sz)) = val.split_once(':')
                    && let Ok(n) = sz.trim().parse::<i32>()
                {
                    self.overlay.font_scale = if n >= 26 { 2 } else { 1 };
                }
            }
            _ => {}
        }
    }

    pub fn load_str(&mut self, toml_str: &str) -> bool {
        toml::parse_str(toml_str, |sec, key, val| match sec {
            "options" => self.apply_option(key, val),
            "aliases" => self.set_alias(key, val),
            "binds" => self.set_bind(key, val),
            _ => {}
        })
    }

    pub fn load_file(&mut self, path: &Path) -> bool {
        if path.as_os_str().is_empty() {
            return false;
        }
        toml::parse_file(path, |sec, key, val| match sec {
            "options" => self.apply_option(key, val),
            "aliases" => self.set_alias(key, val),
            "binds" => self.set_bind(key, val),
            _ => {}
        })
    }

    pub fn load_default_files(&mut self) {
        const FALLBACK: &str = "# Default configuration for kimv (TOML)\n\n[options]\n\
            drag_and_drop = true\nfile_dialog = true\nfile_dialog_floating = true\n\
            browse_directory = false\n# background = \"000000\"\n# scaling_mode = \"full\"\n\
            # upscaling_method = \"linear\"\n# overlay = false\n";

        let mut loaded = env::var("kimv_config")
            .ok()
            .filter(|p| !p.is_empty())
            .is_some_and(|p| self.load_file(Path::new(&p)));

        if !loaded && let Some(cfg_path) = toml::config_path("kimv", "config.toml") {
            if !cfg_path.exists() {
                toml::bootstrap(
                    &cfg_path,
                    Some(Path::new("/etc/kimv/config.toml")),
                    Some(FALLBACK),
                );
            }
            loaded = self.load_file(&cfg_path);
        }
        if !loaded {
            let _ = self.load_file(Path::new("/etc/kimv/config.toml"));
        }
        if !self.suppress_default_binds {
            self.add_default_binds_inner(false);
        }
    }

    pub fn match_key<'a>(&'a self, seq: &str) -> (KeyMatch, Option<&'a str>) {
        if seq.is_empty() {
            return (KeyMatch::None, None);
        }
        let mut pref = false;
        for (k, v) in &self.binds {
            if k == seq {
                return (KeyMatch::Exact, Some(v.as_str()));
            }
            if k.starts_with(seq) {
                pref = true;
            }
        }
        if pref {
            (KeyMatch::Prefix, None)
        } else {
            (KeyMatch::None, None)
        }
    }
}

fn parse_dim_val(s: &str) -> Option<i32> {
    let v = s.trim().parse::<i64>().ok()?;
    if v > 0 {
        Some(v.min(16384) as i32)
    } else {
        None
    }
}

fn parse_pan_pair(val: &str) -> Option<(f64, f64)> {
    let s = val.trim();
    let inner = s
        .strip_prefix('[')
        .and_then(|t| t.strip_suffix(']'))
        .unwrap_or(s);
    let mut parts = if inner.contains(',') {
        inner.split(',').collect::<Vec<_>>()
    } else {
        inner.split_whitespace().collect::<Vec<_>>()
    };
    if parts.len() != 2 {
        return None;
    }
    let py = parts.pop()?.trim().parse::<f64>().ok()?;
    let px = parts.pop()?.trim().parse::<f64>().ok()?;
    if px.is_finite() && py.is_finite() {
        Some((px, py))
    } else {
        None
    }
}

pub fn format_key(sym: u32, ctrl: bool, alt: bool, shift: bool) -> Option<String> {
    const SKIP: [u32; 10] = [
        0x0000, 0xFFE1, 0xFFE2, 0xFFE3, 0xFFE4, 0xFFE9, 0xFFEA, 0xFFEB, 0xFFEC, 0xFFE5,
    ];
    if SKIP.contains(&sym) {
        return None;
    }
    let name = keysym_name(sym)?;
    if name.is_empty() {
        return None;
    }
    if !ctrl && !alt && !shift && name.len() == 1 {
        Some(name)
    } else {
        let mut out = String::with_capacity(name.len() + 20);
        out.push('<');
        if ctrl {
            out.push_str("Ctrl+");
        }
        if alt {
            out.push_str("Meta+");
        }
        if shift {
            out.push_str("Shift+");
        }
        out.push_str(&name);
        out.push('>');
        Some(out)
    }
}

pub fn split_commands<F>(cmd_line: &str, mut cb: F)
where
    F: FnMut(&str),
{
    let bytes = cmd_line.as_bytes();
    let mut buf = String::with_capacity(cmd_line.len());
    let mut quote = 0u8;
    let mut i = 0usize;
    while i < bytes.len() {
        let c = bytes[i];
        if c == b'\\' && quote != b'\'' && i + 1 < bytes.len() {
            if bytes[i + 1] != b';' {
                buf.push('\\');
            }
            buf.push(bytes[i + 1] as char);
            i += 2;
        } else if (c == b'\'' || c == b'"') && (quote == 0 || quote == c) {
            quote = if quote != 0 { 0 } else { c };
            buf.push(c as char);
            i += 1;
        } else if c == b';' && quote == 0 {
            let trimmed = buf.trim();
            if !trimmed.is_empty() {
                cb(trimmed);
            }
            buf.clear();
            i += 1;
        } else {
            let ch = cmd_line[i..].chars().next().unwrap();
            buf.push(ch);
            i += ch.len_utf8();
        }
    }
    let trimmed = buf.trim();
    if !trimmed.is_empty() {
        cb(trimmed);
    }
}

fn format_var(name: &str, vars: &Vars<'_>, buf: &mut String) -> Option<String> {
    buf.clear();
    match name {
        "pid" => {
            let _ = write!(buf, "{}", vars.pid);
            Some(buf.clone())
        }
        "current_file" => Some(vars.current_file.unwrap_or("").to_owned()),
        "scaling_mode" => Some(if vars.scaling_mode.is_empty() {
            "full".to_owned()
        } else {
            vars.scaling_mode.to_owned()
        }),
        "loading" => Some(if vars.loading { "1" } else { "0" }.to_owned()),
        "current_index" => {
            let _ = write!(buf, "{}", vars.current_index);
            Some(buf.clone())
        }
        "file_count" => {
            let _ = write!(buf, "{}", vars.file_count);
            Some(buf.clone())
        }
        "width" => {
            let _ = write!(buf, "{}", vars.width);
            Some(buf.clone())
        }
        "height" => {
            let _ = write!(buf, "{}", vars.height);
            Some(buf.clone())
        }
        "scale" => {
            let _ = write!(buf, "{}", vars.scale_pct);
            Some(buf.clone())
        }
        "slideshow_duration" => {
            let _ = write!(buf, "{:.1}", vars.slideshow_duration);
            Some(buf.clone())
        }
        "slideshow_elapsed" => {
            let _ = write!(buf, "{:.1}", vars.slideshow_elapsed);
            Some(buf.clone())
        }
        _ => None,
    }
}

pub fn expand_vars(tmpl: &str, vars: &Vars<'_>) -> String {
    let bytes = tmpl.as_bytes();
    let mut out = String::with_capacity(tmpl.len() + 32);
    let mut scratch = String::with_capacity(32);
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] == b'$'
            && i + 1 < bytes.len()
            && (bytes[i + 1] == b'{' || bytes[i + 1].is_ascii_alphabetic() || bytes[i + 1] == b'_')
        {
            let braced = bytes[i + 1] == b'{';
            let start = i + 1 + usize::from(braced);
            let mut j = start;
            while j < bytes.len() && (bytes[j].is_ascii_alphanumeric() || bytes[j] == b'_') {
                j += 1;
            }
            if !braced || (j < bytes.len() && bytes[j] == b'}') {
                let vname = &tmpl[start..j];
                let resolved = if let Some(sub) = vname
                    .strip_prefix("imv_")
                    .or_else(|| vname.strip_prefix("kimv_"))
                {
                    format_var(sub, vars, &mut scratch)
                } else {
                    env::var(vname).ok()
                };
                if let Some(val) = resolved {
                    out.push_str(&val);
                }
                i = j + usize::from(braced);
                continue;
            }
        }
        let ch = tmpl[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

pub fn env_pairs(vars: &Vars<'_>) -> Vec<(String, String)> {
    const NAMES: [&str; 11] = [
        "pid",
        "current_file",
        "scaling_mode",
        "loading",
        "current_index",
        "file_count",
        "width",
        "height",
        "scale",
        "slideshow_duration",
        "slideshow_elapsed",
    ];
    let mut out = Vec::with_capacity(NAMES.len() * 2);
    let mut scratch = String::with_capacity(32);
    for n in NAMES {
        let val = format_var(n, vars, &mut scratch).unwrap_or_default();
        out.push((format!("imv_{n}"), val.clone()));
        out.push((format!("kimv_{n}"), val));
    }
    out
}
