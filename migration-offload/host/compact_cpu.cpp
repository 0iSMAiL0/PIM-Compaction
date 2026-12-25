#include "compact_cpu.h"
#include "visualization.h"
#include <cstdio>
#include <algorithm>
#include <vector>

extern "C" {
#include "../support/common.h"
}

// Does Comapction (Defregmentation) on the memory zone (mem_map) of "zone", until it forms a contiguous block of "target_order" size.
// copy_mode decides which value is used for estimated cycles needed to copy a single 4KB page. '1' is more correct 2000 cycles per page copied.
SimResult compact_cpu_zone(BuddyAllocator& zone, int target_order, int allocations_needed, int copy_mode, bool early_exit_on_target, Verbosity verb) {

    if (verb >= Verbosity::NORMAL)
        printf("\n--- Compacting CPU zone (target order=%d, goal=%d blocks, copy_mode=%s, termination=%s) ---\n",
               target_order, allocations_needed, copy_mode == 0 ? "pessimistic" : "optimistic",
               early_exit_on_target ? "target" : "fullcompact");

    if (verb >= Verbosity::NORMAL) {
        print_heatmap(zone, zone.total_pages, "CPU zone BEFORE");
        print_free_areas(zone, "CPU zone BEFORE");
        print_free_areas_tail(zone, "CPU zone BEFORE");
        print_used_areas(zone, "CPU zone BEFORE");
    }

    int migrate_pfn = 0;
    int free_pfn    = zone.total_pages - 1;
    uint64_t total_scan_cycles = 0;
    uint64_t total_copy_cycles = 0;
    int pages_migrated    = 0;
    int batches_processed = 0;
    int allocations_done  = 0;
    bool exhausted = false;
    BuddyAllocator::CompactionScratch scratch;

    // Check if some blocks are already available before compacting
    allocations_done = zone.count_allocatable(target_order);
    if (allocations_done > allocations_needed) allocations_done = allocations_needed;

    // TARGET only: short-circuit if the goal is already met.
    // FULLCOMPACT: keep going regardless; we want to fully compact the bank.
    if (early_exit_on_target && allocations_done >= allocations_needed) {
        if (verb >= Verbosity::NORMAL)
            printf("  [Pre-check] All %d blocks already satisfiable - nothing to compact.\n", allocations_needed);
        return {0, 0, 0, 0.0};
    }

    if (allocations_done > 0 && verb >= Verbosity::NORMAL)
        printf("  [Pre-check] %d/%d blocks already available before compaction.\n", allocations_done, allocations_needed);

    /* After migrate_pfn >= free_pfn we still drain pending src/free lists inside
     * isolate_migration_batch; do not stop the outer loop solely on scanner cross. */
    /* FULLCOMPACT: loop until isolate_migration_batch returns no work (includes draining
     * scratch after scanners cross). TARGET: same drain behaviour until goal or exhaustion. */
    while (!early_exit_on_target || allocations_done < allocations_needed) {

        // TARGET only: stop as soon as the goal is met. FULLCOMPACT keeps scanning.
        int available = zone.count_allocatable(target_order);
        if (early_exit_on_target && available >= allocations_needed) {
            allocations_done = allocations_needed;
            if (verb >= Verbosity::NORMAL)
                printf("  [Success] %d/%d blocks now available after %d pages migrated in %d batches.\n", allocations_needed, allocations_needed, pages_migrated, batches_processed);
            break;
        }
        allocations_done = std::min(available, allocations_needed);

        batches_processed++;

        if (verb >= Verbosity::VERBOSE)
            printf("=== BATCH %d  |  migrate_pfn=%d  free_pfn=%d  |  blocks=%d/%d\n", batches_processed, migrate_pfn, free_pfn, allocations_done, allocations_needed);

        uint64_t scan_before = total_scan_cycles;
        auto migrations =
            zone.isolate_migration_batch(migrate_pfn, free_pfn, COMPACT_CLUSTER_MAX,
                                         total_scan_cycles, scratch);
        uint64_t migrate_scan_cyc = total_scan_cycles - scan_before;

        if (verb >= Verbosity::VERBOSE) {
            int batch_pages = 0;
            for (const auto& m : migrations) batch_pages += 1 << m.order;
            printf("│  [isolate+match] %zu block records, %d pages, %lu scan cycles\n",
                   migrations.size(), batch_pages, migrate_scan_cyc);
            if (verb >= Verbosity::TRACE && !migrations.empty()) {
                printf("│    blocks: ");
                for (size_t i = 0; i < migrations.size() && i < 16; i++)
                    printf("%d->%d(o%d) ", migrations[i].src_pfn, migrations[i].dst_pfn, migrations[i].order);
                if (migrations.size() > 16) printf("... (+%zu more)", migrations.size() - 16);
                printf("\n");
            }
        }

        if (migrations.empty()) {
            if (verb >= Verbosity::VERBOSE)
                printf("│  [EXHAUSTED] no block migrations formable — stopping\n");
            else if (verb >= Verbosity::NORMAL)
                printf("  [Exhausted] scanners crossed after %d pages migrated, %d/%d blocks formed.\n", pages_migrated, allocations_done, allocations_needed);
            exhausted = true;
            break;
        }

        uint64_t cost_per_page = (copy_mode == 0) ? COST_CPU_COPY_4KB_CYCLES : COST_CPU_COPY_HOT_CYCLES;
        int batch_pages = 0;
        for (const auto& m : migrations) {
            int pages = 1 << m.order;
            total_copy_cycles += cost_per_page * (uint64_t)pages;
            zone.free_block(m.src_pfn, m.order);
            batch_pages += pages;
        }
        pages_migrated += batch_pages;

        if (verb >= Verbosity::VERBOSE) {
            printf("|  [migrate] %zu records / %d pages copied (%lu cycles/page)\n",
                   migrations.size(), batch_pages, cost_per_page);
            printf("|  [alloc check] ");
            for (int o = 0; o <= target_order; o++)
                printf("o%d=%s ", o, zone.can_allocate(o) ? "Y" : "-");
            printf("\n");
            int free_accurate = zone.count_free_pages();
            int free_fast     = zone.count_free_pages_fast();
            printf("|  [free count] mem_map=%d free_areas=%d (delta=%d)\n", free_accurate, free_fast, free_fast - free_accurate);
            zone.validate_allocator_state("CPU batch", true);
            printf("============================================\n");
        }
    }

    // Final check — might have formed blocks on the last batch
    if (allocations_done < allocations_needed) {
        int available = zone.count_allocatable(target_order);
        allocations_done = std::min(available, allocations_needed);
        if (allocations_done >= allocations_needed && verb >= Verbosity::NORMAL)
            printf("  [Success] %d/%d blocks available after final batch.\n", allocations_done, allocations_needed);
    }

    if (!exhausted && allocations_done < allocations_needed) {
        if (verb >= Verbosity::NORMAL)
            printf("  [Crossed] migrate_pfn (%d) met free_pfn (%d), only %d/%d blocks formed.\n", migrate_pfn, free_pfn, allocations_done, allocations_needed);
    }

    if (verb >= Verbosity::TRACE) {
        print_heatmap(zone, zone.total_pages, "CPU zone AFTER");
        print_free_areas(zone, "CPU zone AFTER");
        print_free_areas_tail(zone, "CPU zone AFTER");
        print_used_areas(zone, "CPU zone AFTER");
    }

    uint64_t total = total_scan_cycles + total_copy_cycles;
    double energy  = POWER_HOST_CPU_ACTIVE_W * (double)total / (double)(CPU_FREQ_GHZ * 1000.0);

    if (verb >= Verbosity::SUMMARY)
        printf("  [Done] %d pages migrated in %d batches | %d/%d blocks formed | scan=%lu copy=%lu total=%lu cycles | %.4f uJ | %s\n",
               pages_migrated, batches_processed, allocations_done, allocations_needed, total_scan_cycles, total_copy_cycles, total, energy,
               allocations_done >= allocations_needed ? "SUCCESS" : "PARTIAL");
    print_heatmap(zone, zone.mem_map.size(), "CPU ZONE" );
    print_free_areas(zone, "FREE AREAS");
    print_used_areas(zone, "USED AREAS");

    return {total, total_scan_cycles, total_copy_cycles, energy};
}

// Not a necessary function. Was used for detailed debugging, and kept in case needed for further debugging in the future
int debug_compact_zone(BuddyAllocator& zone, int target_order, const char* zone_label) {
    int pages_needed = 1 << target_order;

    printf("\n╔══════════════════════════════════════════════════════════════╗\n");
    printf("║   DEBUG COMPACTION  [%s]  target order=%d (%d pages = %d KB)\n",
           zone_label, target_order, pages_needed, pages_needed * PAGE_SIZE / 1024);
    printf("╚══════════════════════════════════════════════════════════════╝\n");

    print_heatmap(zone, zone.total_pages, "BEFORE COMPACTION");
    print_free_areas(zone, "BEFORE COMPACTION");
    print_free_areas_tail(zone, "BEFORE COMPACTION");
    print_used_areas(zone, "BEFORE COMPACTION");
    print_page_walk(zone, std::min(zone.total_pages, 64), "BEFORE COMPACTION");

    bool already_possible = zone.can_allocate(target_order);
    printf("  [PRE-CHECK] can_allocate(order=%d) = %s\n", target_order, already_possible ? "YES (already satisfiable!)" : "NO");

    // Count viable aligned blocks
    {
        int viable = 0, perfect = 0;
        printf("  [PRE-CHECK] Scanning aligned blocks of size %d pages:\n", pages_needed);
        for (int blk = 0; blk + pages_needed <= zone.total_pages; blk += pages_needed) {
            bool ok = true;
            int used_movable = 0;
            for (int p = blk; p < blk + pages_needed; p++) {
                if (!zone.mem_map[p].is_free) {
                    if (!zone.mem_map[p].is_movable) { ok = false; break; }
                    used_movable++;
                }
            }
            if (ok) {
                viable++;
                if (used_movable == 0) perfect++;
                printf("    Block PFN %d-%d: cost=%d pages%s\n", blk, blk + pages_needed - 1, used_movable, used_movable == 0 ? " (ALREADY FREE!)" : "");
            } else {
                printf("    Block PFN %d-%d: UNMOVABLE — poisoned, skip\n", blk, blk + pages_needed - 1);
            }
        }
        printf("  [PRE-CHECK] Viable blocks: %d  |  Already free: %d\n\n", viable, perfect);
        if (viable == 0) {
            printf("  [ABORT] No viable block exists — unmovable pages block all candidates.\n");
            return 0;
        }
    }

    int migrate_pfn = 0, free_pfn = zone.total_pages - 1;
    int pages_migrated = 0, batch_num = 0;
    uint64_t total_scan_cycles = 0, total_copy_cycles = 0;

    printf("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
    printf("  COMPACTION LOOP  (migrate_pfn up  free_pfn down)\n");
    printf("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n\n");

    while (migrate_pfn < free_pfn) {
        if (zone.can_allocate(target_order)) {
            printf("  can_allocate(order=%d) = TRUE — stopping!\n", target_order);
            break;
        }

        batch_num++;
        printf("┌─── BATCH %d  |  migrate_pfn=%d  free_pfn=%d\n", batch_num, migrate_pfn, free_pfn);

        printf("  [ISOLATE MIGRATE] scanning upward from PFN %d...\n", migrate_pfn);
        uint64_t scan_before = total_scan_cycles;
        std::vector<int> src_pfns = zone.isolate_migratepages(migrate_pfn, free_pfn, COMPACT_CLUSTER_MAX, total_scan_cycles);
        printf("  -> Found %d source pages: ", (int)src_pfns.size());
        for (int p : src_pfns) printf("%d ", p);
        printf("\n  -> Scan cycles this pass: %lu  (total: %lu)\n", total_scan_cycles - scan_before, total_scan_cycles);
        print_heatmap(zone, zone.total_pages, "after isolate_migrate");

        printf("  [ISOLATE FREE] scanning downward from PFN %d...\n", free_pfn);
        scan_before = total_scan_cycles;
        std::vector<int> dst_pfns = zone.isolate_freepages(free_pfn, migrate_pfn, (int)src_pfns.size(), total_scan_cycles);
        printf("  -> Found %d destination pages: ", (int)dst_pfns.size());
        for (int p : dst_pfns) printf("%d ", p);
        printf("\n  -> Scan cycles this pass: %lu  (total: %lu)\n", total_scan_cycles - scan_before, total_scan_cycles);
        print_heatmap(zone, zone.total_pages, "after isolate_free");

        int pairs = std::min((int)src_pfns.size(), (int)dst_pfns.size());

        for (int i = pairs; i < (int)dst_pfns.size(); i++) {
            printf("  [PUT-BACK] Returning surplus dst PFN %d to free\n", dst_pfns[i]);
            zone.free_page(dst_pfns[i]);
        }

        if (pairs == 0) {
            printf("  [WARNING] No pairs formed this batch — scanners may be stuck.\n");
            if (migrate_pfn >= free_pfn) break;
            continue;
        }

        printf("  [MIGRATE] %d page moves:\n", pairs);
        for (int i = 0; i < pairs; i++) {
            printf("    PFN %d -> PFN %d\n", src_pfns[i], dst_pfns[i]);
            total_copy_cycles += COST_CPU_COPY_HOT_CYCLES;
            zone.free_page(src_pfns[i]);
        }
        pages_migrated += pairs;

        printf("  [AFTER MIGRATE] pages_migrated so far: %d\n", pages_migrated);
        print_heatmap(zone, zone.total_pages, "after migrate batch");
        print_free_areas(zone, "after migrate batch");
        print_used_areas(zone, "after migrate batch");

        printf("  [ALLOC CHECK] can_allocate per order:\n");
        for (int o = 0; o <= target_order; o++)
            printf("    order %d (%d KB): %s\n", o, (PAGE_SIZE * (1 << o)) / 1024, zone.can_allocate(o) ? "YES" : "no");

        int free_accurate = zone.count_free_pages();
        int free_fast     = zone.count_free_pages_fast();
        printf("  [FREE COUNT] mem_map (accurate)=%d  free_areas (fast, may differ)=%d  delta=%d\n\n", free_accurate, free_fast, free_fast - free_accurate);
    }

    printf("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
    printf("  COMPACTION COMPLETE\n");
    printf("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
    print_heatmap(zone, zone.total_pages, "AFTER COMPACTION");
    print_free_areas(zone, "AFTER COMPACTION");
    print_free_areas_tail(zone, "AFTER COMPACTION");
    print_used_areas(zone, "AFTER COMPACTION");
    print_page_walk(zone, std::min(zone.total_pages, 64), "AFTER COMPACTION");

    printf("  ┌──────────────────────────────────────────\n");
    printf("  │  Pages migrated  : %d\n", pages_migrated);
    printf("  │  Batches         : %d\n", batch_num);
    printf("  │  Scan cycles     : %lu\n", total_scan_cycles);
    printf("  │  Copy cycles     : %lu\n", total_copy_cycles);
    printf("  │  Total cycles    : %lu\n", total_scan_cycles + total_copy_cycles);
    double ms = (double)(total_scan_cycles + total_copy_cycles) / ((double)CPU_FREQ_GHZ * 1.0e6);
    printf("  │  Approx time     : %.4f ms\n", ms);
    printf("  │  can_allocate(%d) : %s\n", target_order, zone.can_allocate(target_order) ? "YES" : "NO");
    printf("  └──────────────────────────────────────────\n\n");

    return pages_migrated;
}
