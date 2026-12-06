#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod convert;
mod crypto;
mod metadata;
mod ncm;

use std::ffi::{OsString, c_void};
use std::os::windows::ffi::OsStringExt;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

type AppResult<T> = Result<T, Box<dyn std::error::Error>>;

#[repr(C)]
struct Preview {
    title: [u16; 256],
    artist: [u16; 256],
    album: [u16; 256],
    codec: [u16; 16],
    kbps: u32,
    rate: u32,
    channels: u32,
    depth: u32,
    seconds: f64,
}

unsafe extern "C" {
    fn run_desktop(arguments: *const *const u16, count: usize) -> i32;
}

unsafe extern "system" {
    fn AttachConsole(process: u32) -> i32;
    fn GetStdHandle(kind: u32) -> *mut c_void;
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

fn fill_wide(text: &str, buffer: &mut [u16]) {
    if buffer.is_empty() {
        return;
    }
    let mut position = 0;
    for ch in text.chars().filter(|ch| *ch != '\0') {
        if position + ch.len_utf16() >= buffer.len() {
            break;
        }
        position += ch.encode_utf16(&mut buffer[position..]).len();
    }
    buffer[position] = 0;
}

unsafe fn path_from_wide(value: *const u16) -> PathBuf {
    let mut len = 0;
    unsafe {
        while *value.add(len) != 0 {
            len += 1;
        }
        OsString::from_wide(std::slice::from_raw_parts(value, len)).into()
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn inspect_track(
    path: *const u16,
    preview: *mut Preview,
    error: *mut u16,
    capacity: usize,
) -> i32 {
    let path = unsafe { path_from_wide(path) };
    let result = (|| -> AppResult<_> {
        let mut ncm = ncm::Ncm::open(&path)?;
        let audio = ncm.probe()?;
        Ok((ncm.tags, audio))
    })();
    match result {
        Ok((tags, audio)) => {
            let preview = unsafe { &mut *preview };
            let fallback = path.file_stem().unwrap_or_default().to_string_lossy();
            fill_wide(
                if tags.title.is_empty() {
                    &fallback
                } else {
                    &tags.title
                },
                &mut preview.title,
            );
            fill_wide(&tags.artist, &mut preview.artist);
            fill_wide(&tags.album, &mut preview.album);
            fill_wide(audio.codec.name(), &mut preview.codec);
            preview.kbps = audio.kbps.unwrap_or(0);
            preview.rate = audio.rate;
            preview.channels = audio.channels.into();
            preview.depth = audio.depth.unwrap_or(0).into();
            preview.seconds = audio.duration.unwrap_or(-1.0);
            1
        }
        Err(reason) => {
            fill_wide(&reason.to_string(), unsafe {
                std::slice::from_raw_parts_mut(error, capacity)
            });
            0
        }
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn check_target_directory(
    path: *const u16,
    error: *mut u16,
    capacity: usize,
) -> i32 {
    let path = unsafe { path_from_wide(path) };
    match convert::check_output(&path) {
        Ok(()) => 1,
        Err(reason) => {
            fill_wide(&reason.to_string(), unsafe {
                std::slice::from_raw_parts_mut(error, capacity)
            });
            0
        }
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn convert_track(
    path: *const u16,
    output: *const u16,
    kbps: u32,
    message: *mut u16,
    capacity: usize,
) -> i32 {
    let path = unsafe { path_from_wide(path) };
    let output = unsafe { path_from_wide(output) };
    let message = unsafe { std::slice::from_raw_parts_mut(message, capacity) };
    match convert::to_mp3(&path, &output, kbps) {
        Ok(saved) => {
            fill_wide(&saved.to_string_lossy(), message);
            1
        }
        Err(error) => {
            fill_wide(&error.to_string(), message);
            0
        }
    }
}

fn cli(arguments: &[OsString]) -> AppResult<()> {
    match arguments {
        [mode, files @ ..] if mode == "--probe" && !files.is_empty() => {
            let mut failures = 0;
            for source in files {
                let result = ncm::Ncm::open(Path::new(source)).and_then(|mut ncm| {
                    let info = ncm.probe()?;
                    println!(
                        "{}\t{}\t{}\t{}\t{} kbps\t{} Hz\t{} channels\t{} bit\t{:.3} s",
                        source.to_string_lossy(),
                        ncm.tags.title,
                        ncm.tags.artist,
                        info.codec.name(),
                        info.kbps.unwrap_or_default(),
                        info.rate,
                        info.channels,
                        info.depth.unwrap_or_default(),
                        info.duration.unwrap_or(-1.0)
                    );
                    Ok(())
                });
                if let Err(error) = result {
                    failures += 1;
                    eprintln!("{}：{error}", source.to_string_lossy());
                }
            }
            if failures > 0 {
                return Err(format!("{failures} 个文件识别失败").into());
            }
        }
        [mode, target, rate, files @ ..] if mode == "--convert" && !files.is_empty() => {
            let rate = rate.to_str().ok_or("码率应为数字")?.parse::<u32>()?;
            let output = Path::new(target);
            convert::check_output(output)?;
            let mut failures = 0;
            for source in files {
                match convert::to_mp3(Path::new(source), output, rate) {
                    Ok(result) => println!("{}", result.display()),
                    Err(error) => {
                        failures += 1;
                        eprintln!("{}：{error}", source.to_string_lossy());
                    }
                }
            }
            if failures > 0 {
                return Err(format!("{failures} 个文件转换失败").into());
            }
        }
        _ => {
            return Err(
                "用法：--probe <文件> […]，或 --convert <输出目录> <192|256|320> <文件> […]".into(),
            );
        }
    }
    Ok(())
}

fn main() -> ExitCode {
    let arguments = std::env::args_os().skip(1).collect::<Vec<_>>();
    if arguments
        .first()
        .is_some_and(|argument| argument.to_string_lossy().starts_with("--"))
    {
        let stdout = unsafe { GetStdHandle((-11_i32) as u32) };
        if stdout.is_null() {
            unsafe {
                AttachConsole(u32::MAX);
            }
        }
        if let Err(error) = cli(&arguments) {
            eprintln!("{error}");
            return ExitCode::FAILURE;
        }
        return ExitCode::SUCCESS;
    }
    let buffers = arguments
        .iter()
        .map(|arg| convert::path_argument(Path::new(arg)))
        .collect::<Vec<_>>();
    let paths = buffers
        .iter()
        .map(|buffer| buffer.as_ptr())
        .collect::<Vec<_>>();
    ExitCode::from(unsafe { run_desktop(paths.as_ptr(), paths.len()) } as u8)
}
