#ifndef COMPACT_DPU_FULLOFFLOAD_H
#define COMPACT_DPU_FULLOFFLOAD_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"
#include <vector>

extern "C" {
#include <dpu.h>
#include "../support/common.h"
}

/*
 * Full-offload DPU compaction (task4).
 *
 * Sends the compressed page map to each DPU once, launches all DPUs
 * concurrently in a single launch, and lets them scan + copy entirely
 * on-chip. The host retrieves migration pairs and applies them to the
 * buddy allocator so the CPU state stays consistent.
 *
 * mode is shared across all DPUs:
 *   DPU_MODE_FIXED   - migrate exactly max_pairs_per_bank[i] pages, then stop
 *   DPU_MODE_TARGET  - aim to form an order-target_order block. Stops on first
 *                      of: block formed / max_pairs_per_bank[i] reached / scanners cross
 *   DPU_MODE_COMPACT - full compaction until scanners cross (max_pairs_per_bank ignored)
 *
 * max_pairs_per_bank.size() must equal nr_dpus.
 */
CompactionMetrics compact_dpu_fulloffload(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, bool use_parallel_xfer, Verbosity verb = Verbosity::NORMAL);

#endif
