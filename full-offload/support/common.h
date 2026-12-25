#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>

#define PAGE_SIZE  4096
#define OP_COMPACT 0

#ifndef NR_DPUS
#define NR_DPUS 1
#endif

// Zone size in MB - override via Makefile (-DZONE_MB=N) 
#ifndef ZONE_MB
#define ZONE_MB 32
#endif

// Max pages in one DPU bank. Used to size MRAM arrays on the DPU side
#define MAX_ZONE_PAGES (ZONE_MB * 1024 * 1024 / PAGE_SIZE)

// Round x up to the nearest multiple of 8 (for MRAM DMA alignment)
#define ROUND8(x) (((x) + 7u) & ~7u)

// Migration-offload copy command (kept for the reference implementation) 
typedef struct {
    uint32_t src_offset;
    uint32_t dst_offset;
} copy_cmd_t;

/* Full-offload compressed page descriptor
 
  Bit layout (32 bits total):

    [31:24]  unused
    [23:8]   head_idx   compound-page head PFN (CPG_NO_HEAD = 0xFFFF if none)
    [7:4]    order      buddy order 0-10
    [3]      is_free
    [2]      is_movable
    [1]      is_head
    [0]      is_tail

 */
typedef uint32_t compressed_page_t;

#define CPG_FLAG_IS_FREE     (1u << 3)
#define CPG_FLAG_IS_MOVABLE  (1u << 2)
#define CPG_FLAG_IS_HEAD     (1u << 1)
#define CPG_FLAG_IS_TAIL     (1u << 0)
#define CPG_ORDER_SHIFT      4
#define CPG_ORDER_MASK       0xFu
#define CPG_HEAD_IDX_SHIFT   8
#define CPG_HEAD_IDX_MASK    0xFFFFu
#define CPG_NO_HEAD          0xFFFFu

// Usable from both C (DPU) and C++ (host)
static inline compressed_page_t cpg_encode(int is_free, int is_movable, int is_head, int is_tail, int order, int head_idx)
{
    return ((compressed_page_t)((unsigned)head_idx & CPG_HEAD_IDX_MASK) << CPG_HEAD_IDX_SHIFT)
         | ((compressed_page_t)((unsigned)order    & CPG_ORDER_MASK)    << CPG_ORDER_SHIFT)
         | (is_free    ? CPG_FLAG_IS_FREE    : 0u)
         | (is_movable ? CPG_FLAG_IS_MOVABLE : 0u)
         | (is_head    ? CPG_FLAG_IS_HEAD    : 0u)
         | (is_tail    ? CPG_FLAG_IS_TAIL    : 0u);
}

// Full-offload migration result pair 
typedef struct {
    uint16_t src_pfn;
    uint16_t dst_pfn;
    uint8_t  order;
    uint8_t  pad[3];
} migration_pair_t;

// DPU compaction modes 
#define DPU_MODE_FIXED   0u  // migrate exactly max_pairs pages, then stop     
#define DPU_MODE_TARGET  1u  // compact until target order achieved, up to max_pairs pages 
#define DPU_MODE_COMPACT 2u  // full compaction until scanners meet 

// DPU arguments (full-offload) 
typedef struct {
    uint32_t nr_pages;       // total pages in this DPU's bank 
    uint32_t max_pairs;      // if mode FIXED/TARGET: migration limit; if mode COMPACT: 0 
    uint32_t mode;           // DPU_MODE_FIXED / TARGET / COMPACT 
    uint32_t target_order;   // TARGET: desired buddy order 
} dpu_arguments_t;

/* DPU results (full-offload).
  Total size = 32 bytes 
 
  scan_cycles = Phase 0 (tasklet 0 only): mem_alloc, mram_read of the
    compressed map, the two scanner pair finding loop, and mram_write of
    the migration pairs back to MRAM.

  Total DPU active cycles = scan_cycles + copy_cycles
 */
typedef struct {
    uint64_t scan_cycles;       // Phase 0 cycles (scan + I/O on tasklet 0)
    uint64_t copy_cycles;       // Phase 1 cycles (parallel page copies)
    uint32_t nr_pairs;          // migration records found and executed 
    uint32_t new_migrate_pfn;   // where the forward scanner stopped 
    uint32_t new_free_pfn;      // where the backward scanner stopped 
    uint32_t pad;               // padding to 32 bytes 
} dpu_results_t;

#endif 
