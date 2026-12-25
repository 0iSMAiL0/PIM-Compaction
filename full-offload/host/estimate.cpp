#include "estimate.h"

int estimate_pairs_for_target(const BuddyAllocator& bank, int target_order) {
    int block_size = 1 << target_order;
    int n = bank.total_pages;
    if (block_size > n) return -1;

    for (int B = 0; B + block_size <= n; B += block_size) {
        // Block must contain no unmovable allocation or no aligned block of
        // target_order can form here.
        bool blocked = false;
        for (int p = B; p < B + block_size; p++) {
            const auto& pg = bank.mem_map[p];
            if (!pg.is_free && !pg.is_movable) { blocked = true; break; }
        }
        if (blocked) continue;

        // Cost = base pages in movable allocations the scanner must migrate
        // before this target range can become fully free. Compound allocations
        // are atomic, so charge the whole allocation once.
        int cost = 0;
        for (int p = 0; p < B + block_size; ) {
            const auto& pg = bank.mem_map[p];
            int head = pg.is_tail ? pg.head_index : p;
            int order = (head >= 0) ? bank.mem_map[head].order : 0;
            int size = 1 << order;

            if (pg.is_free) {
                p = pg.is_tail ? head + size : p + ((pg.is_head && pg.order > 0) ? size : 1);
                continue;
            }

            if (head == p && pg.is_movable)
                cost += size;
            p = head + size;
        }

        // Need 'cost' free destinations strictly above the block
        int free_above = 0;
        for (int p = B + block_size; p < n; p++)
            if (bank.mem_map[p].is_free) free_above++;
        if (free_above < cost) continue;

        return cost;
    }
    return -1;
}
