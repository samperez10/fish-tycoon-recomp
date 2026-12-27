# Fish Tycoon for Android (`fish-tycoon-recomp`)

Native **Android ARM64 (`arm64-v8a`)** static recompilation port of **Fish Tycoon** (Windows Retail v1.6.2, Last Day of Work) — running offline with zero emulators, full retail unlocked content, authentic `TANKED.XM` tracker music & WAV SFX, real-time offline aquarium progression, direct 1:1 touch drag-and-drop, automatic hook-driven Android IME support, and a right-edge Quick Menu with gated cheats.

> No copyrighted game binaries, artwork, or audio are committed to this repository. Retail files are extracted from `FishTycoonSetup.exe` at build time.

## Features

- **Full Retail Unlocked Content:** All 400+ fish species, all 3 tanks + Isolation Tank, Supply Shop, Sell Shop, Species/Pedigree keypad, Trophy Case, Research tracks, and all 7 Magic Fish of Isola.
- **Native Graphics & Authentic Audio:** Crisp `800×600` OpenGL ES 2.0 rendering (`FIT 4:3` or `FILL`), real-time `TANKED.XM` tracker synthesis via `jar_xm`, and multi-channel WAV SFX via `miniaudio`.
- **Direct Touch & Automatic Android IME:**
  - Drag-and-drop fish (breed, transfer tanks, isolate, trash), tools (food, meds, chemicals, eggs), and ornaments directly with one finger.
  - Native Android soft keyboard opens automatically on editable player profile fields (`Change Player`, `Create Nickname`) with live viewport panning so fields stay visible above the keyboard.
  - Built-in Species numeric keypad (`species_keypad.png`) works natively with finger taps.
  - Android Back maps to `ESC` across dialogs, subscenes, screensaver mode, and tanks, prompting to exit on the Main Menu.
- **Quick Menu & Gated Cheats:**
  - Right-edge auto-fading handle for `FIT / FILL` display mode, Audio Mute, Idle Cursor toggle, **Save Now**, `Back / Menu (ESC)`, and Exit.
  - Master **Cheats** toggle (default **OFF**): cheats remain completely hidden until enabled, unlocking **Freeze Hunger & Sick**, **Turbo Time (5x)**, **Add +$10,000 Cash**, **Feed & Heal All Fish**, **Grow All Fish to Adult**, and **Finish Active Research**.
- **Real-Time Offline Persistence:** Saves automatically on pause/exit and progresses fish growth & hunger naturally using wall-clock time.
