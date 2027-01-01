# ElysiumNet.elf source

The source code for `ElysiumNet.elf` 1.3, the PS5 background program that comes with the ElysiumNet app.

Just here to play Black Ops 2? You don't need any of this.

## What it does
1. Waits for Black Ops 2 (`PPSA34502`) multiplayer or zombies to start.
2. Makes a temporary copy of `/data/ElysiumNet/ElysiumNet.prx` that matches the game's SDK version.
3. Loads the copy into the game, then deletes it.
4. Tells the ElysiumNet app it's running, on port 9057. Only the console itself can connect to that port.

It doesn't change your game files or connect to the internet.

## Files
| File | What it is |
|---|---|
| `main.c` | The program |
| `pt.c`, `pt.h` | Process tracing code by John Törnblom, with small changes |
| `build.sh` | The build script |
| `sdk-nxg-73de00b.tar.gz` | Unmodified source of the PS5 payload SDK. Its start-up code becomes part of the program |
| `COPYING` | The GPL version 3 license |

The ElysiumNet app and `ElysiumNet.prx` are separate programs and aren't included.

## Build
You need Linux or WSL.

1. Extract `sdk-nxg-73de00b.tar.gz`, then follow its `README.md` to build and install the PS5 SDK. This is the slow part, so grab a coffee.
2. In this folder, run:

```
PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk bash build.sh
```

You'll get `ElysiumNet.elf` in the same folder. Put `DEBUG=1` in front of the command for a build that logs to `/data/ElysiumNet/debug.log`.

The MD5 of our release is `57e428df3d90f0b14f65407c88bbda38`. Yours may differ if your compiler or SDK build does, and that's fine.

## Use your build
Replace `/data/ElysiumNet/payloads/ElysiumNet.elf` on the console, then restart and jailbreak again.

If it goes wrong, use Repair installation in the ElysiumNet app to get our version back.

The app keeps its own copy in `game_data/ElysiumStart.dat`. It's the same file with every byte XORed with `0x5A`.

## License
`ElysiumNet.elf` is free software under the GNU General Public License, version 3 or any later version. You can use, share and change it under those terms. It comes with no warranty. The full text is in `COPYING`.

## Thanks
- John Törnblom: `pt.c`, `pt.h` and the PS5 payload SDK
- ps-payload-dev and ItsJokerZz: the SDK, https://github.com/ps-payload-dev/sdk-nxg
- LiteHEN-NG and onionHEN: the two small code stubs in `main.c`, https://github.com/Ial3x92/LiteHEN-NG
