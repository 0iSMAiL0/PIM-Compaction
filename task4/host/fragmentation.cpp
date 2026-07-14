#include "fragmentation.h"
#include <vector>
#include <algorithm>
#include <numeric>
#include <random>

void apply_fragmentation(BuddyAllocator& bank, double fill_ratio, FragStyle style,
                         int seed, double unmovable_ratio, int cluster_chunk,
                         int alloc_max_order) {
    int total_pages  = bank.total_pages;
    int pages_to_fill = (int)(total_pages * fill_ratio);
    if (pages_to_fill < 0) pages_to_fill = 0;
    if (pages_to_fill > total_pages) pages_to_fill = total_pages;
    if (alloc_max_order < 0) alloc_max_order = 0;
    if (alloc_max_order > BuddyAllocator::MAX_ORDER)
        alloc_max_order = BuddyAllocator::MAX_ORDER;

    // Reset entire bank to free buddy blocks.
    for (int i = 0; i <= BuddyAllocator::MAX_ORDER; i++) {
        bank.free_areas[i].clear();
        bank.used_areas[i].clear();
    }
    for (int pfn = 0; pfn < total_pages; ) {
        int order = BuddyAllocator::largest_aligned_order(pfn, total_pages - pfn);
        bank.mark_free_block(pfn, order, true);
        pfn += 1 << order;
    }

    // Decide which pages should be free
    std::vector<bool> should_be_free(total_pages, true);

    if (pages_to_fill > 0) {
        switch (style) {
        case FragStyle::HALF_AND_HALF:
            for (int i = total_pages - 1; i >= total_pages - pages_to_fill; i--)
                should_be_free[i] = false;
            break;

        case FragStyle::CHECKERBOARD: {
            double step = (double)total_pages / (double)pages_to_fill;
            for (int i = 0; i < pages_to_fill; i++) {
                int idx = (int)(i * step);
                if (idx < total_pages) should_be_free[idx] = false;
            }
            break;
        }

        case FragStyle::CLUSTERED: {
            int chunk = std::max(1, cluster_chunk);
            int chunks = (pages_to_fill + chunk - 1) / chunk;
            double step = chunks > 0 ? (double)total_pages / chunks : 1.0;
            int remaining = pages_to_fill;
            for (int i = 0; i < chunks && remaining > 0; i++) {
                int start = (int)(i * step);
                if (start >= total_pages) start = total_pages - 1;
                for (int j = 0; j < chunk && (start + j) < total_pages && remaining > 0; j++) {
                    int idx = start + j;
                    if (should_be_free[idx]) {
                        should_be_free[idx] = false;
                        remaining--;
                    }
                }
            }
            for (int idx = 0; idx < total_pages && remaining > 0; idx++) {
                if (should_be_free[idx]) {
                    should_be_free[idx] = false;
                    remaining--;
                }
            }
            break;
        }

        case FragStyle::RANDOM:
        default: {
            std::vector<int> indices(total_pages);
            std::iota(indices.begin(), indices.end(), 0);
            std::mt19937 g(seed);
            std::shuffle(indices.begin(), indices.end(), g);
            for (int i = 0; i < pages_to_fill; i++)
                should_be_free[indices[i]] = false;
            break;
        }
        }
    }

    // Reserve occupied runs using the largest valid aligned buddy blocks up to
    // alloc_max_order. This applies to every spatial fragmentation pattern.
    for (int p = 0; p < total_pages; ) {
        if (should_be_free[p]) {
            p++;
            continue;
        }

        int run_end = p;
        while (run_end < total_pages && !should_be_free[run_end])
            run_end++;

        while (p < run_end) {
            int order = std::min(BuddyAllocator::largest_aligned_order(p, run_end - p),
                                 alloc_max_order);
            bank.reserve_free_block(p, order, true);
            p += 1 << order;
        }
    }

    // Stamp approximately 'unmovable_ratio' fraction of used pages as UNMOVABLE,
    // at block granularity so compound allocations stay internally consistent.
    if (unmovable_ratio > 0.0) {
        std::vector<int> used_heads;
        used_heads.reserve(total_pages);
        int used_pages = 0;
        for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++) {
            for (int head : bank.used_areas[o]) {
                used_heads.push_back(head);
                used_pages += 1 << o;
            }
        }

        int target_unmovable = (int)(used_pages * unmovable_ratio);

        std::mt19937 gen(seed + 1);
        std::shuffle(used_heads.begin(), used_heads.end(), gen);

        int stamped = 0;
        for (int head : used_heads) {
            if (stamped >= target_unmovable) break;
            int order = bank.mem_map[head].order;
            bank.mark_used_block(head, order, false, false);
            stamped += 1 << order;
        }
    }
}
