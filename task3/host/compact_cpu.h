#ifndef COMPACT_CPU_H
#define COMPACT_CPU_H

#include "../support/types.h"
#include "../support/buddy_allocator.h"

// early_exit_on_target = true (default): stops as soon as `allocations_needed` blocks of order
//                        `target_order` are formable. False: scans until scanners cross.
SimResult compact_cpu_zone(BuddyAllocator& zone, int target_order, int allocations_needed = 1, int copy_mode = 1, bool early_exit_on_target = true, Verbosity verb = Verbosity::NORMAL);

int debug_compact_zone(BuddyAllocator& zone, int target_order, const char* zone_label = "zone");

#endif