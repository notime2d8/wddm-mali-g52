/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DirectFlip (setting DirectFlip, scanout.c): the decisions about the
 * scan-out slots of an application's buffers, and about the copy of a
 * direct flip the display controller cannot show. Plain C with no WDK
 * header, so that tests/dflip-host builds it.
 *
 * What the 4K TV showed (7.11.47.2797 and 2798, VLC full screen): every
 * buffer DWM flipped directly was "not mapped" and went to the CPU copy,
 * 33 MB a frame at 43 to 130 ms, back to back, until the whole system
 * hung. The slots were full (T_DfMaps 8-10, T_DfNoSlot 5-16): every
 * flip-model buffer of any size took one when it became resident and kept
 * it while resident, so the full-screen buffers that came last found
 * none, and a buffer refused once was never entered again. Now:
 *
 * - at map time only a buffer of the size of a screen shown now is
 *   entered (MwDfEagerSize); the rest are not worth a slot;
 * - a buffer DWM flips that has no slot is entered at the flip, by the
 *   copy thread, before anything is copied (scanout.c MwScanLateMap);
 * - with every slot taken, the least recently flipped buffer that no
 *   window shows or is about to show gives its slot up (MwDfPickSlot);
 * - what still cannot be shown is copied at most once per
 *   DirectFlipCopyMs (MwDfCopyDue), and the flips between are reported
 *   done with the picture before them on the screen.
 */
#pragma once

#ifndef MW_HC_INLINE
#ifdef _MSC_VER
#define MW_HC_INLINE static __inline
#else
#define MW_HC_INLINE static inline
#endif
#endif

/* One DirectFlip slot as MwDfPickSlot sees it. Alloc NULL: free. Stamp:
 * when its buffer was last flipped (or entered), a counter that may wrap.
 * Busy: a window shows it, showed it a frame ago, or a flip names it. */
typedef struct _MW_DF_SLOT {
    const void *Alloc;
    unsigned Stamp;
    int Busy;
} MW_DF_SLOT;

/* A stamp older than another, across a wrap of the counter. */
MW_HC_INLINE int MwDfOlder(unsigned A, unsigned B)
{
    return (int)(A - B) < 0;
}

/* The slot for buffer Self among N: the one it already has, else a free
 * one, else the least recently flipped one that is not busy, whose buffer
 * is then evicted (*Evict 1). -1 when every slot is busy. */
MW_HC_INLINE int MwDfPickSlot(const MW_DF_SLOT *S, unsigned N, const void *Self, int *Evict)
{
    int victim = -1;

    *Evict = 0;
    for (unsigned i = 0; i < N; i++)
        if (S[i].Alloc == Self && Self != 0)
            return (int)i;
    for (unsigned i = 0; i < N; i++)
        if (S[i].Alloc == 0)
            return (int)i;
    for (unsigned i = 0; i < N; i++)
        if (!S[i].Busy && (victim < 0 || MwDfOlder(S[i].Stamp, S[(unsigned)victim].Stamp)))
            victim = (int)i;
    if (victim >= 0)
        *Evict = 1;
    return victim;
}

/* At map time: is a buffer of W x H the size of one of the N screens
 * shown now (Sw[i] x Sh[i]; a 0 width is no screen)? Only those can be
 * flipped to directly, so only those take a slot before their first
 * flip. */
MW_HC_INLINE int MwDfEagerSize(unsigned W, unsigned H, const unsigned *Sw, const unsigned *Sh, unsigned N)
{
    if (W == 0 || H == 0)
        return 0;
    for (unsigned i = 0; i < N; i++)
        if (Sw[i] != 0 && Sw[i] == W && Sh[i] == H)
            return 1;
    return 0;
}

/* A direct flip the window cannot show: copy it now? Times are interrupt
 * time (100 ns); Last 0 is never. GapMs 0 copies every one (what the
 * driver did up to 7.11.47.2799). */
MW_HC_INLINE int MwDfCopyDue(unsigned long long Now, unsigned long long Last, unsigned GapMs)
{
    if (GapMs == 0 || Last == 0 || Now < Last)
        return 1;
    return Now - Last >= (unsigned long long)GapMs * 10000ull;
}

/* DirectFlipCopyMs as read: unset 250, at most 10 s. */
#define MW_DF_COPY_MS_DEFAULT 250u
MW_HC_INLINE unsigned MwDfCopyMs(unsigned Setting)
{
    return Setting > 10000u ? 10000u : Setting;
}

/* Why the last direct flip, or the last entry of a buffer for DirectFlip,
 * found no slot address (T_DfMapWhy). */
#define MW_DF_WHY_NONE      0u
#define MW_DF_WHY_SIZE      1u      /* at map: not a screen's size (entered at its first flip instead) */
#define MW_DF_WHY_BIG       2u      /* more pages than a slot holds */
#define MW_DF_WHY_LAYOUT    3u      /* a pitch or size the window cannot read */
#define MW_DF_WHY_NOSLOT    4u      /* every slot busy */
#define MW_DF_WHY_TABLES    5u      /* out of page tables */
#define MW_DF_WHY_NOTSCAN   6u      /* not an MW_ALLOC_SCANOUT buffer (the UMD did not lay it out) */
#define MW_DF_WHY_NOTRES    7u      /* not resident at the flip */
