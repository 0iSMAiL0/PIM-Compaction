#ifndef COMPACT_DPU_H
#define COMPACT_DPU_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"
#include <vector>

extern "C" {
#include <dpu.h>
#include "../support/common.h"
}

struct DPUTracker {
    int migrate_pfn = 0;
    int free_pfn    = 0;
    BuddyAllocator::CompactionScratch scan_scratch;

    std::vector<copy_cmd_t> staged_cmds;
    std::vector<int>        staged_src_pfns;
    std::vector<int>        staged_dst_pfns;
    std::vector<int>        staged_orders;

    std::vector<copy_cmd_t> active_cmds;
    std::vector<int>        active_src_pfns;
    std::vector<int>        active_dst_pfns;
    std::vector<int>        active_orders;
    
    double hw_start_us           = 0.0;
    double hw_expected_finish_us = 0.0;

    bool completed   = false;
    bool exhausted   = false;
    bool batch_ready = false;

    int      total_pages_migrated = 0;
    int      batches_processed    = 0;
    double   total_hw_active_us   = 0.0;
    uint64_t total_hw_cycles      = 0;
    std::vector<DPUEvent> history;
};

int scan_batch_for_dpu(BuddyAllocator& bank, DPUTracker& dpu, uint64_t& scan_cycles_acc, Verbosity verb, int dpu_idx);

CompactionMetrics compact_dpu_distributed(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, int total_allocations_needed,
                                       bool use_parallel_xfer, int max_concurrent, Verbosity verb = Verbosity::NORMAL);

bool verify_dpu_compaction(const std::vector<BuddyAllocator>& banks, uint32_t nr_dpus, int target_order, int total_allocations_needed,
                                     const std::vector<int>& pre_free_counts, bool verbose = true);

#endif
