// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include "../../drivers/maliwddm/gpummu.h"

static unsigned checks, failures;

#define CHECK(condition) do {                                    \
    checks++;                                                    \
    if (!(condition)) {                                          \
        fprintf(stderr, "%d: %s\n", __LINE__, #condition);         \
        failures++;                                              \
    }                                                            \
} while (0)

static void address_spaces(void)
{
    MW_AS_POOL pool = {0};
    unsigned owner[8];

    for (unsigned i = 1; i < MW_AS_COUNT; i++) {
        unsigned slot = MwAsChoose(&pool, 0xff, &owner[i]);
        CHECK(slot == i);
        MwAsRetain(&pool, slot, &owner[i], 0x1000ull * i);
    }
    CHECK(MwAsChoose(&pool, 0xff, &owner[0]) == MW_AS_NONE);
    CHECK(MwAsChoose(&pool, 1, &owner[0]) == MW_AS_NONE);
    CHECK(MwAsChoose(&pool, 0xff, &owner[3]) == 3);
    CHECK(MwAsRootMask(&pool, 0x3000) == 1u << 3);

    MwAsRelease(&pool, 3);
    MwAsRelease(&pool, 4);
    CHECK(MwAsChoose(&pool, 0xff, &owner[0]) == 3);
    MwAsRetain(&pool, 3, &owner[3], 0x3000);
    MwAsRelease(&pool, 3);
    CHECK(MwAsChoose(&pool, 0xff, &owner[0]) == 4);

    MwAsForget(&pool.Slots[4], 0);
    CHECK(MwAsChoose(&pool, 0xff, &owner[0]) == 4);
    CHECK(MwAsRootMask(&pool, 0x4000) == 0);
    MwAsForget(&pool.Slots[4], 1);
    CHECK(MwAsChoose(&pool, 0xff, &owner[0]) == 3);
    CHECK(MwAsChoose(&pool, 1u << 4, &owner[0]) == MW_AS_NONE);
}

typedef unsigned long long TABLE[MW_GPU_PT_ENTRIES];

static unsigned index_at(unsigned long long va, unsigned level)
{
    return (unsigned)((va >> (12 + 9 * level)) & (MW_GPU_PT_ENTRIES - 1));
}

/* A host walker checks the entries issued by the production encoder.
 * The fake physical page numbers index the host's pool of eight tables. */
static unsigned long long walk(const TABLE *tables, unsigned set, unsigned long long va)
{
    if (!MwGpuVaValid(va, 1))
        return 0;
    unsigned long long pa = (unsigned long long)set << 12;
    for (unsigned level = MW_GPU_PT_LEVELS; level--;) {
        unsigned long long pte = tables[pa >> 12][index_at(va, level)];
        if ((pte & 3) != (level ? 3u : 1u))
            return 0;
        pa = pte & MW_GPU_PA_MASK;
        if (level && pa >> 12 >= 8)
            return 0;
    }
    return pa | (va & 4095);
}

typedef struct {
    unsigned long long Pa;
    unsigned Valid, ReadOnly, Nx;
} ENTRY;

static unsigned long long encode(const void *entries, unsigned i, int leaf)
{
    const ENTRY *e = &((const ENTRY *)entries)[i];

    return MwEncodePte(e->Pa, e->Valid, leaf, e->ReadOnly, e->Nx);
}

static unsigned clean_calls;
static unsigned long long clean_first;

static void clean(unsigned long long *table, unsigned count)
{
    clean_calls++;
    if (count)
        clean_first = table[0];
}

static void page_tables(void)
{
    const unsigned long long va = (1ull << 35) - 4096;
    const unsigned long long a = 0x12345000, b = 0x87654000;
    TABLE tables[8] = {0};

    for (unsigned root = 0; root < 8; root += 4) {
        for (unsigned level = 3, page = root; level != 0; level--, page++) {
            unsigned index = index_at(va, level);
            CHECK(MwPteRangeValid(level, index, 1));
            ENTRY e = {.Pa = (page + 1ull) << 12, .Valid = 1};
            MwApplyPtes(tables[page], index, 1, level, 0, &e, encode, clean);
        }
    }
    ENTRY leaf_a = {a, 1, 0, 0}, leaf_b = {b, 1, 1, 1};
    MwApplyPtes(tables[3], 511, 1, 0, 0, &leaf_a, encode, clean);
    MwApplyPtes(tables[7], 511, 1, 0, 0, &leaf_b, encode, clean);
    CHECK(clean_calls == 8 && clean_first == tables[7][511]);
    CHECK(tables[0][0] == 0x1003);
    CHECK(tables[3][511] == (a | 0x2c5));
    CHECK(tables[7][511] == (b | 0x245 | (1ull << 54)));
    CHECK(walk(tables, 0, va + 17) == a + 17);
    CHECK(walk(tables, 4, va + 17) == b + 17);
    CHECK(walk(tables, 0, va - 4096) == 0);
    CHECK(walk(tables, 4, va - 4096) == 0);
    CHECK(walk(tables, 0, MW_GPU_VA_LIMIT) == 0);
    CHECK(walk(tables, 4, MW_GPU_VA_LIMIT) == 0);
    leaf_b.Valid = 0;
    MwApplyPtes(tables[7], 511, 1, 0, 0, &leaf_b, encode, clean);
    CHECK(clean_calls == 9 && clean_first == 0);
    CHECK(walk(tables, 4, va) == 0);
    CHECK(walk(tables, 0, va) == a);
    CHECK(MwGpuVaValid(va, 4096));
    CHECK(!MwGpuVaValid(va, 4097));
    CHECK(!MwGpuVaValid(0, 0));
    CHECK(!MwGpuVaValid(1, ~0ull));
    CHECK(MwPteAddressUnits(0x12345000, 0x12345) == MW_PTE_BYTE_ADDRESS);
    CHECK(MwPteAddressUnits(0x12345, 0x12345) == MW_PTE_PFN_ADDRESS);
    CHECK(MwPteAddressUnits(0x12346000, 0x12345) == MW_PTE_UNVERIFIED);
    CHECK(MwPteAddressUnits(0, 0) == MW_PTE_UNVERIFIED);
    CHECK(MwPteAddressUnits(0, 1ull << 29) == MW_PTE_UNVERIFIED);
    CHECK(MwEncodePte(1ull << 40, 1, 1, 0, 0) == 0);
    CHECK(MwEncodePte(1, 1, 0, 0, 0) == 0);
    CHECK(!MwPteRangeValid(4, 0, 1));
    CHECK(!MwPteRangeValid(0, 512, 1));
    CHECK(!MwPteRangeValid(0, 511, 2));
    CHECK(!MwPteRangeValid(0, 510, ~0u));
}

typedef struct {
    unsigned seen;
    unsigned fail_as;
    unsigned calls;
} FLUSH_TRACE;

static int flush(void *context, unsigned as)
{
    FLUSH_TRACE *trace = context;

    CHECK(clean_first == (0x2000 | 0x2c5));
    CHECK(as > 0 && as < MW_AS_COUNT);
    CHECK(!(trace->seen & (1u << as)));
    trace->seen |= 1u << as;
    trace->calls++;
    return as != trace->fail_as;
}

static void paging_order(void)
{
    TABLE table = {0};
    unsigned owners[2] = {0};
    const ENTRY entries[] = {{0x2000, 1, 0, 0}, {0x3000, 1, 0, 0}};
    const unsigned long long roots[] = {0, 0x6000, 0x4000, 0x4000, 0x8000};
    MW_AS_POOL pool = {0};
    FLUSH_TRACE trace = {0};

    MwAsRetain(&pool, 3, &owners[0], 0x4000);
    MwAsRetain(&pool, 5, &owners[1], 0x6000);
    MwApplyPtes(table, 10, 2, 0, 1, entries, encode, clean);
    CHECK(table[9] == 0 && table[10] == table[11] && table[12] == 0);
    CHECK(trace.calls == 0);  /* building only writes and cleans */
    CHECK(MwFlushPagingRoots(&pool, roots, 5, &trace, flush) == MW_AS_NONE);
    CHECK(trace.calls == 2 && trace.seen == ((1u << 3) | (1u << 5)));
    trace = (FLUSH_TRACE){.fail_as = 3};
    CHECK(MwFlushPagingRoots(&pool, roots, 5, &trace, flush) == 3);
    CHECK(trace.calls == 1 && trace.seen == (1u << 3));
}

static void paging_and_faults(void)
{
    const unsigned code[] = {0xc3, 0xc9, 0xd2, 0xdb, 0xe0, 0xe6, 0xeb};
    const unsigned level[] = {0, 2, 1, 0, 3, 1, 0};

    for (unsigned i = 0; i < sizeof(code) / sizeof(code[0]); i++) {
        MW_AS_FAULT f = MwDecodeAsFault((0xbeefu << 16) | ((i % 4) << 8) | code[i]);
        CHECK(f.Exception == code[i]);
        CHECK(f.Access == i % 4);
        CHECK(f.Source == 0xbeef);
        CHECK(f.Level == level[i]);
    }
    for (unsigned dma = 0; dma <= 9; dma++)
        for (unsigned data = 0; data <= 9; data++)
            for (int have = 0; have <= 1; have++)
                CHECK(MwPagingRoom(dma, have, data) == (have && dma >= 8 && data >= 8));
}

/* I2 by the RAM map: the Vita's RAM (1 GB up), byte and page-number
 * readings never overlap there. */
static void pte_units_by_ram(void)
{
    const MW_RAM_RANGE ram[] = {{0x40000000ull, 0xf0000000ull}, {0x100000000ull, 0x140000000ull}};

    /* PageAddress is a page number (22631 on the Vita). */
    CHECK(MW_PTE_UNITS == MW_PTE_PFN_ADDRESS);
    CHECK(MwPtePa(0x8a3c5ull) == 0x8a3c5000ull);
    CHECK(MwEncodePte(MwPtePa(0x8a3c5ull), 1, 1, 0, 0) == (0x8a3c5000ull | 0x2c5));
    CHECK(MwEncodePte(MwPtePa(0x8a3c5ull), 1, 0, 0, 0) == (0x8a3c5000ull | 3));
    CHECK(MwEncodePte(MwPtePa(1ull << 40), 1, 1, 0, 0) == 0);
    CHECK(MwEncodePte(MwPtePa(1ull << 28), 1, 1, 0, 0) == 0);
    CHECK(MwPteUnitsByRam(0x8a3c5000ull, ram, 2) == MW_PTE_BYTE_ADDRESS);
    CHECK(MwPteUnitsByRam(0x13ffff000ull, ram, 2) == MW_PTE_BYTE_ADDRESS);
    CHECK(MwPteUnitsByRam(0x8a3c5ull, ram, 2) == MW_PTE_PFN_ADDRESS);
    CHECK(MwPteUnitsByRam(0x40000ull, ram, 2) == MW_PTE_PFN_ADDRESS);
    CHECK(MwPteUnitsByRam(0x8a3c5800ull, ram, 2) == MW_PTE_UNVERIFIED);   /* not page aligned */
    CHECK(MwPteUnitsByRam(0xf8000000ull, ram, 2) == MW_PTE_UNVERIFIED);   /* the register hole */
    CHECK(MwPteUnitsByRam(0, ram, 2) == MW_PTE_UNVERIFIED);
    CHECK(MwPteUnitsByRam(0x8a3c5000ull, ram, 0) == MW_PTE_UNVERIFIED);
    {   /* RAM from 0: both readings possible, neither taken. */
        const MW_RAM_RANGE low[] = {{0, 0x80000000ull}};
        CHECK(MwPteUnitsByRam(0x1000ull, low, 1) == MW_PTE_UNVERIFIED);
    }
}

int main(void)
{
    pte_units_by_ram();
    address_spaces();
    page_tables();
    paging_order();
    paging_and_faults();
    printf("GpuMmu: %u checks, %u failed\n", checks, failures);
    return failures != 0;
}
