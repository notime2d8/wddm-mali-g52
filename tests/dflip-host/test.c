// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/dflip_calc.h: which DirectFlip slot a buffer gets, which
 * buffers take one at map time, and when a direct flip the window cannot
 * show is copied. The 4K TV case (7.11.47.2798): eight slots taken by
 * buffers nobody flips, VLC's full-screen buffers then found none.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/dflip_calc.h"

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

static int bufs[32];
#define B(i) ((const void *)&bufs[i])

static void test_pick(void)
{
    MW_DF_SLOT s[8];
    int ev, k;

    /* Free slots: the first one, nothing evicted. */
    memset(s, 0, sizeof(s));
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == 0 && ev == 0, "empty: slot %d evict %d", k, ev);

    /* The buffer's own slot wins over a free one before it. */
    s[3].Alloc = B(1);
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == 3 && ev == 0, "own: slot %d evict %d", k, ev);

    /* All taken by buffers nobody flips (the TV): the oldest goes. */
    for (int i = 0; i < 8; i++) {
        s[i].Alloc = B(10 + i);
        s[i].Stamp = 100 + (unsigned)i;
        s[i].Busy = 0;
    }
    s[5].Stamp = 7;
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == 5 && ev == 1, "full: slot %d evict %d (want 5, 1)", k, ev);

    /* A busy slot is never given up, however old. */
    s[5].Busy = 1;
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == 0 && ev == 1, "busy oldest: slot %d evict %d (want 0, 1)", k, ev);

    /* Every slot busy: none. */
    for (int i = 0; i < 8; i++)
        s[i].Busy = 1;
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == -1 && ev == 0, "all busy: slot %d evict %d", k, ev);

    /* Already in, all busy (it is on the screen): its own slot, no eviction. */
    s[6].Alloc = B(1);
    k = MwDfPickSlot(s, 8, B(1), &ev);
    CHECK(k == 6 && ev == 0, "own while all busy: slot %d evict %d", k, ev);

    /* The stamp counter wraps: 0xFFFFFFF0 is older than 5. */
    memset(s, 0, sizeof(s));
    s[0].Alloc = B(2);
    s[0].Stamp = 5;
    s[1].Alloc = B(3);
    s[1].Stamp = 0xFFFFFFF0u;
    k = MwDfPickSlot(s, 2, B(1), &ev);
    CHECK(k == 1 && ev == 1, "wrap: slot %d evict %d (want 1, 1)", k, ev);

    /* A NULL self never matches a free slot as "its own". */
    memset(s, 0, sizeof(s));
    s[0].Alloc = B(2);
    k = MwDfPickSlot(s, 2, 0, &ev);
    CHECK(k == 1 && ev == 0, "null self: slot %d evict %d", k, ev);

    /* No slots at all (DirectFlip off). */
    k = MwDfPickSlot(s, 0, B(1), &ev);
    CHECK(k == -1 && ev == 0, "no slots: slot %d", k);
}

/* VLC on the TV: a 3-buffer swap chain flipped round and round, while
 * eight other buffers sit in the slots. After the first three flips (and
 * entries) VLC's buffers keep their slots: nothing of VLC's is ever
 * evicted for another VLC buffer. */
static void test_vlc_round(void)
{
    MW_DF_SLOT s[8];
    unsigned stamp = 1000;
    int evicts = 0, own = 0;

    memset(s, 0, sizeof(s));
    for (int i = 0; i < 8; i++) {
        s[i].Alloc = B(10 + i);
        s[i].Stamp = (unsigned)i;
    }
    for (int f = 0; f < 300; f++) {
        int me = 1 + f % 3, ev, k;
        /* the window is on the previous buffer, a frame ago the one before */
        for (int i = 0; i < 8; i++)
            s[i].Busy = s[i].Alloc == B(1 + (f + 2) % 3) || s[i].Alloc == B(1 + (f + 1) % 3);
        k = MwDfPickSlot(s, 8, B(me), &ev);
        CHECK(k >= 0, "frame %d: no slot", f);
        if (k < 0)
            return;
        if (ev) {
            evicts++;
            CHECK(s[k].Alloc != B(1) && s[k].Alloc != B(2) && s[k].Alloc != B(3),
                  "frame %d: evicted VLC's own buffer", f);
        }
        if (s[k].Alloc == B(me))
            own++;
        s[k].Alloc = B(me);
        s[k].Stamp = ++stamp;
    }
    CHECK(evicts == 3, "evictions %d (want 3, one per VLC buffer)", evicts);
    CHECK(own == 297, "frames on an existing slot %d (want 297)", own);
}

static void test_eager(void)
{
    unsigned w[3] = { 3840, 0, 1920 }, h[3] = { 2160, 1080, 1080 };

    CHECK(MwDfEagerSize(3840, 2160, w, h, 3), "4K on the 4K TV");
    CHECK(!MwDfEagerSize(1920, 1080, w, h, 2), "1080p window on the 4K TV (source 1 inactive)");
    CHECK(MwDfEagerSize(1920, 1080, w, h, 3), "1080p on an active third source");
    CHECK(!MwDfEagerSize(1280, 720, w, h, 3), "a 720p window");
    CHECK(!MwDfEagerSize(0, 0, w, h, 3), "empty");
    CHECK(!MwDfEagerSize(2160, 3840, w, h, 3), "turned 4K");
}

static void test_copy_due(void)
{
    const unsigned long long ms = 10000ull;

    CHECK(MwDfCopyDue(5 * ms, 0, 250), "never copied: due");
    CHECK(!MwDfCopyDue(1000 * ms, 900 * ms, 250), "100 ms after: not due");
    CHECK(MwDfCopyDue(1150 * ms, 900 * ms, 250), "250 ms after: due");
    CHECK(MwDfCopyDue(1000 * ms, 999 * ms, 0), "0: every one");
    CHECK(MwDfCopyDue(100 * ms, 900 * ms, 250), "clock behind: due");
    CHECK(MwDfCopyMs(250) == 250 && MwDfCopyMs(0) == 0 && MwDfCopyMs(99999) == 10000, "setting clamp");
    /* 30 flips a second for 10 s at 250 ms: every 8th flip (267 ms), 38 copies, not 300. */
    {
        unsigned long long last = 0;
        int copies = 0;
        for (int f = 0; f < 300; f++) {
            unsigned long long now = 1000 * ms + (unsigned long long)f * 333333ull;
            if (MwDfCopyDue(now, last, 250)) {
                copies++;
                last = now;
            }
        }
        CHECK(copies == 38, "copies in 10 s at 30 fps: %d (want 38)", copies);
    }
}

int main(void)
{
    test_pick();
    test_vlc_round();
    test_eager();
    test_copy_due();
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
