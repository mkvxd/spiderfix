# SpiderFix

![Version](https://img.shields.io/github/v/release/mkvxd/spiderfix?label=version&color=2ea44f)
![Platforms](https://img.shields.io/badge/platforms-Windows%20%7C%20Linux-0078D4)

[Leia em português](README.md)

Marvel's Spider-Man 2 on PC requires a graphics card with DirectX 12 feature level 12_1. The RX 580 stops at 12_0, so the game refuses to start on it. I made SpiderFix to get around that.

It's a single file, `d3d12.dll`, that you copy into the game folder. It works on Windows and on Linux through Proton. To remove it, delete the file.

## Install on Windows

1. Download `d3d12.dll` from the [latest release](https://github.com/mkvxd/spiderfix/releases/latest).
2. With the game closed, copy the file into the folder that contains `Spider-Man2.exe`.
3. Start the game as usual.

If the folder already has a `d3d12.dll` from another mod, such as OptiScaler or ReShade, move that copy somewhere else first. You can only use one of them.

## Install on Linux

Copy `d3d12.dll` into the game folder, same as on Windows. Then open the game's properties in Steam and paste this into the launch options:

```
WINEDLLOVERRIDES="d3d12=n,b" %command%
```

It tells Proton to prefer the DLL in the game folder.

If you were using `VKD3D_FEATURE_LEVEL=12_1` to get the game to start, remove it. That option makes the card report 12_1, and SpiderFix turns itself off when it sees a 12_1 card.

## Check that it worked

Start the game and look for `spiderfix.log` next to the DLL. The log is written in Portuguese. This message means the fixes are active:

```
D3D12CreateDevice liberado pelo proxy
```

If you see `GPU nativa 12_1+: bypass, fix ignorado`, the DLL decided the card already supports 12_1 and did nothing. On an RX 580 under Linux, that means `VKD3D_FEATURE_LEVEL` is still in your launch options.

Expect several lines with `retry without PS`. Each one is a shader the card rejected and the DLL worked around.

## Troubleshooting

**The game closes by itself while loading, on Windows.** In the case I tested, it ran out of virtual memory. The game commits 15 to 17 GB, and on a PC with 16 GB of RAM the automatic page file may not keep up. To make it bigger:

1. Run `sysdm.cpl` and go to **Advanced > Performance > Settings > Advanced > Virtual memory > Change**.
2. Turn off automatic management.
3. On drive `C:`, set the initial size to 16384 MB and the maximum to 32768 MB.
4. Restart the PC.

**The game won't start after you copy the DLL.** Check the folder for another mod that hooks DirectX, such as a `dxgi.dll`. Mod loaders that use `winmm.dll` are fine.

**The loading screen hangs.** If nothing else helps, rename `cache.pso` to `cache.pso.disabled` in the game folder and in `%APPDATA%\Insomniac Games\Marvel's Spider-Man 2`. The next load takes longer because the game compiles its shaders again.

**A visual effect looks incomplete.** That's the cost of working around the rejected shaders. See [How it works](#how-it-works).

**There is no `spiderfix.log`.** Either the game didn't load the DLL, the folder isn't writable, or `SPIDERFIX_LOG=0` is set.

If you're still stuck, open an [issue](https://github.com/mkvxd/spiderfix/issues) and attach `spiderfix.log`.

## Which cards work

| Game | Store | Card | System | Result |
|---|---|---|---|---|
| 2.810.0.0 | Steam | RX 580 2048SP | Windows 10/11, AMD Software: Adrenalin Edition 26.12.1 | ✅ |
| 2.810.0.0 | Steam | RX 580 2048SP | Linux, Mesa 26.3.3 (RADV), proton-cachyos-slr 11.0.20261204 | ✅ |

I've only tested the RX 580. The other Radeon RX 400 and RX 500 cards are 12_0 too, which makes them the next candidates. If you try one, open an issue and say how it went.

Cards below 12_0, such as the Radeon HD 7000, R7 250 and R9 270/280, don't work. If your card already supports 12_1, you don't need SpiderFix. On Windows you need the 64-bit version of 10 or 11.

## How it works

When the game asks for a 12_1 device, the DLL asks the driver whether the card can do it. If it can, the DLL steps aside. If not, it creates the device at 12_0 and gives that same answer when the game checks for 12_1 support. Every other card feature is reported as it is: if the DLL made one up, the game would try to use it and hang.

Shaders are the next problem. The RX 580 has no ROV (rasterizer ordered views), and the driver rejects depth-only pipelines whose pixel shader depends on it. If that error reaches the game, it hangs with `0x887A0006`. So the DLL rebuilds the pipeline without the pixel shader. The game carries on but loses whatever that shader would have written, which can leave an effect incomplete. In my tests every rejected shader used ROV: 85 on Windows and 48 on Linux.

The game also shows an unsupported-card warning. The DLL dismisses it during the first three minutes, and still lets crash, device-removed and out-of-memory messages through.

All other DirectX functions go straight to the system's `d3d12.dll`.

There are two environment variables, and you don't need either one to play. `SPIDERFIX_LOG=0` turns the log off. `SPIDERFIX_FORCE=1` applies the fixes even on 12_1 cards and is only useful for diagnosis. Once the log passes 512 KB it becomes `spiderfix.log.old` and a new one starts.

## Antivirus and safety

The DLL doesn't touch the network, and the log is the only file it writes. Some antivirus programs flag it anyway, because it isn't signed and it changes the game's import table to dismiss the warning.

Before you add an exclusion, check that you have the original file:

```powershell
Get-FileHash .\d3d12.dll -Algorithm SHA256
gh attestation verify d3d12.dll --repo mkvxd/spiderfix
```

The hash must match the one in the `SHA256SUMS.txt` published with the release. The second command needs the GitHub CLI and confirms that the file came from this repository's build. If you add an exclusion, limit it to the game folder.

## Build

You need Visual Studio 2022 or newer (Build Tools works too) with the **Desktop development with C++** workload, which includes MSVC x64 and the Windows 11 SDK. In an x64 PowerShell:

```powershell
.\scripts\build_spider_proxy.ps1   # builds release\d3d12.dll
.\tests\proxy_test.ps1             # unit tests, no GPU needed
.\tests\smoke_test.ps1             # loads the DLL and creates a real device
.\tests\stubs_test.ps1             # tests function forwarding and the log
```

The same source always produces the same binary, as long as the compiler version is the same.

## License

[MIT](LICENSE). This is a fan project, not affiliated with Insomniac, Nixxes, Sony or AMD.
