#ifndef BUDDY_ALLOCATOR_H
#define BUDDY_ALLOCATOR_H

#include <vector>
#include <list>
#include <set>
#include <algorithm>
#include <cstdio>
#include <cassert>
#include "types.h"

struct BuddyAllocator {

    static constexpr int MAX_ORDER = 10;

    std::vector<PageDescriptor> mem_map;
    std::list<int> free_areas[MAX_ORDER + 1];
    std::list<int> used_areas[MAX_ORDER + 1];
    int total_pages;

    struct BlockRef {
        int pfn;
        int order;
    };

    struct MigrationBlock {
        int src_pfn;
        int dst_pfn;
        int order;
    };

    struct CompactionScratch {
        std::vector<BlockRef> src_blocks;
        std::vector<BlockRef> free_blocks;
    };

    BuddyAllocator(int size_in_mb) {
        total_pages = (size_in_mb * 1024 * 1024) / PAGE_SIZE;
        mem_map.resize(total_pages);
        for (int o = 0; o <= MAX_ORDER; o++) {
            free_areas[o].clear();
            used_areas[o].clear();
        }

        int pfn = 0;
        while (pfn < total_pages) {
            int order = largest_aligned_order(pfn, total_pages - pfn);
            mark_free_block(pfn, order, true);
            pfn += 1 << order;
        }
        printf("Initialized BuddyAllocator: %d MB (%d pages)\n", size_in_mb, total_pages);
    }

    static int block_size(int order) { return 1 << order; }

    static bool list_contains(const std::list<int>& lst, int pfn) {
        return std::find(lst.begin(), lst.end(), pfn) != lst.end();
    }

    static int largest_aligned_order(int pfn, int pages_remaining) {
        for (int order = MAX_ORDER; order >= 0; order--) {
            int size = 1 << order;
            if ((pfn % size) == 0 && size <= pages_remaining) return order;
        }
        return 0;
    }

    int head_of(int pfn) const {
        if (pfn < 0 || pfn >= total_pages) return -1;
        return mem_map[pfn].is_tail ? mem_map[pfn].head_index : pfn;
    }

    int order_of(int pfn) const {
        int head = head_of(pfn);
        if (head < 0) return 0;
        return mem_map[head].order;
    }

    void set_block_metadata(int head, int order, bool is_free, bool is_movable) {
        int size = 1 << order;
        for (int i = 0; i < size; i++) {
            int p = head + i;
            mem_map[p].is_free = is_free;
            mem_map[p].is_movable = is_free ? true : is_movable;
            mem_map[p].is_head = (i == 0);
            mem_map[p].is_tail = (i != 0);
            mem_map[p].order = (i == 0) ? order : 0;
            mem_map[p].head_index = (i == 0) ? -1 : head;
        }
    }

    void mark_free_block(int head, int order, bool add_to_list) {
        set_block_metadata(head, order, true, true);
        if (add_to_list && !list_contains(free_areas[order], head))
            free_areas[order].push_back(head);
    }

    void mark_used_block(int head, int order, bool movable, bool add_to_list) {
        set_block_metadata(head, order, false, movable);
        if (add_to_list && !list_contains(used_areas[order], head))
            used_areas[order].push_back(head);
    }

    void remove_free_block(int head, int order) {
        free_areas[order].remove(head);
    }

    void remove_used_block(int head, int order) {
        used_areas[order].remove(head);
    }

    int alloc_pages(int order = 0, bool movable = true) {
        assert(order >= 0 && order <= MAX_ORDER);
        for (int search = order; search <= MAX_ORDER; search++) {
            while (!free_areas[search].empty()) {
                int candidate = free_areas[search].front();
                free_areas[search].pop_front();
                if (!mem_map[candidate].is_free) continue;
                if (!mem_map[candidate].is_head || mem_map[candidate].order != search) continue;

                while (search > order) {
                    search--;
                    int buddy = candidate + (1 << search);
                    mark_free_block(buddy, search, true);
                }

                mark_used_block(candidate, order, movable, true);
                return candidate;
            }
        }
        return -1;
    }

    int alloc_page(bool movable = true) { return alloc_pages(0, movable); }

    // Split a free compound block just enough to isolate target_pfn as an
    // order-0 free page not present in free_areas[]. Used by legacy call sites
    // that immediately overwrite the destination.
    void split_to_isolate(int target_pfn) {
        int head = head_of(target_pfn);
        if (head < 0 || !mem_map[head].is_free)
            return;  

        int current_head = head;
        int current_order = mem_map[head].order;
        remove_free_block(head, current_order);

        while (current_order > 0) {
            current_order--;
            int half_size = 1 << current_order;
            int mid = current_head + half_size;

            if (target_pfn < mid) {
                mark_free_block(mid, current_order, true);
            } else {
                mark_free_block(current_head, current_order, true);
                current_head = mid;
            }
        }

        mark_free_block(target_pfn, 0, false);
    }

    bool reserve_free_block(int dst_head, int order, bool movable = true) {
        int head = head_of(dst_head);
        if (head < 0 || !mem_map[head].is_free) return false;

        int current_head = head;
        int current_order = mem_map[head].order;
        if (current_order < order) return false;
        if (dst_head < head || dst_head + (1 << order) > head + (1 << current_order))
            return false;
        if (dst_head % (1 << order) != 0) return false;

        remove_free_block(head, current_order);
        while (current_order > order) {
            current_order--;
            int half = 1 << current_order;
            int mid = current_head + half;
            if (dst_head < mid) {
                mark_free_block(mid, current_order, true);
            } else {
                mark_free_block(current_head, current_order, true);
                current_head = mid;
            }
        }

        mark_used_block(current_head, order, movable, true);
        return true;
    }

    void free_block(int pfn, int order = -1) {
        if (pfn < 0 || pfn >= total_pages) return;

        int head = head_of(pfn);
        if (head < 0) return;
        if (mem_map[head].is_free) return;

        int current_order = (order >= 0) ? order : mem_map[head].order;
        remove_used_block(head, current_order);

        int current_head = head;
        mark_free_block(current_head, current_order, false);
        while (current_order < MAX_ORDER) {
            int buddy_pfn = current_head ^ (1 << current_order);
            if (buddy_pfn >= total_pages) break;
            if (!mem_map[buddy_pfn].is_free || !mem_map[buddy_pfn].is_head || mem_map[buddy_pfn].order != current_order)
                break;

            free_areas[current_order].remove(buddy_pfn);
            current_head = std::min(current_head, buddy_pfn);
            current_order++;
            mark_free_block(current_head, current_order, false);
        }
        mark_free_block(current_head, current_order, true);
    }

    void free_page(int pfn) {
        free_block(pfn);
    }

    void migrate_block(int src_pfn, int dst_pfn, int order) {
        int src_head = head_of(src_pfn);
        if (src_head < 0 || mem_map[src_head].is_free) return;
        bool movable = mem_map[src_head].is_movable;
        if (reserve_free_block(dst_pfn, order, movable))
            free_block(src_head, order);
    }

    bool can_allocate(int order) {
        int pages_needed = 1 << order;

        // Fast path: check free_areas, purging stale entries
        for (int o = order; o <= MAX_ORDER; o++) {
            for (auto it = free_areas[o].begin(); it != free_areas[o].end(); ) {
                int c = *it;
                if (mem_map[c].is_free && mem_map[c].is_head && mem_map[c].order == o)
                    return true;
                else
                    it = free_areas[o].erase(it);
            }
        }

        // Accurate fallback: walk only aligned candidate positions.
        // A linear run-accumulation does NOT work because buddy blocks are always aligned:
        // a run of N free pages that doesn't start at a multiple of pages_needed cannot
        // yield an order-`order` block even if N >= pages_needed.
        for (int start = 0; start + pages_needed <= total_pages; start += pages_needed) {
            bool all_free = true;
            for (int i = start; i < start + pages_needed && all_free; i++)
                if (!mem_map[i].is_free) all_free = false;
            if (all_free) return true;
        }
        return false;
    }
    // Speculates if, once the pages in `pending_free` are released (in-flight migration),
    // there will be at least `count_needed` allocatable blocks of `order` available.
    // Used by the DPU path to decide whether to pre-scan another batch.
    //
    // We cannot use free_areas here because pending_free pages have not been buddy-merged
    // yet.  Instead we walk every aligned candidate position and check that every page in
    // that block is either already free or will be freed by the in-flight migration.  A
    // block that passes this check WILL be available after the migration completes (all its
    // pages will be free, so the buddy system will merge them into exactly that block).
    bool can_allocate_speculative(int order, int count_needed, const std::set<int>& pending_free) const {
        int pages_needed = 1 << order;
        int blocks_found = 0;
        for (int start = 0; start + pages_needed <= total_pages; start += pages_needed) {
            bool viable = true;
            for (int i = start; i < start + pages_needed; i++) {
                if (!mem_map[i].is_free && !pending_free.count(i)) { viable = false; break; }
            }
            if (viable && (++blocks_found >= count_needed)) return true;
        }
        return false;
    }

    void split_compound_page(int head_pfn) {
        split_to_isolate(head_pfn);
    }

    bool valid_block_ref(const BlockRef& b, bool expect_free) const {
        if (b.pfn < 0 || b.pfn >= total_pages) return false;
        const auto& pg = mem_map[b.pfn];
        return pg.is_head && pg.is_free == expect_free && pg.order == b.order;
    }

    static int total_block_pages(const std::vector<BlockRef>& blocks) {
        int pages = 0;
        for (const auto& b : blocks) pages += 1 << b.order;
        return pages;
    }

    void prune_compaction_scratch(CompactionScratch& scratch) const {
        scratch.src_blocks.erase(
            std::remove_if(scratch.src_blocks.begin(), scratch.src_blocks.end(),
                           [this](const BlockRef& b) { return !valid_block_ref(b, false); }),
            scratch.src_blocks.end());
        scratch.free_blocks.erase(
            std::remove_if(scratch.free_blocks.begin(), scratch.free_blocks.end(),
                           [this](const BlockRef& b) { return !valid_block_ref(b, true); }),
            scratch.free_blocks.end());
    }

    std::vector<BlockRef> isolate_migrateblocks(int& migrate_pfn, int free_pfn, int page_budget, uint64_t& scan_cycles_acc) {
        std::vector<BlockRef> targets;
        int pages_isolated = 0;
        while (pages_isolated < page_budget && migrate_pfn < free_pfn) {
            scan_cycles_acc += COST_SCAN_PER_PAGE_CYCLES;
            const auto& pg = mem_map[migrate_pfn];

            int head = pg.is_tail ? pg.head_index : migrate_pfn;
            int order = (head >= 0) ? mem_map[head].order : 0;
            int size = 1 << order;

            if (pg.is_free) {
                migrate_pfn = pg.is_tail ? head + size : migrate_pfn + ((pg.is_head && pg.order > 0) ? size : 1);
                continue;
            }

            if (!mem_map[head].is_movable) {
                migrate_pfn = head + size;
                continue;
            }

            if (head != migrate_pfn) {
                migrate_pfn = head + size;
                continue;
            }

            targets.push_back({head, order});
            pages_isolated += size;
            migrate_pfn = head + size;
        }
        return targets;
    }

    std::vector<BlockRef> isolate_freeblocks(int& free_pfn, int migrate_pfn, int page_budget, uint64_t& scan_cycles_acc) {
        std::vector<BlockRef> targets;
        int pages_isolated = 0;
        while (pages_isolated < page_budget && free_pfn > migrate_pfn) {
            scan_cycles_acc += COST_SCAN_PER_PAGE_CYCLES;
            const auto& pg = mem_map[free_pfn];
            int head = pg.is_tail ? pg.head_index : free_pfn;
            int order = (head >= 0) ? mem_map[head].order : 0;
            int size = 1 << order;

            if (!pg.is_free) {
                free_pfn = pg.is_tail ? head - 1 : free_pfn - 1;
                continue;
            }
            if (head > migrate_pfn) {
                targets.push_back({head, order});
                pages_isolated += size;
                free_pfn = head - 1;
            } else {
                // Block straddles migrate_pfn: head <= migrate_pfn but the block
                // extends above it (guaranteed since free_pfn > migrate_pfn and
                // free_pfn is a page within this block). Split at the boundary:
                // re-register [head, migrate_pfn] as aligned free sub-blocks,
                // and capture [migrate_pfn+1, head+size-1] as destinations.
                remove_free_block(head, order);
                for (int lo = head; lo <= migrate_pfn; ) {
                    int lo_order = largest_aligned_order(lo, migrate_pfn + 1 - lo);
                    mark_free_block(lo, lo_order, true);
                    lo += 1 << lo_order;
                }
                for (int hi = migrate_pfn + 1, hi_end = head + size; hi < hi_end; ) {
                    int hi_order = largest_aligned_order(hi, hi_end - hi);
                    mark_free_block(hi, hi_order, true);
                    if (pages_isolated < page_budget) {
                        targets.push_back({hi, hi_order});
                        pages_isolated += 1 << hi_order;
                    }
                    hi += 1 << hi_order;
                }
                free_pfn = head - 1;
                break;
            }
        }
        return targets;
    }

    std::vector<MigrationBlock> match_migration_blocks(std::vector<BlockRef>& src_blocks,
                                                       std::vector<BlockRef>& free_blocks) {
        std::vector<MigrationBlock> out;
        std::vector<BlockRef> unmatched_src;

        for (const auto& src : src_blocks) {
            if (!valid_block_ref(src, false)) continue;

            int best = -1;
            for (int i = 0; i < (int)free_blocks.size(); i++) {
                if (!valid_block_ref(free_blocks[i], true)) continue;
                if (free_blocks[i].pfn <= src.pfn) continue;
                if (free_blocks[i].order < src.order) continue;
                if (best < 0 || free_blocks[i].order < free_blocks[best].order)
                    best = i;
            }
            if (best < 0) {
                unmatched_src.push_back(src);
                continue;
            }

            BlockRef dst = free_blocks[best];
            free_blocks.erase(free_blocks.begin() + best);
            remove_free_block(dst.pfn, dst.order);

            int current_head = dst.pfn;
            int current_order = dst.order;
            while (current_order > src.order) {
                current_order--;
                int right = current_head + (1 << current_order);
                mark_free_block(current_head, current_order, true);
                free_blocks.push_back({current_head, current_order});
                current_head = right;
            }

            bool movable = mem_map[src.pfn].is_movable;
            mark_used_block(current_head, src.order, movable, true);
            out.push_back({src.pfn, current_head, src.order});
        }

        src_blocks.swap(unmatched_src);
        free_blocks.erase(
            std::remove_if(free_blocks.begin(), free_blocks.end(),
                           [this](const BlockRef& b) { return !valid_block_ref(b, true); }),
            free_blocks.end());
        return out;
    }

    std::vector<MigrationBlock> isolate_migration_batch(int& migrate_pfn, int& free_pfn, int page_budget,
                                                        uint64_t& scan_cycles_acc, CompactionScratch& scratch) {
        std::vector<MigrationBlock> migrations;

        while (migrations.empty()) {
            prune_compaction_scratch(scratch);

            int old_migrate_pfn = migrate_pfn;
            int old_free_pfn = free_pfn;

            std::vector<BlockRef> src =
                isolate_migrateblocks(migrate_pfn, free_pfn, page_budget, scan_cycles_acc);
            scratch.src_blocks.insert(scratch.src_blocks.end(), src.begin(), src.end());

            int pages_needed = total_block_pages(scratch.src_blocks);
            int pages_have   = total_block_pages(scratch.free_blocks);
            int free_deficit = pages_needed - pages_have;
            if (free_deficit > 0) {
                std::vector<BlockRef> free =
                    isolate_freeblocks(free_pfn, migrate_pfn, free_deficit, scan_cycles_acc);
                scratch.free_blocks.insert(scratch.free_blocks.end(), free.begin(), free.end());
            }

            prune_compaction_scratch(scratch);
            migrations = match_migration_blocks(scratch.src_blocks, scratch.free_blocks);
            if (!migrations.empty()) break;

            if (migrate_pfn >= free_pfn) break;
            if (old_migrate_pfn == migrate_pfn && old_free_pfn == free_pfn) break;
        }

        return migrations;
    }

    std::vector<MigrationBlock> isolate_migration_batch(int& migrate_pfn, int& free_pfn, int page_budget,
                                                        uint64_t& scan_cycles_acc) {
        CompactionScratch scratch;
        return isolate_migration_batch(migrate_pfn, free_pfn, page_budget, scan_cycles_acc, scratch);
    }

    std::vector<int> isolate_freepages(int& free_pfn, int migrate_pfn, int count_needed, uint64_t& scan_cycles_acc) {
        std::vector<int> pages;
        std::vector<BlockRef> blocks = isolate_freeblocks(free_pfn, migrate_pfn, count_needed, scan_cycles_acc);
        for (const auto& b : blocks) {
            for (int i = 0; i < (1 << b.order) && (int)pages.size() < count_needed; i++)
                pages.push_back(b.pfn + i);
        }
        return pages;
    }

    std::vector<int> isolate_migratepages(int& migrate_pfn, int free_pfn, int count_needed, uint64_t& scan_cycles_acc) {
        std::vector<int> pages;
        std::vector<BlockRef> blocks = isolate_migrateblocks(migrate_pfn, free_pfn, count_needed, scan_cycles_acc);
        for (const auto& b : blocks) {
            for (int i = 0; i < (1 << b.order); i++)
                pages.push_back(b.pfn + i);
        }
        return pages;
    }

    int count_free_pages() const {
        int count = 0;
        for (int i = 0; i < total_pages; i++)
            if (mem_map[i].is_free && mem_map[i].is_head) count += 1 << mem_map[i].order;
        return count;
    }

    int count_free_pages_fast() const {
        int count = 0;
        for (int o = 0; o <= MAX_ORDER; o++) count += (int)free_areas[o].size() * (1 << o);
        return count;
    }

    int count_used_pages_fast() const {
        int count = 0;
        for (int o = 0; o <= MAX_ORDER; o++) count += (int)used_areas[o].size() * (1 << o);
        return count;
    }

    // Count how many independent order-'order' blocks can currently be allocated.
    // Uses free_areas (alignment-aware) rather than a linear page scan.
    // A linear scan accumulates consecutive free pages without checking alignment,
    // so it can overcount: e.g. 62 free pages starting at PFN 1 look like 1 order-5
    // block to a scan, but the buddy system stores them as smaller aligned sub-blocks
    // (order 0 at PFN 1, order 1 at PFN 2, ..., order 4 at PFN 32-47, etc.) with no
    // order-5 block available at all.  free_areas[o] only ever holds aligned heads, so
    // iterating it gives the correct answer: every entry of order o >= target contributes
    // 2^(o - target) allocatable blocks of the target order.
    int count_allocatable(int order) const {
        int count = 0;
        for (int o = order; o <= MAX_ORDER; o++) {
            for (int pfn : free_areas[o]) {
                if (mem_map[pfn].is_free && mem_map[pfn].is_head && mem_map[pfn].order == o)
                    count += 1 << (o - order);
            }
        }
        return count;
    }

    void rebuild_used_areas() {
        for (int o = 0; o <= MAX_ORDER; o++) used_areas[o].clear();
        for (int p = 0; p < total_pages; p++) {
            if (mem_map[p].is_head && !mem_map[p].is_free) {
                int order = mem_map[p].order;
                if (order >= 0 && order <= MAX_ORDER)
                    used_areas[order].push_back(p);
            }
        }
    }

    bool validate_allocator_state(const char* label = nullptr, bool verbose = false) const {
        int free_pages = count_free_pages_fast();
        int used_pages = count_used_pages_fast();
        bool ok = (free_pages + used_pages == total_pages);
        for (int o = 0; o <= MAX_ORDER; o++) {
            for (int pfn : free_areas[o])
                ok = ok && mem_map[pfn].is_head && mem_map[pfn].is_free && mem_map[pfn].order == o;
            for (int pfn : used_areas[o])
                ok = ok && mem_map[pfn].is_head && !mem_map[pfn].is_free && mem_map[pfn].order == o;
        }
        if (!ok && verbose)
            printf("[ALLOCATOR CHECK] %s free=%d used=%d total=%d -- INVALID\n",
                   label ? label : "(unnamed)", free_pages, used_pages, total_pages);
        return ok;
    }

};

#endif
