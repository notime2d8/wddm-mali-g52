# Display resolutions and refresh rates

Two ways to offer more than one mode:

- `HdmiHpd` 3 (the default on an HDMI boot): real HDMI modes at every
  refresh rate the EDID lists. Works on the board (JLCLab (LCKFB) TaishanPi 3M, AOC
  Q27B3S2: 2560x1440 at 60 and 75 Hz, kept across a reboot, hot-plug and
  the 15 s revert work).
- Below level 3 and on the DSI panel: smaller source modes scaled up by
  the VOP2 window (`ScaledModes`), at the firmware's timing.

Code: `drivers/maliwddm/scale.h` (source mode list and window arithmetic,
`tests/modes-host`), `hdmi_calc.h` (`MwHdmiModes`, `tests/hdmi-host`),
`display.c`, `hpd.c`, `scanout.c`, `command.c`. Settings: see
[SETTINGS.md](SETTINGS.md). HDMI trace values:
[HDMI-HPD.md](HDMI-HPD.md).

## Real modes at HdmiHpd 3

The EDID comes from `hpd.c`'s DDC read and is re-read on every plug.
Offered, in this order:

1. Detailed timings: base block, CTA-861 and DisplayID extensions (type I
   and VII, where 120 and 144 Hz modes usually are).
2. CTA-861 VICs: every progressive VIC up to 340 MHz (594 MHz 4K with
   scrambling), each 24, 30, 60 or
   120 Hz VIC also at its 1000/1001 rate; with `HdmiYuv420`, the VICs of
   the YCbCr 4:2:0 Video Data Block, and those of the 4:2:0 Capability
   Map that do not fit as RGB, as 4:2:0 (below).
3. Standard timings: the VESA DMT timing of that size and rate, else CVT
   reduced blanking, only when the EDID has a range limits descriptor and
   the mode is inside it.
4. Established timings (DMT).
5. 1920x1080@60 and 1280x720@60.

On an HDMI boot the firmware's own timing comes first for the monitor it
lit. Modes are dropped unless:

| Limit | Value | Why |
|---|---|---|
| TMDS clock | at most 340 MHz; up to 600 MHz with HDMI 2.0 scrambling | above 340 only for a sink whose HF-VSDB or HF-SCDB has SCDC_Present and a higher Max_TMDS_Character_Rate, and `HdmiScrambling` on; a 4:2:0 mode's TMDS clock is half its pixel clock and never above 340 |
| Sink TMDS clock | the HDMI VSDB's Max_TMDS_Clock, when given | older HDMI 1.x sinks |
| PHY | `MwRopllFor` finds a ROPLL setting | table, else calculated |
| Width | multiple of 4 | VOP2 widens other widths past the primary |
| Size | within VP0 (4096x2304) and `HdmiMaxPixels` (3840x2160) | the reserved framebuffer; 4096x2160 (VICs 98 to 102) only with `HdmiMaxPixels` 8847360, and then it is the default on a TV that lists it |
| Scan | progressive | |

Two entries of the same size within 0.05% in refresh rate count as one
(59.998 and 60 Hz are one; 59.94 and 60 are two).

Windows gets one target mode per timing and one source mode per size: a
size is one entry under Display resolution and several under Advanced
display > Choose a refresh rate. The primary's refresh rate is the
committed target's, so DWM flips at 75 Hz in a 75 Hz mode.

### Default: the largest size at 60 Hz

The mode marked preferred (what Windows takes for a monitor with no saved
arrangement) is the largest size in the list, at the rate closest to 60 Hz
that size has (60.000 before 59.94; 75 Hz only when nothing is nearer 60).
Of two sizes with the same area, the one listed first. Nothing else moves.
A saved arrangement (a rate picked in Settings) still wins. `HdmiDefault60`
0 gives the monitor's own preferred timing first. Trace: `Hpd_Default60`,
`Edid_M00`/`Edid_R00` (the default's size and refresh in 1/100 Hz).

To see the default on a board that has a saved arrangement, back it up
and clear it as administrator, then restart:

    reg export "HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers" gfx-backup.reg
    reg delete "HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration" /f
    reg delete "HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Connectivity" /f

### 4K at 60 Hz

What it takes, and where each part stands (December 10, 2026):

| Part | 4K60 RGB (594 MHz TMDS) | 4K60 YCbCr 4:2:0 (297 MHz TMDS) |
|---|---|---|
| VP0 | 4096x2304, two pixels a clock, dclk 594 MHz (dclk_core 297): within the firmware's 600 MHz and mainline's `VOP2_MAX_DCLK_RATE` | `OUT_MODE` 14, `POST_DSP_OUT_R2Y`, `PRE_DITHER_DOWN`, `IF_CTRL` `DCLK_SEL_OUT`, `CLK_CTRL` 4 (dclk 297, dclk_out / 2), overlay `YUV_MODE`, Esmart0 R2Y BT.709 limited, background YCbCr black, as mainline `rk3576_set_intf_mux` |
| Pixel clock | the HDPTX PHY's (`CLKSEL_CON147` bit 11), as for every HDMI mode | the same, at 297 MHz |
| PHY | the ROPLL table's 5940000 entry, lanes at the 1/40 clock ratio | the 2970000 entry (4K30's), 1/10 |
| Controller | SCDC TMDS_Config and `SCRAMB_CONFIG0`, re-checked every 2 s | `VO0_GRF_SOC_CON8` colour format 3, AVI Y = 3, C = BT.709, VIC 97 |
| Sink | HF-VSDB with SCDC_Present and a Max_TMDS_Character_Rate of 600 MHz, VIC 97 in the Video Data Block | VIC 97 in the 4:2:0 Video Data Block, or in the Capability Map |
| Framebuffer | 3840x2160x4 = 33 MB (`Hpd_Reserve` 33177600), a 36 MB scan-out slot, as 4K30 | the same |
| Run | scrambling ran at 1440p100 on the TaishanPi 3M (same SoC); 594 MHz never | not run |

On the Vita with a Hisense 4K TV (December 10) the list stopped at 4K30:
`Hpd_Scrambling` 1, 25 modes, the first 4K30 at 297 MHz. With scrambling
on and VIC 97 at 600 MHz the list would have had 4K60 and made it the
default, so the TV said one of: no SCDC_Present, a Max_TMDS_Character_Rate
of 340 MHz or less, or 4K60 for 4:2:0 only. That is what a TV input in its
standard HDMI format says (Hisense: HDMI 2.0 format "Standard"; "Enhanced"
lists 4K60 RGB). Not verified: that boot's trace did not keep the EDID. Now
`Edid_HfMax`, `Edid_MaxTmds`, `Edid_Y420` and `Edid_Raw` say which.

So, for such a TV:

- Input in its enhanced format: 4K60 RGB at 594 MHz, scrambled; the
  default for a TV with no saved arrangement (Windows keeps a saved one:
  pick 60 Hz under Advanced display).
- Standard format: 4K60, 59.94 and 50 Hz as 4:2:0 (`HdmiYuv420` 1), only
  from Settings > Display > Advanced display > Choose a refresh rate, under
  Windows' 15 s revert; the default stays 4K30 RGB. `HdmiYuv420` 2 makes the
  4:2:0 mode the default too, once it is known to show a picture.
  `Edid_C<i>` has bit 31 set for a 4:2:0 mode, `Mset_Yuv420` 1 when one is
  set.

On the Vita (Mali 2798/2799, December 10) the list had 4K60, 59.94 and 50
as 4:2:0 (`Edid_C21`-`23` 0x80091050/0x80090dff, `Edid_Y420` 4,
`Edid_MaxTmds` 300000, `Edid_HfMax` 0) in both the monitor and the target
mode sets, and Settings still stopped at 30 Hz, with no commit asked for.
The driver's sets do not drop them (`AddTargetModes` keeps every timing of
the pinned size; `RecommendMonitorModes` adds every entry): Windows does,
most likely (not yet shown on the device) from its own reading of the EDID
(`QueryDeviceDescriptor`): to it 4K60 is a
594 MHz RGB timing, beyond a range limits descriptor at 300 MHz and named
only in the 4:2:0 Video Data Block, and a WDDM 2.0 driver cannot say "as
4:2:0" (wire formats are WDDM 2.2+). So since 7.11.47.2801 Windows reads an
EDID that admits the list's modes (`HdmiWinEdid`, `MwEdidForWindows`,
`Hpd_WinEdid`): range limits raised just to cover them, the 4:2:0 VDB as an
ordinary VDB, and a 4:2:0-only preferred timing replaced by the RGB one so
the default stays RGB. The VSDB's Max_TMDS_Clock is left: Windows listed the
AOC's 398 MHz 1440p100 under a VSDB of 340 MHz. An EDID with nothing beyond
its own RGB limits reaches Windows unchanged. `Hpd_MonPre`, `Hpd_MonDup` and
`Hpd_MonFail` say what Windows' monitor mode set held and refused.

Text in 4:2:0 has half the colour resolution: coloured text looks soft.
4K30 RGB is sharp but the pointer moves at 30 Hz.

DisplayPort: on VP0 (the panel at home on VP1) a mode's clock must be a
GPLL or CPLL divider (`DpClockTolPpm`); 4K30 is GPLL / 4 exactly and fits
two HBR2 lanes (7.1 of 8.64 Gbit/s), but DP's framebuffer is 2560x1600
unless `DpMaxPixels` is 8294400. 1440p60 (241.5 MHz) is 1.6 % from the
nearest divider; 4K60 needs four lanes (firmware) and is out of reach.

### Failures and revert

A failed mode set (PHY or lanes do not lock) puts the previous timing back
on the wire before the commit fails (`Mset_Status` non-zero, `Mset_Restore`,
`Hpd_RestoreOk`). The firmware's timing can be set again when it is an EDID
detailed timing, a CEA-861 or a DMT timing (1080p60 for an HDMI boot with
no EDID). Windows' 15 s revert is an ordinary mode set.

## Source modes scaled by the VOP2 (ScaledModes)

Below `HdmiHpd` 3 the target has one mode, the firmware's timing, so the
monitor never resyncs and the refresh rate cannot change. `ScaledModes`
(on by default, used only when scan-out is set up) adds smaller source
modes:

1. The list (`MwSclModes`): the firmware's size, then every progressive
   size the EDID names, then common desktop sizes from 3840x2160 down.
   Kept: no larger than the screen, at most 8 times smaller (the Esmart
   upscale limit), even sizes, not below 800x600, largest first, at most
   32. A portrait screen gets the same sizes turned. The panel gets
   800x1280, 768x1280, 768x1024, 720x1280, 600x800.
2. Scaling: the firmware's size is identity. A smaller size of the same
   shape (within 1%) is stretched; another shape is
   `D3DKMDT_VPPS_ASPECTRATIOCENTEREDMAX` with black bars. Centered is done
   when asked but not offered.
3. The window: on commit, Esmart0 gets `REGION0_VIR`, `YRGB_MST`,
   `ACT_INFO` (source size), `DSP_INFO` (size on screen), `DSP_ST` (bar
   offset), `SCL_FACTOR_YRGB` (the vendor kernel's `vop3_scale_factor`)
   and `SCL_CTRL` (up mode, bicubic across, bilinear down) in one
   config-done. The framebuffer is cleared first. Only scale-up happens.
   No VOP2 register is read. Bars are VP0's background, black.
4. Frames: a primary of a listed size is scanned out like one of the
   firmware's size; anything else is copied to the top left of the
   framebuffer, which is the part the window stretches. Rotation and the
   bugcheck screen work at the source mode's size.
5. Committing the firmware's size, stopping, handing back to Basic Display
   or leaving D0 restores Esmart0 as the firmware set it.

With `ScanOut` 0 every frame is copied and smaller modes still work.

Expected values for 2560x1440: 1920x1080 gives `ACT_INFO` 0x0437077F,
`DSP_INFO` 0x059F09FF, `DSP_ST` 0, `SCL_FACTOR` 0xBFF4BFF9, `SCL_CTRL`
0x59. 1280x1024 gives `DSP_INFO` 0x059F0707 (1800x1440), `DSP_ST` 0x017C.

Trace (`Device Parameters\maliwddm`):

| Value | Meaning |
|---|---|
| `ScaledModes` | 1 if smaller modes are offered |
| `SourceModes`, `SourceMode1`, `SourceModeLast` | count, second and last (W << 16 \| H) |
| `Scl_Src`, `Scl_How` | size last set and how (0 identity, 1 centered, 2 stretched, 3 aspect kept) |
| `Scl_Dst`, `Scl_DstSt`, `Scl_Factor`, `Scl_Ctrl` | values written to `DSP_INFO` (W << 16 \| H), `DSP_ST`, `SCL_FACTOR_YRGB`, `SCL_CTRL` |
| `Scl_Applied`, `Scl_Native` | window changes; the count when last put back |
| `T_SclSrc`, `T_SclFlips` | per snapshot: scaled size now, scaled flips scanned out |
| `Fail_ScanScale`, `Fail_CommitScale`, `Fail_UpdatePathScaling` | a size or scaling refused |
| `EdidEval`, `EdidBytes`, `EdidTiming` | the firmware's EDID (from `GPU0.EDID` in the DSDT) reached Windows; the target mode is its detailed timing |

At levels 0 and 1 the HDMI child is always connected, so a monitor swapped
while Windows runs keeps the boot monitor's EDID.

## Testing

Refresh rates (HDMI boot, no `HdmiHpd` value):

1. `reg query "...\Device Parameters\maliwddm" | findstr /i "Hpd_Level Hpd_Switch Edid_"`:
   `Hpd_LevelFrom` 1, `Hpd_Level` 3, `Hpd_Switch` 1, `Edid_Modes` about 30
   on the AOC, `Edid_M00` 0x0A0005A0 with `Edid_R00` 6000.
2. Choose a refresh rate lists 60 and 75 Hz at 2560x1440 (not 100: above
   340 MHz). Pick 75: the monitor blanks about 2 s, its OSD says 75 Hz,
   `Hpd_CommitMode` 0x0A0005A0, `Mset_Status` 0, `Hpd_Refresh` 7500.
3. Pick 60 and wait: after 15 s Windows reverts.
4. 1920x1080 lists 60, 59.94 and 50 Hz.
5. Hot-plug: unplug 5 s, replug; the same mode comes back, `Hpd_Changes`
   up by 2.
6. Restart at 75 Hz: the firmware boots at 60, Windows comes back at 75.

Scaled modes (`HdmiHpd` 0 or 1, or the panel): expect `ScaledModes` 1 and
`SourceModes` about 20. Pick 1920x1080: full screen, stretched,
`Scl_Src` 0x07800438, `Scl_How` 2, `Scl_Dst` 0x0A0005A0. Pick 1280x1024:
380-pixel bars, `Scl_How` 3, `Scl_DstSt` 0x17C. Back to 2560x1440:
`Scl_How` 0, `Scl_Ctrl` 0. If the screen is wrong, press nothing; Windows
reverts after 15 s.

### Going back

    reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters" /v HdmiHpd /t REG_DWORD /d 0 /f

then reboot. 0 is the driver without hot-plug (`ScaledModes` gives smaller
resolutions at the monitor's timing); 1 also logs HPD and the EDID.
Without a picture: the same over SSH, or from the rescue Windows with the
main SYSTEM hive loaded. Deleting the value returns to the default.
`ScaledModes` 0 removes the scaled modes.

## Known issues

- YCbCr 4:2:0 (`HdmiYuv420`) is written from mainline Linux 7.4 and the
  RK3576 VOP2 register map and checked on the host only. VP0's overlay,
  Esmart0's colour conversion and the background are put back to RGB by
  the next RGB, DisplayPort or panel mode set on VP0 (`hdmi.c` `Vp0Yuv`).
  Only Esmart0 converts; the driver puts no other window on VP0.
- Above 340 MHz (2560x1440@100 at 398 MHz, 4K at 594 MHz) the mode set
  writes the sink's SCDC TMDS_Config (1/40 clock ratio and scrambling),
  enables the controller's scrambler (`SCRAMB_CONFIG0`) and waits 100 ms,
  as Linux dw-hdmi-qp does with bf01e0353815; the PHY's lanes are at 1/40
  already. Every 2 s the poll thread reads SCDC TMDS_Config and writes it
  again if the sink lost it (`Scr_LostCfg`, `Scr_Rewrites`), which covers
  a monitor power cycle or a replug the debounce missed. Traces:
  `Mset_ScrScdc`, `Mset_ScrStatus` (Scrambler_Status), `Mset_ScrFlags` and
  `Scr_Flags` (SCDC Status_Flags_0: bit 0 clock detected, bits 1 to 3
  channels locked; `Scr_Flags` also has Scrambler_Status in bits 8 to 15).
  `HdmiScrambling` 0 keeps every mode at or below 340 MHz.
- The VOP2 scaler registers come from mainline and the vendor kernel and
  are checked on the host only; the panel's list too.
- A flip of a primary of the old size right after a commit is copied and
  cropped for that frame.
