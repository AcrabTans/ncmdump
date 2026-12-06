use std::env;
use std::path::PathBuf;
use std::process::Command;

fn run(command: &mut Command) {
    let status = command.status().unwrap_or_else(|error| {
        panic!("请在 Visual Studio 的 x64 Native Tools 命令提示符中编译。{error}")
    });
    assert!(status.success(), "{command:?} 执行失败");
}

fn main() {
    let output = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR"));
    for source in ["desktop", "audio"] {
        let path = format!("native/{source}.cpp");
        println!("cargo:rerun-if-changed={path}");
        let object = output.join(format!("{source}.obj"));
        run(Command::new("cl.exe")
            .args([
                "/nologo",
                "/c",
                "/O2",
                "/MT",
                "/EHsc",
                "/std:c++17",
                "/utf-8",
                "/DUNICODE",
                "/D_UNICODE",
                "/DNOMINMAX",
                "/W4",
            ])
            .arg(format!("/Fo{}", object.display()))
            .arg(path));
        println!("cargo:rustc-link-arg={}", object.display());
    }
    println!("cargo:rerun-if-changed=native/app.rc");
    println!("cargo:rerun-if-changed=native/app.manifest");
    println!("cargo:rerun-if-changed=native/resource.h");
    println!("cargo:rerun-if-changed=native/ncm.ico");
    let resource = output.join("application.res");
    run(Command::new("rc.exe")
        .current_dir("native")
        .arg("/nologo")
        .arg("/fo")
        .arg(&resource)
        .arg("app.rc"));
    println!("cargo:rustc-link-arg={}", resource.display());
    for library in [
        "user32",
        "gdi32",
        "shell32",
        "comctl32",
        "ole32",
        "uuid",
        "shlwapi",
        "uxtheme",
        "bcrypt",
        "crypt32",
        "mf",
        "mfplat",
        "mfreadwrite",
        "mfuuid",
        "wmcodecdspuuid",
    ] {
        println!("cargo:rustc-link-lib={library}");
    }
}
