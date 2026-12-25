#ifndef VISUALIZATION_H
#define VISUALIZATION_H

#include "../support/buddy_allocator.h"

void print_heatmap(const BuddyAllocator& k, int pages_to_show = 256, const char* label = nullptr);
void print_free_areas(const BuddyAllocator& k, const char* label = nullptr);
void print_free_areas_tail(const BuddyAllocator& k, const char* label = nullptr);
void print_used_areas(const BuddyAllocator& k, const char* label = nullptr);
void print_page_walk(const BuddyAllocator& k, int pages = 64, const char* label = nullptr);

#endif
