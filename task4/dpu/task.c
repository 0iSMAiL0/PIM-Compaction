/*
 * task.c - DPU binary for full-offload compaction (task4)
 *
 * Receives a compressed page map from the host, scans + simulates copies
 * entirely on the DPU, then returns results so the host stays consistent.
 *
 * Two output modes (set DPU_OUTPUT_PAIRS or DPU_OUTPUT_MAP below):
 *   v1 DPU_OUTPUT_PAIRS — writes a migration pair list; host calls migrate_block().
 *   v2 DPU_OUTPUT_MAP   — writes the updated compressed map; host rebuilds state.
 *
 * Execution model:
 *   Phase 0: tasklet 0    — WRAM alloc, map load MRAM->WRAM, scan, emit output
 *   Phase 1: all tasklets — fake MRAM copies per cluster (v1: one big pass; v2: per cluster)
 *   Phase 2: tasklet 0    — record perf results
 */

#include <stdint.h>
#include <string.h>
#include <defs.h>
#include <mram.h>
#include <alloc.h>
#include <perfcounter.h>
#include <barrier.h>
#include "common.h"

#define STEP_SIZE 2048
#define MRAM_DMA_MAX 2048u  // UPMEM mram_read/write hard limit per call 

#ifndef DPU_PAIR_WRAM_CAP
#define DPU_PAIR_WRAM_CAP 3584u
#endif

#ifndef DPU_SCAN_WRAM_BUDGET
#define DPU_SCAN_WRAM_BUDGET (60u * 1024u)
#endif

#ifndef COMPACT_CLUSTER_MAX
#define COMPACT_CLUSTER_MAX 32u
#endif

/* ============================================================
 * Output mode -- comment out one line, uncomment the other.
 *
 *  DPU_OUTPUT_PAIRS (v1, default)
 *      Writes a migration pair list to DPU_MIGRATION_PAIRS (32 KB MRAM).
 *      Host reads the list and calls migrate_block() for each record.
 *
 *  DPU_OUTPUT_MAP (v2)
 *      Iterative: scan one cluster → copy immediately → repeat.
 *      Pairs live only in a small WRAM buffer (V2_CLUSTER_CAP entries);
 *      no large MRAM pair list (saves 32 KB).  Map stays consistent in
 *      WRAM throughout; at the end it is written back to DPU_PAGE_MAP.
 *      Host rebuilds buddy-allocator state from the map.
 *
 *  NOTE: the matching define in compact_dpu_fulloffload.cpp must agree.
 * ============================================================ */
#define DPU_OUTPUT_PAIRS    /* v1 – pair list written to DPU_MIGRATION_PAIRS  */
//#define DPU_OUTPUT_MAP  /* v2 – updated map written back to DPU_PAGE_MAP */

typedef struct {
    uint16_t pfn;
    uint8_t order;
    uint8_t pad;
} block_ref_t;

// Chunked MRAM->WRAM load: mram_read accepts at most 2048 bytes per call
static void mram_read_chunked(const __mram_ptr void *mram_src, void *wram_dst, uint32_t nb_bytes)
{
    uint32_t off = 0;
    while (off < nb_bytes) {
        uint32_t chunk = nb_bytes - off;
        if (chunk > MRAM_DMA_MAX) chunk = MRAM_DMA_MAX;
        mram_read((const __mram_ptr void *)((const uint8_t __mram_ptr *)mram_src + off),
                  (uint8_t *)wram_dst + off, chunk);
        off += chunk;
    }
}

// Chunked WRAM->MRAM store: mram_write accepts at most 2048 bytes per call
static void mram_write_chunked(const void *wram_src, __mram_ptr void *mram_dst, uint32_t nb_bytes)
{
    uint32_t off = 0;
    while (off < nb_bytes) {
        uint32_t chunk = nb_bytes - off;
        if (chunk > MRAM_DMA_MAX) chunk = MRAM_DMA_MAX;
        mram_write((const void *)((const uint8_t *)wram_src + off),
                   (__mram_ptr void *)((__mram_ptr uint8_t *)mram_dst + off), chunk);
        off += chunk;
    }
}

// WRAM host-accessible variables 
__host dpu_arguments_t DPU_INPUT_ARGUMENTS;
__host dpu_results_t   DPU_RESULTS;

// MRAM variables 

// Compressed page map: sent once by host, updated in place by DPU. 
__mram_noinit compressed_page_t DPU_PAGE_MAP[MAX_ZONE_PAGES];  // uint32_t * 8K pages = 32KB

// v1 only: pair list written by Phase 0, read by Phase 1 for copies, returned to host.
//          Not used in v2 (DPU_OUTPUT_MAP) — saves 32 KB MRAM.
#ifdef DPU_OUTPUT_PAIRS
__mram_noinit migration_pair_t DPU_MIGRATION_PAIRS[MAX_ZONE_PAGES / 2 + 2]; // 8 bytes * 4K pairs = 32 KB
#endif /* DPU_OUTPUT_PAIRS */

// Fake heap: read/written only to simulate realistic MRAM cycle counts
#define FAKE_HEAP_SIZE (2u * 1024u * 1024u)
#define FAKE_HEAP_MASK (FAKE_HEAP_SIZE - 1u)
__mram_noinit uint8_t MRAM_FAKE_HEAP[FAKE_HEAP_SIZE];

/* BARRIER_INIT(my_barrier, NR_TASKLETS); */ /* single-tasklet: no barriers needed */

// Shared WRAM state (written by tasklet 0)
static uint32_t wram_nr_pairs;
static uint32_t wram_new_migrate_pfn;
static uint32_t wram_new_free_pfn;
static uint8_t *all_page_bufs; // [NR_TASKLETS][STEP_SIZE]

// Timing counters
static perfcounter_t shared_scan_cycles;
static perfcounter_t shared_copy_start;

// v1 only: MRAM-backed pair write buffer (~1 KB WRAM).  Not needed in v2.
#ifdef DPU_OUTPUT_PAIRS
// Batch 128 pairs (1024 B) into one mram_write instead of one call per pair.
// uint64_t ensures the 8-byte WRAM alignment required by the UPMEM DMA checker.
// sizeof(uint64_t) == sizeof(migration_pair_t) == 8, so index arithmetic is identical.
#define PAIR_FLUSH_BATCH 128u
static uint64_t pair_write_buf[PAIR_FLUSH_BATCH];
static uint32_t pair_write_count;
static uint32_t pair_write_base;
// Phase 1: each tasklet reads pairs in batches of 32 (256 B) instead of one at a time.
#define PAIR_READ_BATCH 32u
#endif /* DPU_OUTPUT_PAIRS */

// v2 only: small WRAM cluster buffer — one cluster's pairs, no MRAM list needed.
#ifdef DPU_OUTPUT_MAP
#define V2_CLUSTER_CAP COMPACT_CLUSTER_MAX
static migration_pair_t v2_cluster_pairs[V2_CLUSTER_CAP];
static uint32_t         v2_cluster_count;
static int              v2_done;
/* Scan state persists across cluster iterations (tasklet 0 writes before barrier) */
static compressed_page_t *v2_wram_map;
static uint32_t  v2_nr_pages;
static uint32_t  v2_pair_cap;
static uint32_t  v2_page_limit;
static uint32_t  v2_mode;
static uint32_t  v2_target_order;
static uint32_t  v2_migrate_pfn;
static uint32_t  v2_free_pfn;
static uint32_t  v2_nr_pairs;
static uint32_t  v2_pages_migrated;
static uint32_t  v2_pending_src_count;
static uint32_t  v2_pending_free_count;
static int       v2_target_satisfied;
static block_ref_t *v2_pending_src;
static block_ref_t *v2_pending_free;
static uint32_t  v2_pending_cap_val;
static perfcounter_t v2_scan_total;
static perfcounter_t v2_copy_total;
#endif /* DPU_OUTPUT_MAP */

/*
============================================================
   Helpers - WRAM compressed map operations
============================================================ 
*/

/*
   Returns 1 iff there is an aligned, all-free block of size 1 << target_order
   anywhere in the WRAM map.
   The caller is
   responsible for keeping the IS_FREE bit in wram_map consistent with the
   post-migration state (we set it on src, clear it on dst after each pair).
*/
static int target_block_available(compressed_page_t *map, uint32_t nr_pages, uint32_t target_order)
{
    uint32_t block_size = 1u << target_order;
    if (block_size == 0u || block_size > nr_pages) return 0;
    for (uint32_t start = 0; start + block_size <= nr_pages; start += block_size) {
        uint32_t i;
        for (i = 0; i < block_size; i++)
            if (!(map[start + i] & CPG_FLAG_IS_FREE)) break;
        if (i == block_size) return 1;
    }
    return 0;
}

static uint32_t cpg_order(compressed_page_t pg)
{
    return (pg >> CPG_ORDER_SHIFT) & CPG_ORDER_MASK;
}

static uint32_t cpg_head_idx(compressed_page_t pg)
{
    return (pg >> CPG_HEAD_IDX_SHIFT) & CPG_HEAD_IDX_MASK;
}

static void set_block_in_map(compressed_page_t *map, uint32_t head_idx, uint32_t order,
                             int is_free, int is_movable)
{
    /* Fast path: order-0 is by far the most common case (fixed0 allocation).
       One direct write avoids the loop, conditional expressions, and extra encode. */
    if (order == 0) {
        map[head_idx] = cpg_encode(is_free, is_movable, 1, 0, 0, (int)CPG_NO_HEAD);
        return;
    }
    uint32_t size = 1u << order;
    for (uint32_t i = 0; i < size; i++) {
        map[head_idx + i] = cpg_encode(is_free, is_movable,
                                       i == 0, i != 0,
                                       i == 0 ? (int)order : 0,
                                       i == 0 ? (int)CPG_NO_HEAD : (int)head_idx);
    }
}

/* 
  Advance *pfn forward until a movable occupied page is found.
  Returns 1 if found (*pfn = target PFN), 0 if the scan is exhausted. 
*/
static int scan_next_migrate(compressed_page_t *map, uint32_t *pfn, uint32_t limit,
                             uint32_t *src_pfn, uint32_t *src_order)
{
    while (*pfn < limit) {
        compressed_page_t pg = map[*pfn];

        /* Fast path: occupied movable head (most common with fixed0 alloc).
           One mask check covers !is_free + is_movable + is_head + !is_tail together,
           avoiding four separate variable extractions before the branch chain. */
        if ((pg & (CPG_FLAG_IS_FREE | CPG_FLAG_IS_MOVABLE |
                   CPG_FLAG_IS_HEAD | CPG_FLAG_IS_TAIL))
                == (CPG_FLAG_IS_MOVABLE | CPG_FLAG_IS_HEAD)) {
            *src_pfn   = *pfn;
            *src_order = cpg_order(pg);
            return 1;
        }

        /* Slow path: free, unmovable, or tail pages */
        uint32_t order = cpg_order(pg);
        int is_free    = (pg & CPG_FLAG_IS_FREE)    ? 1 : 0;
        int is_movable = (pg & CPG_FLAG_IS_MOVABLE) ? 1 : 0;
        int is_head    = (pg & CPG_FLAG_IS_HEAD)    ? 1 : 0;
        int is_tail    = (pg & CPG_FLAG_IS_TAIL)    ? 1 : 0;

        if (is_free) {
            if (is_tail) {
                uint32_t h_idx = cpg_head_idx(pg);
                uint32_t h_ord = cpg_order(map[h_idx]);
                *pfn = h_idx + (1u << h_ord);
            } else {
                *pfn += (is_head && order > 0) ? (1u << order) : 1u;
            }
            continue;
        }

        if (!is_movable) {
            if (is_tail) {
                uint32_t h_idx = cpg_head_idx(pg);
                uint32_t h_ord = cpg_order(map[h_idx]);
                *pfn = h_idx + (1u << h_ord);
            } else if (is_head && order > 0) {
                *pfn += 1u << order;
            } else {
                (*pfn)++;
            }
            continue;
        }

        /* Movable tail: jump past its compound block */
        {
            uint32_t h_idx = cpg_head_idx(pg);
            uint32_t h_ord = cpg_order(map[h_idx]);
            *pfn = h_idx + (1u << h_ord);
        }
    }
    return 0;
}

static uint32_t largest_aligned_order_dpu(uint32_t pfn, uint32_t pages_remaining)
{
    int order;
    for (order = 10; order >= 0; order--) {
        uint32_t size = 1u << order;
        if ((pfn % size) == 0u && size <= pages_remaining) return (uint32_t)order;
    }
    return 0u;
}

/*
  Retreat *pfn backward until a free block is found.
  Returns 1 if found, 0 if the scan is exhausted.
*/
static int scan_next_free_block(compressed_page_t *map, uint32_t *pfn, uint32_t limit,
                                uint32_t *free_pfn, uint32_t *free_order)
{
    while (*pfn > limit) {
        compressed_page_t pg = map[*pfn];

        /* Fast path: occupied non-tail page → step back one.
           When scanning backward through the occupied zone, most pages are
           single-page heads.  Compound blocks are skipped via their tail
           (the last page, which the backward scan always hits first), so
           seeing a non-tail occupied page means it's a single-page block
           or a compound head that was already jumped to — just decrement. */
        if (!(pg & CPG_FLAG_IS_FREE) && !(pg & CPG_FLAG_IS_TAIL)) {
            if (*pfn == 0) return 0;
            (*pfn)--;
            continue;
        }

        int is_free = (pg & CPG_FLAG_IS_FREE) ? 1 : 0;
        int is_tail = (pg & CPG_FLAG_IS_TAIL) ? 1 : 0;

        if (!is_free) {
            /* Occupied tail: jump to just before the compound block's head */
            uint32_t h_idx = cpg_head_idx(pg);
            *pfn = (h_idx > 0) ? h_idx - 1u : 0u;
            continue;
        }

        uint32_t h_idx = is_tail ? cpg_head_idx(pg) : *pfn;
        uint32_t h_order = cpg_order(map[h_idx]);
        uint32_t h_size = 1u << h_order;
        uint32_t h_end = h_idx + h_size;

        if (h_idx > limit) {
            *free_pfn = h_idx;
            *free_order = h_order;
            *pfn = (h_idx > 0) ? h_idx - 1u : 0u;
            return 1;
        }

        // Block straddles limit: h_idx <= limit but h_end > limit (guaranteed
        // since *pfn > limit and *pfn is within this block). Split at the
        // boundary in the WRAM map: re-register [h_idx, limit] as aligned free
        // sub-blocks, re-register [limit+1, h_end-1] as aligned free sub-blocks.
        // Then set *pfn = h_end-1 and continue; the next iteration will find
        // the topmost upper sub-block (head > limit) and return it normally.
        {
#ifdef DPU_OUTPUT_MAP
            /* v2: map is written back to host — lower portion must be consistent.
               Re-register [h_idx, limit] as properly aligned free sub-blocks so the
               host does not see stale "tail of large block" encoding for these pages. */
            {
                uint32_t lo = h_idx;
                while (lo <= limit) {
                    uint32_t lo_order = largest_aligned_order_dpu(lo, limit + 1u - lo);
                    set_block_in_map(map, lo, lo_order, 1, 1);
                    lo += 1u << lo_order;
                }
            }
#endif
            /* v1: lower portion is already behind both scanners, never revisited.
               Skipping the re-registration is safe and saves a few cycles.
            uint32_t lo = h_idx;
            while (lo <= limit) {
                uint32_t lo_order = largest_aligned_order_dpu(lo, limit + 1u - lo);
                set_block_in_map(map, lo, lo_order, 1, 1);
                lo += 1u << lo_order;
            }
            */
            uint32_t hi = limit + 1u;
            while (hi < h_end) {
                uint32_t hi_order = largest_aligned_order_dpu(hi, h_end - hi);
                set_block_in_map(map, hi, hi_order, 1, 1);
                hi += 1u << hi_order;
            }
        }
        *pfn = h_end - 1u;
        /* continue falls through to re-process from h_end-1 */
    }
    return 0;
}

static int valid_pending_block(compressed_page_t *map, uint32_t nr_pages,
                               block_ref_t b, int expect_free)
{
    if ((uint32_t)b.pfn >= nr_pages) return 0;
    compressed_page_t pg = map[b.pfn];
    int is_head = (pg & CPG_FLAG_IS_HEAD) ? 1 : 0;
    int is_free = (pg & CPG_FLAG_IS_FREE) ? 1 : 0;
    return is_head && is_free == expect_free && cpg_order(pg) == (uint32_t)b.order;
}

static void prune_pending_blocks(compressed_page_t *map, uint32_t nr_pages,
                                 block_ref_t *blocks, uint32_t *count,
                                 int expect_free)
{
    uint32_t out = 0;
    for (uint32_t i = 0; i < *count; i++) {
        if (valid_pending_block(map, nr_pages, blocks[i], expect_free))
            blocks[out++] = blocks[i];
    }
    *count = out;
}

static uint32_t pending_block_pages(const block_ref_t *blocks, uint32_t count)
{
    uint32_t pages = 0;
    for (uint32_t i = 0; i < count; i++)
        pages += 1u << blocks[i].order;
    return pages;
}

static int append_pending_block(block_ref_t *blocks, uint32_t *count,
                                uint32_t cap, uint32_t pfn, uint32_t order)
{
    if (*count >= cap) return 0;
    blocks[*count].pfn = (uint16_t)pfn;
    blocks[*count].order = (uint8_t)order;
    blocks[*count].pad = 0;
    (*count)++;
    return 1;
}

/* Order-preserving erase — required for pending_src so processing order matches CPU. */
static void erase_pending_block(block_ref_t *blocks, uint32_t *count, uint32_t idx)
{
    for (uint32_t i = idx + 1; i < *count; i++)
        blocks[i - 1] = blocks[i];
    (*count)--;
}

/* O(1) unordered erase — safe for pending_free because the best-free scan checks
   all remaining entries regardless of order; swapping with last is invisible. */
static void erase_pending_block_fast(block_ref_t *blocks, uint32_t *count, uint32_t idx)
{
    (*count)--;
    if (idx < *count)
        blocks[idx] = blocks[*count];
}

static int isolate_migrate_batch_dpu(compressed_page_t *map,
                                     uint32_t *migrate_pfn, uint32_t free_pfn,
                                     uint32_t page_budget,
                                     block_ref_t *pending_src,
                                     uint32_t *pending_src_count,
                                     uint32_t pending_cap)
{
    uint32_t pages = 0;
    while (pages < page_budget && *migrate_pfn < free_pfn) {
        uint32_t src_pfn = 0, src_order = 0;
        if (!scan_next_migrate(map, migrate_pfn, free_pfn, &src_pfn, &src_order))
            break;
        if (!append_pending_block(pending_src, pending_src_count, pending_cap, src_pfn, src_order))
            return 0;
        pages += 1u << src_order;
        *migrate_pfn = src_pfn + (1u << src_order);
    }
    return 1;
}

static int isolate_free_batch_dpu(compressed_page_t *map,
                                  uint32_t *free_pfn, uint32_t migrate_pfn,
                                  uint32_t page_budget,
                                  block_ref_t *pending_free,
                                  uint32_t *pending_free_count,
                                  uint32_t pending_cap)
{
    uint32_t pages = 0;
    while (pages < page_budget && *free_pfn > migrate_pfn) {
        uint32_t dst_pfn = 0, dst_order = 0;
        if (!scan_next_free_block(map, free_pfn, migrate_pfn, &dst_pfn, &dst_order))
            break;
        if (!append_pending_block(pending_free, pending_free_count, pending_cap, dst_pfn, dst_order))
            return 0;
        pages += 1u << dst_order;
    }
    return 1;
}

#ifdef DPU_OUTPUT_PAIRS
static int emit_migration_pair(uint32_t idx, uint32_t src_pfn,
                               uint32_t dst_pfn, uint32_t order)
{
    (void)idx; /* MRAM position now tracked by pair_write_base + pair_write_count */
    migration_pair_t *p = (migration_pair_t *)&pair_write_buf[pair_write_count];
    p->src_pfn = (uint16_t)src_pfn;
    p->dst_pfn = (uint16_t)dst_pfn;
    p->order   = (uint8_t)order;
    p->pad[0]  = 0; p->pad[1] = 0; p->pad[2] = 0;
    pair_write_count++;
    if (pair_write_count == PAIR_FLUSH_BATCH) {
        mram_write(pair_write_buf,
                   (__mram_ptr uint64_t *)DPU_MIGRATION_PAIRS + pair_write_base,
                   PAIR_FLUSH_BATCH * sizeof(migration_pair_t));
        pair_write_base  += PAIR_FLUSH_BATCH;
        pair_write_count  = 0;
    }
    return 1;
}

static void flush_pair_write_buf(void)
{
    if (pair_write_count == 0) return;
    mram_write(pair_write_buf,
               (__mram_ptr uint64_t *)DPU_MIGRATION_PAIRS + pair_write_base,
               pair_write_count * sizeof(migration_pair_t));
    pair_write_base += pair_write_count;
    pair_write_count = 0;
}
#endif /* DPU_OUTPUT_PAIRS */

static int match_pending_blocks_dpu(compressed_page_t *map, uint32_t nr_pages,
                                    block_ref_t *pending_src, uint32_t *pending_src_count,
                                    block_ref_t *pending_free, uint32_t *pending_free_count,
                                    uint32_t pending_cap,
                                    uint32_t *nr_pairs, uint32_t pair_cap,
                                    uint32_t *pages_migrated, uint32_t page_limit,
                                    uint32_t mode, uint32_t target_order,
                                    int *target_satisfied)
{
    uint32_t src_i = 0;
    uint32_t matched = 0;

    while (src_i < *pending_src_count &&
           *nr_pairs < pair_cap &&
           *pages_migrated < page_limit &&
           !*target_satisfied) {
        block_ref_t src = pending_src[src_i];
        if (!valid_pending_block(map, nr_pages, src, 0)) {
            erase_pending_block(pending_src, pending_src_count, src_i);
            continue;
        }

        int best = -1;
        for (uint32_t i = 0; i < *pending_free_count; i++) {
            if (!valid_pending_block(map, nr_pages, pending_free[i], 1))
                continue;
            if (pending_free[i].pfn <= src.pfn)
                continue;
            if (pending_free[i].order < src.order)
                continue;
            if (best < 0 || pending_free[i].order < pending_free[(uint32_t)best].order)
                best = (int)i;
        }

        if (best < 0) {
            src_i++;
            continue;
        }

        block_ref_t dst = pending_free[(uint32_t)best];
        erase_pending_block_fast(pending_free, pending_free_count, (uint32_t)best);

        uint32_t current_head = dst.pfn;
        uint32_t current_order = dst.order;
        while (current_order > src.order) {
            current_order--;
            uint32_t right = current_head + (1u << current_order);
            set_block_in_map(map, current_head, current_order, 1, 1);
            if (!append_pending_block(pending_free, pending_free_count,
                                      pending_cap, current_head, current_order))
                return -1;
            current_head = right;
        }

#ifdef DPU_OUTPUT_MAP
        /* v2: map must stay consistent — host rebuilds buddy state from it. */
        {
            int movable = (map[src.pfn] & CPG_FLAG_IS_MOVABLE) ? 1 : 0;
            set_block_in_map(map, current_head, src.order, 0, movable);
            set_block_in_map(map, src.pfn,      src.order, 1, 1);
        }
#else
        /* v1 (DPU_OUTPUT_PAIRS): map need not be updated — no scanner revisits
           these PFNs and target_block_available is never called in COMPACT mode.
        int movable = (map[src.pfn] & CPG_FLAG_IS_MOVABLE) ? 1 : 0;
        set_block_in_map(map, current_head, src.order, 0, movable);
        set_block_in_map(map, src.pfn,      src.order, 1, 1);
        */
#endif
#ifdef DPU_OUTPUT_PAIRS
        emit_migration_pair(*nr_pairs, src.pfn, current_head, src.order);
#endif
        (*nr_pairs)++;
        *pages_migrated += 1u << src.order;
        matched++;

        erase_pending_block(pending_src, pending_src_count, src_i);

        if (mode == DPU_MODE_TARGET &&
            target_block_available(map, nr_pages, target_order))
            *target_satisfied = 1;
    }

    prune_pending_blocks(map, nr_pages, pending_src, pending_src_count, 0);
    prune_pending_blocks(map, nr_pages, pending_free, pending_free_count, 1);
    return (int)matched;
}

/* 
Simulate a page copy by reading and writing FAKE_HEAP.
*/
static void __attribute__((noinline))
move_page(uint32_t src_pfn, uint32_t dst_pfn, uint8_t *buf)
{
    uint32_t src_off = (src_pfn * (uint32_t)PAGE_SIZE) & FAKE_HEAP_MASK;
    uint32_t dst_off = (dst_pfn * (uint32_t)PAGE_SIZE) & FAKE_HEAP_MASK;
    for (int i = 0; i < (PAGE_SIZE / STEP_SIZE); i++) {
        uint32_t s = (src_off + (uint32_t)(i * STEP_SIZE)) & FAKE_HEAP_MASK;
        uint32_t d = (dst_off + (uint32_t)(i * STEP_SIZE)) & FAKE_HEAP_MASK;
        mram_read (&MRAM_FAKE_HEAP[s], buf, STEP_SIZE);
        mram_write(buf, &MRAM_FAKE_HEAP[d], STEP_SIZE);
    }
}

static void __attribute__((noinline))
move_block(uint32_t src_pfn, uint32_t dst_pfn, uint32_t order, uint8_t *buf)
{
    uint32_t pages = 1u << order;
    for (uint32_t p = 0; p < pages; p++)
        move_page(src_pfn + p, dst_pfn + p, buf);
}

/*
============================================================
   main (v1: DPU_OUTPUT_PAIRS)
   Phase 0: scan, emit pair records to DPU_MIGRATION_PAIRS MRAM
   Phase 1: all tasklets read pairs, do fake copies
   Phase 2: tasklet 0 records perf results; host reads pair list
============================================================
*/
#ifdef DPU_OUTPUT_PAIRS
int main(void)
{
    unsigned int tasklet_id = me();

    if (tasklet_id == 0) {
        mem_reset();
        perfcounter_config(COUNT_CYCLES, true);
        perfcounter_t scan_start = perfcounter_get();

        uint32_t nr_pages     = DPU_INPUT_ARGUMENTS.nr_pages;
        uint32_t mode         = DPU_INPUT_ARGUMENTS.mode;
        uint32_t max_pairs_in = DPU_INPUT_ARGUMENTS.max_pairs;
        uint32_t pair_cap     = nr_pages / 2u + 2u;
        if (pair_cap > DPU_PAIR_WRAM_CAP) pair_cap = DPU_PAIR_WRAM_CAP;

        uint32_t page_limit;
        if (mode == DPU_MODE_COMPACT || max_pairs_in == 0) page_limit = 0xFFFFFFFFu;
        else page_limit = max_pairs_in;

        uint32_t map_bytes  = ROUND8(nr_pages * sizeof(compressed_page_t));
        uint32_t bufs_bytes = (uint32_t)NR_TASKLETS * STEP_SIZE;
        uint32_t wram_used  = map_bytes + bufs_bytes;
        uint32_t pending_cap = nr_pages / 2u + 2u;
        if (DPU_SCAN_WRAM_BUDGET > wram_used) {
            uint32_t cap_by_wram =
                (DPU_SCAN_WRAM_BUDGET - wram_used) / (2u * sizeof(block_ref_t));
            if (pending_cap > cap_by_wram) pending_cap = cap_by_wram;
        } else {
            pending_cap = 0;
        }

        compressed_page_t *wram_map = (compressed_page_t *) mem_alloc(map_bytes);
        block_ref_t *pending_src  = (block_ref_t *)0;
        block_ref_t *pending_free = (block_ref_t *)0;
        if (pending_cap > 0) {
            pending_src  = (block_ref_t *) mem_alloc(ROUND8(pending_cap * sizeof(block_ref_t)));
            pending_free = (block_ref_t *) mem_alloc(ROUND8(pending_cap * sizeof(block_ref_t)));
        }
        all_page_bufs = (uint8_t *) mem_alloc(bufs_bytes);

        mram_read_chunked(DPU_PAGE_MAP, wram_map, map_bytes);

        uint32_t migrate_pfn = 0;
        uint32_t free_pfn = nr_pages - 1;
        uint32_t nr_pairs = 0;
        uint32_t pages_migrated = 0;
        uint32_t target_order = DPU_INPUT_ARGUMENTS.target_order;
        uint32_t pending_src_count = 0;
        uint32_t pending_free_count = 0;
        int target_satisfied = 0;

        if (mode == DPU_MODE_TARGET &&
            target_block_available(wram_map, nr_pages, target_order)) {
            target_satisfied = 1;
        } else {
            while (!target_satisfied &&
                   nr_pairs < pair_cap &&
                   pages_migrated < page_limit &&
                   pending_cap > 0) {
                uint32_t old_migrate_pfn = migrate_pfn;
                uint32_t old_free_pfn    = free_pfn;
                uint32_t old_src_count   = pending_src_count;
                uint32_t old_free_count  = pending_free_count;

                if (migrate_pfn < free_pfn) {
                    uint32_t budget = (page_limit == 0xFFFFFFFFu)
                                    ? (uint32_t)COMPACT_CLUSTER_MAX
                                    : page_limit - pages_migrated;
                    if (budget == 0) break;

                    if (!isolate_migrate_batch_dpu(wram_map, &migrate_pfn, free_pfn,
                                                   budget, pending_src,
                                                   &pending_src_count, pending_cap))
                        break;

                    uint32_t pages_needed = pending_block_pages(pending_src,  pending_src_count);
                    uint32_t pages_have   = pending_block_pages(pending_free, pending_free_count);
                    uint32_t free_deficit = (pages_needed > pages_have) ? (pages_needed - pages_have) : 0u;
                    if (free_deficit > 0 &&
                        !isolate_free_batch_dpu(wram_map, &free_pfn, migrate_pfn,
                                                free_deficit, pending_free,
                                                &pending_free_count, pending_cap))
                        break;
                }

                prune_pending_blocks(wram_map, nr_pages, pending_src,  &pending_src_count,  0);
                prune_pending_blocks(wram_map, nr_pages, pending_free, &pending_free_count, 1);

                int matched = match_pending_blocks_dpu(wram_map, nr_pages,
                                                       pending_src,  &pending_src_count,
                                                       pending_free, &pending_free_count,
                                                       pending_cap, &nr_pairs, pair_cap,
                                                       &pages_migrated, page_limit,
                                                       mode, target_order, &target_satisfied);
                if (matched < 0) break;
                if (matched > 0) continue;

                if (migrate_pfn >= free_pfn) break;
                if (old_migrate_pfn == migrate_pfn &&
                    old_free_pfn    == free_pfn    &&
                    old_src_count   == pending_src_count &&
                    old_free_count  == pending_free_count)
                    break;
            }
        }

        flush_pair_write_buf();
        wram_nr_pairs         = nr_pairs;
        wram_new_migrate_pfn  = migrate_pfn;
        wram_new_free_pfn     = free_pfn;

        perfcounter_t scan_end = perfcounter_get();
        shared_scan_cycles = scan_end - scan_start;
    }

    /* barrier_wait(&my_barrier); */ /* single-tasklet: no barrier needed */

    shared_copy_start = perfcounter_get();

    /* Copy phase: read pairs from MRAM and perform fake page copies.
     * Multi-tasklet distribution commented out — single tasklet processes all pairs. */
    {
        uint8_t  *page_buf = all_page_bufs; /* tasklet 0 only: no offset needed */
        uint32_t  nr_pairs = wram_nr_pairs;
        for (uint32_t i = 0; i < nr_pairs; ) {
            uint32_t batch = nr_pairs - i;
            if (batch > PAIR_READ_BATCH) batch = PAIR_READ_BATCH;
            /* uint64_t gives the 8-byte WRAM alignment the UPMEM DMA checker requires */
            uint64_t rbuf[PAIR_READ_BATCH];
            mram_read((__mram_ptr uint64_t *)DPU_MIGRATION_PAIRS + i,
                      rbuf, batch * sizeof(migration_pair_t));
            migration_pair_t *rpairs = (migration_pair_t *)rbuf;
            for (uint32_t j = 0; j < batch; j++)
                move_block(rpairs[j].src_pfn, rpairs[j].dst_pfn, rpairs[j].order, page_buf);
            i += batch;
        }
    }

    /* barrier_wait(&my_barrier); */ /* single-tasklet: no barrier needed */

    {
        perfcounter_t copy_end = perfcounter_get();
        DPU_RESULTS.scan_cycles      = (uint64_t)shared_scan_cycles;
        DPU_RESULTS.copy_cycles      = (uint64_t)(copy_end - shared_copy_start);
        DPU_RESULTS.nr_pairs         = wram_nr_pairs;
        DPU_RESULTS.new_migrate_pfn  = wram_new_migrate_pfn;
        DPU_RESULTS.new_free_pfn     = wram_new_free_pfn;
        DPU_RESULTS.pad              = 0;
    }

    return 0;
}
#endif /* DPU_OUTPUT_PAIRS */

/*
============================================================
   main (v2: DPU_OUTPUT_MAP)
   Iterative compaction: scan one small cluster, copy it, repeat.
   No large MRAM pair list — pairs live only in the WRAM cluster
   buffer (v2_cluster_pairs, V2_CLUSTER_CAP entries).
   At the end tasklet 0 writes the updated WRAM map to DPU_PAGE_MAP;
   host rebuilds buddy state from it.
============================================================
*/
#ifdef DPU_OUTPUT_MAP
int main(void)
{
    unsigned int tasklet_id = me();

    /* Init: tasklet 0 loads map and initialises all scan state */
    if (tasklet_id == 0) {
        mem_reset();
        perfcounter_config(COUNT_CYCLES, true);

        v2_nr_pages     = DPU_INPUT_ARGUMENTS.nr_pages;
        v2_mode         = DPU_INPUT_ARGUMENTS.mode;
        uint32_t max_pairs_in = DPU_INPUT_ARGUMENTS.max_pairs;
        v2_pair_cap     = v2_nr_pages / 2u + 2u;
        if (v2_pair_cap > DPU_PAIR_WRAM_CAP) v2_pair_cap = DPU_PAIR_WRAM_CAP;
        v2_page_limit   = (v2_mode == DPU_MODE_COMPACT || max_pairs_in == 0)
                        ? 0xFFFFFFFFu : max_pairs_in;
        v2_target_order = DPU_INPUT_ARGUMENTS.target_order;

        uint32_t map_bytes  = ROUND8(v2_nr_pages * sizeof(compressed_page_t));
        uint32_t bufs_bytes = (uint32_t)NR_TASKLETS * STEP_SIZE;
        uint32_t wram_used  = map_bytes + bufs_bytes;
        v2_pending_cap_val  = v2_nr_pages / 2u + 2u;
        if (DPU_SCAN_WRAM_BUDGET > wram_used) {
            uint32_t cap_by_wram =
                (DPU_SCAN_WRAM_BUDGET - wram_used) / (2u * sizeof(block_ref_t));
            if (v2_pending_cap_val > cap_by_wram) v2_pending_cap_val = cap_by_wram;
        } else {
            v2_pending_cap_val = 0;
        }

        v2_wram_map = (compressed_page_t *) mem_alloc(map_bytes);
        v2_pending_src  = (block_ref_t *)0;
        v2_pending_free = (block_ref_t *)0;
        if (v2_pending_cap_val > 0) {
            v2_pending_src  = (block_ref_t *) mem_alloc(ROUND8(v2_pending_cap_val * sizeof(block_ref_t)));
            v2_pending_free = (block_ref_t *) mem_alloc(ROUND8(v2_pending_cap_val * sizeof(block_ref_t)));
        }
        all_page_bufs = (uint8_t *) mem_alloc(bufs_bytes);

        mram_read_chunked(DPU_PAGE_MAP, v2_wram_map, map_bytes);

        v2_migrate_pfn        = 0;
        v2_free_pfn           = v2_nr_pages - 1;
        v2_nr_pairs           = 0;
        v2_pages_migrated     = 0;
        v2_pending_src_count  = 0;
        v2_pending_free_count = 0;
        v2_scan_total         = 0;
        v2_copy_total         = 0;
        v2_cluster_count      = 0;

        v2_target_satisfied = (v2_mode == DPU_MODE_TARGET &&
            target_block_available(v2_wram_map, v2_nr_pages, v2_target_order)) ? 1 : 0;
        v2_done = (v2_target_satisfied || v2_pending_cap_val == 0) ? 1 : 0;
    }
    /* barrier_wait(&my_barrier); */ /* single-tasklet: no barrier needed */

    /* Iterative scan + copy loop */
    while (!v2_done) {

        /* --- Scan one cluster (tasklet 0) --- */
        if (tasklet_id == 0) {
            perfcounter_t scan_t0 = perfcounter_get();
            uint32_t cluster_pairs = 0;
            uint32_t old_migrate  = v2_migrate_pfn;
            uint32_t old_free     = v2_free_pfn;
            uint32_t old_src_cnt  = v2_pending_src_count;
            uint32_t old_free_cnt = v2_pending_free_count;

            if (v2_migrate_pfn < v2_free_pfn) {
                uint32_t budget = (v2_page_limit == 0xFFFFFFFFu)
                                ? (uint32_t)V2_CLUSTER_CAP
                                : v2_page_limit - v2_pages_migrated;
                if (budget > 0) {
                    isolate_migrate_batch_dpu(v2_wram_map, &v2_migrate_pfn, v2_free_pfn,
                                             budget, v2_pending_src, &v2_pending_src_count,
                                             v2_pending_cap_val);
                    uint32_t pages_needed = pending_block_pages(v2_pending_src,  v2_pending_src_count);
                    uint32_t pages_have   = pending_block_pages(v2_pending_free, v2_pending_free_count);
                    uint32_t deficit = (pages_needed > pages_have) ? (pages_needed - pages_have) : 0u;
                    if (deficit > 0)
                        isolate_free_batch_dpu(v2_wram_map, &v2_free_pfn, v2_migrate_pfn,
                                              deficit, v2_pending_free, &v2_pending_free_count,
                                              v2_pending_cap_val);
                }
            }

            prune_pending_blocks(v2_wram_map, v2_nr_pages, v2_pending_src,  &v2_pending_src_count,  0);
            prune_pending_blocks(v2_wram_map, v2_nr_pages, v2_pending_free, &v2_pending_free_count, 1);

            /* Match src→free, fill v2_cluster_pairs, update WRAM map in place */
            uint32_t src_i = 0;
            while (src_i < v2_pending_src_count &&
                   cluster_pairs < V2_CLUSTER_CAP &&
                   v2_nr_pairs < v2_pair_cap &&
                   v2_pages_migrated < v2_page_limit &&
                   !v2_target_satisfied) {
                block_ref_t src = v2_pending_src[src_i];
                if (!valid_pending_block(v2_wram_map, v2_nr_pages, src, 0)) {
                    erase_pending_block(v2_pending_src, &v2_pending_src_count, src_i);
                    continue;
                }
                int best = -1;
                for (uint32_t i = 0; i < v2_pending_free_count; i++) {
                    /* valid_pending_block check removed: prune_pending_blocks ran
                       before this loop, and split-down only appends new entries
                       without invalidating existing ones — all entries are valid. */
                    if (v2_pending_free[i].pfn <= src.pfn) continue;
                    if (v2_pending_free[i].order < src.order) continue;
                    if (best < 0 || v2_pending_free[i].order < v2_pending_free[(uint32_t)best].order)
                        best = (int)i;
                }
                if (best < 0) { src_i++; continue; }
                block_ref_t dst = v2_pending_free[(uint32_t)best];
                erase_pending_block_fast(v2_pending_free, &v2_pending_free_count, (uint32_t)best);
                uint32_t cur_head  = dst.pfn;
                uint32_t cur_order = dst.order;
                while (cur_order > src.order) {
                    cur_order--;
                    uint32_t right = cur_head + (1u << cur_order);
                    set_block_in_map(v2_wram_map, cur_head, cur_order, 1, 1);
                    append_pending_block(v2_pending_free, &v2_pending_free_count,
                                         v2_pending_cap_val, cur_head, cur_order);
                    cur_head = right;
                }
                {
                    int movable = (v2_wram_map[src.pfn] & CPG_FLAG_IS_MOVABLE) ? 1 : 0;
                    set_block_in_map(v2_wram_map, cur_head,  src.order, 0, movable);
                    set_block_in_map(v2_wram_map, src.pfn,   src.order, 1, 1);
                }
                v2_cluster_pairs[cluster_pairs].src_pfn = (uint16_t)src.pfn;
                v2_cluster_pairs[cluster_pairs].dst_pfn = (uint16_t)cur_head;
                v2_cluster_pairs[cluster_pairs].order   = (uint8_t)src.order;
                v2_cluster_pairs[cluster_pairs].pad[0]  = 0;
                v2_cluster_pairs[cluster_pairs].pad[1]  = 0;
                v2_cluster_pairs[cluster_pairs].pad[2]  = 0;
                cluster_pairs++;
                v2_nr_pairs++;
                v2_pages_migrated += 1u << src.order;
                erase_pending_block(v2_pending_src, &v2_pending_src_count, src_i);
                if (v2_mode == DPU_MODE_TARGET) {
                    /* Incremental check: only the aligned block containing src.pfn
                       can have just become fully free — that is the page we freed.
                       Any block freed by a prior migration was caught by its own check. */
                    uint32_t bs    = 1u << v2_target_order;
                    uint32_t start = (src.pfn >> v2_target_order) << v2_target_order;
                    if (start + bs <= v2_nr_pages) {
                        uint32_t k;
                        for (k = 0; k < bs; k++)
                            if (!(v2_wram_map[start + k] & CPG_FLAG_IS_FREE)) break;
                        if (k == bs) v2_target_satisfied = 1;
                    }
                }
            }
            /* Post-match prune removed: matched entries were explicitly erased,
               invalid srcs were explicitly erased, split-down sub-blocks are freshly
               valid — nothing stale remains after the match loop. */

            v2_cluster_count = cluster_pairs;

            int stalled = (cluster_pairs == 0 &&
                           v2_migrate_pfn        == old_migrate  &&
                           v2_free_pfn           == old_free     &&
                           v2_pending_src_count  == old_src_cnt  &&
                           v2_pending_free_count == old_free_cnt);
            v2_done = (v2_target_satisfied            ||
                       v2_nr_pairs    >= v2_pair_cap  ||
                       v2_pages_migrated >= v2_page_limit ||
                       v2_migrate_pfn >= v2_free_pfn  ||
                       stalled) ? 1 : 0;

            v2_scan_total += perfcounter_get() - scan_t0;
        }
        /* barrier_wait(&my_barrier); */ /* single-tasklet: no barrier needed */

        /* --- Copy this cluster (single tasklet — multi-tasklet distribution removed) --- */
        shared_copy_start = perfcounter_get();
        {
            uint8_t *page_buf = all_page_bufs;
            uint32_t n = v2_cluster_count;
            for (uint32_t i = 0; i < n; i++)
                move_block(v2_cluster_pairs[i].src_pfn, v2_cluster_pairs[i].dst_pfn,
                           v2_cluster_pairs[i].order, page_buf);
        }
        /* barrier_wait(&my_barrier); */ /* single-tasklet: no barrier needed */
        v2_copy_total += perfcounter_get() - shared_copy_start;
    }

    /* Write updated map back to DPU_PAGE_MAP MRAM */
    {
        uint32_t map_bytes = ROUND8(v2_nr_pages * sizeof(compressed_page_t));
        mram_write_chunked(v2_wram_map, DPU_PAGE_MAP, map_bytes);

        DPU_RESULTS.scan_cycles     = (uint64_t)v2_scan_total;
        DPU_RESULTS.copy_cycles     = (uint64_t)v2_copy_total;
        DPU_RESULTS.nr_pairs        = v2_nr_pairs;
        DPU_RESULTS.new_migrate_pfn = v2_migrate_pfn;
        DPU_RESULTS.new_free_pfn    = v2_free_pfn;
        DPU_RESULTS.pad             = v2_pages_migrated; /* pages moved (host uses this for stats) */
    }

    return 0;
}
#endif /* DPU_OUTPUT_MAP */
