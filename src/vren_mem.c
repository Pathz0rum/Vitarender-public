#include "vren_internal.h"

#include <stdlib.h>
#include <string.h>

/*
 * Independent GPU memory manager for VitaRender:
 * - Off-pool CPU metadata (doubly-linked free-list with block splitting & coalescing)
 * - Open-addressing pointer lookup table for O(1) vrenFree / vrenDeferredFree
 * - Per-frame lock-free bump scratch ring in GPU-mapped uncached LPDDR
 * - Frame-delayed garbage collector safe for multi-buffered SceGxm queues
 */

typedef struct VrenMemBlock {
    uint32_t offset;
    uint32_t size;
    bool     used;
    struct VrenMemBlock *prev;
    struct VrenMemBlock *next;
} VrenMemBlock;

typedef struct VrenPoolState {
    SceUID       uid;
    uint8_t     *base;
    uint32_t     size;
    uint32_t     used_bytes;
    uint32_t     peak_bytes;
    uint32_t     alloc_count;
    unsigned int usse_offset;
    bool         is_usse_v;
    bool         is_usse_f;
    VrenMemBlock *head;
    VrenMemBlock *free_hint;
} VrenPoolState;

/* Pointer -> (pool, block) hash table */
#define VREN_PTR_MAP_CAP  16384u
#define VREN_PTR_MAP_MASK (VREN_PTR_MAP_CAP - 1u)

typedef struct VrenPtrEntry {
    uintptr_t    key;       /* 0 = empty, 1 = tombstone */
    VrenMemBlock *block;
    uint8_t      pool_id;
} VrenPtrEntry;

/* Deferred GC queue per frame slot */
typedef struct VrenGcSlot {
    void    **items;
    uint32_t  count;
    uint32_t  cap;
} VrenGcSlot;

static VrenPoolState g_pools[VREN_MEM_POOL_COUNT];
static VrenPtrEntry  g_ptr_map[VREN_PTR_MAP_CAP];

/* Scratch ring state */
static SceUID   g_scratch_uid        = -1;
static uint8_t *g_scratch_base       = NULL;
static uint32_t g_scratch_per_frame  = 0;
static uint32_t g_scratch_num_slots  = 0;
static uint32_t g_scratch_cur_slot   = 0;
static uint32_t g_scratch_cur_offset = 0;

/* Deferred GC ring */
static VrenGcSlot g_gc_slots[VREN_GC_RING_SLOTS];
static uint32_t  g_gc_cur_slot = 0;

static inline uint32_t ptrHash(uintptr_t p) {
    uint32_t x = (uint32_t)(p >> 4);
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return x & VREN_PTR_MAP_MASK;
}

static void ptrMapInsert(void *ptr, uint8_t pool_id, VrenMemBlock *blk) {
    uintptr_t key = (uintptr_t)ptr;
    uint32_t idx = ptrHash(key);
    for (uint32_t i = 0; i < VREN_PTR_MAP_CAP; ++i) {
        VrenPtrEntry *e = &g_ptr_map[(idx + i) & VREN_PTR_MAP_MASK];
        if (e->key == 0 || e->key == key) {
            e->key     = key;
            e->pool_id = pool_id;
            e->block   = blk;
            return;
        }
    }
    vrenLog("mem: ptr map overflow (cap=%u)", VREN_PTR_MAP_CAP);
}

static bool ptrMapRemove(void *ptr, uint8_t *out_pool, VrenMemBlock **out_blk) {
    uintptr_t key = (uintptr_t)ptr;
    uint32_t idx = ptrHash(key);
    for (uint32_t i = 0; i < VREN_PTR_MAP_CAP; ++i) {
        uint32_t pos = (idx + i) & VREN_PTR_MAP_MASK;
        VrenPtrEntry *e = &g_ptr_map[pos];
        if (e->key == 0) return false;
        if (e->key == key) {
            *out_pool = e->pool_id;
            *out_blk  = e->block;
            /* Backward-shift subsequent cluster entries so tombstones never accumulate */
            uint32_t hole = pos;
            for (uint32_t step = 1; step < VREN_PTR_MAP_CAP; ++step) {
                uint32_t cur = (pos + step) & VREN_PTR_MAP_MASK;
                if (g_ptr_map[cur].key == 0) break;
                uint32_t home = ptrHash(g_ptr_map[cur].key);
                if (((hole - home) & VREN_PTR_MAP_MASK) < ((cur - home) & VREN_PTR_MAP_MASK)) {
                    g_ptr_map[hole] = g_ptr_map[cur];
                    hole = cur;
                }
            }
            g_ptr_map[hole].key   = 0;
            g_ptr_map[hole].block = NULL;
            return true;
        }
    }
    return false;
}

static bool initPool(VrenMemPool id, const char *name, SceKernelMemBlockType mtype,
                     uint32_t size, uint32_t align, bool map_v_usse, bool map_f_usse) {
    VrenPoolState *p = &g_pools[id];
    memset(p, 0, sizeof(*p));
    p->uid = -1;
    if (size == 0) return true;

    size = VREN_ALIGN_UP(size, align);
    SceUID uid = sceKernelAllocMemBlock(name, mtype, (int)size, NULL);
    if (uid < 0) {
        vrenLog("mem: sceKernelAllocMemBlock(%s, %u bytes) failed: 0x%08X", name, size, uid);
        return false;
    }

    void *base = NULL;
    int r = sceKernelGetMemBlockBase(uid, &base);
    if (r < 0 || !base) {
        vrenLog("mem: sceKernelGetMemBlockBase(%s) failed: 0x%08X", name, r);
        sceKernelFreeMemBlock(uid);
        return false;
    }

    if (map_v_usse) {
        r = sceGxmMapVertexUsseMemory(base, size, &p->usse_offset);
        p->is_usse_v = true;
    } else if (map_f_usse) {
        r = sceGxmMapFragmentUsseMemory(base, size, &p->usse_offset);
        p->is_usse_f = true;
    } else {
        r = sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    }
    if (r < 0) {
        vrenLog("mem: GXM map failed for %s: 0x%08X", name, r);
        sceKernelFreeMemBlock(uid);
        return false;
    }

    VrenMemBlock *root = (VrenMemBlock *)calloc(1, sizeof(VrenMemBlock));
    if (!root) {
        sceKernelFreeMemBlock(uid);
        return false;
    }
    root->offset = 0;
    root->size   = size;
    root->used   = false;

    p->uid       = uid;
    p->base      = (uint8_t *)base;
    p->size      = size;
    p->head      = root;
    p->free_hint = root;

    vrenLog("mem: pool %-12s base=%p size=%u KiB%s",
           name, base, size / 1024u,
           (map_v_usse || map_f_usse) ? " (USSE)" : "");
    return true;
}

static void destroyPool(VrenMemPool id) {
    VrenPoolState *p = &g_pools[id];
    VrenMemBlock *blk = p->head;
    while (blk) {
        VrenMemBlock *nxt = blk->next;
        free(blk);
        blk = nxt;
    }
    if (p->base) {
        if (p->is_usse_v)      sceGxmUnmapVertexUsseMemory(p->base);
        else if (p->is_usse_f) sceGxmUnmapFragmentUsseMemory(p->base);
        else                   sceGxmUnmapMemory(p->base);
    }
    if (p->uid >= 0) {
        sceKernelFreeMemBlock(p->uid);
    }
    memset(p, 0, sizeof(*p));
    p->uid = -1;
}

bool vrenMemInit(const VrenConfig *cfg) {
    memset(g_pools, 0, sizeof(g_pools));
    memset(g_ptr_map, 0, sizeof(g_ptr_map));
    memset(g_gc_slots, 0, sizeof(g_gc_slots));

    SceKernelFreeMemorySizeInfo free_info;
    memset(&free_info, 0, sizeof(free_info));
    free_info.size = sizeof(free_info);
    sceKernelGetFreeMemorySize(&free_info);
    vrenLog("mem: free before pools: user=%u MiB, cdram=%u MiB, phycont=%u MiB",
           (uint32_t)(free_info.size_user / (1024u * 1024u)),
           (uint32_t)(free_info.size_cdram / (1024u * 1024u)),
           (uint32_t)(free_info.size_phycont / (1024u * 1024u)));

    /* 1. Allocate fixed-size USSE, SLOW, and scratch ring first so RAM pool sizes accurately */
    uint32_t v_usse_size = cfg->patcher_v_usse_size ? cfg->patcher_v_usse_size : 2u << 20;
    uint32_t f_usse_size = cfg->patcher_f_usse_size ? cfg->patcher_f_usse_size : 2u << 20;

    if (!initPool(VREN_MEM_SLOW,   "VREN_SLOW",   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,         2u << 20,   4096u, false, false)) return false;
    if (!initPool(VREN_MEM_USSE_V, "VREN_USSE_V", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, v_usse_size, 4096u, true,  false)) return false;
    if (!initPool(VREN_MEM_USSE_F, "VREN_USSE_F", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, f_usse_size, 4096u, false, true))  return false;

    /* Per-frame scratch ring buffer */
    g_scratch_num_slots = (cfg->display_buffers >= 2 && cfg->display_buffers <= VREN_MAX_DISPLAY_BUFFERS)
                          ? cfg->display_buffers : 3u;
    g_scratch_per_frame = cfg->scratch_size_per_frame ? VREN_ALIGN_UP(cfg->scratch_size_per_frame, 4096u) : (4u << 20);
    uint32_t total_scratch = g_scratch_per_frame * g_scratch_num_slots;

    g_scratch_uid = sceKernelAllocMemBlock("VREN_SCRATCH", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                           (int)total_scratch, NULL);
    if (g_scratch_uid < 0) {
        vrenLog("mem: failed to alloc scratch ring (%u KiB): 0x%08X", total_scratch / 1024u, g_scratch_uid);
        return false;
    }
    void *sbase = NULL;
    sceKernelGetMemBlockBase(g_scratch_uid, &sbase);
    int r = sceGxmMapMemory(sbase, total_scratch, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0) {
        vrenLog("mem: failed to map scratch ring: 0x%08X", r);
        return false;
    }
    g_scratch_base       = (uint8_t *)sbase;
    g_scratch_cur_slot   = 0;
    g_scratch_cur_offset = 0;

    /* 2. Query remaining free memory and size CDRAM & GPU-mapped RAM pools */
    sceKernelGetFreeMemorySize(&free_info);

    uint32_t cdram_size = cfg->cdram_pool_size;
    if (cdram_size == 0) {
        /* Leave headroom for display FBs + depth buffer (~16 MiB) plus any caller reserve */
        uint32_t reserve = cfg->cdram_reserve_bytes ? (cfg->cdram_reserve_bytes + (12u << 20)) : (16u << 20);
        uint32_t avail   = (free_info.size_cdram > (int)reserve) ? (uint32_t)(free_info.size_cdram - (int)reserve) : (16u << 20);
        cdram_size = avail & ~((256u << 10) - 1u);
        if (cdram_size < (8u << 20)) cdram_size = (8u << 20);
    }

    uint32_t ram_size = cfg->ram_pool_size;
    if (ram_size == 0) {
        /* Leave caller reserve + 8 MiB headroom for GXM context rings and OS threads */
        uint32_t reserve = (cfg->ram_reserve_bytes ? cfg->ram_reserve_bytes : (16u << 20)) + (8u << 20);
        uint32_t avail   = (free_info.size_user > (int)reserve) ? (uint32_t)(free_info.size_user - (int)reserve) : (8u << 20);
        ram_size = avail & ~4095u;
        if (ram_size > (64u << 20)) ram_size = (64u << 20);
        if (ram_size < (4u << 20)) ram_size = (4u << 20);
    }

    if (!initPool(VREN_MEM_VRAM, "VREN_CDRAM", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,   cdram_size, 256u << 10, false, false)) return false;
    if (!initPool(VREN_MEM_RAM,  "VREN_RAM",   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, ram_size,   4096u,      false, false)) return false;

    vrenLog("mem: scratch ring base=%p (%u slots x %u KiB)",
           sbase, g_scratch_num_slots, g_scratch_per_frame / 1024u);
    return true;
}

void vrenMemShutdown(void) {
    vrenGcFlushAll();

    for (uint32_t i = 0; i < VREN_GC_RING_SLOTS; ++i) {
        free(g_gc_slots[i].items);
        g_gc_slots[i].items = NULL;
        g_gc_slots[i].count = 0;
        g_gc_slots[i].cap   = 0;
    }

    if (g_scratch_base) {
        sceGxmUnmapMemory(g_scratch_base);
        g_scratch_base = NULL;
    }
    if (g_scratch_uid >= 0) {
        sceKernelFreeMemBlock(g_scratch_uid);
        g_scratch_uid = -1;
    }

    for (int i = VREN_MEM_POOL_COUNT - 1; i >= 0; --i) {
        destroyPool((VrenMemPool)i);
    }
}

void vrenMemGetUsseBase(VrenMemPool pool, void **base, uint32_t *size, unsigned int *offset) {
    VrenPoolState *p = &g_pools[pool];
    if (base)   *base   = p->base;
    if (size)   *size   = p->size;
    if (offset) *offset = p->usse_offset;
}

void *vrenAllocAligned(uint32_t size, uint32_t alignment, VrenMemPool pool) {
    if (size == 0 || pool >= VREN_MEM_POOL_COUNT) return NULL;
    if (alignment < 16u) alignment = 16u;
    size = VREN_ALIGN_UP(size, 16u);

    VrenPoolState *p = &g_pools[pool];
    if (!p->base) return NULL;

    VrenMemBlock *start = p->free_hint ? p->free_hint : p->head;
    VrenMemBlock *blk   = start;
    bool wrapped = false;
    while (blk) {
        if (!blk->used) {
            uint32_t aligned_off = VREN_ALIGN_UP(blk->offset, alignment);
            uint32_t pad = aligned_off - blk->offset;
            if (blk->size >= pad + size) {
                /* Split leading alignment padding if non-zero */
                if (pad > 0) {
                    VrenMemBlock *pre = (VrenMemBlock *)calloc(1, sizeof(VrenMemBlock));
                    if (!pre) return NULL;
                    pre->offset = blk->offset;
                    pre->size   = pad;
                    pre->used   = false;
                    pre->prev   = blk->prev;
                    pre->next   = blk;
                    if (blk->prev) blk->prev->next = pre;
                    else           p->head         = pre;
                    blk->prev   = pre;
                    blk->offset = aligned_off;
                    blk->size  -= pad;
                }

                /* Split trailing remainder if large enough */
                if (blk->size > size) {
                    VrenMemBlock *rem = (VrenMemBlock *)calloc(1, sizeof(VrenMemBlock));
                    if (!rem) return NULL;
                    rem->offset = blk->offset + size;
                    rem->size   = blk->size - size;
                    rem->used   = false;
                    rem->prev   = blk;
                    rem->next   = blk->next;
                    if (blk->next) blk->next->prev = rem;
                    blk->next = rem;
                    blk->size = size;
                }

                blk->used = true;
                p->free_hint = blk->next ? blk->next : p->head;
                p->used_bytes += blk->size;
                if (p->used_bytes > p->peak_bytes) p->peak_bytes = p->used_bytes;
                p->alloc_count++;

                void *ptr = p->base + blk->offset;
                ptrMapInsert(ptr, (uint8_t)pool, blk);
                return ptr;
            }
        }
        blk = blk->next;
        if (!blk && !wrapped && start != p->head) {
            blk     = p->head;
            wrapped = true;
        }
        if (wrapped && blk == start) break;
    }

    vrenLog("mem: OOM in pool %d (req=%u align=%u free=%u)",
           (int)pool, size, alignment, p->size - p->used_bytes);
    return NULL;
}

void *vrenAlloc(uint32_t size, VrenMemPool pool) {
    return vrenAllocAligned(size, 16u, pool);
}

void vrenFree(void *ptr) {
    if (!ptr) return;
    uint8_t pool_id = 0;
    VrenMemBlock *blk = NULL;
    if (!ptrMapRemove(ptr, &pool_id, &blk) || !blk) {
        return;
    }

    VrenPoolState *p = &g_pools[pool_id];
    if (!blk->used) return;

    blk->used = false;
    p->used_bytes -= blk->size;
    if (p->alloc_count > 0) p->alloc_count--;

    /* Coalesce with next free block */
    if (blk->next && !blk->next->used) {
        VrenMemBlock *nxt = blk->next;
        if (p->free_hint == nxt) p->free_hint = blk;
        blk->size += nxt->size;
        blk->next  = nxt->next;
        if (nxt->next) nxt->next->prev = blk;
        free(nxt);
    }

    /* Coalesce with previous free block */
    if (blk->prev && !blk->prev->used) {
        VrenMemBlock *prv = blk->prev;
        if (p->free_hint == blk) p->free_hint = prv;
        prv->size += blk->size;
        prv->next  = blk->next;
        if (blk->next) blk->next->prev = prv;
        free(blk);
        blk = prv;
    }
    p->free_hint = blk;
}

void vrenDeferredFree(void *ptr) {
    if (!ptr) return;
    VrenGcSlot *slot = &g_gc_slots[g_gc_cur_slot];
    if (slot->count >= slot->cap) {
        uint32_t new_cap = slot->cap ? (slot->cap * 2u) : 64u;
        void **new_items = (void **)realloc(slot->items, new_cap * sizeof(void *));
        if (!new_items) {
            vrenFree(ptr);
            return;
        }
        slot->items = new_items;
        slot->cap   = new_cap;
    }
    slot->items[slot->count++] = ptr;
}

void vrenGcTick(uint64_t frame_index) {
    g_gc_cur_slot = (uint32_t)(frame_index % VREN_GC_RING_SLOTS);
    VrenGcSlot *slot = &g_gc_slots[g_gc_cur_slot];
    for (uint32_t i = 0; i < slot->count; ++i) {
        vrenFree(slot->items[i]);
    }
    slot->count = 0;
}

void vrenGcFlushAll(void) {
    for (uint32_t s = 0; s < VREN_GC_RING_SLOTS; ++s) {
        for (uint32_t i = 0; i < g_gc_slots[s].count; ++i) {
            vrenFree(g_gc_slots[s].items[i]);
        }
        g_gc_slots[s].count = 0;
    }
}

uint32_t vrenGcPendingCount(void) {
    uint32_t total = 0;
    for (uint32_t s = 0; s < VREN_GC_RING_SLOTS; ++s) {
        total += g_gc_slots[s].count;
    }
    return total;
}

void vrenScratchBeginFrame(uint64_t frame_index) {
    if (g_scratch_num_slots == 0) return;
    g_scratch_cur_slot   = (uint32_t)(frame_index % g_scratch_num_slots);
    g_scratch_cur_offset = 0;
}

void *vrenAllocScratch(uint32_t size, uint32_t alignment) {
    if (!g_scratch_base || size == 0) return NULL;
    if (alignment < 4u) alignment = 4u;
    uint32_t off = VREN_ALIGN_UP(g_scratch_cur_offset, alignment);
    if (off + size > g_scratch_per_frame) {
        vrenLog("mem: scratch ring overflow (used=%u req=%u cap=%u)",
               g_scratch_cur_offset, size, g_scratch_per_frame);
        return NULL;
    }
    g_scratch_cur_offset = off + size;
    return g_scratch_base + (g_scratch_cur_slot * g_scratch_per_frame) + off;
}

uint32_t vrenScratchUsed(void) {
    return g_scratch_cur_offset;
}

uint32_t vrenScratchCapacity(void) {
    return g_scratch_per_frame;
}

uint32_t vrenMemTotal(VrenMemPool pool) {
    if (pool >= VREN_MEM_POOL_COUNT) return 0;
    return g_pools[pool].size;
}

uint32_t vrenMemFree(VrenMemPool pool) {
    if (pool >= VREN_MEM_POOL_COUNT) return 0;
    return g_pools[pool].size - g_pools[pool].used_bytes;
}

void vrenGetMemStats(VrenMemPool pool, VrenMemStats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (pool >= VREN_MEM_POOL_COUNT) return;
    VrenPoolState *p = &g_pools[pool];
    out->total_bytes     = p->size;
    out->used_bytes      = p->used_bytes;
    out->free_bytes      = p->size - p->used_bytes;
    out->peak_used_bytes = p->peak_bytes;
    out->alloc_count     = p->alloc_count;
}
