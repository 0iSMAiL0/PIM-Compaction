#include "compact_dpu_fulloffload.h"
#include "visualization.h"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>
#include <string>

extern "C" {
#include <dpu.h>
#include <dpu_log.h>
}

#ifndef DPU_BINARY
#define DPU_BINARY "./bin/dpu_code"
#endif

/* ============================================================
 * Output mode -- must match the define in full-offload/dpu/task.c.
 * Comment out one line and uncomment the other to switch.
 *
 *  DPU_OUTPUT_PAIRS (v1, default)
 *      Host retrieves the migration pair list and calls migrate_block()
 *      for each record.  Fast to apply; requires reading 32 KB from MRAM.
 *
 *  DPU_OUTPUT_MAP (v2)
 *      Host retrieves the full updated compressed page map (32 KB) and
 *      rebuilds the buddy allocator state from scratch.  No pair list needed.
 * ============================================================ */
#define DPU_OUTPUT_PAIRS    /* v1 – apply pair list from DPU_MIGRATION_PAIRS */
//#define DPU_OUTPUT_MAP /* v2 – rebuild state from updated DPU_PAGE_MAP  */

/* ============================================================
   compress_mem_map
 
   Convert a BuddyAllocator's PageDescriptor vector into the compact
   32-bit format understood by the DPU.
  ============================================================
*/
static std::vector<compressed_page_t> compress_mem_map(const BuddyAllocator& bank)
{
    std::vector<compressed_page_t> out;
    out.reserve((size_t)bank.total_pages);

    for (int i = 0; i < bank.total_pages; i++) {
        const PageDescriptor& pd = bank.mem_map[i];

        int hi = (pd.head_index >= 0) ? pd.head_index : (int)CPG_NO_HEAD;

        out.push_back(cpg_encode(pd.is_free, pd.is_movable, pd.is_head, pd.is_tail, pd.order, hi));
    }
    return out;
}

/* ============================================================
   apply_migration_pairs  (v1 — DPU_OUTPUT_PAIRS)

   For each (src, dst, order) record the DPU returned, move the block from
   src to dst in the buddy allocator.  Preserves compound allocation order.
   After this loop the BuddyAllocator matches the DPU's post-compaction state.
  ============================================================ */
#ifdef DPU_OUTPUT_PAIRS
static void apply_migration_pairs(BuddyAllocator& bank, const migration_pair_t *pairs, uint32_t nr_pairs, Verbosity verb, int dpu_idx)
{
    if (verb >= Verbosity::VERBOSE && nr_pairs > 0)
        printf("      [APPLY] DPU %d: applying %u pair(s)\n", dpu_idx, nr_pairs);

    for (uint32_t p = 0; p < nr_pairs; p++) {
        int src = (int)pairs[p].src_pfn;
        int dst = (int)pairs[p].dst_pfn;
        int order = (int)pairs[p].order;

        bank.migrate_block(src, dst, order);

        if (verb >= Verbosity::TRACE)
            printf("        record[%u]: src=%d -> dst=%d order=%d pages=%d\n",
                   p, src, dst, order, 1 << order);
    }
}
#endif /* DPU_OUTPUT_PAIRS */

/* ============================================================
   apply_compressed_map  (v2 — DPU_OUTPUT_MAP)

   Rebuilds the entire BuddyAllocator state from the updated compressed page
   map the DPU wrote back.  Clears all lists first, then walks the map once:
   each head page's order/free/movable flags are decoded and the block is
   added to the appropriate free_areas or used_areas list.
  ============================================================ */
#ifdef DPU_OUTPUT_MAP
static void apply_compressed_map(BuddyAllocator& bank,
                                  const std::vector<compressed_page_t>& cmap,
                                  Verbosity verb, int dpu_idx)
{
    if (verb >= Verbosity::VERBOSE)
        printf("      [APPLY-MAP] DPU %d: rebuilding buddy state from compressed map\n", dpu_idx);

    // Clear existing allocator state
    for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++) {
        bank.free_areas[o].clear();
        bank.used_areas[o].clear();
    }
    bank.mem_map.assign(bank.total_pages, PageDescriptor{});

    // Pass 1: decode cmap into mem_map (no list updates here)
    for (int i = 0; i < bank.total_pages; i++) {
        compressed_page_t pg = cmap[(size_t)i];
        bool is_free    = (pg & CPG_FLAG_IS_FREE)    != 0;
        bool is_movable = (pg & CPG_FLAG_IS_MOVABLE) != 0;
        bool is_head    = (pg & CPG_FLAG_IS_HEAD)    != 0;
        bool is_tail    = (pg & CPG_FLAG_IS_TAIL)    != 0;
        int  order      = (int)((pg >> CPG_ORDER_SHIFT)   & CPG_ORDER_MASK);
        int  head_idx   = (int)((pg >> CPG_HEAD_IDX_SHIFT) & CPG_HEAD_IDX_MASK);
        if (head_idx == (int)CPG_NO_HEAD) head_idx = -1;

        PageDescriptor& pd = bank.mem_map[(size_t)i];
        pd.is_free    = is_free;
        pd.is_movable = is_free ? true : is_movable;
        pd.is_head    = is_head;
        pd.is_tail    = is_tail;
        pd.order      = order;
        pd.head_index = head_idx;
    }

    // Pass 2: rebuild used_areas and seed free_areas (no merging yet)
    for (int p = 0; p < bank.total_pages; p++) {
        if (!bank.mem_map[p].is_head) continue;
        int o = bank.mem_map[p].order;
        if (o < 0 || o > BuddyAllocator::MAX_ORDER) continue;
        if (bank.mem_map[p].is_free)
            bank.free_areas[o].push_back(p);
        else
            bank.used_areas[o].push_back(p);
    }

    // Pass 3: coalesce free buddies bottom-up (mirrors free_block's merge loop).
    // The DPU map encodes every free sub-block individually; adjacent free buddies
    // must be merged so free_areas matches what a real buddy allocator would hold.
    for (int o = 0; o < BuddyAllocator::MAX_ORDER; o++) {
        auto it = bank.free_areas[o].begin();
        while (it != bank.free_areas[o].end()) {
            int pfn = *it;
            int buddy = pfn ^ (1 << o);
            if (buddy >= bank.total_pages ||
                !bank.mem_map[buddy].is_free ||
                !bank.mem_map[buddy].is_head ||
                bank.mem_map[buddy].order != o) {
                ++it;
                continue;
            }
            // Merge pfn and buddy into one block of order o+1
            it = bank.free_areas[o].erase(it);
            bank.free_areas[o].remove(buddy);
            int merged = std::min(pfn, buddy);
            bank.mark_free_block(merged, o + 1, true);
            // Restart scan at this order since new merges may be possible
            it = bank.free_areas[o].begin();
        }
    }

    // Pass 4: sort each free_areas list by PFN so the order matches the CPU path.
    for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++)
        bank.free_areas[o].sort();
}
#endif /* DPU_OUTPUT_MAP */

// ============================================================
//  Mode label helper (for printing)

static const char* mode_name(uint32_t mode)
{
    switch (mode) {
    case DPU_MODE_FIXED:   return "FIXED";
    case DPU_MODE_TARGET:  return "TARGET";
    case DPU_MODE_COMPACT: return "COMPACT";
    default:               return "UNKNOWN";
    }
}

/* ============================================================
   compact_dpu_fulloffload
   ============================================================ 
*/
CompactionMetrics compact_dpu_fulloffload(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, bool use_parallel_xfer, Verbosity verb)
{

    if (verb >= Verbosity::NORMAL) {
        printf("\n=================================================================\n");
        printf("==  DPU FULL-OFFLOAD COMPACTION  [%s xfer]\n",
               use_parallel_xfer ? "parallel" : "serial");
        printf("==  mode=%s  target_order=%d (%d pages = %d KB)  %u DPU(s)\n",
               mode_name(mode), target_order, 1 << target_order,
               (PAGE_SIZE * (1 << target_order)) / 1024, nr_dpus);
        printf("==  max_pairs per DPU: ");
        for (uint32_t i = 0; i < nr_dpus; i++) printf("%u ", max_pairs_per_bank[i]);
        printf("\n=================================================================\n\n");
    }

    if (verb >= Verbosity::TRACE) {
        for (uint32_t i = 0; i < nr_dpus; i++) {
            print_heatmap(banks[i], banks[i].total_pages,
                          ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_free_areas(banks[i],
                             ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_used_areas(banks[i],
                             ("DPU " + std::to_string(i) + " INITIAL").c_str());
        }
    }

    double   current_time_us  = 0.0;
    uint64_t total_bus_bytes  = 0;

    // ============================================================
    //  PHASE A - H2D: send compressed maps + arguments

    if (verb >= Verbosity::NORMAL)
        printf("[A] H2D - compressing page maps and sending to DPUs [%s]\n",
               use_parallel_xfer ? "parallel" : "serial");

    double phase_a_start_us = current_time_us;

    uint32_t nr_pages = (uint32_t)banks[0].total_pages;
    uint32_t map_bytes = nr_pages * (uint32_t)sizeof(compressed_page_t);
    uint32_t map_bytes_padded = ROUND8(map_bytes);

    std::vector<std::vector<compressed_page_t>> cmaps(nr_dpus);
    for (uint32_t i = 0; i < nr_dpus; i++)
        cmaps[i] = compress_mem_map(banks[i]);

    if (verb >= Verbosity::VERBOSE) {
        printf("    map: %u pages x %zu B = %u B (padded to %u B)\n",
               nr_pages, sizeof(compressed_page_t), map_bytes, map_bytes_padded);
    }

    std::vector<dpu_arguments_t> args_buf(nr_dpus);
    for (uint32_t i = 0; i < nr_dpus; i++)
        args_buf[i] = {nr_pages, max_pairs_per_bank[i], mode, (uint32_t)target_order};
    

    if (use_parallel_xfer) {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_prepare_xfer(dpu, cmaps[idx].data()));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU,
                                 "DPU_PAGE_MAP", 0,
                                 map_bytes_padded, DPU_XFER_DEFAULT));
    } else {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_copy_to(dpu, "DPU_PAGE_MAP", 0,
                                   cmaps[idx].data(), map_bytes_padded));
    }


    if (use_parallel_xfer) {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_prepare_xfer(dpu, &args_buf[idx]));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU,
                                 "DPU_INPUT_ARGUMENTS", 0,
                                 sizeof(dpu_arguments_t), DPU_XFER_DEFAULT));
    } else {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_copy_to(dpu, "DPU_INPUT_ARGUMENTS", 0,
                                   &args_buf[idx], sizeof(dpu_arguments_t)));
    }

    // H2D latency (map + args counted together)
    // maybe they should be calculated seperately? that would increase latency because it's not linear
    uint32_t h2d_bytes_per_dpu = map_bytes_padded + (uint32_t)sizeof(dpu_arguments_t);
    double h2d_us = estimate_small_transfer_latency(
        (int)(h2d_bytes_per_dpu * nr_dpus), (int)nr_dpus, use_parallel_xfer);
    current_time_us += h2d_us;
    total_bus_bytes += (uint64_t)h2d_bytes_per_dpu * nr_dpus;

    if (verb >= Verbosity::NORMAL)
        printf("    H2D: %u B/DPU x %u DPU(s) = %lu B total  ->  %.2f us\n\n",
               h2d_bytes_per_dpu, nr_dpus,
               (unsigned long)(h2d_bytes_per_dpu * nr_dpus), h2d_us);

    // ============================================================
    //  PHASE B - LAUNCH all DPUs (single concurrent launch)

    double hw_start_us = current_time_us;

    if (verb >= Verbosity::NORMAL)
        printf("[B] LAUNCH - %u DPU(s) concurrently  |  T=%.2f us\n\n",
               nr_dpus, hw_start_us);

    {
        struct dpu_set_t dpu; //uint32_t idx;
        //DPU_FOREACH(dpu_set, dpu, idx)
        DPU_FOREACH(dpu_set, dpu)
            DPU_ASSERT(dpu_launch(dpu, DPU_ASYNCHRONOUS));
    }

    /* ============================================================
       PHASE C - POLL
       On the simulator dpu_status() is always immediately "done"
       we keep the loop for side-effect correctness. Real timing is
       reconstructed from the perfcounter cycles in Phase D.
      ============================================================ */
    if (verb >= Verbosity::NORMAL)
        printf("[C] POLL (triggers DPU execution on simulator)\n\n");
    {
        bool all_done = false;
        while (!all_done) {
            all_done = true;
            struct dpu_set_t dpu; //uint32_t idx;
            DPU_FOREACH(dpu_set, dpu) {
                bool done = false, fault = false;
                DPU_ASSERT(dpu_status(dpu, &done, &fault));
                if (!done) all_done = false;
            }
        }
    }

    // ============================================================
    //  PHASE D - D2H: retrieve DPU_RESULTS (always) + output data (mode-dependent)

    if (verb >= Verbosity::NORMAL)
        printf("[D] D2H - retrieving results and %s [%s]\n",
#ifdef DPU_OUTPUT_PAIRS
               "migration pairs",
#else
               "updated page map",
#endif
               use_parallel_xfer ? "parallel" : "serial");

    double phase_d_start_us = current_time_us;

    std::vector<dpu_results_t> results_buf(nr_dpus);

    // Always retrieve DPU_RESULTS (scan/copy cycles, nr_pairs, scanner positions)
    if (use_parallel_xfer) {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_prepare_xfer(dpu, &results_buf[idx]));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_FROM_DPU,
                                 "DPU_RESULTS", 0,
                                 sizeof(dpu_results_t), DPU_XFER_DEFAULT));
    } else {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_copy_from(dpu, "DPU_RESULTS", 0,
                                     &results_buf[idx], sizeof(dpu_results_t)));
    }

    // Mode-specific output retrieval + d2h_data_bytes for latency accounting
#ifdef DPU_OUTPUT_PAIRS
    // v1: retrieve migration pair list from DPU_MIGRATION_PAIRS
    // Parallel xfer requires all DPUs to transfer the same fixed size.
    uint32_t max_pairs_per_dpu = nr_pages / 2u + 2u;
    uint32_t pairs_buf_bytes   = max_pairs_per_dpu * (uint32_t)sizeof(migration_pair_t);
    std::vector<std::vector<migration_pair_t>> pairs_buf(nr_dpus);
    for (uint32_t i = 0; i < nr_dpus; i++)
        pairs_buf[i].resize(max_pairs_per_dpu);

    if (use_parallel_xfer) {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_prepare_xfer(dpu, pairs_buf[idx].data()));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_FROM_DPU,
                                 "DPU_MIGRATION_PAIRS", 0,
                                 pairs_buf_bytes, DPU_XFER_DEFAULT));
    } else {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_copy_from(dpu, "DPU_MIGRATION_PAIRS", 0,
                                     pairs_buf[idx].data(), pairs_buf_bytes));
    }
    uint32_t d2h_data_bytes = pairs_buf_bytes;
#endif /* DPU_OUTPUT_PAIRS */

#ifdef DPU_OUTPUT_MAP
    // v2: retrieve the updated compressed page map from DPU_PAGE_MAP
    std::vector<std::vector<compressed_page_t>> updated_cmaps(nr_dpus);
    for (uint32_t i = 0; i < nr_dpus; i++)
        updated_cmaps[i].resize(nr_pages);

    if (use_parallel_xfer) {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_prepare_xfer(dpu, updated_cmaps[idx].data()));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_FROM_DPU,
                                 "DPU_PAGE_MAP", 0,
                                 map_bytes_padded, DPU_XFER_DEFAULT));
    } else {
        struct dpu_set_t dpu; uint32_t idx;
        DPU_FOREACH(dpu_set, dpu, idx)
            DPU_ASSERT(dpu_copy_from(dpu, "DPU_PAGE_MAP", 0,
                                     updated_cmaps[idx].data(), map_bytes_padded));
    }
    uint32_t d2h_data_bytes = map_bytes_padded;
#endif /* DPU_OUTPUT_MAP */

    // D2H latency (results + output data). Clock is advanced in Phase E.
    uint32_t d2h_bytes_per_dpu = (uint32_t)sizeof(dpu_results_t) + d2h_data_bytes;
    double d2h_us = estimate_small_transfer_latency((int)(d2h_bytes_per_dpu * nr_dpus), (int)nr_dpus, use_parallel_xfer);
    total_bus_bytes += (uint64_t)d2h_bytes_per_dpu * nr_dpus;

    if (verb >= Verbosity::NORMAL)
        printf("    D2H: %u B/DPU x %u DPU(s) = %lu B total  ->  %.2f us\n\n",
               d2h_bytes_per_dpu, nr_dpus,
               (unsigned long)(d2h_bytes_per_dpu * nr_dpus), d2h_us);

    // ============================================================
    //  PHASE E - advance clock to actual DPU hw finish, apply pairs

    if (verb >= Verbosity::NORMAL)
        printf("[E] APPLY - updating host buddy-allocator state\n");

    double max_hw_finish_us    = hw_start_us;
    int    total_pages_mig     = 0;
    int    total_blocks_formed = 0;
    double total_dpu_active_us = 0.0;
    double total_dpu_scan_us   = 0.0;
    double total_dpu_copy_us   = 0.0;
    uint64_t total_dpu_cycles  = 0;
    double total_apply_us      = 0.0;
    std::vector<PageFormationEvent> page_timeline;
    std::vector<double> dpu_active_us(nr_dpus, 0.0);
    std::vector<double> dpu_scan_us  (nr_dpus, 0.0);
    std::vector<double> dpu_copy_us  (nr_dpus, 0.0);

    for (uint32_t i = 0; i < nr_dpus; i++) {
        uint64_t scan_cycles = results_buf[i].scan_cycles;
        uint64_t copy_cycles = results_buf[i].copy_cycles;
        uint64_t hw_cycles   = scan_cycles + copy_cycles;
        uint32_t nr_pairs    = results_buf[i].nr_pairs;

        double scan_us      = (double)scan_cycles / DPU_FREQ_MHZ;
        double copy_us      = (double)copy_cycles / DPU_FREQ_MHZ;
        double hw_exec_us   = scan_us + copy_us;
        double hw_finish_us = hw_start_us + hw_exec_us;
        max_hw_finish_us    = std::max(max_hw_finish_us, hw_finish_us);
        dpu_scan_us[i]      = scan_us;
        dpu_copy_us[i]      = copy_us;
        dpu_active_us[i]    = hw_exec_us;
        total_dpu_scan_us   += scan_us;
        total_dpu_copy_us   += copy_us;
        total_dpu_active_us += hw_exec_us;
        total_dpu_cycles    += hw_cycles;

        if (verb >= Verbosity::NORMAL) {
            printf("    DPU %u: scan=%lu cycles (%.2f us)  copy=%lu cycles (%.2f us)  records=%u\n", i,
                   (unsigned long)scan_cycles, scan_us,
                   (unsigned long)copy_cycles, copy_us,
                   nr_pairs);
        }

        // Apply state update to the host buddy allocator
#ifdef DPU_OUTPUT_PAIRS
        apply_migration_pairs(banks[i], pairs_buf[i].data(), nr_pairs, verb, (int)i);
        if (verb >= Verbosity::VERBOSE)
            banks[i].validate_allocator_state("full-offload apply (pairs)", true);
        {
            int dpu_pages_mig = 0;
            for (uint32_t p = 0; p < nr_pairs; p++)
                dpu_pages_mig += 1 << pairs_buf[i][p].order;
            total_pages_mig += dpu_pages_mig;
            /* 2 set_block_metadata calls per migrated page (reserve dst + free src),
               each costing ~COST_SPLIT_PER_PAGE_CYCLES on the host. */
            total_apply_us += (double)(2 * dpu_pages_mig * COST_SPLIT_PER_PAGE_CYCLES)
                              / (CPU_FREQ_GHZ * 1000.0);
        }
#endif /* DPU_OUTPUT_PAIRS */
#ifdef DPU_OUTPUT_MAP
        apply_compressed_map(banks[i], updated_cmaps[i], verb, (int)i);
        if (verb >= Verbosity::VERBOSE)
            banks[i].validate_allocator_state("full-offload apply (map)", true);
        total_pages_mig += (int)results_buf[i].pad; /* DPU sends v2_pages_migrated via pad */
        /* Full nr_pages decode pass (read compressed_page_t, write PageDescriptor).
           Modelled at COST_SCAN_PER_PAGE_CYCLES per page — sequential memory work. */
        total_apply_us += (double)(nr_pages * COST_SCAN_PER_PAGE_CYCLES)
                         / (CPU_FREQ_GHZ * 1000.0);
#endif /* DPU_OUTPUT_MAP */

        // Per-DPU goal is always 1 block of target_order. 
        int  available = banks[i].count_allocatable(target_order);
        bool formed = (available >= 1);
        if (formed) total_blocks_formed += 1;

        if (formed) {
            double finish_ms = hw_finish_us / 1000.0;
            page_timeline.push_back({(int)i, finish_ms});
        }

        if (verb >= Verbosity::NORMAL) {
            printf("    DPU %u: count_allocatable(order=%d)=%d  %s\n",
                   i, target_order, available,
                   formed ? "=> SUCCESS" : "=> NOT FORMED");
        }
        if (verb >= Verbosity::VERBOSE) {
            print_free_areas(banks[i], ("DPU " + std::to_string(i) + " post-apply").c_str());
            print_used_areas(banks[i], ("DPU " + std::to_string(i) + " post-apply").c_str());
        }
    }


    // total time = h2d + hw_exec + d2h + cpu_apply
    if (verb >= Verbosity::NORMAL)
        printf("\n    [TIMING] DPU finish=%.2f us  D2H=%.2f us  apply=%.2f us  total=%.2f us\n",
               max_hw_finish_us, d2h_us, total_apply_us,
               max_hw_finish_us + d2h_us + total_apply_us);
    current_time_us = max_hw_finish_us + d2h_us + total_apply_us;


    double total_sim_ms  = current_time_us / 1000.0;
    double cpu_active_us = (phase_d_start_us - phase_a_start_us)
                         + d2h_us
                         + total_apply_us;

    double total_energy_uj = 0.0;
    total_energy_uj += cpu_active_us * POWER_HOST_CPU_ACTIVE_W;
    total_energy_uj += total_dpu_active_us * POWER_UPMEM_DPU_W;

    double dpu_wall_total_us = current_time_us * (double)nr_dpus;
    double dpu_idle_total_us = std::max(0.0, dpu_wall_total_us - total_dpu_active_us);
    total_energy_uj += dpu_idle_total_us * POWER_UPMEM_DPU_IDLE_W;
    total_energy_uj += (double)(total_bus_bytes / 1000) * nJ_per_byte;

    if (verb >= Verbosity::NORMAL) {
        printf("\n=================================================================\n");
        printf("==  DPU FULL-OFFLOAD COMPLETE\n");
        printf("=================================================================\n\n");
        for (uint32_t i = 0; i < nr_dpus; i++) {
            int avail = banks[i].count_allocatable(target_order);
            uint64_t total_cyc = results_buf[i].scan_cycles + results_buf[i].copy_cycles;
            printf("  DPU %u: %s | %u records | scan=%.2f us  copy=%.2f us  total=%.2f us (%.0f cycles)\n",
                   i,
                   (avail >= 1) ? "SUCCESS" : "NOT FORMED",
                   results_buf[i].nr_pairs,
                   dpu_scan_us[i], dpu_copy_us[i], dpu_active_us[i],
                   (double)total_cyc);
        }
        if (verb >= Verbosity::TRACE) {
            for (uint32_t i = 0; i < nr_dpus; i++) {
                print_heatmap(banks[i], banks[i].total_pages,
                              ("DPU " + std::to_string(i) + " FINAL").c_str());
                print_free_areas(banks[i],
                                 ("DPU " + std::to_string(i) + " FINAL").c_str());
                print_used_areas(banks[i],
                                 ("DPU " + std::to_string(i) + " FINAL").c_str());
            }
        }
    }

    if (verb >= Verbosity::SUMMARY) {
        for (uint32_t i = 0; i < nr_dpus; i++) {
            char label[24];
            snprintf(label, sizeof(label), "DPU %u", i);
            print_heatmap   (banks[i], (size_t)banks[i].total_pages, label);
            print_free_areas(banks[i], label);
            print_used_areas(banks[i], label);
        }
        printf("\n  =====================================================================\n");
        printf("  |  Mode                : DPU FULL-OFFLOAD (%s)\n", mode_name(mode));
        printf("  |  Target order        : %d\n", target_order);
        printf("  |  max_pairs per DPU   : ");
        for (uint32_t i = 0; i < nr_dpus; i++) printf("%u ", max_pairs_per_bank[i]);
        printf("\n");
        printf("  |  Total wall time     : %.3f ms\n", total_sim_ms);
        printf("  |  Total pages migrated: %d\n",       total_pages_mig);
        printf("  |  Blocks formed       : %d / %u\n",  total_blocks_formed, nr_dpus);
        printf("  |  Total energy        : %.4f uJ\n",  total_energy_uj);
        printf("  |\n");
        printf("  |  Host time breakdown (of %.2f us total):\n", current_time_us);
        printf("  |    H2D (map + args)  : %8.2f us\n", h2d_us);
#ifdef DPU_OUTPUT_PAIRS
        printf("  |    D2H (res + pairs) : %8.2f us\n", d2h_us);
        printf("  |    Apply (pairs)     : %8.2f us  [2 x %d pages x %lu cyc / %lu GHz]\n",
               total_apply_us, total_pages_mig,
               COST_SPLIT_PER_PAGE_CYCLES, CPU_FREQ_GHZ);
#else
        printf("  |    D2H (res + map)   : %8.2f us\n", d2h_us);
        printf("  |    Apply (map decode): %8.2f us  [%u pages x %lu DPUs x %lu cyc / %lu GHz]\n",
               total_apply_us, nr_pages, (unsigned long)nr_dpus,
               COST_SCAN_PER_PAGE_CYCLES, CPU_FREQ_GHZ);
#endif
        printf("  |\n");
        printf("  |  DPU active time breakdown (sum across DPUs):\n");
        printf("  |    Scan (Phase 0)    : %8.2f us\n", total_dpu_scan_us);
        printf("  |    Copy (Phase 1)    : %8.2f us\n", total_dpu_copy_us);
        printf("  |    Total active      : %8.2f us\n", total_dpu_active_us);
        printf("  |\n");
        printf("  |  Per-DPU utilisation:\n");
        for (uint32_t i = 0; i < nr_dpus; i++) {
            uint64_t total_cyc = results_buf[i].scan_cycles + results_buf[i].copy_cycles;
            printf("  |    DPU %u: scan=%.2f us  copy=%.2f us  total=%.2f us (%.1f%%)  %.0f cycles\n",
                   i, dpu_scan_us[i], dpu_copy_us[i], dpu_active_us[i],
                   100.0 * dpu_active_us[i] / std::max(current_time_us, 1.0),
                   (double)total_cyc);
        }
        printf("  |\n");
        printf("  |  Block formation timeline:\n");
        for (const auto& ev : page_timeline)
            printf("  |    DPU %d: order-%d block formed at %.3f ms\n",
                   ev.dpu_id, target_order, ev.time_ms);
        printf("  =====================================================================\n\n");
    }

    uint64_t total_cycles = (uint64_t)(total_sim_ms * 1000.0 * CPU_FREQ_GHZ * 1000.0);

    return {total_cycles, 0, 0, 0, total_energy_uj, total_pages_mig, page_timeline, total_sim_ms};
}
