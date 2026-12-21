# Infinity Base Emulator
by PondStalker

**For help with any questions, issues, or if you have any ideas, join https://discord.gg/TZqhupXxmF**

Play Disney Infinity 3.0 on a PS4 without the base. Pick any figure, play set or power disc on your PC and it shows up in the game. Levels save too. Only works on PS4 with GoldHEN for now.

Only get it from github.com/PondStalker, the release page has fingerprints if you wanna check your download.

## What do I need?
- A jailbroken PS4 with GoldHEN
- Disney Infinity 3.0 **CUSA01705**. Other regions won't work, the plugin checks and just does nothing there
- A Windows 10 or 11 PC on the same network. Nothing else to install

## How do I set it up?
1. Turn on GoldHEN and its FTP server on the PS4, game closed
2. Copy `plugin/infpad.prx` to `/data/GoldHEN/plugins/` with any FTP program, like FileZilla
3. Add this at the end of `/data/GoldHEN/plugins.ini`, keep what's already in there

```
[CUSA01705]
/data/GoldHEN/plugins/infpad.prx
```

4. Make sure plugins are on in the GoldHEN settings
5. Unzip everything first, then open `Infinity Base.exe` and hit Find my PS4, or type in its IP (Settings > Network > View Connection Status) and port 2121. Keep the exe in the same folder as `parts`
6. Start the game, once it says Base is awake you're good

## Wanna use your real base?
Plug it in and restart the game. The plugin stays off while it's plugged in.

## What do the colors mean?
Green = good, red = empty or the game didn't take it, yellow = not connected. The bar in each slot is the color the game shows on the base.

## Some play sets have the wrong name?
Could be, the 3.0 play sets might have each other's names. I haven't checked all of them yet.

## What's in the dumps folder?
The whole Disney Infinity NFC pack from skylandersNFC, sorted by game, type and group. `dumps/list.csv` lists them all if you wanna search it. The app makes its own so it doesn't need them.

## Game crashes right after starting?
The next start waits longer by itself, after that it's back to normal.

## Nothing happens?
Check the game region, the plugins.ini lines, that plugins are on in GoldHEN and that no real base is plugged in.

## How do I remove it?
Take those 2 lines out of plugins.ini. Your figures stay on the PS4 in `/data/infpad` till you delete them.

## Don't trust the exe?
All the code is in `source` on the GitHub page. Run `source/app/infpad.py` with Python, or build the exe yourself with `pip install pyinstaller pywebview` then `pyinstaller --windowed --add-data "ui;ui" --add-data "figures.json;." infpad.py`.

No game files in here. Not made by or connected to Disney or Sony.
