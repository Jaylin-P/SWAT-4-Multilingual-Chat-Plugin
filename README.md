# SWAT 4 Multilingual Chat & Event Overlay Plugin (`Swat4CnChat`)

[English](README.md) | [简体中文](README.zh-CN.md)

> Created and released by **SWAT 4 Chinese Community** — Official Website: https://swat4.cn

A lightweight, **client-side-only** Direct3D 9 Unicode chat & event overlay (`dinput8.dll` + `Swat4CnChat.ini`) for **SWAT 4**.

It **never modifies any `.u`, `.utx`, or map files**, so players with this plugin can play **100% seamlessly on any LAN or Internet server** alongside unmodded players (zero package mismatch, zero MD5 errors).

## Supported Game Versions & Mods
- **SWAT 4** (1.0 / 1.1)
- **SWAT 4: The Stetchkov Syndicate** (TSS / `Swat4X.exe`)
- **SEF** and its derivative mods, **SSF**, **SAS**, and other multiplayer mods
- Directly compatible with **ReShade**, **DXVK**, and **dgVoodoo2** (`d3d9.dll` wrappers) with zero renaming or chaining required.

## Supported Operating Systems
- **Windows 10 / Windows 11** (32-bit, 64-bit, ARM64): **Works out of the box** (no extra runtime required).
- **Windows 7 SP1 / Windows 8 / Windows 8.1** (32-bit, 64-bit): **Fully supported** (zero Win8+ Win32 kernel API dependencies, automatic system font fallback).
  - *Note: On an unpatched original 2011 Windows 7 SP1 installation, if a missing `api-ms-win-crt-*.dll` dialog appears, install the official Microsoft **Visual C++ 2015–2022 Redistributable (x86)** or Windows Update **KB2999226**.*
- Windows XP / Vista are not supported.

## Key Features
- **Full Unicode / Multilingual Chat**: Type and read Chinese (Simplified/Traditional), Japanese, Korean, Cyrillic (Russian/Ukrainian), European diacritics (German/French/Spanish/Portuguese/Polish/Turkish), Arabic, Thai, Vietnamese, and more using crisp Windows system fonts with automatic font linking.
- **100% Vanilla Multiplayer Compatible**:
  - Plain ASCII / English messages are sent **as standard plaintext** — unmodded players read them completely normally.
  - Non-ASCII / Unicode messages use a compact ASCII-safe `~c:` wire format (with automatic multi-chunk splitting for long messages), decoded cleanly by all players running this plugin (both English and Chinese editions share the exact same protocol).
- **Unified In-Game Event Feed**: Displays all game & mod event broadcasts (kills, arrests, team kills, suicides, joins/leaves, team switches, votes, kicks/bans, objectives, VIP/bomb/briefcase notices, server announcements) directly inside the crisp overlay with original `[c=RRGGBB]` colors and `[b]` bold formatting preserved, while hiding duplicate vanilla lines.
- **Native IME & Fullscreen Candidate Support**: Uses native OS IME popups in Windowed mode and automatically renders a built-in D3D9 candidate bar via Windows TSF (`ITfUIElementSink`) + IMM32 in Exclusive Fullscreen and across Fullscreen ↔ Windowed transitions.
- **Smart Auto-IME Guard**: Automatically disables OS IME during gameplay so `WASD` / `Shift` never accidentally trigger IME popups, enabling IME only when you press `T` / `Y` to open chat and disabling it immediately after sending or pressing `Esc`.
- **Modern Chat Controls**: `Ctrl+V` paste, `Ctrl+C` / `Ctrl+X` copy/cut, arrow-key caret editing, `Up` / `Down` sent-message recall, and `PageUp` / `PageDown` or mouse wheel history scrolling.

## Installation
Copy **`dinput8.dll`** and **`Swat4CnChat.ini`** into the folder containing **`Swat4X.exe`** or **`Swat4.exe`**:

1. **SWAT 4X (TSS) / SEF & derivative mods / SSF / SAS & other TSS mods**:
   Place both files into **`SWAT4\ContentExpansion\System\`** (next to `Swat4X.exe` — *note: mod launchers execute `ContentExpansion\System\Swat4X.exe`, so do not put them inside `SEF\System\`*).
2. **SWAT 4 Base Game (1.0 / 1.1)**:
   Place both files into **`SWAT4\Content\System\`** (next to `Swat4.exe`).

## Uninstallation
Simply delete `dinput8.dll` (and optionally `Swat4CnChat.ini`) from the `System` folder.

## Controls
- Press your normal in-game chat keys (default **`T`** for Global chat, **`Y`** for Team chat).
- Type in any language, press **`Enter`** to send, or **`Esc`** to cancel.
- While the input box is open: **`PageUp` / `PageDown`** or **Mouse Wheel** scrolls history; **`Up` / `Down`** recalls previously sent messages; **`Ctrl+V`** pastes from clipboard.

## Configuration (`Swat4CnChat.ini`)
- `Enabled=1`: Master switch (`0` disables the overlay cleanly).
- `UiLanguage=en`: Overlay UI language (`en` = English, `zh` = Simplified Chinese).
- `FontName=Segoe UI`: Font face name (Windows font linking automatically handles CJK/Cyrillic/Arabic/European glyphs).
- `FontSize=18`: Base font height in pixels (recommended `16`–`22`).
- `AutoScaleFont=1`: Auto-scale font size slightly with game resolution (`1` = on, `0` = fixed pixels).
- `UnifiedChat=1`: Show all Global/Team/Web chat in the HD overlay (`0` = multilingual messages only).
- `ShowGameEvents=1`: Also show in-game event broadcasts (kills/arrests/joins/votes/notices) with original colors (`0` = chat only).
- `SuppressVanillaChat=1`: Hide intercepted lines from the vanilla `SwatChatPanel` (`~c:` encoded packets are always hidden).
- `PosX=24`: Left margin in pixels.
- `PosYRatio=0.72`: Bottom anchor as a ratio of viewport height (`0.15`–`0.92`; default `0.72` sits above the lower-left HUD).
- `Width=560`: Base overlay panel width in pixels (at 1920px reference width).
- `AutoScaleWidth=1`: Automatically adapt overlay width & left margin to game resolution, preventing oversized chat boxes in windowed/low-res displays (`1` = on, `0` = fixed pixels).
- `MaxVisibleLines=9`: Maximum visible lines at once (use `PageUp` / `PageDown` or mouse wheel while typing to scroll history).
- `FadeSeconds=8`: Idle fade-out delay in seconds (`0` = never fade).
- `BgOpacity=0`: Input & active panel background opacity (`0`–`255`; `0` = fully transparent backdrop with shadowed text).
- `AutoDisableIme=1`: Automatically disable OS IME outside chat input (`0` = off).
- `DebugLog=0`: Set to `1` to write a diagnostic `Swat4CnChat.log` next to `dinput8.dll`.

## Troubleshooting (Windows 10 Fullscreen Alt+Tab)
- `v1.5.7` uses a **zero-COM-wrapper D3D9 vtable hook + native `EndScene` rendering** architecture with unlimited per-device dynamic vtable re-hooking: SWAT 4 receives genuine unmodified `IDirect3D9`/`IDirect3DDevice9` objects, `Present()` is 100% passthrough, and repeated Alt+Tab / Alt+Enter switches never freeze or lose the overlay.
- If your GPU driver still stalls legacy D3D9 exclusive fullscreen on Windows 10, try checking **Disable fullscreen optimizations** in `Swat4X.exe` / `Swat4.exe` → **Properties** → **Compatibility**, or play in Windowed / Borderless mode.

## Building from Source
Source code is included under `src/`. With [Zig](https://ziglang.org/) installed:
```powershell
.\src\build.ps1 -Lang en
```

## Prebuilt Binaries
Download ready-to-use `dinput8.dll` packages (English & Chinese defaults) from [GitHub Releases](https://github.com/Jaylin-P/SWAT-4-Multilingual-Chat-Plugin/releases).

## Feedback & Support
If you encounter any issues or bugs, please send feedback to [support@swat4.cn](mailto:support@swat4.cn) — and please attach any supporting files (such as screenshots, `Swat4CnChat.log`, or reproduction steps) if available.

## License
Released under the [MIT License](LICENSE).
