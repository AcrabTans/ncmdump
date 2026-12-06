# NCM 转 MP3

适用于 Windows 10 和 11（x64）的 NCM 批量转换工具。支持拖拽导入和文件夹扫描，在本地识别曲目信息并输出 MP3。

## 下载与使用

打开 [GitHub Releases](https://github.com/AcrabTans/ncmdump/releases/latest)，下载 Windows x64 ZIP，解压后双击 `NcmToMp3-0.1.2.exe`。Release 也提供同版本的单文件 EXE。

1. 点击「选择文件夹」或「添加文件」，也可以将 NCM 文件或文件夹拖入转换列表。扫描子文件夹时勾选「包含子文件夹」。
2. 检查列表中的曲目、艺人、内封格式、时长、平均源码率、采样率、FLAC 位深和声道。选中条目可查看专辑、文件路径和转换结果。
3. 选择目标文件夹和输出码率，点击「开始转换」。默认输出到源目录下的 `MP3` 文件夹。默认目录不可用时，程序会尝试在 EXE 所在目录下创建 `MP3` 文件夹。

| NCM 内封格式 | MP3 输出方式 |
| --- | --- |
| MP3 | 直接提取音频，保留原码率和已有的 ID3 标签 |
| FLAC | 用 Windows 媒体组件重新编码，可选 192、256 或 320 kbps，默认 320 kbps |

转换 FLAC 时，可读取的曲名、艺人、专辑和内嵌 JPEG 或 PNG 封面会写入输出文件。高采样率的音频会按编码器支持的采样率重采样，例如 96 kHz 转为 48 kHz。所选码率仅支持双声道时，单声道 FLAC 会转为双声道。

目标中已有同名文件时，新文件会追加 `(2)`、`(3)` 等编号。转换失败时，选中对应条目可查看受阻操作和路径。更改目录后可以重试失败条目。

## 从源码构建

安装 Rust 的 `x86_64-pc-windows-msvc` 工具链、Visual Studio 的「使用 C++ 的桌面开发」组件和 Windows SDK。然后在项目目录运行：

```bat
build.cmd
```

构建产物为 `dist/NcmToMp3-<版本号>.exe`。项目没有第三方 Cargo 依赖，可以离线构建。转换依赖 Windows 媒体组件，无需单独安装 FFmpeg。

| 路径 | 内容 |
| --- | --- |
| `src/` | Rust 入口、NCM 解包、音频信息识别、标签写入和输出管理 |
| `native/` | Win32 界面、Windows 媒体组件桥接和应用资源 |
| `build.rs`、`build.cmd` | 原生组件链接和 Windows 发布版构建 |

## 参考项目

- [taurusxin/ncmdump](https://github.com/taurusxin/ncmdump)
- [WhatDamon/NCMDumpGUI](https://github.com/WhatDamon/NCMDumpGUI)
- [lissettecarlr/ncmdump](https://github.com/lissettecarlr/ncmdump)
- [shuixxing233/ncmdump](https://github.com/shuixxing233/ncmdump)
- [nonPointer/ncmdump-go](https://github.com/nonPointer/ncmdump-go)

应用图标沿用网易云音乐的 NCM 文件图标。
