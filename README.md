# Swallowwave

[English](README.md) · [简体中文](README.zh-CN.md)

Swallowwave streams Windows system audio to Android over USB or Wi-Fi via ADB. The Windows app is portable and requires no Android app installation.

## Features

- Streams Windows system audio as stereo PCM over USB or Wi-Fi ADB, with no Android app to install.
- Adapts playback buffering and displays estimated end-to-end delay.
- Supports AudioTrack and Oboe playback, with AAudio or OpenSL ES depending on the device.
- Reconnects to the last-used device and can automatically switch to Wi-Fi when USB drops, then switch back when USB returns.
- Offers independent transmission volume, system tray minimization, launch at Windows sign-in, and debug logging.

## Quick start

1. Download and extract the Windows x64 ZIP from **Releases**.
2. Enable ADB on your Android device and connect it over USB or Wi-Fi.
3. Run `Swallowwave.exe`, select the device, and click **Connect**.

Supports Windows 10/11 x64 and Android 5.1 (API 22) or later.

Swallowwave was inspired by [AudioShare](https://github.com/ysbing/AudioShare). It has a lightweight native Win32 client and an Android playback service adapted to support Android 5.1 (API 22). The project retains portions of AudioShare code and is licensed under LGPL-3.0-or-later.
