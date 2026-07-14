#ifndef COMPACT_CPU_H
#define COMPACT_CPU_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"

SimResult compact_cpu_zone(BuddyAllocator& zone, int target_order, int allocations_needed = 1, int copy_mode = 1, Verbosity verb = Verbosity::NORMAL);

int debug_compact_zone(BuddyAllocator& zone, int target_order, const char* zone_label = "zone");

#endif