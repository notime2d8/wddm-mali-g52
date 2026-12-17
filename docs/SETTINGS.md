# Settings

Every switch the driver reads. All are `REG_DWORD`. A value that is not
there means the default. Other docs link here instead of repeating this.

## Where they live

| Key | Path | Read |
|---|---|---|
| Device Parameters | `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters` | at adapter start, unless the table says otherwise |
| Parameters | `HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters` | once, in DriverEntry: a change needs a full reboot |

The subkey `Device Parameters\maliwddm` holds the driver's trace values
(`Hpd_*`, `Tdr<n>_*`, `Fail_*`, `Probe2000\Wd_*` and so on). It is for
reading. A setting written there has no effect.

Example:

```
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters" /v HdmiHpd /t REG_DWORD /d 3 /f
```

To go back to the default, delete the value (`reg delete ... /v HdmiHpd /f`).

## Device Parameters

### User-mode driver

Read at each adapter query (new processes see a change, no reboot) unless
noted. Details in [D3D11-UMD.md](D3D11-UMD.md).

| Name | Default | Meaning |
|---|---|---|
| `UmdDdi` | 101 | 100: D3D10.0 DDI, feature level 10_0. 101: D3D10.1 DDI, 10_1. 110 and 111 are defined but not implemented (treated as 101). |
| `UmdFeatureLevel` | 0xa000 | Passed to the UMD; not used by it. |
| `UmdDxgi12` | 0 | Reserved for the DXGI 1.2 DDI; not used. |
| `UmdMsaa` | 1 | Multisample answers. 0: none. 1: only in msedge.exe, chrome.exe, msedgewebview2.exe, d3dprobe.exe. 2: every process. 4 and 5 act as 1 and 2. Reboot to change. |
| `UmdRedirect` | 3 at WDDM 2.x, 2 at 1.3 | DXGI redirection. 1: no process (a D3D11 window then shows nothing). 2: the browsers above and vlc.exe, by name. 3: every process. See [EDGE-PRESENT.md](EDGE-PRESENT.md). The files `C:\mali\noredirect` and `C:\mali\redirect` override it. |
| `UmdReportFL11` | 1 | 1: feature level 11_0 for every process except dwm.exe, logonui.exe and consent.exe (2859); only Chromium's GPU process, VLC, Moonlight and `D3D10UMD_FL11=1` programs also get the video DDI. `D3D10UMD_FL11=0` per program: 10_1. 0: 10_x everywhere. See [CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md). |
| `UmdCopyOnGpu` | 1 | Texture copies on the GPU. 0: on the CPU. |
| `UmdReadbackOneCopy` | 1 | A read-back present copies the frame once. |
| `UmdMergeSubmit` | 1 | A batch's vertex/tiler and fragment chains go out as one render. |
| `UmdCopyBatch` | 1 | A GPU copy becomes a draw in the open batch, with no flush. |

The last four reach running processes within about a second.

### Video decode

A change needs a full restart. Details in
[VIDEO-DECODE.md](VIDEO-DECODE.md).

| Name | Default | Meaning |
|---|---|---|
| `UmdVideo` | 2 | 0: off. 1: D3D11.1 interface and a video device with no profiles in mpv, ffmpeg, ffplay, ffprobe, vlc, vdectest, d3dprobe. 2: as 1, with the decoder's profiles when `\\.\VDPU383` opens. 3: as 2 in every process except dwm, logonui, consent. Above 3 counts as 0. |
| `UmdVideoCodecs` | 0 | Profiles offered, bit 0 H.264, 1 HEVC Main, 2 VP9 profile 0, 3 AV1 Main, 4 HEVC Main 10 (P010 out; the GPU unpacks the decoder's NV15). 0: all five. 1: H.264 only. 0xF: all but Main 10. Read only with `UmdVideo` set. |
| `UmdAv1Synth` | 0 | AV1 tile wrapping. 0: one OBU_TILE_GROUP. 1: an OBU_FRAME with a 16-byte zero frame header. |
| `UmdVp9Mpp` | 0 | VP9 frame contexts. 0: as the spec says. 1: reset all four on intra frames (as MPP). 2: write the adapted context (as MPP). 3: both. |
| `UmdVideoZeroCopy` | 1 | The decoder writes into the application's texture. 0: copy every picture. |
| `UmdVideoKmd` | 1 | The decoder's calls go through maliwddm ([CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md), C2): no process opens `\\.\VDPU383`. 0: the UMD opens it itself, which needs vdpu383.sys's `UserAccess`. |

The decoder driver `vdpu383.sys` (woa-rockchip) has its own key,
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP0383\0\Device Parameters`:
`UserAccess` 0 (leave it: players go through maliwddm; 1: desktop processes
may open `\\.\VDPU383`, 2: also low-integrity and app-container processes,
both test boards only, with `UmdVideoKmd` 0) and `Iommu` 1 (the maliwddm
path needs it).

### Display

Read at adapter start. Details in [HDMI-HPD.md](HDMI-HPD.md),
[DISPLAY-MODES.md](DISPLAY-MODES.md) and [DUAL-DISPLAY.md](DUAL-DISPLAY.md).

| Name | Default | Meaning |
|---|---|---|
| `ScanOut` | 1 | The VOP2 reads primaries directly. 0: every frame is copied into the firmware framebuffer. |
| `DirectFlip` | 0 | 1: DirectFlip. DWM may show an application's full-screen flip-model buffer itself instead of composing it: the KMD reports `SupportDirectFlip` and a DirectFlip segment, enters the UMD's `MW_ALLOC_SCANOUT` buffers in scan-out slots of their own (RGBA through the window's RB_SWAP bit), and dwm.exe gets the D3D11.1 interface so that it can ask `CheckDirectFlipSupport`. Read at the start; takes a restart. Trace: `DirectFlipAtStart` (bit 0 the setting, bits 4-5 the `DirectFlipParts` in force), `T_DirectFlip`, `T_DfMaps`, `T_DfNoSlot`, `T_FlipsDirect`, `T_DfRgbaFlips`. Since 7.11.47.2800 (dflip_calc.h): only buffers of a screen's size take a slot when they become resident (`T_DfSkipSize` counts the others); a buffer DWM flips to that has no slot gets one at that flip, from the copy thread, before anything is copied (`T_DfLateMaps`, then `T_DfLateFlips` when the window goes onto it); with every slot taken, the least recently flipped buffer no window is on gives its slot up (`T_DfEvicts`). `T_DfMapWhy` is the last refusal at entry (1 not a screen's size, 2 too big, 3 a pitch the window cannot read, 4 every slot busy, 5 out of page tables); `T_DfFlipWhy` the last direct flip the window did not go onto at once (bits 0-7 the reason as in `T_CopyWhy*`: 1 scan-out off, 2 no slot address, 3 rotated, 4 another size, 8 window busy, 9 invisible; bit 8 `MW_ALLOC_SCANOUT`, bit 9 resident, bit 10 a slot address), with `T_DfFlipFlags`, `T_DfFlipWH`, `T_DfFlipPitch`. |
| `DirectFlipCopyMs` | 250 | With `DirectFlip` = 1 only: a direct flip the display controller still cannot show is copied by the CPU at most once per this many ms (`T_DfCopies`); the flips between are reported done with the picture before them on the screen (`T_DfCopyDrops`). 0 copies every one, as up to 7.11.47.2799 (33 MB a frame at 4K, 43-130 ms each; the 4K TV run hung the whole system). At most 10000. Read with `DirectFlip`, at the start. |
| `DirectFlipParts` | 3 | With `DirectFlip` = 1 only: what dxgkrnl is told. Bit 0: `DXGK_DRIVERCAPS.SupportDirectFlip` (the runtime then makes flip-model swap chain buffers as shared managed primaries); bit 1: the segment's DirectFlip flag. The UMD side (`MW_UMD_ADAPTER_INFO.DirectFlip`, `MW_ALLOC_SCANOUT` slots) stays on whatever this says, so 1 and 2 split the two for an A/B in one boot each. Read with `DirectFlip`, at the start; takes a restart. Trace: `DirectFlipAtStart`. |
| `ScanFaultRetry` | 0 | An IOMMU fault turns scan-out off, and every flip after it is copied. 0: for the rest of the start, as before. 1 to 600: on again once no fault has been seen for that many seconds, at most 3 times per start (switching it by hand with `m5test scan` cancels a pending retry). Trace: `ScanFaultRetry` (the seconds, at start), `Scan_AutoOff` and `Scan_FaultAddr` (each turn-off, with or without the setting), `Scan_Retries`, and `T_ScanFaultRetry`, `T_ScanRetries` in `m5test perf`. Not run on a board. |
| `ScaledModes` | 1 | Below `HdmiHpd` 3: smaller source modes, upscaled by the VOP2. 0: the firmware's size only. |
| `RotateFlips` | 0 | At 180 degrees, the driver also rotates flips of the screen's own size. |
| `PanelRotation` | unset | On a DSI panel boot: the path rotation, in counter-clockwise degrees (0, 90, 180, 270), that shows the panel the right way up. Unset: the firmware's `GPU0.PROT`, if it has one (edk2's clockwise panel angle; 270 there is 90 here). 0: no policy, as before. Never applies to HDMI. |
| `PanelRotationLock` | 1 | With `PanelRotation`: 0 all four rotations, Windows picks (identity, as before). 1 upright only until Windows has committed it once, then all four. 2 upright and upright + 180 only. 3 upright only. |
| `PanelRotationSeen` | 0 | Written by the driver: 1 once Windows committed upright under lock 1. Delete it to have the next boot come up upright again. |
| `HdmiHpd` | 3 (also on a DSI panel boot since 7.11.39; 0 there before) | 0: nothing. 1: poll HPD and read the EDID, trace only. 2: report plug, unplug and the EDID to Windows, no mode set. 3: the driver's own HDMI mode set and HDMI audio. A value set by hand wins over the boot default. |
| `HdmiHpdSource` | 0 | HPD bit. 0: `IOC_HDMI_HPD_STATUS` bit 3. 1: bit 6. 2: the GPIO4_PC1 pad. |
| `HdmiHpdPollMs` | 200 | HPD poll period, 50 to 2000. |
| `HdmiHpdDebounceMs` | 1000 | A level counts after holding this long, 300 to 10000. |
| `HdmiAudio` | 1 | 0: no audio setup after a mode set. |
| `HdmiAudioJack` | 1 | Tell csaudiork3x whether HDMI can carry audio (a monitor with HDMI audio, driven), so Windows marks the HDMI endpoint unplugged or active (audjack.c, [HDMI-HPD.md](HDMI-HPD.md)). Needs the matching csaudiork3x; an older one ignores it. 0: send nothing. |
| `HdmiDiag` | 0 | 1: VP0 colour bars after the mode set. 2: eight bars and a white frame in the driver's framebuffer. |
| `HdmiExclusive` | 1 | Level 3 on a DSI boot: the panel is reported gone while HDMI is connected. 0: report both (HDMI stays black with one source). Ignored with `HdmiExtend` 1 and next to DisplayPort (`Dp_Panel` 1). |
| `HdmiDefault60` | 1 | Level 3: the preferred mode is the largest size at the rate nearest 60 Hz. 0: the monitor's preferred timing. |
| `HdmiExtend` | 0 | 1, on a DSI boot with `HdmiHpd` 3 set by hand: panel and HDMI as an extended desktop. Not run on a board. |
| `HdmiExtendPort` | 0 | The port the panel moves to while both outputs are in use: 1 (VP1) or 2 (VP2). 0: the known panel's own, VP2 for the TaishanPi 3M's 800x1280, VP1 for the RG Vita Pro's 1080x1920 ([DUAL-DISPLAY.md](DUAL-DISPLAY.md)). |
| `HdmiMaxPixels` | 8294400 (3840x2160) | Size of the level 3 framebuffer; larger modes are not offered. 1280x720 to 4096x2304. When that much contiguous memory is not there at start, 2560x1600 (`Hpd_ReserveFellBack`). |
| `HdmiScrambling` | 1 | Level 3: modes above 340 MHz TMDS (up to 600) with HDMI 2.0 scrambling, for a sink whose EDID has SCDC. 0: nothing above 340 MHz. |
| `HdmiYuv420` | 1 | Level 3: YCbCr 4:2:0 for the CTA modes a sink takes only that way (its 4:2:0 Video Data Block) or not as RGB within its TMDS limit (its 4:2:0 Capability Map), at most 340 MHz TMDS: 4K at 50 and 60 Hz (297 MHz) on a TV whose input is in its standard HDMI format. 1: offered in Settings, never the default (a monitor with no saved arrangement starts in RGB). 2: may also be the default. 0: none. Not run on a board ([DISPLAY-MODES.md](DISPLAY-MODES.md)). |
| `HdmiWinEdid` | 1 | Level 3: when the HDMI mode list has modes beyond what the EDID says as RGB (4:2:0, or above 340 MHz), Windows reads a copy of the EDID that admits them: range limits raised to cover them, a 4:2:0 Video Data Block as an ordinary one, and (with `HdmiYuv420` 1) a 4:2:0-only preferred timing replaced by the RGB one of that size. Without it Windows never lists those refresh rates (4K at 50/60 Hz on a TV in its standard HDMI format). The driver itself always uses the EDID as read. 0: Windows reads the EDID as read. Trace `Hpd_WinEdid`. |
| `UsbcDp` | 1 | With `HdmiHpd` 3: a monitor on USB-C (DisplayPort Alt Mode) as a display, when the firmware has entered the mode (the RG Vita Pro's always does). 0 turns it off. On by default since 7.11.47.2768. [USBC-DP.md](USBC-DP.md). |
| `PanelPort` | unset | The video port the firmware lit the panel on. Unset: read from `MIPI0_IF_CTRL` once at start (trace `Panel_IfCtrl`, `Panel_Home`). 0: take VP0 without reading (every firmware before the Vita Pro's `PanelVp1` images). 1 or 2: take that port, Esmart1. [DUAL-DISPLAY.md](DUAL-DISPLAY.md), "The panel at home on VP1". |
| `PanelLayerSel` | unset | Test aid, only with the panel at home on VP1 or VP2: written to that port's `OVL_LAYER_SEL` at start (the firmware writes 0xfff2). |
| `DpMaxPixels` | 4096000 (2560x1600) | `UsbcDp`: size of DisplayPort's framebuffer; larger modes are not offered. Only DisplayPort on VP0 (the panel at home on VP1) goes past 2560x1600: 8294400 (3840x2160) lets 4K at 30 Hz through on two HBR2 lanes (297 MHz = GPLL / 4), for 17 MB more contiguous memory. Up to 4096x2304; 2560x1600 when that much is not there at start (`Dp_Reserve`). Not run on a board. |
| `DpClockTolPpm` | 5000 | DisplayPort on VP0 (`UsbcDp` on a boot with the panel at home on VP1): how far a GPLL or CPLL divider's clock may be from a mode's for the mode to be offered, in parts per million, at most 50000. |
| `DpAudio` | 1 | Sound on the DisplayPort link (since 7.11.47.2761): 1 to a monitor whose EDID declares basic audio, 2 to any monitor, 0 never. Needs firmware that clocks `spdif_tx3` (edk2-rk3576 `PcdDpAudioPreset`) and the woa-rk3576 audio drivers with the "dp" endpoint; without that clock nothing is written. Trace: `Dp_Audio` (0 the setting, 1 no clock, 2 the sink declares no audio, 3 on). Not run on a board. |
| `TripleDisplay` | 0 | 1, with `UsbcDp` on a boot with the panel at home on VP1 and a monitor on HDMI at start: the panel, HDMI and DisplayPort as three displays (three targets, three sources). DisplayPort is then on VP2 through Esmart2, with a GPLL or CPLL divider for its clock (`DpClockTolPpm`), and offers at most 1920x1080 and 150 MHz, the port's limits (60 Hz is GPLL / 8 = 148.5 MHz). Decided once at start: without a monitor on HDMI then, the panel and DisplayPort are the two displays `UsbcDp` alone gives. Rotation stays source 0's. Trace: `Tri_Setting`, `Tri_Why` (0 on, 1 the setting, 2 `UsbcDp` off, 3 not a level 3 panel boot, 4 the panel is not on VP1, 5 no framebuffer, 6 nothing on HDMI at start, 7 no alt mode or sink), `Tri_On`, `Dp_Vp` 2, `Dp_LbMode`, `Dp_Clksel147`, `Tri_IsSup`, `Dual_Bind2`, `Per3_*`. Not run on a board. |
| `UsbcDpHdmi` | 1 | On a panel boot where `UsbcDp` puts DisplayPort next to the panel (`Dp_Panel` 1) and the panel is at home on VP1 or VP2: HDMI is a child too (child 2; the panel 0, DisplayPort 1) and its HPD is polled, so a TV plugged in after start becomes the second display next to the panel. HDMI and DisplayPort share VP0 and take turns: 1 the one plugged first keeps it and the other waits (reported disconnected) until it is unplugged; 2 HDMI takes VP0 from DisplayPort when plugged; 3 DisplayPort takes it from HDMI. 0: HDMI is not offered next to DisplayPort, as before 7.11.47.2795. Trace: `Hdx_Setting`, `Hdx_Why`, `Hdx_On`, `Hdx_Owner`, `Hdx_Held`, `Hdx_Handover` ([HDMI-HPD.md](HDMI-HPD.md#hdmi-next-to-usb-c-displayport)). Not run on hardware. |
| `UsbcDpHotPlug` | 1 | With `UsbcDp`: follow the firmware's DisplayPort hot-plug state (UEFI variable `VitaProUsbCDpState`, read once a second), so a monitor plugged in, turned over or swapped after start is picked up: the link is parked, the old monitor reported gone and the new one read. Does nothing unless the firmware option is on (UEFI variable `VitaProUsbcDpHotPlug` = 1, read at power-on; off by default). 0: never. Trace `Dp_HotPlug`, `Dp_Wait`, `Dp_FwGen`, `Dp_FwCc`, `Dp_FwChanges`, `Dp_FwFails`, `Dp_Present`. Not run on hardware. |

### GPU clock, temperature, scheduling

Read at adapter start. Details in [PERF.md](PERF.md) and
[PERFDATA.md](PERFDATA.md).

| Name | Default | Meaning |
|---|---|---|
| `GpuClkHigh` | not set: 1 if the firmware reports the GPU rail at 775 mV or more, else 0 | 0: never above 600 MHz. 1: mainline operating points (702 MHz allowed). 2: the vendor's voltages for each level. |
| `GpuRailUv` | 0 | The rail in microvolts, measured another way (550000 to 900000). With a firmware reading too, the lower wins. It never turns `GpuClkHigh` on. |
| `GpuClk` | 0 | The stored start clock, `(parent << 8) \| divider`, written by `m5test clk <p> <d> keep`. 0: 702 MHz with `GpuClkHigh` on, else 594 MHz. |
| `GpuClkRestoreHoldSec` | 0 (90 s) | Seconds below 75 C before the clock comes back after a thermal drop, at most 3600. |
| `PerfTemp` | 0 | 1: `m5test prof` reads the temperature sensors even when the guard has not mapped them. |
| `PerfData` | 1 | 0: do not answer Task Manager's temperature and clock queries (WDDM 2.x). |
| `TimeSlice` | 0 | Time slice in ms with soft-stop preemption, at most 1000. 0: preempt only between DMA buffers. |
| `PollMs` | 1 | Job status poll period while work is in flight, 1 to 50. |
| `VsyncTimer` | 1 | The emulated vsync keeps the mode's own refresh period on a high-resolution timer. 0: a 16 ms timer, as before 2026-11-28. |
| `PreemptAnswer` | 1 | 0: ignore node-0 preemption requests at `TimeSlice` 0. For A/B tests only; it causes TDRs. |
| `JobSlotOverlap` | 1 | Two job slots at once ([PERF.md](PERF.md#two-job-slots), since 7.11.47.2774). 0: one chain at a time, as before. 1: a vertex/tiler chain the UMD marked independent may start beside an earlier submission's fragment chain (no UMD marks chains yet, so this acts as 0). 2: as 1, and unmarked chains of different devices; for tests. Above 2 counts as 2. Shape 1 (`Wddm2Shape` 1, GpuMmu) always runs one chain at a time. |

## Parameters (service key)

Read once per boot. Details in [WDDM2.md](WDDM2.md).

| Name | Default | Meaning |
|---|---|---|
| `WddmProbe` | not set (WDDM 2.0) | 0x1300: force WDDM 1.3. 0x2000 to 0x3100: a one-shot probe at that version (0x2400 is the Task Manager probe). The driver deletes it when a probe falls back. |
| `WddmProbeKeep` | 0 | 1: no fallback for a probe. |
| `Wddm2Shape` | 1 (set by the INF; 0 when the value is missing) | 0: physical mode with a copy paging node. 1: also GpuMmu caps and DDIs: per-process address spaces on AS1-AS7, a GPU fault stops only its program; needs the `mesa-vita` user-mode drivers ([WDDM2.md](WDDM2.md#101-the-p3-gates)). The INF does not overwrite a value already there. |
| `Wddm2VirtualOnly` | 0 | Shape 1 only. 1: refuse the contexts of the physical-mode user drivers (Direct3D, OpenGL, Vulkan) at creation, so they fail there and not with a page fault at every submission. System and GDI contexts are kept. |
| `Wddm2Budget` | 1 | 0: no segment budget group or application-target flags. |
| `Wddm2LocalBudget` | 1 | 0: the segment goes in the non-local budget group (bugcheck 0x7E). |
| `Wddm2PowerDdis` | 1 | 0: leave out CalibrateGpuClock and SetStablePowerState (dxgkrnl refuses the start). |
| `Wddm2RotOffset` | 1 | 0: leave out rotation Offset0 (bugcheck 0x113 or 0x1C). |
| `Wddm2AcquireHandle` | 1 | 0: use DxgkCbGetHandleData (black screen at 2.0). |
| `PagingMarker` | 1 | An 8-byte marker in paging DMA buffers at 2.x. 0: off. |
| `ProbeWatchdog` | 0 | 1: run the watchdog at 1.3 too (it always runs at 2.x). |
| `ProbeUart` | 0 | 1: one watchdog line a second on the UART. |
| `ProbeUartBase` | 0x2AD40000 | The UART's physical base. |
| `ProbeJournalMax` | not set | Lowers the journal limit (400 events, 1500 on a probe; never above 1500). |

`GpuMmuPtSegment` is obsolete. Shape 1 puts its page tables in system memory.

The `Wddm2*` and `PagingMarker` switches exist to bisect
a failing start; leave them at their defaults.

The driver writes these itself; do not set them: `WddmProbeArmed`,
`WddmProbeConfirmed`, `WddmProbeFellBack`, `WddmProbeFellBackBuild`,
`WddmProbeFellBackBoot`, `WddmProbeFellBackReason`, `WddmProbeStage`,
`WddmProbeHardMisses`, `WddmProbeSoftMisses`, `WddmProbeLastMiss`,
`WddmProbeBackBoots` (boots at 1.3 since a fallback or the last retry),
`WddmProbeRetries` (retries of 2.0 after a fallback that failed; see
[WDDM2.md](WDDM2.md#the-fallback)), `WddmProbeArmFailed`, `WddmProbeUnknown`, `ProbeBoots`, and the journal
under `Services\maliwddm\Probe\Boot<n>`.

## Set by the INF

`HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Scheduler`,
`EnablePreemption` = 0. The INF also writes the UMD and OpenGL ICD names
(`UserModeDriverName`, `OpenGLDriverName` and their `Wow` forms) in the
adapter's key.

## Environment and files

For CI and debugging. When the kernel driver answers, the `D3D10UMD_UMD*`
variables are not read.

| Name | Meaning |
|---|---|
| `D3D10UMD_UMDDDI`, `D3D10UMD_UMDMSAA`, `D3D10UMD_UMDVIDEO`, `D3D10UMD_UMDFL11` | Stand-ins for the settings above when no kernel driver answers (CI). |
| `D3D10UMD_COPYBATCH` | Per-process override of `UmdCopyBatch`. |
| `D3D10UMD_VDEC_FAKE=1` | Build the decoder's register file and write a known pattern instead of decoding. |
| `D3D10UMD_VDEC_REGLOG=<file>` | Log every register file built. |
| `D3D10UMD_VDEC_ZEROCOPY=0` | Force the video copy path. |
| `D3D10UMD_VDEC_PATH` | `direct`: open `\\.\VDPU383` and not maliwddm; `kmd`: maliwddm only. Unset: maliwddm, else the device. |
| `D3D10UMD_NV12_ALIAS=0` | NV12 plane views are copies of the texture, not aliases of it. |
| `C:\mali\vdec-shared-copy` | Shared decoder textures (Chromium's) are copied into, not decoded into. |
| `C:\mali\dealloc-one` | Closed allocations are freed one `pfnDeallocateCb` each instead of all in one call. Slow; to compare. |
| `C:\mali\present-readback` | A window's blt present reads the frame back on the CPU instead of copying it on the GPU ([EDGE-PRESENT.md](EDGE-PRESENT.md)). Slow; to compare. |
| `C:\mali\open-write` | Surfaces opened from another process are listed as written. Freezes the session at the first flip model present; to compare. |
| `MALIKM_FAKE=1` | No device: the shim answers every call itself ([M3.md](M3.md)). 2 also logs each call. |
| `MALIKM_TRACE=1` | The shim logs every driver call. |
| `C:\mali\log` | The UMD log directory ([EDGE-PRESENT.md](EDGE-PRESENT.md#umd-log)); a file named `off` in it stops new logs. |
