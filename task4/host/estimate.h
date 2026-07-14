#ifndef ESTIMATE_H
#define ESTIMATE_H

#include "../support/buddy_allocator.h"

// Read-only walk of bank.mem_map.
// Returns the number of movable-occupied pages that the forward scanner
// would have to migrate out of the bottom region in order to free up the
// lowest aligned block of size 2^target_order.
// Returns 0 if such a block already exists in the bank.
// Returns -1 if no aligned block is achievable (every aligned slot has
// an unmovable page, or there aren't enough free destinations above, or
// 2^target_order > nr_pages).
int estimate_pairs_for_target(const BuddyAllocator& bank, int target_order);

#endif
