# cs2-Sandbox

Thin Win32 / DirectX 11 / Direct2D host testbed for verifying clean-room Counter-Strike 2 engine reconstructions in real time.

> [!IMPORTANT]
> **Requires `cs2-reverse`**: This repository only contains the thin host/presentation layer (`sandbox/`). To build and test `cs2-Sandbox`, you **must** also include the clean-room `game/` and `sdk/` C++20 engine files from **[https://github.com/Hanzkii/cs2-reverse](https://github.com/Hanzkii/cs2-reverse)**.

## Setup & Build

1. Clone the main reverse-engineering repository (`cs2-reverse`) and clone `cs2-Sandbox` into its `sandbox/` directory:
   ```bat
   git clone https://github.com/Hanzkii/cs2-reverse.git
   git clone https://github.com/Hanzkii/cs2-Sandbox.git cs2-reverse/sandbox
   ```
2. Build with MSVC x64 (`/std:c++20 /W4 /WX /O2`, Visual Studio 2022+ Build Tools):
   ```bat
   cd cs2-reverse\sandbox
   build_sandbox.bat
   ```
3. Run the headless verification suite or launch the interactive sandbox:
   ```bat
   cs2_sandbox.exe --headless-test
   cs2_sandbox.exe
   ```

## Runtime Assets

- Loaded `.vmdl_c`, `.vtex_c`, `.vwrld_c`, and `.vpk` map/weapon/agent resources are read at runtime from your local Counter-Strike 2 installation (`<STEAM_LIBRARY>\steamapps\common\Counter-Strike Global Offensive\game\csgo\`).

## Controls (Interactive Mode)

- `WASD` / `Space` / `Ctrl` / `Shift` — Source 2 movement (`CPlayerMovement`)
- `Mouse` / `LMB` / `RMB` — Aim, fire (`CWeaponAccuracyPipeline`), scope
- `1`–`4` / `Q` — Primary / Secondary / Knife / Utility slots & quick-switch (`lastinv`)
- `R` / `F` / `B` — Reload / Inspect / Buy Menu
- `F5` — Developer Console | `M` — Main Menu
