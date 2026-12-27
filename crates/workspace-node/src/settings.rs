//! Where this device keeps its configuration.
#[cfg(any(target_os = "windows", test))]
use std::path::Path;
use std::path::PathBuf;

/// Machine-wide state directory used by the Windows system service installation.
#[cfg(any(target_os = "windows", test))]
pub fn machine_state_dir_from(program_data: Option<&Path>) -> PathBuf {
    program_data
        .filter(|p| !p.as_os_str().is_empty())
        .map(Path::to_path_buf)
        .unwrap_or_else(|| PathBuf::from(r"C:\ProgramData"))
        .join("CraniBox")
}

#[cfg(target_os = "windows")]
pub fn machine_state_dir() -> PathBuf {
    let base = std::env::var_os("ProgramData")
        .or_else(|| std::env::var_os("PROGRAMDATA"))
        .map(PathBuf::from);
    machine_state_dir_from(base.as_deref())
}

#[cfg(any(target_os = "windows", test))]
fn under_program_files(exe: &Path, roots: &[PathBuf]) -> bool {
    let path = exe.to_string_lossy().to_lowercase().replace('/', "\\");
    roots.iter().any(|root| {
        let root = root.to_string_lossy().to_lowercase().replace('/', "\\");
        let root = root.trim_end_matches('\\');
        !root.is_empty() && path.starts_with(&format!("{root}\\"))
    })
}

#[cfg(any(target_os = "windows", test))]
fn choose_windows_default_path(
    service_mode: bool,
    current_exe: Option<&Path>,
    program_files: &[PathBuf],
    program_data: Option<&Path>,
    machine_peers_exists: bool,
    app_data: Option<&Path>,
) -> PathBuf {
    let machine_dir = machine_state_dir_from(program_data);
    let installed_machine_wide =
        current_exe.is_some_and(|exe| under_program_files(exe, program_files));
    if service_mode || installed_machine_wide || machine_peers_exists {
        return machine_dir.join("settings.json");
    }
    app_data
        .map(Path::to_path_buf)
        .unwrap_or_else(|| PathBuf::from("."))
        .join("cranibox")
        .join("settings.json")
}

pub fn default_path() -> PathBuf {
    #[cfg(target_os = "windows")]
    {
        let program_data = std::env::var_os("ProgramData")
            .or_else(|| std::env::var_os("PROGRAMDATA"))
            .map(PathBuf::from);
        let machine_dir = machine_state_dir_from(program_data.as_deref());
        let program_files: Vec<PathBuf> = ["ProgramFiles", "ProgramFiles(x86)"]
            .into_iter()
            .filter_map(std::env::var_os)
            .map(PathBuf::from)
            .collect();
        let exe = std::env::current_exe().ok();
        let app_data = std::env::var_os("APPDATA").map(PathBuf::from);
        let service_mode = crate::windows_session::is_service_session();
        let machine_peers_exists = machine_dir.join("peers.json").exists();
        return choose_windows_default_path(
            service_mode,
            exe.as_deref(),
            &program_files,
            program_data.as_deref(),
            machine_peers_exists,
            app_data.as_deref(),
        );
    }
    #[cfg(target_os = "macos")]
    let base = std::env::var_os("HOME")
        .map(|home| PathBuf::from(home).join("Library/Application Support"));
    #[cfg(not(any(target_os = "windows", target_os = "macos")))]
    let base = std::env::var_os("XDG_CONFIG_HOME")
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|home| PathBuf::from(home).join(".config")));
    #[cfg(not(target_os = "windows"))]
    base.unwrap_or_else(|| PathBuf::from("."))
        .join("cranibox/settings.json")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn windows_default_path_prefers_program_data_for_machine_install_and_service() {
        let pf = [PathBuf::from(r"C:\Program Files")];
        let pd = Path::new(r"C:\ProgramData");
        let ad = Path::new(r"C:\Users\alice\AppData\Roaming");

        assert_eq!(
            choose_windows_default_path(
                true,
                Some(Path::new(r"C:\dev\cranibox.exe")),
                &pf,
                Some(pd),
                false,
                Some(ad),
            ),
            pd.join("CraniBox").join("settings.json")
        );
        assert_eq!(
            choose_windows_default_path(
                false,
                Some(Path::new(r"C:\Program Files\Cranibox\cranibox.exe")),
                &pf,
                Some(pd),
                false,
                Some(ad),
            ),
            pd.join("CraniBox").join("settings.json")
        );
        assert_eq!(
            choose_windows_default_path(
                false,
                Some(Path::new(r"C:\dev\cranibox.exe")),
                &pf,
                Some(pd),
                true,
                Some(ad),
            ),
            pd.join("CraniBox").join("settings.json")
        );
        assert_eq!(
            choose_windows_default_path(
                false,
                Some(Path::new(r"C:\Users\alice\target\cranibox.exe")),
                &pf,
                Some(pd),
                false,
                Some(ad),
            ),
            ad.join("cranibox").join("settings.json")
        );
    }
}
