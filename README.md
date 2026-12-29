# Ehrgeiz: God Bless the Ring — v0.1.0-alpha (BYO Pre-release)

Static recompilation of *Ehrgeiz: God Bless the Ring* (© 1998 DreamFactory / Namco Ltd. / Square Co., Ltd.).
**RECOMPILED BY KILLERS' HEAVEN, 2026**

> **Bring Your Own Game Files:** No ROMs, disc images, or copyrighted game data are included in this release. All executable code is lifted and compiled on-device/locally from your own legally owned copy using TinyCC (`libtcc`).

## Downloads
- `Ehrgeiz-v0.1.0-alpha-android-arm64.apk` — Android arm64-v8a BYO app (16 KiB page-aligned, v2+v3 signed)
- `Ehrgeiz-v0.1.0-alpha-windows-x64.zip` — Windows x64 BYO build (`ehrgeiz_byo.exe`, `libtcc.dll`, `THIRD-PARTY-NOTICES.txt`)
- `SHA256SUMS.txt` — SHA-256 checksums for verification

## What's Included
- **PlayStation Original Menu & Multi-EXE `LoadExec`:** Boots into the original `TOP00.EXE` menu and dynamically swaps across `EZ00.EXE` (Arcade / VS), `RPG00.EXE` (Brand New Quest — The Forsaken Dungeon), `BATFLG00.EXE` (Battle Runner), and `BATPNL00.EXE` (Battle Panel) for both USA (`SLUS-00809`) and Japan (`SLPS-01750`), preserving VRAM, memory card, and settings.
- **Namco System 12 Arcade Support:** Supports EG1 (Japan), EG2 (World), and EG3 (USA) with operator options (Free Play, Start Credits, Boot to Test Menu, persistent NVRAM).
- **Smooth 60 FPS Option:** Optional geometric frame interpolation (`OPTIONS -> FRAME PACING -> SMOOTH (60 FPS)`) that smooths 30 FPS modes without speeding up game logic, alongside `ORIGINAL (30/60)` and `UNCAPPED`.
- **Killers' Heaven Launcher & Live In-Game Menu:** Matches *The Grid* menu style with crisp DejaVu Sans Bold rendering, display scaling (1x–4x), linear/nearest filtering, aspect ratios (4:3 / 16:9 / Stretch), audio mixer, and rebindable gamepad/keyboard controls.
- **In-Game Menu Shortcut & Return to Launcher:** Press `L3+R3`, `SELECT+L1+R1`, `Guide`/`Menu`, `F1`/`Esc`, Android `Back`, or tap the top-right corner during gameplay to open the live menu. Includes `CONTROLS` and `RETURN TO LAUNCHER` (returns directly to the launcher without replaying the splash screen).

## Required Game Files
Place your own files in the app's external storage folder (Android: `/sdcard/Android/data/com.killersheaven.ehrgeiz.byo/files/`):
- **PS1 USA:** `.bin`/`.img` disc image containing `SLUS_008.09`
- **PS1 JPN:** `.bin`/`.img` disc image containing `SLPS_017.50`
- **Arcade:** `arcade_eg3_main.exe`, `arcade_data.bin`, region program ROM (`arcade_eg3_usa.bin` / `arcade_eg2_world.bin` / `arcade_eg1_jpn.bin`), and optional audio ROMs (`eg1vera.11s`, `eg1wave0.2`)

## Disclaimer
Unofficial fan preservation project. Not affiliated with or endorsed by DreamFactory, Namco Ltd., or Square Co., Ltd.
