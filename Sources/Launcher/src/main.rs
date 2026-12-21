#![windows_subsystem = "windows"]

use std::env;
use std::ffi::OsStr;
use std::iter::once;
use std::os::windows::ffi::OsStrExt;
use std::os::windows::process::CommandExt;
use std::path::Path;
use std::process::Command;
use std::ptr::null_mut;

#[link(name = "user32")]
extern "system" {
    fn MessageBoxW(hwnd: *mut core::ffi::c_void, text: *const u16, caption: *const u16, flags: u32) -> i32;
}

fn show_error(message: &str) {
    let text: Vec<u16> = OsStr::new(message).encode_wide().chain(once(0)).collect();
    let caption: Vec<u16> = OsStr::new("Far Cry VR").encode_wide().chain(once(0)).collect();
    // MB_OK | MB_ICONERROR | MB_SETFOREGROUND
    unsafe {
        MessageBoxW(null_mut(), text.as_ptr(), caption.as_ptr(), 0x0000_0010 | 0x0001_0000);
    }
}

fn main() {
    let exe_path = match env::current_exe() {
        Ok(path) => path,
        Err(err) => {
            show_error(&format!("Failed to determine launcher path: {err}"));
            std::process::exit(1);
        }
    };
    let install_dir = exe_path.parent().unwrap_or(Path::new("."));
    let bin32_dir = install_dir.join("Bin32");
    let farcry_exe_path = bin32_dir.join("FarCry.exe");

    if !farcry_exe_path.exists() {
        show_error(&format!(
            "Could not find FarCry.exe at:\n{}\n\nMake sure Far Cry VR Mod is installed into your Far Cry directory.",
            farcry_exe_path.display()
        ));
        std::process::exit(1);
    }

    let mod_dll_path = install_dir.join("Mods").join("CryVR").join("Bin32").join("CryGame.dll");
    if !mod_dll_path.exists() {
        show_error(&format!(
            "Could not find the Far Cry VR game module at:\n{}\n\nPlease reinstall Far Cry VR Mod or check if your antivirus quarantined CryGame.dll.",
            mod_dll_path.display()
        ));
        std::process::exit(1);
    }

    let pass_on_args: Vec<String> = env::args().skip(1).collect();

    let args = vec![
        "-MOD:CryVR",
    ];

    let mut process = match Command::new(&farcry_exe_path)
        .args(pass_on_args)
        .args(&args)
        // tells the Far Cry VR d3d9.dll proxy to turn the game's D3D9 device into a D3D9Ex one
        .env("FCVR_D3D9EX", "1")
        .current_dir(&bin32_dir)
        .creation_flags(0x200)
        .spawn()
    {
        Ok(child) => child,
        Err(err) => {
            show_error(&format!(
                "Failed to launch {}:\n{}",
                farcry_exe_path.display(),
                err
            ));
            std::process::exit(1);
        }
    };

    if let Ok(value) = env::var("FCVR_WAIT") {
        if value == "1" {
            let _ = process.wait();
        }
    }
}
