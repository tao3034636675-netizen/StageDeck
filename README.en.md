# StageDeck

<p align="center">
  <strong>Native C++20 Stage Manager &amp; Optical Liquid Glass Desktop Experience for Windows 11</strong><br/>
  Built directly on Win32, Direct3D 11, DirectComposition, Direct2D/DirectWrite, and Windows Graphics Capture (WGC)
</p>

<p align="center">
  <a href="./README.md">简体中文</a> ·
  <a href="#features">Features</a> ·
  <a href="#window-safety-architecture">Safety Architecture</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="#building-from-source">Build</a> ·
  <a href="./docs/phase1_contract.md">Safety Contract</a>
</p>

---

## Overview

**StageDeck** is a lightweight, native C++20 Stage Manager and desktop shell enhancement for Windows 11 — with zero Electron, WebView, or .NET runtime overhead.

It combines a 3D perspective Stage Manager strip, an optical Liquid Glass menu bar and Control Center, a bottom desktop file drawer, and a fully transparent right-edge quick dock, backed by a crash-proof **dual-process Watchdog + atomic write-before-move Recovery Journal** so your windows are never stranded off-screen or permanently hidden.

---

## Features

- **Stage Manager Strip & 3D Perspective Cards**: Left/right edge docking, four display modes (`AutoHide`, `AlwaysVisible`, `DesktopOnly`, `HotkeyOnly`), two-stage leave choreography (tilt -> hold -> slide-out), and C0/C1-continuous mid-flight reversals.
- **Zero-Readback GPU Window Capture**: Uses Windows 11 WGC shared GPU textures directly inside Direct3D 11 without CPU staging readbacks, supporting stacked multi-window group cards and per-window app badges.
- **Drag-to-Shrink, Merge & Split**: Dragging a window into the strip zone smoothly shrinks it around the cursor anchor to card scale; drop on a card to merge into a group, drop in a gap to create a new card, or pull a card out to bring it onto the active stage.
- **Top Menu Bar & Liquid Glass Control Center**: Automatic light/dark contrast from desktop wallpaper luminance, live focus app title, media controls, IME status, 64-bit network speed, CPU/RAM/SSD indicators, Wi-Fi, Bluetooth, DDC/CI brightness, audio device switching, Chinese lunar calendar, system tray integration (`TrayBridge`), and automatic full-screen media hiding.
- **Native Direct2D Spring Micro-Interactions**: Fluid sliding Liquid Glass hover pill and tactile press ripples across the menu bar; Play/Pause geometric vertex morphing with subtle twist, staggered Prev/Next double-chevron skip kicks with stop-bar impact bounce; per-icon choreography for Wi-Fi radar waves, rotating Display Sun, Volume sound waves & mute wiggle, Search tilt, opposing Control Center dual-slider knobs, Stage Manager fill morph, IME flip-pop; plus live 3-bar Control Center equalizer, sliding dropdown focus pills, 2D Calendar hover squircle, and spring sliders (zero idle wakeups & full Windows reduced-motion support).
- **Clear Optical Liquid Glass**: High-transmission refraction with compact-support Squircle shadows (zero rectangular halo clipping) and live WGC backdrop pass-through.
- **Desktop Drawer & Transparent Right Quick Dock**: Apple continuous Squircle (`sdAppleSquircle`) + viscous spring bottom file drawer, plus a transparent right-edge floating dock for quick folder sharing ("AirDrop"-style one-click clipboard copy), pinned app shortcuts via drag-and-drop, and side-docked WeChat zoom.

---

## Window Safety Architecture

Every window-hiding operation follows the strict invariants documented in [docs/phase1_contract.md](./docs/phase1_contract.md):

1. **Atomic Write-Before-Move Journal**: Original window geometry, extended styles, and DPI context are persisted with CRC32 verification and atomic rename before any window is modified.
2. **Independent Watchdog (`StageDeckWatchdog.exe`)**: Monitors the main process handle and restores all stowed windows and Windows Snap settings in `< 2s` if the main process exits abnormally, crashes, or is killed, while listening for the global rescue hotkey (`Ctrl+Alt+Shift+R`).
3. **Lossless Layered Window Handling**: Distinguishes normal, LWA translucent, and ULW windows — never invoking `SetLayeredWindowAttributes` on ULW windows.
4. **Hung-Window Isolation**: Cross-process Win32 calls execute through a bounded, reusable worker pool with per-window timeout guards so one unresponsive window never stalls staging or rescue.
5. **Safe Dry-Run Default**: Launching `StageDeck.exe` with no flags enters `dryRun=true` (tracking only); hiding windows requires explicitly passing `--enable-hide`.

---

## Measured Performance (Release Build)

Measured via `StageDeckPhase8Verify --self-check-isolated` and `StageDeckPhase8UnitTests`:

| Metric | Measured Result |
|---|---|
| 2,000 × 160 Hz controller ticks | **`0.095 ms`** (`~0.00005 ms / frame`) |
| Max click dispatch latency | **`6.92 ms`** (budget `<= 33 ms`) |
| Flight animation frame pacing (160 Hz) | **`6.25 – 6.40 ms`** |
| Peak per-frame draw CPU | **`0.02 ms`** |
| Idle CPU usage & background draws | **`0.00% – 0.04%`** / `0` draws |
| Working set / Private commit memory | **`82.7 MB`** / **`79.9 MB`** |

---

## Quick Start

1. Download `StageDeck-v1.0.0-win64-portable.zip` from [Releases](../../releases) on Windows 11 (x64).
2. Run `启动StageDeck.bat` or create a shortcut to `StageDeck.exe` with:
   ```text
   --enable-hide --strip --allow-proc *
   ```
3. Press `Ctrl+Alt+Shift+R` at any time (or run `StageDeck.exe --rescue`) to immediately restore every staged window.

---

## Building from Source

### Prerequisites
- Windows 10/11 SDK (with C++/WinRT headers)
- Visual Studio 2022 (MSVC C++20 Build Tools)
- CMake >= 3.24 and Ninja

### Build & Test
```powershell
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build

# Run unit test suites
.\build\tests\StageDeckUnitTests.exe
.\build\tests\StageDeckPhase2LayoutTests.exe
.\build\tests\StageDeckPhase4PendingUnitTests.exe
.\build\tests\StageDeckPhase4FlightUnitTests.exe
.\build\tests\StageDeckPhase5DragUnitTests.exe
.\build\tests\StageDeckPhase6TopBarUnitTests.exe
.\build\tests\StageDeckPhase8UnitTests.exe
.\build\tests\StageDeckFullSpecUnitTests.exe

# Run isolated-desktop end-to-end verification suites
.\build\tests\StageDeckPhase4FlightVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase5DragVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase6TopBarVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase8Verify.exe --self-check-isolated
```

---

## License

Released under the [MIT License](./LICENSE). See [CONTRIBUTING.md](./CONTRIBUTING.md) for development guidelines and safety invariants.
