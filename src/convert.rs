use crate::{AppResult, ncm};
use std::ffi::OsString;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufWriter, Read, Seek, SeekFrom, Write};
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

unsafe extern "C" {
    fn encode_flac_as_mp3(input: *const u16, output: *const u16, kbps: u32, stage: *mut u32)
    -> i32;
}
unsafe extern "system" {
    fn MoveFileExW(source: *const u16, target: *const u16, flags: u32) -> i32;
}

struct Workspace(PathBuf);

fn unique_name() -> String {
    static COUNT: AtomicU64 = AtomicU64::new(0);
    let number = COUNT.fetch_add(1, Ordering::Relaxed);
    format!(".ncm-convert-{}-{number}", std::process::id())
}

impl Workspace {
    fn create(parent: &Path) -> io::Result<Self> {
        loop {
            let folder = parent.join(unique_name());
            match fs::create_dir(&folder) {
                Ok(()) => return Ok(Self(folder)),
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
                Err(error) => return Err(error),
            }
        }
    }
}

impl Drop for Workspace {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

struct PendingOutput(PathBuf);

impl PendingOutput {
    fn create(output: &Path) -> io::Result<(Self, File)> {
        loop {
            let path = output.join(format!("{}.tmp", unique_name()));
            match OpenOptions::new().write(true).create_new(true).open(&path) {
                Ok(file) => return Ok((Self(path), file)),
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
                Err(error) => return Err(error),
            }
        }
    }
}

impl Drop for PendingOutput {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

fn at<T>(result: io::Result<T>, step: &str, path: &Path) -> AppResult<T> {
    result.map_err(|error| format!("{step}失败。{error}\r\n{}", path.display()).into())
}

fn prepare_output(output: &Path) -> AppResult<PathBuf> {
    let output = at(std::path::absolute(output), "解析目标路径", output)?;
    at(fs::create_dir_all(&output), "创建目标文件夹", &output)?;
    Ok(output)
}

pub fn check_output(output: &Path) -> AppResult<()> {
    let output = prepare_output(output)?;
    let (temporary, mut file) = at(PendingOutput::create(&output), "写入目标文件夹", &output)?;
    let write = file.write_all(&[0]);
    drop(file);
    at(write, "写入目标文件夹", &output)?;
    at(
        fs::remove_file(&temporary.0),
        "删除目标文件夹内的临时文件",
        &output,
    )
}

pub fn path_argument(path: &Path) -> Vec<u16> {
    path.as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect()
}

fn move_path_argument(path: &Path) -> Vec<u16> {
    const BACKSLASH: u16 = b'\\' as u16;
    let path = path_argument(path);
    if path.len() < 248 || path.starts_with(&[BACKSLASH, BACKSLASH, b'?' as u16, BACKSLASH]) {
        return path;
    }
    let (prefix, rest) = if path.starts_with(&[BACKSLASH, BACKSLASH]) {
        (r"\\?\UNC\", &path[2..])
    } else {
        (r"\\?\", path.as_slice())
    };
    prefix.encode_utf16().chain(rest.iter().copied()).collect()
}

pub fn to_mp3(source: &Path, output: &Path, kbps: u32) -> AppResult<PathBuf> {
    if ![192, 256, 320].contains(&kbps) {
        return Err("输出码率应为 192、256 或 320 kbps".into());
    }
    let mut track = ncm::Ncm::open(source)
        .map_err(|error| format!("打开 NCM 源文件失败。{error}\r\n{}", source.display()))?;
    let info = track
        .probe()
        .map_err(|error| format!("识别 NCM 音频失败。{error}\r\n{}", source.display()))?;
    let output = prepare_output(output)?;
    let picture = at(track.cover(), "读取内嵌封面", source)?;
    let tags = std::mem::take(&mut track.tags);
    at(track.seek_audio(info.begin), "定位 NCM 音频", source)?;

    let ready = match info.codec {
        ncm::Codec::Mp3 => {
            let mut header = [0; 10];
            at(track.read_exact(&mut header), "读取 NCM 音频", source)?;
            at(track.seek_audio(info.begin), "定位 NCM 音频", source)?;
            let add_tags = ncm::id3_length(&header).is_none();
            write_output(
                &output,
                &mut track,
                add_tags.then_some(&tags),
                &picture,
                source,
            )?
        }
        ncm::Codec::Flac => {
            let temp = std::env::temp_dir();
            let work = at(Workspace::create(&temp), "创建转码临时目录", &temp)?;
            let flac = work.0.join("source.flac");
            let encoded = work.0.join("encoded.mp3");
            {
                let file = at(File::create(&flac), "创建临时 FLAC", &flac)?;
                let mut writer = BufWriter::new(file);
                copy_audio(&mut track, &mut writer, source, &flac)?;
                at(writer.flush(), "保存临时 FLAC", &flac)?;
            }
            let mut stage = 0;
            let status = unsafe {
                encode_flac_as_mp3(
                    path_argument(&flac).as_ptr(),
                    path_argument(&encoded).as_ptr(),
                    kbps,
                    &mut stage,
                )
            };
            if status < 0 {
                let action = match stage {
                    1 => "初始化 Windows 媒体组件",
                    2 => "打开 FLAC",
                    3 => "解码或重采样",
                    4 => "配置 MP3 编码器",
                    5 => "编码音频",
                    7 => "配置 MP3 输出",
                    8 => "配置 PCM 编码输入",
                    9 => "启动 MP3 编码器",
                    10 => "创建临时 MP3",
                    _ => "写入 MP3",
                };
                return Err(format!("{action}失败（0x{:08X}）", status as u32).into());
            }
            let mut input = at(File::open(&encoded), "读取临时 MP3", &encoded)?;
            let mut header = [0; 10];
            at(input.read_exact(&mut header), "读取临时 MP3", &encoded)?;
            at(
                input.seek(SeekFrom::Start(ncm::id3_length(&header).unwrap_or(0))),
                "定位临时 MP3 音频",
                &encoded,
            )?;
            write_output(&output, &mut input, Some(&tags), &picture, &encoded)?
        }
    };

    let stem = source.file_stem().ok_or("无法确定源文件名")?;
    let temporary = move_path_argument(&ready.0);
    for number in 1.. {
        let mut filename = OsString::from(stem);
        if number > 1 {
            filename.push(format!(" ({number})"));
        }
        filename.push(".mp3");
        let target = output.join(filename);
        if unsafe { MoveFileExW(temporary.as_ptr(), move_path_argument(&target).as_ptr(), 0) } != 0
        {
            return Ok(target);
        }
        let error = io::Error::last_os_error();
        if error.kind() != io::ErrorKind::AlreadyExists && !target.exists() {
            return at(Err(error), "保存目标 MP3", &target);
        }
    }
    unreachable!()
}

fn copy_audio(
    input: &mut impl Read,
    writer: &mut impl Write,
    input_path: &Path,
    output_path: &Path,
) -> AppResult<()> {
    let mut buffer = [0; 64 * 1024];
    loop {
        let bytes = at(input.read(&mut buffer), "读取音频数据", input_path)?;
        if bytes == 0 {
            return Ok(());
        }
        at(
            writer.write_all(&buffer[..bytes]),
            "写入音频数据",
            output_path,
        )?;
    }
}

fn write_output(
    output: &Path,
    input: &mut impl Read,
    tags: Option<&crate::metadata::Tags>,
    picture: &[u8],
    input_path: &Path,
) -> AppResult<PendingOutput> {
    let (ready, file) = at(PendingOutput::create(output), "写入目标文件夹", output)?;
    let mut writer = BufWriter::new(file);
    if let Some(tags) = tags {
        at(
            write_id3(&mut writer, tags, picture),
            "写入 MP3 标签",
            output,
        )?;
    }
    copy_audio(input, &mut writer, input_path, output)?;
    at(writer.flush(), "写入目标文件夹", output)?;
    Ok(ready)
}

fn frame(tag: &[u8; 4], payload: &[u8], body: &mut Vec<u8>) {
    body.extend(tag);
    body.extend((payload.len() as u32).to_be_bytes());
    body.extend([0, 0]);
    body.extend(payload);
}

fn write_id3(
    writer: &mut impl Write,
    tags: &crate::metadata::Tags,
    picture: &[u8],
) -> io::Result<()> {
    let mut body = Vec::new();
    for (key, data) in [
        (b"TIT2", &tags.title),
        (b"TPE1", &tags.artist),
        (b"TALB", &tags.album),
    ] {
        if data.is_empty() {
            continue;
        }
        let mut text = vec![1, 0xff, 0xfe];
        for code in data.encode_utf16() {
            text.extend(code.to_le_bytes());
        }
        frame(key, &text, &mut body);
    }

    let mime = if picture.starts_with(&[0xff, 0xd8, 0xff]) {
        Some("image/jpeg")
    } else if picture.starts_with(b"\x89PNG\r\n\x1a\n") {
        Some("image/png")
    } else {
        None
    };
    if let Some(mime) = mime {
        let mut cover = vec![0];
        cover.extend(mime.as_bytes());
        cover.extend([0, 3, 0]);
        cover.extend(picture);
        frame(b"APIC", &cover, &mut body);
    }
    if body.is_empty() {
        return Ok(());
    }
    let length = body.len() as u32;
    let length = [21, 14, 7, 0].map(|shift| ((length >> shift) & 0x7f) as u8);
    writer.write_all(b"ID3\x03\0\0")?;
    writer.write_all(&length)?;
    writer.write_all(&body)
}
