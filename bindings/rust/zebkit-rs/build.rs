//! Finds the engine, downloading it if need be, and tells the linker.
//!
//! In this order:
//!
//! 1. `ZEBKIT_DIR`: a directory holding the engine (`libzebkit.so.1` on
//!    Linux, `Zebkit.framework` on macOS) and what is shipped beside it.
//!    For an engine built by hand, and for building offline.
//! 2. The package of the zebkit repository's slim profile
//!    (`out/blink/slim/package`, `out/blink/slim-macos/package` on macOS),
//!    when this crate is being built from inside the repository
//!    (`scripts/package.sh`).
//! 3. The release archive for this crate's version and the target, from
//!    GitHub. It is downloaded once into a cache directory, checked against
//!    the SHA-256 in `engines.txt`, and unpacked there.
//!
//! The download uses the system's `curl`, `sha256sum` (`shasum` on macOS,
//! `certutil` on Windows), `tar` and `xz`, so that this crate needs no
//! others to build.
//!
//! On Android and iOS libzebkit is built without the engine (docs/MOBILE.md):
//! `libzebkit.so` or `Zebkit.framework`, from `ZEBKIT_DIR`, the repository's
//! `out/blink/slim-android/package` or `slim-ios/package`, or else the
//! release's `zebkit-<version>-android` or `-ios` archive, which has every
//! ABI (`jni/<abi>/`, `Zebkit.xcframework`), downloaded and checked as above.
//! It has PDF, canvas, text, the services without HTTP and the viewer. The
//! engine's functions are declared all the same: a program that calls one
//! does not link.
//!
//! Environment:
//!
//! - `ZEBKIT_DIR`: see above.
//! - `ZEBKIT_CACHE_DIR`: where downloads are kept. Default
//!   `$XDG_CACHE_HOME/zebkit`, else `%LOCALAPPDATA%\zebkit` on Windows,
//!   else `~/.cache/zebkit`.
//! - `ZEBKIT_DOWNLOAD_URL`: where the archives are, for a mirror. Default
//!   `https://github.com/ikey4u/zebkit/releases/download/v<version>`.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

const RELEASES: &str = "https://github.com/ikey4u/zebkit/releases/download";

fn main() {
    for variable in ["ZEBKIT_DIR", "ZEBKIT_CACHE_DIR", "ZEBKIT_DOWNLOAD_URL"] {
        println!("cargo:rerun-if-env-changed={variable}");
    }
    println!("cargo:rerun-if-changed=engines.txt");
    // docs.rs builds the documentation and links nothing.
    if env::var_os("DOCS_RS").is_some() {
        return;
    }

    let manifest = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap());
    let macos = env::var("CARGO_CFG_TARGET_OS").is_ok_and(|system| system == "macos");
    let windows = env::var("CARGO_CFG_TARGET_OS").is_ok_and(|system| system == "windows");
    let android = env::var("CARGO_CFG_TARGET_OS").is_ok_and(|system| system == "android");
    let ios = env::var("CARGO_CFG_TARGET_OS").is_ok_and(|system| system == "ios");
    if android || ios {
        return link_mobile(&manifest, ios);
    }
    // What a package directory is known by.
    let engine_name = if macos {
        "Zebkit.framework"
    } else if windows {
        "zebkit.dll"
    } else {
        "libzebkit.so.1"
    };
    let intel = env::var("CARGO_CFG_TARGET_ARCH").is_ok_and(|arch| arch == "x86_64");
    let arm64 = env::var("CARGO_CFG_TARGET_ARCH").is_ok_and(|arch| arch == "aarch64");
    let profile = if macos && intel {
        "slim-macos-intel"
    } else if macos {
        "slim-macos"
    } else if windows {
        "slim-windows"
    } else if arm64 {
        "slim-linux-arm64"
    } else {
        "slim"
    };
    let root = manifest.join("../../..");
    let mut locals = Vec::new();
    if macos {
        locals.push(root.join("dist/release"));
        locals.push(root.join("out/blink/slim-macos-native/package"));
        // A native package can appear after an earlier build selected the
        // cross-built package. Watch the local package parents for that.
        if root.join("upstream.lock").exists() {
            for parent in [root.join("dist"), root.join("out/blink")] {
                if parent.exists() {
                    println!("cargo:rerun-if-changed={}", parent.display());
                }
            }
        }
    }
    locals.push(root.join("out/blink").join(profile).join("package"));
    let directory = if let Some(given) = env::var_os("ZEBKIT_DIR") {
        PathBuf::from(given)
    } else if let Some(local) = locals.into_iter().find(|path| path.join(engine_name).exists()) {
        local
    } else {
        download(&manifest, &env::var("TARGET").unwrap())
    };
    let directory = directory
        .canonicalize()
        .unwrap_or_else(|_| fail(&format!("there is no directory {}", directory.display())));
    let engine = directory.join(engine_name);
    if !engine.exists() {
        fail(&format!(
            "{} has no {engine_name}; it is not a zebkit package directory",
            directory.display()
        ));
    }

    if macos {
        println!("cargo:rerun-if-changed={}", engine.join("Versions/A/Zebkit").display());
        println!("cargo:rustc-link-search=framework={}", directory.display());
        println!("cargo:rustc-link-lib=framework=Zebkit");
        // For this crate's own tests, which cargo does not help to find a
        // framework as it helps to find a library. Dependents say this
        // themselves (zebkit-build).
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", directory.display());
    } else if windows {
        println!("cargo:rerun-if-changed={}", engine.display());
        println!("cargo:rustc-link-search=native={}", directory.display());
        // Its import library, zebkit.dll.lib.
        println!("cargo:rustc-link-lib=dylib:+verbatim=zebkit.dll.lib");
        // The sandbox, for an executable with the static C runtime as it needs
        // (<zebkit/win_sandbox.h>): zebkit::win_startup().
        if env::var("CARGO_CFG_TARGET_FEATURE").is_ok_and(|features| features.split(',').any(|f| f == "crt-static"))
            && directory.join("zebkit_sandbox.lib").exists()
        {
            println!("cargo:rustc-link-lib=static:+verbatim=zebkit_sandbox.lib");
        }
    } else {
        println!("cargo:rerun-if-changed={}", engine.display());
        println!("cargo:rustc-link-search=native={}", directory.display());
        // The package has the library under its run-time name only, with no
        // "libzebkit.so" for the linker to find, hence the exact file name.
        println!("cargo:rustc-link-lib=dylib:+verbatim=libzebkit.so.1");
    }
    // For dependents' build scripts, as DEP_ZEBKIT_LIB_DIR.
    println!("cargo:lib_dir={}", directory.display());
}

/// libzebkit without the engine, on Android and iOS: from `ZEBKIT_DIR` or
/// the repository's package of it (scripts/package-mobile.sh).
fn link_mobile(manifest: &Path, ios: bool) {
    let profile = if ios { "slim-ios" } else { "slim-android" };
    let local = manifest.join("../../../out/blink").join(profile).join("package");
    let marker = if ios { "Zebkit.framework" } else { "libzebkit.so" };
    let directory = match env::var_os("ZEBKIT_DIR") {
        Some(given) => PathBuf::from(given),
        None if local.join(marker).exists() => local,
        // The release's package for every ABI: zebkit-<version>-android or -ios.
        None => download(manifest, if ios { "ios" } else { "android" }),
    };
    let directory = directory
        .canonicalize()
        .unwrap_or_else(|_| fail(&format!("there is no directory {}", directory.display())));
    // A package of one profile has the library at its top; the release's has
    // every ABI: jni/<abi>/ on Android, Zebkit.xcframework's slices on iOS.
    let arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let simulator = env::var("TARGET").is_ok_and(|t| t.ends_with("-sim") || (ios && t.starts_with("x86_64")));
    let found = if directory.join(marker).exists() {
        directory.clone()
    } else if ios {
        directory.join("Zebkit.xcframework").join(if simulator { "ios-arm64-simulator" } else { "ios-arm64" })
    } else {
        directory.join("jni").join(match arch.as_str() {
            "aarch64" => "arm64-v8a",
            "x86_64" => "x86_64",
            other => fail(&format!("zebkit has no Android library for {other}: arm64 and x86-64")),
        })
    };
    let library = found.join(marker);
    if !library.exists() {
        fail(&format!("{} has no {marker} for this target; it is not a zebkit package for {profile}", directory.display()));
    }
    println!("cargo:rerun-if-changed={}", library.display());
    if ios {
        println!("cargo:rustc-link-search=framework={}", found.display());
        println!("cargo:rustc-link-lib=framework=Zebkit");
    } else {
        println!("cargo:rustc-link-search=native={}", found.display());
        println!("cargo:rustc-link-lib=dylib=zebkit");
    }
    println!("cargo:lib_dir={}", found.display());
}

/// The engine for this crate's version and the target, from the cache or
/// from the release page. Returns the directory it is unpacked in.
fn download(manifest: &Path, target: &str) -> PathBuf {
    let version = env::var("CARGO_PKG_VERSION").unwrap();
    let engines = fs::read_to_string(manifest.join("engines.txt")).unwrap_or_default();
    let checksum = engines
        .lines()
        .filter(|line| !line.starts_with('#'))
        .map(|line| line.split_whitespace().collect::<Vec<_>>())
        .find(|fields| fields.len() == 3 && fields[0] == version && fields[1] == target)
        .map(|fields| fields[2].to_string())
        .unwrap_or_else(|| {
            let known: Vec<&str> = engines
                .lines()
                .filter(|line| !line.starts_with('#'))
                .filter_map(|line| line.split_whitespace().nth(1))
                .collect();
            fail(&format!(
                "there is no prebuilt zebkit {version} for {target} (there is one for: {}).\n\
                 Build the engine from https://github.com/ikey4u/zebkit and set ZEBKIT_DIR to its package directory",
                if known.is_empty() { "none".to_string() } else { known.join(", ") }
            ))
        });

    let name = format!("zebkit-{version}-{target}");
    let cache = cache_directory();
    let directory = cache.join(&name);
    // The marker is written last, so a directory that has it is complete.
    let marker = directory.join(".zebkit-complete");
    if fs::read_to_string(&marker).is_ok_and(|recorded| recorded.trim() == checksum) {
        return directory;
    }

    fs::create_dir_all(&cache).unwrap_or_else(|error| fail(&format!("cannot create {}: {error}", cache.display())));
    let base = env::var("ZEBKIT_DOWNLOAD_URL").unwrap_or_else(|_| format!("{RELEASES}/v{version}"));
    let url = format!("{}/{name}.tar.xz", base.trim_end_matches('/'));
    // Other builds may be doing the same at this moment: each works in a
    // place of its own and moves the result in at the end.
    let scratch = cache.join(format!(".{name}.{}", std::process::id()));
    let _ = fs::remove_dir_all(&scratch);
    fs::create_dir_all(&scratch).unwrap_or_else(|error| fail(&format!("cannot create {}: {error}", scratch.display())));
    let archive = scratch.join("archive.tar.xz");

    println!("cargo:warning=downloading zebkit {version} for {target} (once) from {url}");
    run(
        Command::new("curl").args(["--fail", "--location", "--silent", "--show-error", "--retry", "3", "--output"]).arg(&archive).arg(&url),
        &format!("cannot download {url}.\nIf this machine has no access to it, download the file elsewhere, unpack it and set ZEBKIT_DIR to the directory"),
    );
    let actual = sha256(&archive);
    if actual != checksum {
        let _ = fs::remove_dir_all(&scratch);
        fail(&format!(
            "{url} is not the file this crate was published with:\n  expected sha256 {checksum}\n  got             {actual}"
        ));
    }
    run(
        Command::new(tar_program()).arg("-xJf").arg(&archive).arg("-C").arg(&scratch),
        "cannot unpack the engine; this needs tar and xz",
    );
    let unpacked = scratch.join(&name);
    fs::write(unpacked.join(".zebkit-complete"), &checksum)
        .unwrap_or_else(|error| fail(&format!("the archive has no {name}/ directory: {error}")));
    let _ = fs::remove_dir_all(&directory);
    // Losing this race to another build is fine: what is there is the same.
    if fs::rename(&unpacked, &directory).is_err() && !marker.exists() {
        fail(&format!("cannot move the engine into {}", directory.display()));
    }
    let _ = fs::remove_dir_all(&scratch);
    directory
}

/// The tar to unpack with. On a Windows host, the system's own
/// (%SystemRoot%\System32\tar.exe, bsdtar) when it is there: a GNU tar
/// earlier in PATH (Git's, MSYS2's) takes the `C:` of a path for a remote
/// host's name.
fn tar_program() -> PathBuf {
    if cfg!(windows) {
        if let Some(root) = env::var_os("SystemRoot") {
            let system = Path::new(&root).join("System32").join("tar.exe");
            if system.is_file() {
                return system;
            }
        }
    }
    PathBuf::from("tar")
}

/// The file's SHA-256, in lowercase hex, with the host's own tool: shasum
/// on macOS, sha256sum elsewhere on Unix, certutil on Windows.
fn sha256(file: &Path) -> String {
    let mut sum = if cfg!(windows) {
        let mut certutil = Command::new("certutil");
        certutil.arg("-hashfile").arg(file).arg("SHA256");
        certutil
    } else if cfg!(target_os = "macos") {
        let mut shasum = Command::new("shasum");
        shasum.args(["-a", "256"]).arg(file);
        shasum
    } else {
        let mut sha256sum = Command::new("sha256sum");
        sha256sum.arg(file);
        sha256sum
    };
    let output = sum.output().unwrap_or_else(|error| fail(&format!("cannot compute the archive's SHA-256: {error}")));
    let text = String::from_utf8_lossy(&output.stdout);
    if cfg!(windows) {
        // "SHA256 hash of <file>:", the sum (spaced in pairs on older
        // Windows), "CertUtil: -hashfile command completed successfully."
        text.lines()
            .map(|line| line.split_whitespace().collect::<String>().to_ascii_lowercase())
            .find(|line| line.len() == 64 && line.bytes().all(|byte| byte.is_ascii_hexdigit()))
            .unwrap_or_default()
    } else {
        // Both print the sum first.
        text.split_whitespace().next().unwrap_or_default().to_string()
    }
}

fn cache_directory() -> PathBuf {
    if let Some(given) = env::var_os("ZEBKIT_CACHE_DIR") {
        return PathBuf::from(given);
    }
    if let Some(cache) = env::var_os("XDG_CACHE_HOME").filter(|value| !value.is_empty()) {
        return PathBuf::from(cache).join("zebkit");
    }
    if cfg!(windows) {
        if let Some(local) = env::var_os("LOCALAPPDATA").filter(|value| !value.is_empty()) {
            return PathBuf::from(local).join("zebkit");
        }
    }
    match env::var_os("HOME").filter(|value| !value.is_empty()) {
        Some(home) => PathBuf::from(home).join(".cache").join("zebkit"),
        None => fail("no place to keep the downloaded engine: set ZEBKIT_CACHE_DIR"),
    }
}

fn run(command: &mut Command, problem: &str) {
    match command.status() {
        Ok(status) if status.success() => {}
        Ok(_) => fail(problem),
        Err(error) => fail(&format!("{problem}\n({:?} could not be run: {error})", command.get_program())),
    }
}

fn fail(message: &str) -> ! {
    eprintln!("\nzebkit-rs: {message}\n");
    std::process::exit(1);
}
