#ifndef FRAGMENTATION_H
#define FRAGMENTATION_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"

void apply_fragmentation(BuddyAllocator& bank,
                         double fill_ratio,
                         FragStyle style,
                         int seed = 42,
                         double unmovable_ratio = UNMOVABLE_PAGES_RATIO,
                         int cluster_chunk = 16,
                         int alloc_max_order = 0 );

#endif
