fn main() {
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        println!("cargo:rustc-link-arg=-Wl,-rpath,/usr/lib/swift");
    }
    #[cfg(feature = "desktop")]
    {
        // The managed node runs without a GUI event loop. Set DPI awareness at
        // process creation so monitor bounds, GDI capture and input agree.
        let windows = tauri_build::WindowsAttributes::new()
            .app_manifest(include_str!("windows/cranibox.manifest"));
        tauri_build::try_build(tauri_build::Attributes::new().windows_attributes(windows))
            .expect("build desktop resources");
    }
}
