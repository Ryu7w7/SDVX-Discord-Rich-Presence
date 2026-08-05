# SDVX Rich Presence

This DLL monitors the game's state and updates your Discord status in real-time to show what song you are playing, the current game mode, and menu navigation. It also shows your player name and VolForce, and supports custom charts (`music_db.merged.xml`).

**Zero configuration:** drop the DLL in your game folder, add it in spicecfg (Inject DLL Hooks), and it works. Card ID, server URL, name and VolForce are detected automatically.

## Features

- **Real-Time Status**: Displays whether you are in the Menu, Selecting a song, Playing, or viewing Results.
- **Detailed Game Modes**: Shows specific modes like Premium Time, Blaster Start, Megamix Battle, Arena Battle, and Hexa Diver.
- **VolForce + Player Name**: Shown together in the activity tooltip (e.g. `Ryu7w7 · VF 17.783`), fetched from the RyuNET Rich Presence endpoint (`/api/rp/lookup?cid=<card_id>`).
- **Custom charts**: Parses `music_db.merged.xml` from any `data_mods/<mod>/others/` folder (e.g. `ryunet_custom`, `omnimix`) so custom song titles show instead of IDs.
- **Fully automatic detection**:
  - Card ID: `card0.txt` → `-card0` command line argument → game log (16-hex pattern).
  - Server URL: `data/ea3-config.xml` → `spice2x.cfg` → default `https://x.ryu7w7.xyz`.
  - Player name buffer in memory is auto-located by scanning `soundvoltex.dll` (offset cached in `sdvxrpc.ini`, legacy `0x11FE8E1` used as fallback).
- **Linux support**: works when running the game under Wine/Proton with a native Discord client, via the `sdvxrpc-bridge.py` companion (see below).

## Requisites

To compile the source code, you will need a **64-bit** MinGW-w64 toolchain:
- **MSYS2** with the `ucrt64` environment (`C:\msys64\ucrt64\bin\g++.exe`) — a 32-bit g++ will NOT work, the game DLL is x64.
- `make` (optional, a Makefile is provided).

## Setup & Compilation

1. Open a terminal in this folder and compile:
   ```bash
   make
   ```
2. The compilation generates `sdvxrpc.dll` (x64, statically linked — no extra runtime DLLs needed).

*The Discord Application ID is already configured (`896595145959551036`). If you want your own app, change `CLIENT_ID` in `main.cpp` and create the application at the [Discord Developer Portal](https://discord.com/developers/applications).*

## Usage (Windows)

1. Copy `sdvxrpc.dll` to your SDVX game folder.
2. In spicecfg, add `sdvxrpc.dll` under **Inject DLL Hooks**.
3. Make sure your Discord Desktop app is open before starting the game.

## Usage (Linux / Wine + native Discord)

The game runs under Wine, but the Windows Discord IPC (named pipes) does not reach the **native Linux Discord client**. The DLL now broadcasts the presence over UDP to `127.0.0.1:46650` and a small Python companion forwards it to Discord's Unix socket.

1. Install the DLL exactly like on Windows (game folder + spicecfg Inject DLL Hooks) and run the game under Wine/Proton.
2. Before starting the game, run the bridge natively (no Wine):
   ```bash
   python3 sdvxrpc-bridge.py --debug    # --debug optional
   ```
   It auto-detects the Discord IPC socket in `$XDG_RUNTIME_DIR` (supports normal, flatpak, snap and Vesktop installs). Leave it running in the background while you play. Works on Windows too if you prefer.

3. Optional: the bridge can run as a service / autostart entry, or with a different port:
   ```bash
   python3 sdvxrpc-bridge.py --port 46650
   ```

## Optional configuration

Everything is automatic, but `sdvxrpc.ini` (same folder as the game) lets you override detection if needed:

```ini
server_url=https://x.ryu7w7.xyz
card_id=E0040100B593B74D
player_name=Ryu7w7
name_offset=0x11fe8e1
udp_port=46650
```

- `server_url` / `card_id`: override the auto-detected values.
- `player_name`: nick used to locate the live name buffer in memory.
- `name_offset`: cached offset (written automatically once found).
- `udp_port`: UDP port for the bridge (default `46650`).
