# 音燕（Swallowwave）

[English](README.md) · [简体中文](README.zh-CN.md)

音燕通过 ADB 把 Windows 系统声音经 USB 或 Wi-Fi 传到安卓设备。Windows 端解压即用，安卓端无需安装 App。

## 主要功能

- 通过 USB 或 Wi-Fi ADB 传输 Windows 系统声音，使用立体声 PCM，安卓端无需安装 App。
- 自动调整播放缓冲，实时显示总延时估计。
- 支持 AudioTrack 和 Oboe，Oboe 根据设备使用 AAudio 或 OpenSL ES。
- 支持自动连接上次使用的设备，也可在 USB 掉线时自动切换到 Wi-Fi，USB 恢复后自动切回。
- 支持传输音量独立于电脑音量、最小化到托盘、登录 Windows 时启动和 Debug 日志。

## 快速开始

1. 从 **Releases** 下载并解压 Windows x64 ZIP。
2. 在安卓设备上开启 ADB，通过 USB 或 Wi-Fi 连接。
3. 运行 `Swallowwave.exe`，选择设备并点击 **连接**。

支持 Windows 10/11 x64 和 Android 5.1（API 22）及以上版本。

音燕的开发受到 [AudioShare](https://github.com/ysbing/AudioShare) 启发。Windows 客户端采用轻量的原生 Win32 实现，安卓播放服务经过优化以兼容 Android 5.1（API 22）。项目保留了 AudioShare 的部分代码，采用 LGPL-3.0-or-later 许可证。
