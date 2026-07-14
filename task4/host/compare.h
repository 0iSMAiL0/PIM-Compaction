#ifndef COMPARE_H
#define COMPARE_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"
#include <vector>

extern "C" {
#include <dpu.h>
}

// Compact N independent CPU zones sequentially and return aggregate metrics.
// allocs_per_zone_vec[i] is the number of order-`target_order` blocks zone i must form.
// This mirrors what compact_dpu_distributed does but on the CPU side, giving
// an apples-to-apples comparison: same number of banks, same initial state,
// same target order, same per-zone quotas, same batch size.
CompactionMetrics compact_cpu_multi_zone(std::vector<BuddyAllocator>& banks, int target_order, const std::vector<int>& allocs_per_zone_vec, int copy_mode = 1, Verbosity verb = Verbosity::SILENT);

// Create two identical copies of `banks`, compact one set with CPU (sequential)
// and the other with DPU (distributed), then print a side-by-side comparison.
void compare_cpu_vs_dpu(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, int total_allocations_needed, bool use_parallel_xfer, int max_concurrent, Verbosity verb = Verbosity::SUMMARY);

// Same but uses the task4 full-offload DPU path (DPU scans + copies).
// mode selects DPU_MODE_FIXED / TARGET / COMPACT (see common.h).
// max_pairs_per_bank[i] is the per-zone migration limit for FIXED/TARGET
// (ignored in COMPACT). Size must equal banks.size().
// Per-zone goal on the comparison side is 1 block of target_order.
void compare_cpu_vs_dpu_fulloffload(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, bool use_parallel_xfer, Verbosity verb = Verbosity::SUMMARY);

#endif
