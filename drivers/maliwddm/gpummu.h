// SPDX-License-Identifier: GPL-2.0
#ifndef MW_GPUMMU_H
#define MW_GPUMMU_H

#define MW_AS_COUNT 8u
#define MW_AS_NONE MW_AS_COUNT
#define MW_GPU_VA_LIMIT (1ull << 35)
#define MW_GPU_PA_MASK 0x000000fffffff000ull
#define MW_GPU_PT_ENTRIES 512u
#define MW_GPU_PT_LEVELS 4u
#define MW_PAGING_RECORD_BYTES 8u
#define MW_PAGING_RECORD_COUNT 128u

typedef struct {
    const void *Owner;
    unsigned long long Root;
    unsigned long long Age;
    unsigned Busy;
    unsigned Unusable;
    unsigned long long PtGen;   /* the page-table generation its last flush saw */
} MW_AS_SLOT;

typedef struct {
    MW_AS_SLOT Slots[MW_AS_COUNT];
    unsigned long long Age;
} MW_AS_POOL;

/* Panfrost panfrost_mmu_as_get: use an existing binding, then a free slot,
 * then the least recently used idle binding. The caller owns the IRQ lock. */
static inline unsigned MwAsChoose(const MW_AS_POOL *pool, unsigned present, const void *owner)
{
    unsigned freeSlot = MW_AS_NONE, oldest = MW_AS_NONE;

    for (unsigned i = 1; i < MW_AS_COUNT; i++) {
        const MW_AS_SLOT *s = &pool->Slots[i];

        if (!(present & (1u << i)) || s->Unusable)
            continue;
        if (s->Owner == owner)
            return i;
        if (!s->Owner) {
            if (freeSlot == MW_AS_NONE)
                freeSlot = i;
        } else if (!s->Busy && (oldest == MW_AS_NONE || s->Age < pool->Slots[oldest].Age)) {
            oldest = i;
        }
    }
    return freeSlot != MW_AS_NONE ? freeSlot : oldest;
}

static inline void MwAsRetain(MW_AS_POOL *pool, unsigned slot, const void *owner,
                              unsigned long long root)
{
    MW_AS_SLOT *s = &pool->Slots[slot];

    s->Owner = owner;
    s->Root = root;
    s->Age = ++pool->Age;
    s->Busy++;
}

static inline void MwAsRelease(MW_AS_POOL *pool, unsigned slot)
{
    pool->Slots[slot].Busy--;
}

static inline void MwAsForget(MW_AS_SLOT *slot, unsigned unusable)
{
    slot->Owner = 0;
    slot->Root = 0;
    slot->Age = 0;
    slot->Busy = 0;
    slot->PtGen = 0;
    slot->Unusable = unusable;
}

static inline unsigned MwAsRootMask(const MW_AS_POOL *pool, unsigned long long root)
{
    unsigned mask = 0;

    for (unsigned as = 1; as < MW_AS_COUNT; as++)
        if (pool->Slots[as].Owner && pool->Slots[as].Root == root)
            mask |= 1u << as;
    return mask;
}

typedef int (*MW_FLUSH_AS)(void *context, unsigned as);

static inline unsigned MwFlushPagingRoots(const MW_AS_POOL *pool, const unsigned long long *roots,
                                          unsigned count, void *context, MW_FLUSH_AS flush)
{
    unsigned mask = 0;

    for (unsigned i = 0; i < count; i++)
        mask |= MwAsRootMask(pool, roots[i]);
    for (unsigned as = 1; as < MW_AS_COUNT; as++)
        if ((mask & (1u << as)) && !flush(context, as))
            return as;
    return MW_AS_NONE;
}

static inline int MwPagingRoom(unsigned dmaBytes, int havePrivate, unsigned privateBytes)
{
    return dmaBytes >= MW_PAGING_RECORD_BYTES && havePrivate &&
           privateBytes >= MW_PAGING_RECORD_BYTES;
}

static inline int MwGpuVaValid(unsigned long long va, unsigned long long bytes)
{
    return bytes && va < MW_GPU_VA_LIMIT && bytes <= MW_GPU_VA_LIMIT - va;
}

static inline int MwGpuPaValid(unsigned long long pa)
{
    return (pa & ~MW_GPU_PA_MASK) == 0;
}

enum {
    MW_PTE_UNVERIFIED = 0,
    MW_PTE_BYTE_ADDRESS = 1,
    MW_PTE_PFN_ADDRESS = -1,
};

static inline int MwPteAddressUnits(unsigned long long address, unsigned long long pfn)
{
    if (pfn == 0 || pfn > (MW_GPU_PA_MASK >> 12))
        return MW_PTE_UNVERIFIED;
    if (address == (pfn << 12))
        return MW_PTE_BYTE_ADDRESS;
    if (address == pfn)
        return MW_PTE_PFN_ADDRESS;
    return MW_PTE_UNVERIFIED;
}

/* I2 without an MDL: the board's RAM, as the memory manager reports it
 * (MmGetPhysicalMemoryRanges), decides a leaf's PageAddress units. On the
 * RK3576 RAM starts at 1 GB, so a RAM byte address and a RAM page number
 * never overlap: as a byte address, a page number is below 1 GB. */
#define MW_RAM_RANGES 8u
#define MW_PTE_RAM_VOTES 1u     /* agreeing leaves before MW_PTE_UNITS is taken: with RAM from 1 GB one is decisive */

typedef struct {
    unsigned long long Base, End;       /* End exclusive */
} MW_RAM_RANGE;

static inline int MwRamHas(const MW_RAM_RANGE *Ranges, unsigned Count, unsigned long long Pa)
{
    for (unsigned i = 0; i < Count; i++)
        if (Pa >= Ranges[i].Base && Pa < Ranges[i].End)
            return 1;
    return 0;
}

static inline int MwPteUnitsByRam(unsigned long long Address, const MW_RAM_RANGE *Ranges, unsigned Count)
{
    int asByte = (Address & 0xfffull) == 0 && MwRamHas(Ranges, Count, Address);
    int asPfn = Address != 0 && Address <= (MW_GPU_PA_MASK >> 12) &&
                MwRamHas(Ranges, Count, Address << 12);

    if (asByte && !asPfn)
        return MW_PTE_BYTE_ADDRESS;
    if (asPfn && !asByte)
        return MW_PTE_PFN_ADDRESS;
    return MW_PTE_UNVERIFIED;
}

/* DXGK_PTE.PageAddress / PageTableAddress hold page numbers ("the high 52
 * bits" of the address): Windows 11 22631 on the RG Vita Pro, 2026-12-13,
 * read 0xFFFFFFFF in Wd_PteUnits. The byte address, or 1 (never page
 * aligned, so MwEncodePte refuses it) for a number beyond the GPU's PA. */
#define MW_PTE_UNITS MW_PTE_PFN_ADDRESS

static inline unsigned long long MwPtePa(unsigned long long PageNumber)
{
    return PageNumber <= (MW_GPU_PA_MASK >> 12) ? PageNumber << 12 : 1ull;
}

static inline unsigned long long MwEncodePte(unsigned long long pa, unsigned valid,
                                             unsigned leaf, unsigned readOnly, unsigned noExecute)
{
    if (!valid || !MwGpuPaValid(pa))
        return 0;
    if (!leaf)
        return pa | 3ull;
    pa |= 0x2c5ull;
    if (readOnly)
        pa &= ~0x80ull;
    if (noExecute)
        pa |= 1ull << 54;
    return pa;
}

static inline int MwPteRangeValid(unsigned level, unsigned start, unsigned count)
{
    return level < MW_GPU_PT_LEVELS && start < MW_GPU_PT_ENTRIES &&
           count <= MW_GPU_PT_ENTRIES - start;
}

typedef unsigned long long (*MW_ENCODE_ENTRY)(const void *entries, unsigned index, int leaf);
typedef void (*MW_CLEAN_PTES)(unsigned long long *entries, unsigned count);

static inline void MwApplyPtes(unsigned long long *table, unsigned start, unsigned count,
                               unsigned level, int repeat, const void *entries,
                               MW_ENCODE_ENTRY encode, MW_CLEAN_PTES clean)
{
    for (unsigned i = 0; i < count; i++)
        table[start + i] = encode(entries, repeat ? 0 : i, level == 0);
    clean(table + start, count);
}

typedef struct {
    unsigned Exception, Access, Source, Level;
} MW_AS_FAULT;

static inline MW_AS_FAULT MwDecodeAsFault(unsigned status)
{
    /* Panfrost AS_FAULTSTATUS and panfrost_exception_name. */
    MW_AS_FAULT fault = {status & 0xff, (status >> 8) & 3, status >> 16, 0};

    switch (fault.Exception & ~3u) {
    case 0xc0: /* translation */
    case 0xc8: /* permission */
    case 0xd0: /* table bus */
    case 0xd8: /* access flag */
    case 0xe0: /* input address size */
    case 0xe4: /* output address size */
    case 0xe8: /* memory attributes */
        fault.Level = 3u - (fault.Exception & 3u); /* Dxgk numbers leaves as zero */
        break;
    }
    return fault;
}

#endif
