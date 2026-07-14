#ifndef COMPACT_CPU_FULLOFFLOAD_H
#define COMPACT_CPU_FULLOFFLOAD_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"
#include <vector>

extern "C" {
#include "../support/common.h"
}

/*
 * CPU mirror of compact_dpu_fulloffload.
 *
 * Each bank is compacted independently with the same two-scanner loop the
 * DPU uses (forward scanner picks movable occupied sources from PFN 0;
 * backward scanner picks free destinations from PFN nr_pages-1).
 * Termination depends on mode (per common.h):
 *   DPU_MODE_FIXED   - migrate exactly max_pairs pages, then stop
 *   DPU_MODE_TARGET  - stop on first of: order-target_order block formed,
 *                      max_pairs reached, or scanners cross
 *   DPU_MODE_COMPACT - run until scanners cross (max_pairs ignored)
 *
 * copy_mode: 0 = pessimistic (full DRAM roundtrip), 1 = optimistic (cache hot).
 */
SimResult compact_cpu_fulloffload_zone(BuddyAllocator& zone, int target_order, uint32_t mode, uint32_t max_pairs, int copy_mode = 1, Verbosity verb = Verbosity::NORMAL);

// Multi-zone wrapper. Aggregates metrics in the same shape as compact_dpu_fulloffload.
// max_pairs_per_bank.size() must equal banks.size(). Per-zone goal is 1 block of target_order.
CompactionMetrics compact_cpu_fulloffload(std::vector<BuddyAllocator>& banks, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, int copy_mode = 1, Verbosity verb = Verbosity::NORMAL);

#endif
