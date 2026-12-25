#include "compact_cpu_fulloffload.h"
#include "visualization.h"
#include <cstdio>
#include <cstdint>
#include <climits>
#include <algorithm>
#include <vector>
#include <string>

extern "C" {
#include "../support/common.h"
}

static const char* fo_mode_name(uint32_t mode)
{
    switch (mode) {
    case DPU_MODE_FIXED:   return "FIXED";
    case DPU_MODE_TARGET:  return "TARGET";
    case DPU_MODE_COMPACT: return "COMPACT";
    default:               return "UNKNOWN";
    }
}

/* ------------------------------------------------------------
   scan_next_migrate_cpu
 
   Mirrors scan_next_migrate() on the DPU side: walks UP from
   *migrate_pfn looking for a movable occupied page.
   Splits any compound page it has to descend into
   so the target becomes an independent order-0 page.

   Returns true with *migrate_pfn pointing at the found page,
   or false if the scan crosses limit.
  ------------------------------------------------------------
*/
[[maybe_unused]] static bool scan_next_migrate_cpu(BuddyAllocator& bank, int& migrate_pfn, int limit, uint64_t& scan_cycles)
{
    while (migrate_pfn < limit) {
        scan_cycles += COST_SCAN_PER_PAGE_CYCLES;
        const PageDescriptor& pg = bank.mem_map[migrate_pfn];

        if (pg.is_free) {

            if (pg.is_tail) {
                int hi    = pg.head_index;
                int h_ord = bank.mem_map[hi].order;
                migrate_pfn = hi + (1 << h_ord);
            } else {
                migrate_pfn += (pg.is_head && pg.order > 0) ? (1 << pg.order) : 1;
            }
            continue;
        }

        if (!pg.is_movable) {

            if (pg.is_tail) {
                int hi    = pg.head_index;
                int h_ord = bank.mem_map[hi].order;
                migrate_pfn = hi + (1 << h_ord);
            } else if (pg.is_head && pg.order > 0) {
                migrate_pfn += 1 << pg.order;
            } else {
                migrate_pfn++;
            }
            continue;
        }
        
        if (pg.is_tail || (pg.is_head && pg.order > 0)) {
            bank.split_to_isolate(migrate_pfn);
            scan_cycles += COST_SPLIT_PER_PAGE_CYCLES;
        }
        return true;
    }
    return false;
}

/* ------------------------------------------------------------
   scan_next_free_cpu
 
   Mirrors scan_next_free() on the DPU side: walks DOWN from
   *free_pfn looking for a free page.
   Splits any compound free block to isolate the target while
   preserving siblings as maximal compound free blocks (keeps
   free_areas[] consistent).
 
   Returns true with *free_pfn pointing at the found page,
   or false if the scan crosses limit.
  ------------------------------------------------------------ 
*/
[[maybe_unused]] static bool scan_next_free_cpu(BuddyAllocator& bank, int& free_pfn, int limit, uint64_t& scan_cycles)
{
    while (free_pfn > limit) {
        scan_cycles += COST_SCAN_PER_PAGE_CYCLES;
        const PageDescriptor& pg = bank.mem_map[free_pfn];

        if (!pg.is_free) {
            
            if (pg.is_tail) {
                int hi = pg.head_index;
                free_pfn = (hi > 0) ? hi - 1 : 0;
                if (hi == 0) return false;
            } else {
                if (free_pfn == 0) return false;
                free_pfn--;
            }
            continue;
        }

        if (pg.is_tail || (pg.is_head && pg.order > 0)) {
            bank.split_to_isolate(free_pfn);
            scan_cycles += COST_SPLIT_PER_PAGE_CYCLES;
        }
        return true;
    }
    return false;
}

/* ============================================================
   compact_cpu_fulloffload_zone
 
   Per-pair scan loop that mirrors the DPU's Phase-0 scan exactly.
   Stops condition:
    - mode FIXED/TARGET: pages_migrated == max_pairs
    - any mode: scanners cross
   TARGET does NOT early-exit on block formation; the caller
   checks count_allocatable() afterwards.
  ============================================================ 
*/
SimResult compact_cpu_fulloffload_zone(BuddyAllocator& zone, int target_order, uint32_t mode, uint32_t max_pairs, int copy_mode, Verbosity verb)
{
    if (verb >= Verbosity::NORMAL)
        printf("\n--- CPU full-offload zone (mode=%s, target_order=%d, max_pairs=%u, copy_mode=%s) ---\n",
               fo_mode_name(mode), target_order, max_pairs,
               copy_mode == 0 ? "pessimistic" : "optimistic");

    if (verb >= Verbosity::TRACE) {
        print_heatmap   (zone, zone.total_pages, "CPU zone BEFORE");
        print_free_areas(zone, "CPU zone BEFORE");
        print_used_areas(zone, "CPU zone BEFORE");
    }

    // COMPACT mode (or max_pairs == 0) means unlimited. The limit is a base-page
    // isolation budget; one larger compound block may overshoot it.
    int page_limit = (mode == DPU_MODE_COMPACT || max_pairs == 0)? INT_MAX : (int)max_pairs;

    int      migrate_pfn = 0;
    int      free_pfn = zone.total_pages - 1;
    uint64_t total_scan_cycles = 0;
    uint64_t total_copy_cycles = 0;
    int      pages_migrated  = 0;
    bool     scanners_crossed  = false;
    BuddyAllocator::CompactionScratch scratch;

    uint64_t cost_per_page = (copy_mode == 0)? COST_CPU_COPY_4KB_CYCLES : COST_CPU_COPY_HOT_CYCLES;

    /* TARGET may already be satisfied by the initial state. */
    bool target_satisfied = (mode == DPU_MODE_TARGET) &&
                            (zone.count_allocatable(target_order) >= 1);

    /* Scanner PFNs may cross while pending scratch still has matchable pairs; keep batching. */
    while (!target_satisfied && pages_migrated < page_limit) {

        int budget = (page_limit == INT_MAX) ? COMPACT_CLUSTER_MAX : std::max(1, page_limit - pages_migrated);
        auto migrations =
            zone.isolate_migration_batch(migrate_pfn, free_pfn, budget,
                                         total_scan_cycles, scratch);

        if (migrations.empty()) {
            scanners_crossed = true;
            break;
        }

        for (const auto& m : migrations) {
            int pages = 1 << m.order;
            zone.free_block(m.src_pfn, m.order);
            total_copy_cycles += cost_per_page * (uint64_t)pages;
            pages_migrated += pages;

            if (verb >= Verbosity::TRACE)
                printf("    block: src=%d -> dst=%d order=%d pages=%d\n",
                       m.src_pfn, m.dst_pfn, m.order, pages);

            /* TARGET: stop as soon as the buddy allocator has at least one
             * order-`target_order` block available. FIXED/COMPACT keep going. */
            if (mode == DPU_MODE_TARGET &&
                zone.count_allocatable(target_order) >= 1) {
                target_satisfied = true;
                break;
            }
            if (pages_migrated >= page_limit && mode != DPU_MODE_COMPACT) break;
        }
    }

    if (verb >= Verbosity::TRACE) {
        print_heatmap(zone, zone.total_pages, "CPU zone AFTER");
        print_free_areas(zone, "CPU zone AFTER");
        print_used_areas(zone, "CPU zone AFTER");
    }

    uint64_t total = total_scan_cycles + total_copy_cycles;
    double energy = POWER_HOST_CPU_ACTIVE_W * (double)total / (double)(CPU_FREQ_GHZ * 1000.0);

    if (verb >= Verbosity::SUMMARY) {
        const char *stop_reason = target_satisfied  ? "target formed"
                                : scanners_crossed  ? "scanners crossed"
                                                    : "max_pairs reached";
        int avail = zone.count_allocatable(target_order);

        printf("  [Done] mode=%s | %d pairs migrated | "
               "scan=%lu copy=%lu total=%lu cycles | %.4f uJ | "
               "stop=%s | order-%d count=%d\n",
               fo_mode_name(mode), pages_migrated,
               total_scan_cycles, total_copy_cycles, total, energy,
               stop_reason, target_order, avail);
    }

    return {total, total_scan_cycles, total_copy_cycles, energy};
}

/* ============================================================
   compact_cpu_fulloffload (multi-zone wrapper)
 
   Aggregates metrics in the same shape as compact_dpu_fulloffload so
   compare_cpu_vs_dpu_fulloffload can do a symmetric side-by-side.
   Per-zone goal: 1 block of `target_order`.
  ============================================================ 
*/
CompactionMetrics compact_cpu_fulloffload(std::vector<BuddyAllocator>& banks, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, int copy_mode, Verbosity verb)
{
    uint32_t n = (uint32_t)banks.size();
    uint64_t total_scan = 0, total_copy = 0, total_cycles = 0;
    double  total_energy = 0.0;
    int total_pages_mig = 0;
    int blocks_formed   = 0;
    std::vector<PageFormationEvent> timeline;

    if (verb >= Verbosity::NORMAL) {
        printf("\n=== CPU FULL-OFFLOAD (%u zone(s), mode=%s, target_order=%d) ===\n",
               n, fo_mode_name(mode), target_order);
        printf("    max_pairs per zone: ");
        for (uint32_t i = 0; i < n; i++) printf("%u ", max_pairs_per_bank[i]);
        printf("\n");
    }

    uint64_t cumulative_cycles = 0;

    for (uint32_t i = 0; i < n; i++) {

        if (verb >= Verbosity::NORMAL)
            printf("\n--- CPU Zone %u ---\n", i);

        SimResult r = compact_cpu_fulloffload_zone(banks[i], target_order, mode, max_pairs_per_bank[i], copy_mode, verb);

        total_scan   += r.scan_cycles;
        total_copy   += r.copy_cycles;
        total_cycles += r.cycles;
        total_energy += r.energy_uj;
        cumulative_cycles += r.cycles;

        uint64_t cost = (copy_mode == 0) ? COST_CPU_COPY_4KB_CYCLES : COST_CPU_COPY_HOT_CYCLES;
        int pages_mig = (cost > 0) ? (int)(r.copy_cycles / cost) : 0;
        total_pages_mig += pages_mig;

        // Per-zone goal: 1 block of target_order
        int avail = banks[i].count_allocatable(target_order);
        if (avail >= 1) {
            blocks_formed++;
            double finish_ms = (double)cumulative_cycles / ((double)CPU_FREQ_GHZ * 1.0e6);
            timeline.push_back({(int)i, finish_ms});
        }
    }

    double sim_ms = (double)total_cycles / ((double)CPU_FREQ_GHZ * 1.0e6);

    if (verb >= Verbosity::SUMMARY) {
        printf("\n  === CPU FULL-OFFLOAD RESULT =========================\n");
        printf("  |  Zones compacted     : %u\n", n);
        printf("  |  Mode                : %s\n", fo_mode_name(mode));
        printf("  |  Blocks formed       : %d / %u\n", blocks_formed, n);
        printf("  |  Total pages migrated: %d\n", total_pages_mig);
        printf("  |  Simulated time      : %.3f ms\n", sim_ms);
        printf("  |  Total energy        : %.4f uJ\n", total_energy);
        printf("  =======================================================\n");
    }

    return {total_cycles, total_scan, 0, 0, total_energy,
            total_pages_mig, timeline, sim_ms};
}
