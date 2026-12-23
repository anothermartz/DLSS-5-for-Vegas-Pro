Yes this is just a small project I asked Claude to make for me for my own personal use, uploaded in case anyone else wants to do the same and/or develop it further themselves/with an agent if they so desire, enjoy! Or not! I don't care I just wanted it to exist.

# DLSS 5 for Vegas Pro

A video effect (OpenFX plugin) that applies NVIDIA DLSS 5 Neural Rendering to clips in VEGAS Pro. It works on ordinary
video, with no depth or game data needed. It does not upscale or add frames.

> **Experimental, and tested on one computer only:** a laptop with an **RTX 5070 Laptop GPU** (8 GB), Windows 11 and
> **VEGAS Pro 2026**. See [What has been tested](#what-has-been-tested).

Not affiliated with, sponsored by or endorsed by NVIDIA or MAGIX.

## Requirements

- Windows 10 or 11, 64-bit, and VEGAS Pro with OpenFX support
- A GeForce RTX 50 series GPU. NVIDIA's DLSS 5 file does not support older cards.
- NVIDIA driver **616.92 or newer**, the minimum NVIDIA gives for the RTX Remix release that the DLSS 5 file comes from.
  Driver 616.56 does **not** work.
- NVIDIA's `nvngx_dlssnr.dll`, which you download yourself (step 2)

## Install

**1. Copy the plugin.** Download the newest zip from this project's **Releases** page and extract it. Close VEGAS, then
copy the whole `DLSS5ForVegasPro.ofx.bundle` folder to:

```
C:\Program Files\Common Files\OFX\Plugins\
```

**2. Add NVIDIA's DLSS 5 file.** It belongs to NVIDIA, so it is not included here. Open the
[RTX Remix 1.6.1 release](https://github.com/NVIDIAGameWorks/rtx-remix/releases/tag/remix-1.6.1) and download
`rtx-remix-for-x64-games-release-remix-1.6.1.zip` (531 MB) from **Assets**. Copy **`nvngx_dlssnr.dll`** (266 MB) out of
it to:

```
C:\Program Files\Common Files\OFX\Plugins\DLSS5ForVegasPro.ofx.bundle\Contents\Win64\runtime\
```

You do not need to install RTX Remix. Do not rename the file, and do not use `nvngx_dlss.dll`, which is normal DLSS
upscaling. Avoid copies from "DLL" sites: the file runs inside VEGAS, so a modified one is a security risk.

**3. Use it.** Start VEGAS and add **DLSS 5** from Video FX.

<details>
<summary>Check that you have the right DLSS 5 file</summary>

Only version **310.9.16.0** has been tested. Run this in PowerShell:

```powershell
Get-FileHash "C:\Program Files\Common Files\OFX\Plugins\DLSS5ForVegasPro.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll"
```

The result should be `2BC19BC09A7B89DD44F73E2AC0108FCC586E2154BDD0830F242F4F040E28789F`.
</details>

## Controls

| Control | What it does |
|---|---|
| View | Finished picture, source, motion map or protected highlights |
| Model | **Latest (310.9.16)** is newer and faster. **Original (310.8.0)** is slower and slightly stronger. Both are in the same file |
| Passes | Runs DLSS 5 up to 4 times on each frame, for a stronger look |
| Strength | Mix between the original picture (0) and the DLSS 5 result (1) |
| Intensity | How hard the model works |
| Style | Default, Natural or Cinematic |
| Colour | Colour of the result, from greyscale to full |
| Local Structure / Local Tone | Added detail / lighting changes |
| Auto Mask, Skin Structure | NVIDIA's settings for people. Skin Structure made no difference in tests |
| Motion Estimation | Keeps detail steady between frames. Off is slightly faster |
| Protect Highlights | Keeps the original picture in very bright areas |
| Linear Light Project | Only for 32-bit projects with a compositing gamma of 1.0 |

**Passes:** 2 adds clearly more texture, 3 is heavy and stylised, and 4 can make skin blotchy. It is faster than stacking
the effect, but Strength, Colour and Protect Highlights apply once at the end. Stack separate effects if you want
different settings for each pass. Each extra pass uses about 270 MB of GPU memory at 1080p, or 700 MB at 4K, per clip.

## Speed

Time per frame on the RTX 5070 Laptop GPU in 8-bit projects, not counting decoding and encoding:

| Resolution | 1 pass | 2 passes | 3 passes | 4 passes | Original model, 1 pass |
|---|---|---|---|---|---|
| 1920x1080 | 10 ms | 17 ms | 25 ms | 33 ms | 15 ms |
| 2560x1440 | 17 ms | 30 ms | 44 ms | 55 ms | 25 ms |
| 3840x2160 | 40 ms | 67 ms | 93 ms | 120 ms | 57 ms |

## What has been tested

- **In VEGAS Pro 2026, driver 621.47:** short clips in 8-bit projects, with 1 to 4 passes at 1080p and 1 to 2 at 4K. The
  previous version also worked in a 4K 32-bit (video levels) project and as a Video Output FX.
- **Outside VEGAS, in a small test program:** both models, 1 to 4 passes, up to 4K, in 8, 16 and 32-bit.
- **Not tested:** long renders, 32-bit (full range) projects, other GPUs, other VEGAS versions, and other hosts such as
  DaVinci Resolve.

Reports are welcome. Please include your GPU, driver, VEGAS version and the log.

## If it does not work

- **It looks wrong or missing:** set **View** to **Final** and **Strength** to 1.
- **It is very slow:** GPU memory may be full. Lower **Passes** or the preview quality.
- **Anything else:** the reason is in the log. Paste `%TEMP%\dlss5-for-vegas-pro.log` into the File Explorer address bar.

| Log message | Fix |
|---|---|
| `nvngx_dlssnr.dll is missing` | Repeat step 2 and check the folder |
| `the NVIDIA driver could not start DLSS 5` | Update the driver, then check the GPU and the file's hash |
| `motion estimation unavailable` | The effect still works, but detail may flicker more |

Restart VEGAS after fixing a problem. To uninstall, close VEGAS and delete the `DLSS5ForVegasPro.ofx.bundle` folder.

## Build

You need Visual Studio 2022 or its Build Tools, with C++ and a Windows SDK. Run `get-sdk.bat` to download the public
NVIDIA and OpenFX headers, then `build.bat`. The plugin is written to `build\DLSS5ForVegasPro.ofx.bundle`.

To test without VEGAS, copy `nvngx_dlssnr.dll` into the built bundle's `runtime` folder, then run this with a 1080p clip
at least 6 seconds long. It needs Python 3 and FFmpeg.

```
python tests\hosttest.py build\DLSS5ForVegasPro.ofx.bundle\Contents\Win64\DLSS5ForVegasPro.ofx clip.mp4
```

NVIDIA has no public DirectX 12 guide for DLSS 5 yet. The plugin uses the driver's normal NGX entry points with
parameter names NVIDIA has not documented for this use, so a future driver or DLL could break it.

## Licence

The plugin's own code is under the [MIT licence](LICENSE). NVIDIA's files and headers are not covered by it. See
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

NVIDIA, GeForce, RTX and DLSS are trademarks of NVIDIA Corporation. VEGAS Pro is a trademark of its owner.
