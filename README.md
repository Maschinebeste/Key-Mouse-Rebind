# Key Remapper

A tiny Windows app that rebinds any keyboard key or mouse button to another one, with separate **keybind packs** for every game.

One small `.exe`, no installer, no background service, nothing sent over the internet.

## Features

- **Rebind anything**: every keyboard key, plus left / right / middle click, the two side buttons and the scroll wheel, in any direction (key → mouse, mouse → key, key → key, ...).
- **Disable keys** you keep hitting by accident.
- **Detect button**: click *Detect…* and just press the key or button you mean.
- **Keybind packs**: keep a separate set of keybinds for each game and switch between them in a second.
- **Auto-switch per game**: link a pack to a game and it turns on by itself whenever that game is in front, then switches back when you leave.
- **On/off switch** in the window, the tray menu and a global hotkey.
- **Holds and repeats correctly**: holding a key holds the new key, auto-repeat works, and keys never get stuck when you turn it off.
- **Keeps the order** of everything you press, even when typing fast.
- **Repairs itself** if Windows ever drops its keyboard or mouse hook.
- **Game friendly**: sends real scan codes, so games that read raw input (Roblox included) see a normal key press.
- Runs in the system tray and can start with Windows.

## Hotkeys

| Shortcut | What it does |
|---|---|
| `Ctrl + Shift + F12` | Turn remapping on / off from anywhere (high beep = on, low beep = off) |
| `Ctrl + Shift + F11` | Switch to the next keybind pack |

## Download

Get `KeyRemapper.exe` from the [Releases](../../releases) page and run it. Nothing to install.

Windows may show *"Windows protected your PC"* because the file isn't code-signed. Click **More info → Run anyway**.

## How to use it

1. Click **Detect…** next to *When I press* and press the key or mouse button you want to change.
2. Click **Detect…** next to *It should do* and press what it should become (or pick *Nothing* to disable it).
3. Click **Save keybind**. It works right away.

**Packs:** use **New…** to make a pack per game. Switch with the dropdown, the tray menu or `Ctrl+Shift+F11`.

**Auto-switch:** start your game, then use **Link to game…** and pick it from the list.

Closing the window keeps Key Remapper running in the tray. Right-click the tray icon to exit.

## Good to know

- Programs running **as administrator** ignore normal remappers. Run Key Remapper as administrator too if you need it there.
- Some **anti-cheat** systems block simulated key presses in their games.
- Settings are saved in `%APPDATA%\KeyRemapper\config.txt` (plain text).

## Building from source

The app is a single C file using only the Windows API.

- **Windows:** install [w64devkit](https://github.com/skeeto/w64devkit) or MSYS2, then run `build.bat`
- **Linux:** `sudo apt install mingw-w64`, then `./build.sh`

The result is `build/KeyRemapper.exe`. GitHub Actions also builds it on every push. Pushing a tag such as `v1.1.0` publishes a release with the `.exe` attached.

## How it works

Low-level keyboard and mouse hooks (`WH_KEYBOARD_LL` / `WH_MOUSE_LL`) run on their own high-priority thread and only decide what to swallow. The replacement input is sent with `SendInput` from a separate sender thread through a lock-free queue, so the hooks always answer Windows instantly. Injected events are tagged so they are never remapped twice, which makes swaps like A ↔ B work.
