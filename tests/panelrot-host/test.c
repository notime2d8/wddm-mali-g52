// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/panelrot_calc.h: where the upright angle comes from,
 * which rotations each PanelRotationLock offers, and a model of what
 * Windows does with them across boots (display.c's EnumVidPnCofuncModality,
 * IsSupportedVidPn, CommitVidPn and UpdateActiveVidPnPresentPath, reduced
 * to the mask they share).
 *
 * The model of Windows is an assumption, not a measurement: at a boot it
 * first tries the configuration it saved for the monitor, if any; if
 * IsSupportedVidPn refuses it, or there is none, it pins one of the
 * rotations EnumVidPnCofuncModality offers, the lowest (identity first,
 * as Windows does with all four offered). The "first" lock offers one
 * rotation until it is committed, so which one Windows would prefer among
 * several does not matter for the first boot.
 */
#include <stdio.h>
#include "../../drivers/maliwddm/panelrot_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ---- the pieces ---- */

static void sources(void)
{
    unsigned from;

    CHECK(MwPrFromFirmware(270) == 90, "firmware 270 is path 90");
    CHECK(MwPrFromFirmware(90) == 270, "firmware 90 is path 270");
    CHECK(MwPrFromFirmware(180) == 180 && MwPrFromFirmware(0) == 0, "0 and 180 are themselves");
    CHECK(MwPrFromFirmware(45) == MW_PR_UNSET && MwPrFromFirmware(360) == MW_PR_UNSET, "not an angle");

    CHECK(MwPrUpright(MW_PR_UNSET, 0, 0, &from) == 0 && from == MW_PR_FROM_NONE, "nothing: no policy");
    CHECK(MwPrUpright(90, 1, 90, &from) == 90 && from == MW_PR_FROM_SETTING, "the setting wins over ACPI");
    CHECK(MwPrUpright(0, 1, 270, &from) == 0 && from == MW_PR_FROM_SETTING, "PanelRotation 0 turns it off");
    CHECK(MwPrUpright(MW_PR_UNSET, 1, 270, &from) == 90 && from == MW_PR_FROM_ACPI, "PROT 270 is 90");
    CHECK(MwPrUpright(MW_PR_UNSET, 0, 270, &from) == 0 && from == MW_PR_FROM_NONE, "no method: ignored");
    CHECK(MwPrUpright(MW_PR_UNSET, 1, 33, &from) == 0 && from == MW_PR_FROM_NONE, "PROT not an angle");
    CHECK(MwPrUpright(7, 1, 270, &from) == 90 && from == MW_PR_FROM_ACPI, "a bad setting falls to ACPI");

    CHECK(MwPrLock(MW_PR_UNSET) == MW_PR_LOCK_FIRST && MwPrLock(9) == MW_PR_LOCK_FIRST, "default lock");
    for (unsigned l = 0; l <= 3; l++)
        CHECK(MwPrLock(l) == l, "lock %u kept", l);
}

static void masks(void)
{
    /* HDMI, or no upright angle: all four, whatever the lock. */
    for (unsigned l = 0; l <= 3; l++)
        for (int seen = 0; seen < 2; seen++) {
            CHECK(MwPrMask(0, 90, l, seen) == MW_PR_ALL, "HDMI lock %u", l);
            CHECK(MwPrMask(1, 0, l, seen) == MW_PR_ALL, "no angle lock %u", l);
            CHECK(MwPrMask(1, 45, l, seen) == MW_PR_ALL, "bad angle lock %u", l);
        }
    CHECK(MwPrMask(1, 90, MW_PR_LOCK_OFF, 0) == MW_PR_ALL, "off");
    CHECK(MwPrMask(1, 90, MW_PR_LOCK_FIRST, 0) == 0x2, "first, before: 90 only");
    CHECK(MwPrMask(1, 90, MW_PR_LOCK_FIRST, 1) == MW_PR_ALL, "first, after: all");
    CHECK(MwPrMask(1, 90, MW_PR_LOCK_LANDSCAPE, 0) == 0xA && MwPrMask(1, 90, MW_PR_LOCK_LANDSCAPE, 1) == 0xA,
          "landscape: 90 and 270");
    CHECK(MwPrMask(1, 270, MW_PR_LOCK_LANDSCAPE, 1) == 0xA, "landscape from 270: 270 and 90");
    CHECK(MwPrMask(1, 180, MW_PR_LOCK_LANDSCAPE, 1) == 0x5, "landscape from 180: 180 and 0");
    CHECK(MwPrMask(1, 90, MW_PR_LOCK_UPRIGHT, 1) == 0x2 && MwPrMask(1, 270, MW_PR_LOCK_UPRIGHT, 0) == 0x8, "upright");

    CHECK(MwPrAllowed(0x2, 90) && !MwPrAllowed(0x2, 0) && !MwPrAllowed(0x2, 270), "allowed");
    CHECK(!MwPrAllowed(MW_PR_ALL, 45), "not an angle is never allowed");

    CHECK(MwPrBecomesSeen(1, 90, MW_PR_LOCK_FIRST, 0, 90), "first upright commit");
    CHECK(!MwPrBecomesSeen(1, 90, MW_PR_LOCK_FIRST, 1, 90), "only once");
    CHECK(!MwPrBecomesSeen(1, 90, MW_PR_LOCK_FIRST, 0, 0), "identity does not count");
    CHECK(!MwPrBecomesSeen(1, 90, MW_PR_LOCK_LANDSCAPE, 0, 90), "other locks keep nothing");
    CHECK(!MwPrBecomesSeen(0, 90, MW_PR_LOCK_FIRST, 0, 90), "not on HDMI");
}

/* ---- boots ---- */

typedef struct {
    int Internal;
    unsigned Upright, Lock;
    int Seen;                   /* PanelRotationSeen in the registry */
    int Saved;                  /* Windows has a configuration for the monitor */
    unsigned SavedDeg;
} MODEL;

/* One boot; returns the rotation Windows ends up with. */
static unsigned boot(MODEL *M)
{
    unsigned mask = MwPrMask(M->Internal, M->Upright, M->Lock, M->Seen), deg = ~0u;

    if (M->Saved && MwPrAllowed(mask, M->SavedDeg)) {
        deg = M->SavedDeg;                              /* IsSupportedVidPn accepts it */
    } else {
        for (unsigned d = 0; d < 360; d += 90)          /* a new one from what is offered */
            if (MwPrAllowed(mask, d)) {
                deg = d;
                break;
            }
    }
    CHECK(deg != ~0u, "nothing offered (mask %x)", mask);
    CHECK(MwPrAllowed(mask, deg), "commit outside the mask");
    if (MwPrBecomesSeen(M->Internal, M->Upright, M->Lock, M->Seen, deg))
        M->Seen = 1;                                    /* PanelCommitted */
    M->Saved = 1;
    M->SavedDeg = deg;
    return deg;
}

/* Settings > Display orientation (a smooth rotation): accepted or not. */
static int turn(MODEL *M, unsigned Deg)
{
    unsigned mask = MwPrMask(M->Internal, M->Upright, M->Lock, M->Seen);

    if (!MwPrAllowed(mask, Deg))
        return 0;
    if (MwPrBecomesSeen(M->Internal, M->Upright, M->Lock, M->Seen, Deg))
        M->Seen = 1;
    M->SavedDeg = Deg;
    return 1;
}

static void boots(void)
{
    /* The Vita Pro with the package's PanelRotation 90 and the default lock:
     * a card that never ran Mali on the panel. */
    MODEL v = { 1, 90, MW_PR_LOCK_FIRST, 0, 0, 0 };
    CHECK(boot(&v) == 90, "first boot (Setup) upright");
    CHECK(v.Seen, "seen after it");
    CHECK(boot(&v) == 90, "second boot upright");
    CHECK(turn(&v, 0) && turn(&v, 180) && turn(&v, 270) && turn(&v, 90), "Settings offers all four after");
    CHECK(turn(&v, 0) && boot(&v) == 0, "a portrait choice is kept across a boot");

    /* A card that ran Mali on the panel before (MaliPanelTest): Windows saved
     * identity. It is refused once and the panel comes up upright. */
    MODEL old = { 1, 90, MW_PR_LOCK_FIRST, 0, 1, 0 };
    CHECK(boot(&old) == 90, "stale identity configuration replaced by upright");
    CHECK(boot(&old) == 90 && old.Seen, "and kept");

    /* The same with PanelRotationSeen lost (Device Parameters reset): upright
     * once more, then free again. */
    MODEL lost = { 1, 90, MW_PR_LOCK_FIRST, 0, 1, 180 };
    CHECK(boot(&lost) == 90 && lost.Seen, "reset: upright again");

    /* Before the first commit Settings cannot leave upright. */
    MODEL early = { 1, 90, MW_PR_LOCK_FIRST, 0, 0, 0 };
    CHECK(!turn(&early, 0) && !turn(&early, 270) && turn(&early, 90), "first lock before a commit");

    /* Landscape lock: flipped landscape allowed, portrait never. */
    MODEL land = { 1, 90, MW_PR_LOCK_LANDSCAPE, 0, 1, 0 };
    CHECK(boot(&land) == 90, "landscape lock replaces identity with 90");
    CHECK(turn(&land, 270) && boot(&land) == 270, "flipped landscape kept");
    CHECK(!turn(&land, 0) && !turn(&land, 180), "no portrait");

    /* Upright lock. */
    MODEL up = { 1, 270, MW_PR_LOCK_UPRIGHT, 0, 1, 90 };
    CHECK(boot(&up) == 270 && !turn(&up, 90), "upright lock");

    /* Lock off: the old behaviour, identity. */
    MODEL off = { 1, 90, MW_PR_LOCK_OFF, 0, 0, 0 };
    CHECK(boot(&off) == 0 && !off.Seen, "lock off: identity as before");

    /* HDMI: unrotated, and Settings free, whatever the settings say. */
    MODEL hdmi = { 0, 90, MW_PR_LOCK_UPRIGHT, 0, 0, 0 };
    CHECK(boot(&hdmi) == 0, "HDMI unrotated");
    CHECK(turn(&hdmi, 90) && turn(&hdmi, 0) && !hdmi.Seen, "HDMI free, nothing recorded");
}

int main(void)
{
    sources();
    masks();
    boots();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
