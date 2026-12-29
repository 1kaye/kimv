use std::process::Command;

fn pkg_config_libs(pkgs: &[&str]) {
    let out = Command::new("pkg-config")
        .arg("--libs")
        .args(pkgs)
        .output()
        .expect("pkg-config failed");
    assert!(
        out.status.success(),
        "pkg-config --libs {:?} failed: {}",
        pkgs,
        String::from_utf8_lossy(&out.stderr)
    );
    let flags = String::from_utf8(out.stdout).expect("pkg-config utf8");
    for tok in flags.split_whitespace() {
        if let Some(lib) = tok.strip_prefix("-l") {
            println!("cargo:rustc-link-lib={lib}");
        } else if let Some(dir) = tok.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={dir}");
        }
    }
}

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    pkg_config_libs(&[
        "libturbojpeg",
        "libpng",
        "libwebpdecoder",
        "libwebpdemux",
        "libnsgif",
    ]);
}
