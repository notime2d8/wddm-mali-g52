# wddm-mali for the Anbernic RG Vita Pro

A Windows (WDDM) graphics driver for the Arm Mali-G52 in the Anbernic RG
Vita Pro handheld (Rockchip RK3576), with Vulkan, OpenGL, Direct3D 10/11
and hardware video decode. This is the `rg-vita-pro` branch of a fork of
[gahingwoo/wddm-mali](https://github.com/gahingwoo/wddm-mali), whose
`main` (TaishanPi 3M, ROCK 4D, CM5-IO) it follows; read upstream's
README for the driver's design and the other boards.

> **Unofficial, test quality.** Needs Windows 11 23H2 ARM64 with test
> signing on. Neither Anbernic nor the upstream project supports it.

The Vita Pro needs four parts:

| Part | Where |
| --- | --- |
| UEFI firmware | [notime2d8/edk2-rk3576](https://github.com/notime2d8/edk2-rk3576/tree/rg-vita-pro) |
| Windows drivers: input, sound, storage, power, sensors, VitaControl | [notime2d8/woa-rk3576](https://github.com/notime2d8/woa-rk3576/tree/rg-vita-pro) |
| This graphics driver | this branch |
| RTL8852BE Wi-Fi driver | [notime2d8/rtw89-win](https://github.com/notime2d8/rtw89-win/tree/rg-vita-pro) |

## What it adds for the Vita Pro

**Displays.** The 1080x1920 DSI panel on VP1, mounted sideways, shown
upright with Windows' own rotation; HDMI next to it (hot-plug, extended
desktop, 4K60 as YCbCr 4:2:0, HDMI audio and its jack state for the
sound driver); DisplayPort over USB-C (Alt Mode from the firmware) as a
second screen with DisplayPort audio; screens attached after boot.

**Kernel driver.** WDDM 2.0 with GpuMmu by default (`Wddm2Shape` 1):
each process gets its own GPU address space, so a GPU fault stops only
its program; physical mode stays as an option. WDDM 2.0 retries after a
fallback to 1.3; DirectFlip (`DirectFlip`) with slots for flipped
buffers; a 2 GB GPU segment; two job slots at once (in shape 1 only for
one program's own chains); Mali timestamps for timer queries; GPU busy
time for the CPU/GPU frequency driver (load scaling, 300-900 MHz); no
DisplayPort AUX traffic while the display is off.

**Vulkan.** PanVK (Bifrost v7, not conformant) at Vulkan 1.4 with
geometry and tessellation shaders and transform feedback, for ARM64, x64
and 32-bit x86 programs (the x86 driver compiles shaders in a native
ARM64 helper); DXVK games and FurMark run; ARMSX2 (PS2) uses it.

**OpenGL.** Panfrost at OpenGL 3.3 core with geometry shaders, presenting
through DXGI; Zink (OpenGL on Vulkan) per program as an option.

**Direct3D 10/11.** Feature level 11_0 for every program but the
desktop: compute, hull and domain shaders (tessellation), multisampling,
indirect draws, pipeline statistics; cheap draws in emulated x86 and x64
programs; fewer and cheaper submissions for dwm.exe.

**Video.** VDPU383 decode of H.264, HEVC (Main 10 with P010 out), VP9 and
AV1 through D3D11 video, zero copy, in VLC, Moonlight, Edge and Chrome;
4K 10-bit HEVC through NV15.

Switches: [docs/SETTINGS.md](docs/SETTINGS.md). Per-program settings
live in `HKLM\SOFTWARE\VitaMali\Graphics\Apps\<program>.exe`; the VitaControl app
in woa-rk3576 sets them.

## Building

The kernel driver and tools build as upstream's do (`drivers/maliwddm`,
[docs/](docs/README.md)). The user-mode drivers come from Mesa with the
[mesa-vita](mesa-vita/) series. Host tests: `make -C tests/<name>-host run`.

## Credits and licence

All credit for the driver goes to Ga Hing Woo
([gahingwoo](https://github.com/gahingwoo)) and the wddm-mali
contributors; this branch adds the RG Vita Pro on top. Mesa, PanVK and
Panfrost are the Mesa project's work. Licences as upstream:
[LICENSE](LICENSE); the Mesa patches keep Mesa's.
