<div align="center">

# SpiderFix

**Marvel's Spider-Man 2 on DirectX 12 feature level 12_0 graphics cards.**

![Version](https://img.shields.io/badge/version-1.0-2ea44f)
![Windows](https://img.shields.io/badge/Windows-10%20%7C%2011%20x64-0078D4?logo=windows&logoColor=white)
![Tested](https://img.shields.io/badge/tested-RX%20580-ED1C24?logo=amd&logoColor=white)

[Português](README.md)

</div>

The game asks for feature level 12_1 and refuses to start on cards that stop at 12_0, such as the Radeon RX 580. SpiderFix is a single `d3d12.dll` that you put in the game folder. It fixes the calls that fail on those cards and passes everything else to the Windows DirectX runtime. There is no installer, no settings file and no window, and nothing outside the game folder is changed.

On cards that already support 12_1 the DLL notices on its own and stays out of the way.

## Install

1. Close the game.
2. Download `d3d12.dll` from the [latest release](https://github.com/mkvxd/spiderfix/releases/latest).
3. Copy it to the game folder, next to `Spider-Man2.exe`.
4. Start the game.

If that folder already has a `d3d12.dll` from another mod (OptiScaler, ReShade installed as d3d12), move it somewhere else first. The two cannot work together.

To check the download (optional):

```powershell
Get-FileHash .\d3d12.dll -Algorithm SHA256              # compare with the release's SHA256SUMS.txt
gh attestation verify d3d12.dll --repo mkvxd/spiderfix  # needs GitHub CLI
```

To uninstall, delete `d3d12.dll` from the game folder and, if you want, `spiderfix.log`.

## Linux (Proton)

1. Copy `d3d12.dll` to the game folder, next to `Spider-Man2.exe`.
2. In Steam, set the game's launch options to:

```
WINEDLLOVERRIDES="d3d12=n,b" %command%
```

Do not set `VKD3D_FEATURE_LEVEL=12_1`: the DLL then sees a native 12_1 card and turns itself off.

To confirm it works, look for `Tentativa D3D12CreateDevice FL 12_0: HRESULT 0x00000000` in `spiderfix.log`.

## Requirements

- Windows 10 or 11, 64-bit.
- A DirectX 12 feature level 12_0 card, such as the Radeon RX 400 and RX 500 series. Only the RX 580 has been tested. Cards below 12_0 (Radeon HD 7000, R7 250, R9 270/280) do not work.
- Enough virtual memory: the game commits 15 to 17 GB. With 16 GB of RAM and an automatic page file it can close on its own while loading. See [Common problems](#common-problems).

## Options

Two environment variables, both optional:

| Variable | Effect |
|---|---|
| `SPIDERFIX_LOG=0` | Do not write `spiderfix.log`. |
| `SPIDERFIX_FORCE=1` | Apply the fixes even on 12_1 or newer cards. For diagnostics only. |

## The log

The DLL writes `spiderfix.log` next to itself. Past 512 KB the file becomes `spiderfix.log.old` and a new one starts.

| Line | Meaning |
|---|---|
| `D3D12CreateDevice liberado pelo proxy` | The fixes are active. |
| `GPU nativa 12_1+: bypass, fix ignorado` | The card already supports 12_1 and the DLL does not interfere. |
| `Depth-only PSO retry without PS ... ROV=sim` | The driver rejected a shader and the DLL rebuilt the pipeline without it. Expected on the RX 580. |
| `Aviso GPU suprimido` | The game's unsupported-card popup was dismissed. |

## Common problems

| Symptom | What to do |
|---|---|
| The game closes while loading, with no message | In the tested case it was low virtual memory. Open `sysdm.cpl` > Advanced > Performance > Settings > Advanced > Virtual memory > Change. Untick automatic and set `C:` to initial 16384 MB and maximum 32768 MB. Restart the PC. |
| The game does not start after copying the DLL | Look for another `d3d12.dll` or a proxy that also touches DirectX (`dxgi.dll`) in the game folder. Mod loaders such as `winmm.dll` work alongside SpiderFix. |
| Some visual effect looks incomplete | That is the cost of the shader fix explained in [How it works](#how-it-works). Without it the game hangs. |
| Stuck on the loading screen | Last resort: rename `cache.pso` to `cache.pso.disabled` in the game folder and in `%APPDATA%\Insomniac Games\Marvel's Spider-Man 2`. The game recompiles shaders in the next session, which loads more slowly. |
| `spiderfix.log` does not appear | Check that `SPIDERFIX_LOG=0` is not set and that the game folder is writable. |

If the problem persists, open an [issue](https://github.com/mkvxd/spiderfix/issues) and attach `spiderfix.log`.

## How it works

| Part | What the DLL does |
|---|---|
| Detection | Asks the driver whether the card the game picked supports 12_1. If it does, everything passes through with no fixes. |
| Device creation | Creates the device at 12_0 when the game asks for 12_1. Cards below 12_0 get the driver's error instead of a device that would hang later. |
| Feature queries | When the game asks whether the card supports 12_1 (without accepting 12_0 in the same query), it answers 12_0, and only if the card really reaches 12_0. No other feature is faked. |
| Rejected shaders | The RX 580 rejects depth-only pipelines whose pixel shader uses ROV (rasterizer ordered views). Returning that error hangs the game with `0x887A0006`. The DLL rebuilds the pipeline without the pixel shader and remembers the shader so the rejected call is not repeated. In testing, all 85 rejected shaders used ROV. The cost is losing what that pass would write, which can leave an effect incomplete. |
| Game popup | Dismisses the unsupported-card popup during the first 3 minutes. Never hides crash, device-removed or out-of-memory messages. |
| Overlays | If an overlay copies the device's function table, the DLL recognizes it by most of its functions and keeps working. |
| Rest of DirectX | Every other function goes straight to the Windows DLL. |

## Build

Install Visual Studio 2022 or newer, or Build Tools, with **Desktop development with C++** (MSVC x64 and Windows 11 SDK). In an x64 PowerShell:

```powershell
.\scripts\build_spider_proxy.ps1   # builds release\d3d12.dll
.\tests\proxy_test.ps1             # unit tests with a fake driver, no GPU needed
.\tests\smoke_test.ps1             # loads the DLL and creates a real device
.\tests\stubs_test.ps1             # function forwarding and the log option
```

The build is reproducible (`/Brepro`), treats warnings as errors and links the CRT statically, so no redistributable is needed.

## Tested on

| Game | Store | Card | Driver | Result |
|---|---|---|---|---|
| 2.810.0.0 | Steam | RX 580 2048SP | 26.12.1 | Works |
| not recorded | Steam | RX 580 2048SP | Linux, Mesa 26.3.3 (RADV), proton-cachyos-slr 11.0.20261204 | Works |

Tested on another card? Open an issue with the result.

## Security

The DLL is not signed and it changes the game's import table to dismiss the popup, so some antivirus programs report a false positive. Check the download's hash and attestation before adding an exclusion, and limit the exclusion to the game folder. The DLL makes no network access and only writes its own log.

## License

MIT, see [LICENSE](LICENSE). Unofficial project, not affiliated with Insomniac, Nixxes, Sony or AMD.
