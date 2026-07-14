#ifndef COMPARE_H
#define COMPARE_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"
#include <vector>
#include <string>

extern "C" {
#include <dpu.h>
}

// Compact N independent CPU zones sequentially and return aggregate metrics.
// allocs_per_zone_vec[i] is the number of order-`target_order` blocks zone i must form.
// This mirrors what compact_dpu_distributed does but on the CPU side, giving
// an apples-to-apples comparison: same number of banks, same initial state,
// same target order, same per-zone quotas, same batch size.
// early_exit_on_target = true (default): each zone stops at allocs_per_zone_vec[i] blocks formed.
//                        false: each zone scans until its scanners cross (full compaction).
CompactionMetrics compact_cpu_multi_zone(std::vector<BuddyAllocator>& banks, int target_order, const std::vector<int>& allocs_per_zone_vec, int copy_mode = 1, bool early_exit_on_target = true, Verbosity verb = Verbosity::SILENT);

// Create two identical copies of `banks`, compact one set with CPU (sequential)
// and the other with DPU, then print a side-by-side comparison.
//
// Two orthogonal axes control the DPU side:
//   batch_mode             "wave"    -> compact_dpu_distributed (wave-loop, BATCH_SIZE-driven)
//                          "oneshot" -> compact_dpu_oneshot     (single launch)
//   early_exit_on_target   true      -> stop when allocs_per_dpu blocks of target_order are formed
//                          false     -> stop only when scanners cross (full bank compaction)
//
// All four combinations are valid and supported.
void compare_cpu_vs_dpu(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, int total_allocations_needed, bool use_parallel_xfer, int max_concurrent, const std::string& batch_mode = "wave", bool early_exit_on_target = true, Verbosity verb = Verbosity::SUMMARY);

#endif
