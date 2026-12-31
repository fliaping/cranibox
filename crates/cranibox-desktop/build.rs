use std::{
    env, fs,
    path::{Path, PathBuf},
    process::Command,
};

fn main() {
    println!("cargo:rustc-check-cfg=cfg(has_tailremote_native)");
    println!("cargo:rustc-check-cfg=cfg(has_tailremote_portal)");
    println!("cargo:rerun-if-env-changed=TAILRTC_MBEDTLS_PREFIX");
    println!("cargo:rerun-if-env-changed=CRANIBOX_DISABLE_TAILREMOTE_NATIVE");

    println!("cargo:rerun-if-env-changed=CRANIBOX_REQUIRE_NATIVE_DESKTOP");
    println!("cargo:rustc-check-cfg=cfg(require_native_desktop)");
    if env::var_os("CRANIBOX_REQUIRE_NATIVE_DESKTOP").is_some() {
        println!("cargo:rustc-cfg=require_native_desktop");
    }
    if env::var_os("CARGO_FEATURE_TAILREMOTE_NATIVE").is_none()
        || env::var_os("CRANIBOX_DISABLE_TAILREMOTE_NATIVE").is_some()
    {
        return;
    }

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let vendor_dir = manifest_dir.join("vendor/tailremote");
    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
    let profile = env::var("PROFILE").unwrap_or_else(|_| "debug".into());

    println!(
        "cargo:rerun-if-changed={}",
        vendor_dir.join("tailrtc").display()
    );
    println!(
        "cargo:rerun-if-changed={}",
        vendor_dir.join("tailvision").display()
    );
    println!(
        "cargo:rerun-if-changed={}",
        vendor_dir.join("shared").display()
    );

    match target_os.as_str() {
        "macos" => build_macos(&vendor_dir, &out_dir, &profile),
        "linux" => build_linux(&vendor_dir, &out_dir, &profile),
        "windows" => build_windows(&vendor_dir, &out_dir, &profile),
        _ => {}
    }
}

fn find_mbedtls3_prefix(vendor_dir: &Path) -> Option<PathBuf> {
    let mut candidates = Vec::new();
    if let Ok(p) = env::var("TAILRTC_MBEDTLS_PREFIX")
        && !p.is_empty()
    {
        candidates.push(PathBuf::from(p));
    }
    candidates.push(vendor_dir.join("tailrtc/.deps/mbedtls-min"));
    candidates.push(PathBuf::from("/opt/homebrew/opt/mbedtls@3"));
    candidates.push(PathBuf::from("/usr/local/opt/mbedtls@3"));
    candidates.push(PathBuf::from("/opt/homebrew/opt/mbedtls"));
    candidates.push(PathBuf::from("/usr/local/opt/mbedtls"));

    for prefix in candidates {
        let header = prefix.join("include/mbedtls/build_info.h");
        let msvc = env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc");
        let has = |name: &str| {
            let file = if msvc {
                format!("{name}.lib")
            } else {
                format!("lib{name}.a")
            };
            prefix.join("lib").join(file).is_file()
        };
        if (has("mbedtls") || (msvc && has("mbedtls_srv")))
            && has("mbedcrypto")
            && has("mbedx509")
            && fs::read_to_string(&header).ok().is_some_and(|s| {
                s.lines().any(|line| {
                    let mut words = line.split_whitespace();
                    words.next() == Some("#define")
                        && words.next() == Some("MBEDTLS_VERSION_MAJOR")
                        && words.next() == Some("3")
                })
            })
        {
            return Some(prefix);
        }
    }
    None
}

fn find_file_recursive(root: &Path, filename: &str) -> Option<PathBuf> {
    let entries = fs::read_dir(root).ok()?;
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_file() && path.file_name().and_then(|n| n.to_str()) == Some(filename) {
            return Some(path);
        }
        if path.is_dir()
            && let Some(found) = find_file_recursive(&path, filename)
        {
            return Some(found);
        }
    }
    None
}

fn build_macos(vendor_dir: &Path, out_dir: &Path, profile: &str) {
    let macos_dir = vendor_dir.join("macos");
    println!("cargo:rerun-if-changed={}", macos_dir.display());

    let Some(mbedtls) = find_mbedtls3_prefix(vendor_dir) else {
        println!(
            "cargo:warning=mbedtls@3 not found; building cranibox-desktop without native TailRemote on macOS (install with `brew install mbedtls@3`)"
        );
        return;
    };

    let swift_cfg = if profile == "release" {
        "release"
    } else {
        "debug"
    };
    let scratch_dir = out_dir.join("tailremote-swift-build");
    let status = Command::new("swift")
        .args([
            "build",
            "--package-path",
            macos_dir.to_str().unwrap(),
            "--scratch-path",
            scratch_dir.to_str().unwrap(),
            "-c",
            swift_cfg,
            "--product",
            "TailRemoteHost",
        ])
        .env("TAILRTC_MBEDTLS_PREFIX", &mbedtls)
        .status()
        .expect("failed to invoke `swift build` for TailRemoteHost");
    assert!(status.success(), "swift build TailRemoteHost failed");

    let lib_path = find_file_recursive(&scratch_dir, "libTailRemoteHost.a")
        .expect("libTailRemoteHost.a not found after swift build");
    let lib_dir = lib_path.parent().unwrap();

    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=static=TailRemoteHost");

    let mbed_lib = mbedtls.join("lib");
    println!("cargo:rustc-link-search=native={}", mbed_lib.display());
    println!("cargo:rustc-link-lib=static=mbedtls");
    println!("cargo:rustc-link-lib=static=mbedx509");
    println!("cargo:rustc-link-lib=static=mbedcrypto");
    for extra in ["everest", "p256m"] {
        if mbed_lib.join(format!("lib{extra}.a")).is_file() {
            println!("cargo:rustc-link-lib=static={extra}");
        }
    }

    // Link Swift standard runtime from macOS SDK / Xcode CommandLineTools.
    if let Ok(output) = Command::new("xcrun").arg("--show-sdk-path").output()
        && output.status.success()
    {
        let sdk = String::from_utf8_lossy(&output.stdout).trim().to_owned();
        println!("cargo:rustc-link-search=native={sdk}/usr/lib/swift");
    }
    if let Ok(output) = Command::new("xcode-select").arg("-p").output()
        && output.status.success()
    {
        let dev = String::from_utf8_lossy(&output.stdout).trim().to_owned();
        let swift_lib = PathBuf::from(&dev).join("usr/lib/swift/macosx");
        if swift_lib.is_dir() {
            println!("cargo:rustc-link-search=native={}", swift_lib.display());
        }
    }
    println!("cargo:rustc-link-arg=-Wl,-rpath,/usr/lib/swift");

    for fw in [
        "AppKit",
        "ApplicationServices",
        "AudioToolbox",
        "CoreFoundation",
        "CoreGraphics",
        "CoreMedia",
        "CoreVideo",
        "Foundation",
        "IOKit",
        "ImageIO",
        "Network",
        "QuartzCore",
        "ScreenCaptureKit",
        "Security",
        "ServiceManagement",
        "UniformTypeIdentifiers",
        "VideoToolbox",
    ] {
        println!("cargo:rustc-link-lib=framework={fw}");
    }

    println!("cargo:rustc-cfg=has_tailremote_native");
}

fn build_linux(vendor_dir: &Path, out_dir: &Path, profile: &str) {
    let linux_dir = vendor_dir.join("linux");
    println!("cargo:rerun-if-changed={}", linux_dir.display());

    let has_wayland = Command::new("pkg-config")
        .args([
            "--exists",
            "wayland-client",
            "wayland-protocols",
            "libdrm",
            "openssl >= 3",
        ])
        .status()
        .is_ok_and(|s| s.success());
    let has_scanner = Command::new("wayland-scanner")
        .arg("--version")
        .status()
        .is_ok_and(|s| s.success());
    let has_cmake = Command::new("cmake")
        .arg("--version")
        .status()
        .is_ok_and(|s| s.success());

    // PAM is loaded dynamically. Its pkg-config metadata may require unrelated
    // private build dependencies, while only the headers are needed here.
    let has_pam = Command::new("cc")
        .args([
            "-E",
            "-include",
            "security/pam_appl.h",
            "-x",
            "c",
            "/dev/null",
        ])
        .output()
        .is_ok_and(|result| result.status.success());
    if !has_wayland || !has_scanner || !has_cmake || !has_pam {
        println!(
            "cargo:warning=Wayland, DRM, PAM, OpenSSL 3 or CMake development files missing on Linux; building without native Wayland TailRemote (Selkies remains enabled)"
        );
        return;
    }

    let build_dir = out_dir.join("tailremote-linux-build");
    let cmake_type = if profile == "release" {
        "Release"
    } else {
        "Debug"
    };
    let cfg = Command::new("cmake")
        .args([
            "-S",
            linux_dir.to_str().unwrap(),
            "-B",
            build_dir.to_str().unwrap(),
            &format!("-DCMAKE_BUILD_TYPE={cmake_type}"),
        ])
        .status()
        .expect("failed to configure Linux TailRemote via cmake");
    assert!(cfg.success(), "cmake configure for Linux TailRemote failed");

    let built = Command::new("cmake")
        .args([
            "--build",
            build_dir.to_str().unwrap(),
            "--target",
            "tailremote_host",
            "--parallel",
        ])
        .status()
        .expect("failed to build Linux TailRemote via cmake");
    assert!(built.success(), "cmake build for Linux TailRemote failed");

    for lib in ["tailremote_host", "tailhttp", "tailrtc", "tailvision"] {
        if let Some(found) = find_file_recursive(&build_dir, &format!("lib{lib}.a")) {
            println!(
                "cargo:rustc-link-search=native={}",
                found.parent().unwrap().display()
            );
            println!("cargo:rustc-link-lib=static={lib}");
        }
    }
    for sys in ["wayland-client", "ssl", "crypto", "pthread", "dl", "m"] {
        println!("cargo:rustc-link-lib={sys}");
    }
    let available = |package: &str| {
        Command::new("pkg-config")
            .args(["--exists", package])
            .status()
            .is_ok_and(|s| s.success())
    };
    let pipewire = available("libpipewire-0.3");
    let systemd = available("libsystemd");
    if pipewire {
        println!("cargo:rustc-link-lib=pipewire-0.3");
    }
    if systemd {
        println!("cargo:rustc-link-lib=systemd");
    }
    if available("libei-1.0 >= 1.1") {
        println!("cargo:rustc-link-lib=ei");
    }
    if pipewire && systemd {
        println!("cargo:rustc-cfg=has_tailremote_portal");
    }

    println!("cargo:rustc-cfg=has_tailremote_native");
}

fn build_windows(vendor_dir: &Path, out_dir: &Path, profile: &str) {
    let win_dir = vendor_dir.join("windows");
    println!("cargo:rerun-if-changed={}", win_dir.display());

    let Some(mbedtls) = find_mbedtls3_prefix(vendor_dir) else {
        println!(
            "cargo:warning=mbedtls@3 not found on Windows; set TAILRTC_MBEDTLS_PREFIX to enable embedded TailRemote"
        );
        return;
    };

    let build_dir = out_dir.join("tailremote-win-build");
    let cmake_cfg = if profile == "release" {
        "Release"
    } else {
        "Debug"
    };
    let cfg = Command::new("cmake")
        .args([
            "-S",
            win_dir.to_str().unwrap(),
            "-B",
            build_dir.to_str().unwrap(),
        ])
        .env("TAILRTC_MBEDTLS_PREFIX", &mbedtls)
        .status()
        .expect("failed to configure Windows TailRemote via cmake");
    assert!(
        cfg.success(),
        "cmake configure for Windows TailRemote failed"
    );

    let built = Command::new("cmake")
        .args([
            "--build",
            build_dir.to_str().unwrap(),
            "--config",
            cmake_cfg,
            "--target",
            "tailremote_host",
            "--parallel",
        ])
        .status()
        .expect("failed to build Windows TailRemote via cmake");
    assert!(built.success(), "cmake build for Windows TailRemote failed");

    for lib in ["tailremote_host", "rtc", "media", "tailrtc", "tailvision"] {
        if let Some(found) = find_file_recursive(&build_dir, &format!("{lib}.lib")) {
            println!(
                "cargo:rustc-link-search=native={}",
                found.parent().unwrap().display()
            );
            println!("cargo:rustc-link-lib=static={lib}");
        }
    }
    println!(
        "cargo:rustc-link-search=native={}",
        mbedtls.join("lib").display()
    );
    let ssl = if mbedtls.join("lib/mbedtls_srv.lib").is_file() {
        "mbedtls_srv"
    } else {
        "mbedtls"
    };
    for lib in [ssl, "mbedx509", "mbedcrypto"] {
        println!("cargo:rustc-link-lib=static={lib}");
    }
    for extra in ["everest", "p256m"] {
        if mbedtls.join(format!("lib/{extra}.lib")).is_file() {
            println!("cargo:rustc-link-lib=static={extra}");
        }
    }
    for sys in [
        "advapi32",
        "avrt",
        "cfgmgr32",
        "uiautomationcore",
        "bcrypt",
        "crypt32",
        "d3d11",
        "d3dcompiler",
        "dwmapi",
        "dxgi",
        "gdi32",
        "iphlpapi",
        "mf",
        "mfplat",
        "mfuuid",
        "newdev",
        "ole32",
        "oleaut32",
        "powrprof",
        "setupapi",
        "shcore",
        "shell32",
        "shlwapi",
        "user32",
        "userenv",
        "uuid",
        "version",
        "windowscodecs",
        "windowsapp",
        "winhttp",
        "winmm",
        "wintrust",
        "ws2_32",
        "wtsapi32",
    ] {
        println!("cargo:rustc-link-lib={sys}");
    }

    println!("cargo:rustc-cfg=has_tailremote_native");
}
