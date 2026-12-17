/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Which rotations an internal panel offers Windows, so that a panel
 * mounted at an angle to its own scan comes up the right way up.
 *
 * The case is a handheld whose DSI panel scans 1080 x 1920 (portrait) but
 * sits in the case in landscape, such as the Anbernic RG Vita Pro's TD4310.
 * The firmware turns its own menus and hands Windows the panel's native
 * framebuffer. Windows treats the panel as what it scans, portrait, and
 * with all four rotations offered it picks identity: Setup, the sign-in
 * screen and the desktop come up sideways.
 *
 * The panel stays portrait to Windows here; the driver only steers which
 * rotation Windows takes. That keeps everything else as it was: DWM turns
 * the desktop into the native primary (display.c, "rotation"), so the
 * VOP2 scans it out as before, and a touch digitizer that reports the
 * panel's native axes is mapped by Windows with the same rotation
 * (rotate.h, MwRotUnpoint). The RK3576 VOP2 cannot turn a picture by 90
 * or 270 degrees itself: no window lists DRM_MODE_ROTATE_90/270 in Linux's
 * rk3576_vop_win_data (Esmart: REFLECT_Y only; Cluster: REFLECT_X and Y,
 * and no X mirror unless AFBC).
 *
 * Path-independent rotation (the OFFSET values) does not help: dxgkrnl
 * allows offsets other than 0 only on the secondary path of a clone
 * (wddm2plan.h, Mw2RotationSupportFault). With one path, the only lever a
 * driver has is the set of rotations it offers in
 * DxgkDdiEnumVidPnCofuncModality and accepts in DxgkDdiIsSupportedVidPn.
 *
 * Upright is the path rotation, in D3DKMDT degrees (counter-clockwise,
 * rotate.h), that shows the panel the right way up. It comes from the
 * PanelRotation setting, or GPU0.PROT in the DSDT, which gives the angle
 * as edk2's panel description has it: the clockwise angle the firmware
 * turns its own drawing (270 on the Vita Pro). Firmware 270 maps a
 * logical pixel to the same framebuffer pixel as D3DKMDT 90 (tests/
 * rotate-host checks LcdGraphicsBltRotated against rotate.h), so the
 * conversion is 360 minus the angle.
 *
 * PanelRotationLock says what is offered:
 *   0 off        all four; Windows picks (identity), as before.
 *   1 first      upright only, until Windows commits upright once; then all
 *                four (the default). Windows keeps the configuration it
 *                committed per monitor, so the panel stays upright on later
 *                boots, and Settings can turn it to anything afterwards.
 *                A stale identity configuration from an earlier driver is
 *                refused once, which makes Windows build a new one.
 *   2 landscape  upright and upright + 180, always.
 *   3 upright    upright only, always.
 *
 * Plain C with no WDK header, so that the host test can build it.
 */
#pragma once

#ifndef MW_PR_INLINE
#ifdef _MSC_VER
#define MW_PR_INLINE static __inline
#else
#define MW_PR_INLINE static inline
#endif
#endif

#define MW_PR_UNSET         0xFFFFFFFFu     /* a setting that is not there */

#define MW_PR_LOCK_OFF       0u
#define MW_PR_LOCK_FIRST     1u
#define MW_PR_LOCK_LANDSCAPE 2u
#define MW_PR_LOCK_UPRIGHT   3u

#define MW_PR_FROM_NONE      0u
#define MW_PR_FROM_SETTING   1u
#define MW_PR_FROM_ACPI      2u

/* Rotation masks: bit n is n * 90 degrees, the order of the low four bits
 * of D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT (Identity, Rotate90,
 * Rotate180, Rotate270). */
#define MW_PR_ALL            0xFu

MW_PR_INLINE int MwPrValid(unsigned Deg)
{
    return Deg == 0 || Deg == 90 || Deg == 180 || Deg == 270;
}

MW_PR_INLINE unsigned MwPrBit(unsigned Deg)
{
    return MwPrValid(Deg) ? 1u << (Deg / 90) : 0u;
}

/* edk2's angle (clockwise, the firmware turning its own drawing) to the
 * path rotation that shows the same picture. MW_PR_UNSET if not an angle. */
MW_PR_INLINE unsigned MwPrFromFirmware(unsigned FwDeg)
{
    return MwPrValid(FwDeg) ? (360u - FwDeg) % 360u : MW_PR_UNSET;
}

/* Upright: the setting if it is an angle, else the firmware's (AcpiOk: the
 * method was there and returned an integer), else 0 (no policy). */
MW_PR_INLINE unsigned MwPrUpright(unsigned Setting, int AcpiOk, unsigned AcpiFwDeg, unsigned *From)
{
    if (MwPrValid(Setting)) {
        *From = MW_PR_FROM_SETTING;
        return Setting;
    }
    if (AcpiOk && MwPrValid(AcpiFwDeg)) {
        *From = MW_PR_FROM_ACPI;
        return MwPrFromFirmware(AcpiFwDeg);
    }
    *From = MW_PR_FROM_NONE;
    return 0;
}

/* An unknown lock value is the default. */
MW_PR_INLINE unsigned MwPrLock(unsigned Setting)
{
    return Setting <= MW_PR_LOCK_UPRIGHT ? Setting : MW_PR_LOCK_FIRST;
}

/* The rotations offered. Internal: the output is the panel (not HDMI), so
 * the policy applies; an HDMI monitor is offered all four, as before, and
 * comes up unrotated. Seen: Windows has committed upright once. */
MW_PR_INLINE unsigned MwPrMask(int Internal, unsigned Upright, unsigned Lock, int Seen)
{
    if (!Internal || Upright == 0 || !MwPrValid(Upright))
        return MW_PR_ALL;
    switch (Lock) {
    case MW_PR_LOCK_OFF:       return MW_PR_ALL;
    case MW_PR_LOCK_LANDSCAPE: return MwPrBit(Upright) | MwPrBit((Upright + 180u) % 360u);
    case MW_PR_LOCK_UPRIGHT:   return MwPrBit(Upright);
    default:                   return Seen ? MW_PR_ALL : MwPrBit(Upright);
    }
}

MW_PR_INLINE int MwPrAllowed(unsigned Mask, unsigned Deg)
{
    return (Mask & MwPrBit(Deg)) != 0;
}

/* After a commit or a smooth rotation to Deg: 1 if that is the first
 * upright commit under the "first" lock, which the driver then records. */
MW_PR_INLINE int MwPrBecomesSeen(int Internal, unsigned Upright, unsigned Lock, int Seen, unsigned Deg)
{
    return Internal && Upright != 0 && MwPrValid(Upright) && Lock == MW_PR_LOCK_FIRST && !Seen &&
           Deg == Upright;
}
