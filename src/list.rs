use crate::image::has_supported_ext;
use kbit_core::toml;
use std::fs;
use std::io::{self, BufRead};
use std::os::unix::fs::MetadataExt;
use std::path::Path;

const MAX_SCAN_DEPTH: usize = 64;

#[derive(Clone, Debug)]
pub struct FileList {
    pub items: Vec<String>,
    pub cur: usize,
    pub loop_input: bool,
}

impl Default for FileList {
    fn default() -> Self {
        Self::new()
    }
}

impl FileList {
    pub fn new() -> Self {
        Self {
            items: Vec::new(),
            cur: 0,
            loop_input: true,
        }
    }

    pub fn clear(&mut self) {
        self.items.clear();
        self.cur = 0;
    }

    pub fn current(&self) -> Option<&str> {
        self.items.get(self.cur).map(String::as_str)
    }

    pub fn print_all(&self) {
        for item in &self.items {
            println!("{item}");
        }
    }

    fn scan_dir(
        &mut self,
        dir_path: &str,
        recursive: bool,
        anc: &mut Vec<(u64, u64)>,
        depth: usize,
    ) {
        if depth >= MAX_SCAN_DEPTH {
            return;
        }
        if depth == 0 {
            let Ok(st) = fs::metadata(dir_path) else {
                return;
            };
            anc.push((st.dev(), st.ino()));
        }
        let Ok(rd) = fs::read_dir(dir_path) else {
            return;
        };
        let mut names: Vec<String> = rd
            .flatten()
            .filter_map(|e| e.file_name().into_string().ok())
            .filter(|n| n != "." && n != "..")
            .collect();
        names.sort();

        let sep = if dir_path.ends_with('/') { "" } else { "/" };
        for nm in names {
            let full = format!("{dir_path}{sep}{nm}");
            let Ok(st) = fs::metadata(&full) else {
                continue;
            };
            if st.is_dir() && recursive && depth + 1 < MAX_SCAN_DEPTH {
                let id = (st.dev(), st.ino());
                if !anc.contains(&id) {
                    anc.push(id);
                    self.scan_dir(&full, true, anc, depth + 1);
                    anc.pop();
                }
            } else if st.is_file() && has_supported_ext(&full) {
                self.items.push(full);
            }
        }
    }

    pub fn add_path(&mut self, path: &str, recursive: bool) {
        if path.is_empty() {
            return;
        }
        if path == "-" {
            self.add_stdin();
            return;
        }
        let Ok(st) = fs::metadata(path) else {
            return;
        };
        if st.is_dir() {
            let mut anc = Vec::with_capacity(MAX_SCAN_DEPTH);
            self.scan_dir(path, recursive, &mut anc, 0);
        } else if st.is_file() {
            self.items.push(path.to_owned());
        }
    }

    pub fn add_with_siblings(&mut self, file_path: &str, recursive: bool) {
        if file_path.is_empty() {
            return;
        }
        let Ok(tst) = fs::metadata(file_path) else {
            self.add_path(file_path, recursive);
            return;
        };
        if !tst.is_file() {
            self.add_path(file_path, recursive);
            return;
        }
        let (dir, base) = match file_path.rfind('/') {
            None => (".", file_path),
            Some(0) => ("/", &file_path[1..]),
            Some(pos) => (&file_path[..pos], &file_path[pos + 1..]),
        };
        let start = self.items.len();
        let mut anc = Vec::with_capacity(MAX_SCAN_DEPTH);
        self.scan_dir(dir, false, &mut anc, 0);

        let mut ino_hit: Option<usize> = None;
        for i in start..self.items.len() {
            let item = &self.items[i];
            let ib = item.rsplit('/').next().unwrap_or(item.as_str());
            if item == file_path || ib == base {
                self.cur = i;
                return;
            }
            if ino_hit.is_none()
                && let Ok(st) = fs::metadata(item)
                && st.dev() == tst.dev()
                && st.ino() == tst.ino()
            {
                ino_hit = Some(i);
            }
        }
        if let Some(hit) = ino_hit {
            self.cur = hit;
            return;
        }
        self.items.push(file_path.to_owned());
        if !self.items.is_empty() {
            self.cur = self.items.len() - 1;
        }
    }

    pub fn add_stdin(&mut self) {
        let stdin = io::stdin();
        for line in stdin.lock().lines().map_while(Result::ok) {
            let trimmed = line.trim_end_matches(['\r', '\n']);
            if !trimmed.is_empty() && trimmed != "-" {
                self.add_path(trimmed, false);
            }
        }
    }

    pub fn add_uri_list(&mut self, data: &[u8], recursive: bool) -> usize {
        if data.is_empty() {
            return 0;
        }
        let before = self.items.len();
        let mut pos = 0usize;
        while pos < data.len() {
            let start = pos;
            while pos < data.len() && data[pos] != b'\n' && data[pos] != b'\r' {
                pos += 1;
            }
            let line = &data[start..pos];
            while pos < data.len() && (data[pos] == b'\n' || data[pos] == b'\r') {
                pos += 1;
            }
            if line.is_empty() || line[0] == b'#' {
                continue;
            }
            if let Some(decoded) = decode_dnd_uri_line(line)
                && decoded != "-"
            {
                self.add_path(&decoded, recursive);
            }
        }
        self.items.len() - before
    }

    pub fn move_by(&mut self, delta: i64) -> bool {
        let n = self.items.len();
        if n == 0 || delta == 0 {
            return false;
        }
        let cur = if self.cur < n { self.cur } else { 0 };
        let mag = delta.unsigned_abs() as usize;
        let idx = if self.loop_input {
            let m = mag % n;
            if delta > 0 {
                if m >= n - cur {
                    m - (n - cur)
                } else {
                    cur + m
                }
            } else if cur >= m {
                cur - m
            } else {
                cur + (n - m)
            }
        } else if delta > 0 {
            if mag >= n - 1 - cur { n - 1 } else { cur + mag }
        } else {
            cur.saturating_sub(mag)
        };
        if idx != self.cur {
            self.cur = idx;
            true
        } else {
            false
        }
    }

    pub fn goto(&mut self, index_1based: i64) -> bool {
        let n = self.items.len();
        if n == 0 || index_1based == 0 {
            return false;
        }
        let idx = if index_1based > 0 {
            let k = (index_1based as u64) - 1;
            if k < n as u64 { k as usize } else { n - 1 }
        } else {
            let b = index_1based.unsigned_abs();
            if b < n as u64 {
                n - (b as usize)
            } else {
                0
            }
        };
        if idx != self.cur {
            self.cur = idx;
            true
        } else {
            false
        }
    }

    pub fn select_spec(&mut self, spec: &str) -> bool {
        if spec.is_empty() || self.items.is_empty() {
            return false;
        }
        if let Some(pos) = self.items.iter().position(|s| s == spec) {
            self.cur = pos;
            return true;
        }
        if let Ok(idx) = spec.parse::<i64>()
            && idx != 0
        {
            self.goto(idx);
            return true;
        }
        false
    }

    pub fn remove_index(&mut self, idx: usize) -> bool {
        if idx >= self.items.len() {
            return false;
        }
        self.items.remove(idx);
        if idx < self.cur {
            self.cur -= 1;
        }
        if self.items.is_empty() {
            self.cur = 0;
        } else if self.cur >= self.items.len() {
            self.cur = self.items.len() - 1;
        }
        true
    }
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn decode_dnd_uri_line(mut s: &[u8]) -> Option<String> {
    if let Some(rest) = s.strip_prefix(b"file://") {
        if rest.is_empty() {
            return None;
        }
        if rest[0] == b'/' {
            s = rest;
        } else {
            let slash = rest.iter().position(|&b| b == b'/')?;
            s = &rest[slash..];
        }
    }
    let mut out = Vec::with_capacity(s.len());
    let mut i = 0usize;
    while i < s.len() {
        if s[i] == b'%'
            && i + 2 < s.len()
            && let (Some(hi), Some(lo)) = (hex_val(s[i + 1]), hex_val(s[i + 2]))
        {
            let ch = (hi << 4) | lo;
            if ch == 0 {
                return None;
            }
            out.push(ch);
            i += 3;
        } else {
            if s[i] == 0 {
                return None;
            }
            out.push(s[i]);
            i += 1;
        }
    }
    if out.is_empty() {
        return None;
    }
    String::from_utf8(out).ok()
}

pub fn expand_glob(pattern: &str) -> Vec<String> {
    let expanded = toml::expand_tilde(pattern);
    if !expanded.contains(['*', '?', '[']) {
        return vec![expanded];
    }
    let (dir, pat) = match expanded.rfind('/') {
        None => (".", expanded.as_str()),
        Some(0) => ("/", &expanded[1..]),
        Some(pos) => (&expanded[..pos], &expanded[pos + 1..]),
    };
    let Ok(rd) = fs::read_dir(Path::new(dir)) else {
        return vec![expanded];
    };
    let mut hits: Vec<String> = Vec::new();
    let sep = if dir == "/" { "" } else { "/" };
    for entry in rd.flatten() {
        let Ok(name) = entry.file_name().into_string() else {
            continue;
        };
        if name.starts_with('.') && !pat.starts_with('.') {
            continue;
        }
        if wildcard_match(pat.as_bytes(), name.as_bytes()) {
            let path = if dir == "." && !expanded.starts_with("./") {
                name
            } else {
                format!("{dir}{sep}{name}")
            };
            hits.push(path);
        }
    }
    hits.sort();
    if hits.is_empty() {
        vec![expanded]
    } else {
        hits
    }
}

fn wildcard_match(pat: &[u8], text: &[u8]) -> bool {
    let (mut pi, mut ti) = (0usize, 0usize);
    let (mut star_p, mut star_t) = (None, 0usize);
    while ti < text.len() {
        if pi < pat.len() && (pat[pi] == b'?' || pat[pi] == text[ti]) {
            pi += 1;
            ti += 1;
        } else if pi < pat.len() && pat[pi] == b'*' {
            star_p = Some(pi);
            pi += 1;
            star_t = ti;
        } else if pi < pat.len()
            && pat[pi] == b'['
            && let Some((matched, next_p)) = match_bracket(&pat[pi..], text[ti])
            && matched
        {
            pi += next_p;
            ti += 1;
        } else if let Some(sp) = star_p {
            pi = sp + 1;
            star_t += 1;
            ti = star_t;
        } else {
            return false;
        }
    }
    while pi < pat.len() && pat[pi] == b'*' {
        pi += 1;
    }
    pi == pat.len()
}

fn match_bracket(pat: &[u8], ch: u8) -> Option<(bool, usize)> {
    let mut i = 1usize;
    if i >= pat.len() {
        return None;
    }
    let neg = pat[i] == b'!' || pat[i] == b'^';
    if neg {
        i += 1;
    }
    let mut found = false;
    let start = i;
    while i < pat.len() {
        if pat[i] == b']' && i > start {
            return Some((if neg { !found } else { found }, i + 1));
        }
        if i + 2 < pat.len() && pat[i + 1] == b'-' && pat[i + 2] != b']' {
            if ch >= pat[i] && ch <= pat[i + 2] {
                found = true;
            }
            i += 3;
        } else {
            if ch == pat[i] {
                found = true;
            }
            i += 1;
        }
    }
    None
}
