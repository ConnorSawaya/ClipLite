# ClipLite

**Install:** paste this into Command Prompt or PowerShell and press Enter.

```powershell
powershell -NoProfile -Command "irm https://raw.githubusercontent.com/ConnorSawaya/ClipLite/master/install.ps1 | iex"
```

That is all: it downloads ClipLite, installs it and starts it. No administrator rights are needed, and there is nothing to set up. ClipLite then keeps itself up to date.

ClipLite is a lightweight Windows desktop recorder for instant replays. It keeps a rolling buffer of your screen and audio in the background, saves the last N seconds on demand, and gives you a simple local library for finding and playing clips.

> Native stack: C++20 / CMake / Ninja / MSVC, Win32 + Direct2D, Media Foundation H.264/AAC. The window is drawn by ClipLite itself; there is no browser in it.

## Install

The command at the top of this page downloads the [latest release](https://github.com/ConnorSawaya/ClipLite/releases/latest), adds ClipLite to the Start Menu and starts it. ClipLite records while a game runs; press `F8` to save a clip. To record at any time, turn on **Settings → Capture → Record all the time**.

### Updates

ClipLite keeps itself up to date. It looks at this repository's latest release a minute after it starts and then every hour, checks the download against the release's SHA-256 checksum, and swaps itself for the new version as soon as you are not in a game and have not touched the mouse or keyboard for 15 seconds (five minutes while its window is open, which it then opens again). A download that is still waiting is installed the next time ClipLite starts. Your settings and clips stay. If the new version does not start, the old one is put back.

To look at once, choose **Check for updates** from the tray icon's menu. To switch it off, use **Settings → General → Update automatically**. Version 0.1.0 cannot update itself yet: run the install command once more to get a version that can.

To remove it, turn off starting with Windows in **Settings → General**, quit ClipLite from its tray icon, then delete `%LOCALAPPDATA%\Programs\ClipLite` and the Start Menu shortcut.

## Features

- **Instant replay buffer** — continuous desktop capture (DXGI Desktop Duplication) encoded on the graphics card into a ring of small files on disk. Saving a clip copies the encoded video, so it takes a fraction of a second and loses nothing.
- **One-key save** — `Clip Now` hotkey (default `F8`) saves the last 60s (configurable).
- **Game-aware naming** — executable + window title detection for readable clip names and thumbnails.
- **Audio capture** — record desktop and microphone audio with the devices you choose.
- **Library** — search, filter, sort, and play saved clips; rename, copy, reveal, or delete files.
- **Desktop interface** — a compact command bar with Capture, Library, and Settings workspaces.
- **Keeps itself running** — recording resumes by itself after a locked screen, sleep, a graphics driver reset, a lost sound device, or a full disk.
- **Light in the background** — about 15 MB of RAM while it records, also with the library open once that has settled. Opening the window, scrolling and playing a clip need more for a moment (about 45 MB while a clip plays), which is given back afterwards.
- **System integration** — tray icon, global hotkey, startup toggle, notifications, single-instance guard.

## Requirements

- Windows 10/11 x64
- GPU with Media Foundation H.264 (hardware preferred, software fallback)
- Unlocked interactive desktop for capture; default audio endpoint for loopback; mic if mic capture is enabled
- Only to build it yourself: MSVC 2022 Build Tools + Windows SDK + CMake 3.21+ + Ninja

## Build from source

### Install from a local build

```powershell
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cmake --build build --config Release'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cmake --install build --config Release --prefix "%LOCALAPPDATA%\Programs\ClipLite"'
"%LOCALAPPDATA%\Programs\ClipLite\ClipLite.exe"
```

### CLI flags

```powershell
ClipLite.exe --version
ClipLite.exe --selftest
ClipLite.exe --library-selftest
ClipLite.exe --open
```

## Build and test

Configure once, then build and test:

```powershell
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cmake --build build && ctest --test-dir build --output-on-failure'
```

Direct unit suite (no capture hardware needed):

```powershell
.\build\cliplite_tests.exe
```

Optional AddressSanitizer build:

```powershell
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Release -DCLIPLITE_ASAN=ON
```

## Using the app

1. Launch `ClipLite.exe` — it sits in the tray and starts buffering.
2. Press the hotkey (`F8` by default) or click **Clip Now** to save.
3. Open **Library** to search or sort clips, then select one to play it. Use the **⋯** button on a clip (or right-click it) for rename, copy, open-folder, and delete actions.

### Settings

Open **Settings → Capture** to choose a display or window and configure desktop or game capture. **Settings → Audio** controls desktop audio, microphone capture, and the microphone device. Recording quality and replay length are under **Settings → Recording**; startup, notifications, and the hotkey are under **Settings → General**. Capture source and microphone choices apply immediately; use **Save settings** for the remaining options. Preferences are stored at:

- `%LOCALAPPDATA%\ClipLite\settings.ini`

### Editing the interface

The window is in `src/ui/`. Every frame is drawn anew from the current state, and each control adds itself to the list that mouse, keyboard and screen readers use:

- `window.cpp` — life of the window, messages, when to draw
- `window_library.cpp`, `window_settings.cpp` — the pages, player and dialogs
- `window_parts.cpp`, `window_input.cpp` — buttons, fields, menus; mouse and keys
- `canvas.cpp`, `clip_player.cpp`, `accessibility.cpp` — Direct2D, video, UI Automation

See `DESIGN.md` for the visual system. The earlier browser window (`assets/web/`, `src/ui/webview_window.cpp`, `third_party/webview2/`) is no longer built.

### Command line

`--open` shows the library, `--clip` saves a clip, and `--exit` closes the running copy. `--test-instance` starts a second, independent copy for testing; it uses the folders given by the `LOCALAPPDATA` and `USERPROFILE` environment variables.

## Storage

- Clips: `%USERPROFILE%\Videos\ClipLite` (configurable via settings)
- Buffer (rolling segments): `%LOCALAPPDATA%\ClipLite\Buffer`
- Thumbnails / peaks cache: `%LOCALAPPDATA%\ClipLite\thumbs`
- Per-clip audio metadata: `<clip>.apps.json` and `<clip>.stems/` (when per-app stems are available)

## Privacy

All capture and rendering happens locally on your machine. ClipLite does not upload clips to a cloud service. The only thing it uses the internet for is asking GitHub for a new version, which can be switched off. Clips are regular MP4 files on disk; delete them from the library or Explorer like any other file.

## Troubleshooting

- **No clips yet** — run with an unlocked desktop and default audio endpoint available; press the hotkey and check `%USERPROFILE%\Videos\ClipLite`.
- **Mic silent** — check Windows Sound → Input, and the in-app mic picker/level meter.
- **File locked during test** — close any open file handle to the clip before deleting it; the app releases the file on `Finalize()`.
- **Locked test binary on rebuild** — a running `cliplite_dxgi_test.exe` or `ClipLite.exe` can hold the file; stop the process and rebuild.

## Project status

Active development. Capture, playback, and rendering use local files and Windows media APIs. See `THIRD_PARTY_NOTICES.md` for attribution.

## License

MIT — see `LICENSE`. Third-party notices in `THIRD_PARTY_NOTICES.md`. WebView2 loader binaries in `third_party/webview2/` are distributed under Microsoft's WebView2 terms.

## Contributing

Issues and pull requests are welcome. Keep changes focused, keep every control reachable by keyboard and named for screen readers, and include a clear description of the change and its manual verification. Run `cmake --build build && ctest --test-dir build --output-on-failure` before submitting.
