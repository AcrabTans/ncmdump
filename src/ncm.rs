use crate::{AppResult, crypto, metadata};
use std::fs::File;
use std::io::{self, BufReader, Read, Seek, SeekFrom};
use std::path::Path;

#[derive(Clone, Copy, PartialEq)]
pub enum Codec {
    Mp3,
    Flac,
}

impl Codec {
    pub fn name(self) -> &'static str {
        match self {
            Self::Mp3 => "MP3",
            Self::Flac => "FLAC",
        }
    }
}

pub struct AudioInfo {
    pub codec: Codec,
    pub duration: Option<f64>,
    pub kbps: Option<u32>,
    pub rate: u32,
    pub channels: u8,
    pub depth: Option<u8>,
    pub begin: u64,
}

pub struct Ncm {
    input: BufReader<File>,
    mask: [u8; 256],
    audio_offset: u64,
    length: u64,
    position: u64,
    cover_offset: u64,
    cover_size: u32,
    pub tags: metadata::Tags,
}

fn le_u32(input: &mut impl Read) -> io::Result<u32> {
    let mut bytes = [0; 4];
    input.read_exact(&mut bytes)?;
    Ok(u32::from_le_bytes(bytes))
}

fn block(input: &mut impl Read, max: u32, xor: u8) -> AppResult<Vec<u8>> {
    let size = le_u32(input)?;
    if size > max {
        return Err("NCM 头部字段长度异常".into());
    }
    let mut bytes = vec![0; size as usize];
    input.read_exact(&mut bytes)?;
    for byte in &mut bytes {
        *byte ^= xor;
    }
    Ok(bytes)
}

impl Ncm {
    pub fn open(path: &Path) -> AppResult<Self> {
        let file = File::open(path)?;
        let size = file.metadata()?.len();
        let mut input = BufReader::new(file);
        let mut header = [0; 10];
        input.read_exact(&mut header)?;
        if &header[..8] != b"CTENFDAM" {
            return Err("文件头不是可识别的 NCM 格式".into());
        }
        let secret = block(&mut input, 4096, 0x64)?;
        let raw_key = crypto::decrypt(b"hzHRAmso5kInbaxW", &secret)?;
        let key = raw_key
            .strip_prefix(b"neteasecloudmusic")
            .filter(|key| !key.is_empty())
            .ok_or("NCM 音频密钥无效")?;
        let mask = crypto::audio_mask(key);

        let encrypted_tags = block(&mut input, 4 * 1024 * 1024, 0x63)?;
        let tags = encrypted_tags
            .strip_prefix(b"163 key(Don't modify):")
            .and_then(|encoded| crypto::from_base64(encoded).ok())
            .and_then(|cipher| crypto::decrypt(b"#14ljk_!\\]&0U<'(", &cipher).ok())
            .map(|decoded| metadata::parse(&decoded))
            .unwrap_or_default();

        let mut reserved = [0; 5];
        input.read_exact(&mut reserved)?;
        let cover_capacity = le_u32(&mut input)?;
        let cover_size = le_u32(&mut input)?;
        let cover_offset = input.stream_position()?;
        let audio_offset = cover_offset + u64::from(cover_capacity.max(cover_size));
        if audio_offset >= size {
            return Err("NCM 文件缺少音频数据或已截断".into());
        }
        input.seek(SeekFrom::Start(audio_offset))?;
        Ok(Self {
            input,
            mask,
            audio_offset,
            length: size - audio_offset,
            position: 0,
            cover_offset,
            cover_size,
            tags,
        })
    }

    pub fn seek_audio(&mut self, position: u64) -> io::Result<()> {
        self.input
            .seek(SeekFrom::Start(self.audio_offset + position))?;
        self.position = position;
        Ok(())
    }

    pub fn cover(&mut self) -> io::Result<Vec<u8>> {
        if self.cover_size == 0 || self.cover_size > 16 * 1024 * 1024 {
            return Ok(Vec::new());
        }
        self.input.seek(SeekFrom::Start(self.cover_offset))?;
        let mut bytes = vec![0; self.cover_size as usize];
        self.input.read_exact(&mut bytes)?;
        self.seek_audio(self.position)?;
        Ok(bytes)
    }

    pub fn probe(&mut self) -> AppResult<AudioInfo> {
        let mut header = [0; 10];
        self.seek_audio(0)?;
        self.read_exact(&mut header)?;
        let begin = id3_length(&header).unwrap_or(0);
        if begin + 4 > self.length {
            return Err("ID3 标签超出音频数据范围".into());
        }
        let mut magic = [0; 4];
        self.seek_audio(begin)?;
        self.read_exact(&mut magic)?;
        if &magic == b"fLaC" {
            self.probe_flac(begin)
        } else {
            self.probe_mp3(begin)
        }
    }

    fn probe_flac(&mut self, begin: u64) -> AppResult<AudioInfo> {
        let mut descriptor = [0; 4];
        self.read_exact(&mut descriptor)?;
        if descriptor[0] & 0x7f != 0 || descriptor[1..] != [0, 0, 34] {
            return Err("FLAC 流缺少有效的 STREAMINFO".into());
        }
        let mut stream_info = [0; 34];
        self.read_exact(&mut stream_info)?;
        let packed = u64::from_be_bytes(stream_info[10..18].try_into()?);
        let rate = (packed >> 44) as u32;
        let channels = ((packed >> 41) & 7) as u8 + 1;
        let depth = ((packed >> 36) & 31) as u8 + 1;
        let samples = packed & ((1 << 36) - 1);
        if rate == 0 {
            return Err("FLAC 采样率无效".into());
        }
        let mut first_frame = self.position;
        while descriptor[0] & 0x80 == 0 {
            self.seek_audio(first_frame)?;
            self.read_exact(&mut descriptor)?;
            let size = u32::from_be_bytes([0, descriptor[1], descriptor[2], descriptor[3]]);
            first_frame = self.position + u64::from(size);
            if first_frame >= self.length {
                return Err("FLAC 文件缺少音频帧".into());
            }
        }
        if first_frame >= self.length {
            return Err("FLAC 文件缺少音频帧".into());
        }
        let duration = if samples == 0 {
            self.tags.duration
        } else {
            Some(samples as f64 / f64::from(rate))
        };
        let kbps = duration
            .map(|seconds| ((self.length - first_frame) as f64 * 0.008 / seconds).round() as u32)
            .or(self.tags.bitrate);
        Ok(AudioInfo {
            codec: Codec::Flac,
            duration,
            kbps,
            rate,
            channels,
            depth: Some(depth),
            begin,
        })
    }

    fn probe_mp3(&mut self, begin: u64) -> AppResult<AudioInfo> {
        self.seek_audio(begin)?;
        let mut prefix = vec![0; (self.length - begin).min(64 * 1024) as usize];
        self.read_exact(&mut prefix)?;
        let Some((local_start, first)) =
            prefix.windows(4).enumerate().find_map(|(offset, bytes)| {
                let frame = Mp3Frame::parse(bytes)?;
                let next = offset + frame.bytes as usize;
                if begin + next as u64 == self.length
                    || prefix
                        .get(next..next + 4)
                        .and_then(Mp3Frame::parse)
                        .is_some_and(|following| following.rate == frame.rate)
                {
                    Some((offset as u64, frame))
                } else {
                    None
                }
            })
        else {
            return Err("未识别到 FLAC 或 MP3 音频帧".into());
        };
        let audio_start = begin + local_start;
        let (mut end, mut samples) = (audio_start, 0_u64);
        let mut header = [0; 4];
        while end + 4 <= self.length {
            self.seek_audio(end)?;
            self.read_exact(&mut header)?;
            let Some(frame) = Mp3Frame::parse(&header) else {
                break;
            };
            if frame.rate != first.rate {
                break;
            }
            let next = end + u64::from(frame.bytes);
            if next > self.length {
                break;
            }
            end = next;
            samples += u64::from(frame.samples);
        }
        if samples == 0 {
            return Err("MP3 音频帧不完整".into());
        }
        let seconds = samples as f64 / f64::from(first.rate);
        let kbps = ((end - audio_start) as f64 * 0.008 / seconds).round() as u32;
        Ok(AudioInfo {
            codec: Codec::Mp3,
            duration: Some(seconds),
            kbps: Some(kbps),
            rate: first.rate,
            channels: first.channels,
            depth: None,
            begin: if begin > 0 { 0 } else { audio_start },
        })
    }
}

impl Read for Ncm {
    fn read(&mut self, target: &mut [u8]) -> io::Result<usize> {
        let read = self.input.read(target)?;
        for (index, byte) in target[..read].iter_mut().enumerate() {
            *byte ^= self.mask[(self.position as usize + index) & 255];
        }
        self.position += read as u64;
        Ok(read)
    }
}

pub fn id3_length(header: &[u8; 10]) -> Option<u64> {
    if &header[..3] != b"ID3" || header[6..].iter().any(|byte| byte & 0x80 != 0) {
        return None;
    }
    let len = header[6..]
        .iter()
        .fold(0_u64, |total, byte| (total << 7) | u64::from(*byte));
    let footer = if header[3] == 4 && header[5] & 0x10 != 0 {
        10
    } else {
        0
    };
    Some(10 + len + footer)
}

struct Mp3Frame {
    bytes: u32,
    rate: u32,
    channels: u8,
    samples: u32,
}

impl Mp3Frame {
    fn parse(bytes: &[u8]) -> Option<Self> {
        let data = u32::from_be_bytes(bytes.try_into().ok()?);
        if data >> 21 != 0x7ff || (data >> 17) & 3 != 1 {
            return None;
        }
        let version = (data >> 19) & 3;
        let divisor = match version {
            3 => 1,
            2 => 2,
            0 => 4,
            _ => return None,
        };
        let rate = *[44100, 48000, 32000].get(((data >> 10) & 3) as usize)? / divisor;
        let bitrate_index = ((data >> 12) & 15) as usize;
        if !(1..=14).contains(&bitrate_index) {
            return None;
        }
        let (factor, samples, rates) = if version == 3 {
            (
                144000,
                1152,
                [
                    32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320,
                ],
            )
        } else {
            (
                72000,
                576,
                [8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160],
            )
        };
        let bytes = factor * rates[bitrate_index - 1] / rate + ((data >> 9) & 1);
        let channels = if (data >> 6) & 3 == 3 { 1 } else { 2 };
        Some(Self {
            bytes,
            rate,
            channels,
            samples,
        })
    }
}
