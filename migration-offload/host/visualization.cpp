#include "visualization.h"
#include <cstdio>
#include <algorithm>

extern "C" {
#include "../support/common.h"
}

void print_heatmap(const BuddyAllocator& k, int pages_to_show, const char* label) {
    pages_to_show = std::min(pages_to_show, k.total_pages);
    int cols = 32;
    if (pages_to_show <= 64)  cols = 16;
    if (pages_to_show >= 512) cols = 64;

    printf("\n=== Memory Heatmap%s%s ===\n", label ? " [" : "", label ? label : "");
    printf("    (. = free   # = used/movable   X = used/UNMOVABLE)\n\n");

    for (int i = 0; i < pages_to_show; i++) {
        if (i % cols == 0) printf("  %4d | ", i);
        const auto& pg = k.mem_map[i];
        if (pg.is_free)          putchar('.');
        else if (pg.is_movable)  putchar('#');
        else                     putchar('X');
        if ((i + 1) % cols == 0) putchar('\n');
    }
    if (pages_to_show % cols != 0) putchar('\n');
    putchar('\n');
}


void print_free_areas(const BuddyAllocator& k, const char* label) {
    printf("\n=== Free Areas%s%s ===\n", label ? " [" : "", label ? label : "");
    printf("  %-6s  %-8s  %-10s  %s\n", "Order", "Size", "Count", "Head PFNs");
    printf("  %-6s  %-8s  %-10s  %s\n", "-----", "----", "-----", "---------");

    int total_free_pages = 0;
    for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++) {
        int count       = (int)k.free_areas[o].size();
        int pages_order = count * (1 << o);
        total_free_pages += pages_order;
        int size_kb = (PAGE_SIZE * (1 << o)) / 1024;
        printf("  %-6d  %-5d KB  %-10d  ", o, size_kb, count);

        int shown = 0;
        for (int pfn : k.free_areas[o]) {
            if (shown++ >= 8) { printf("..."); break; }
            printf("%d ", pfn);
        }
        printf("\n");
    }
    printf("  Total free pages tracked by free_areas: %d\n", total_free_pages);
    printf("  Total free pages from mem_map (accurate): %d\n\n", k.count_free_pages());
}


void print_free_areas_tail(const BuddyAllocator& k, const char* label) {
    printf("\n=== Free Areas (last PFNs)%s%s ===\n", label ? " [" : "", label ? label : "");
    printf("  %-6s  %-8s  %-10s  %s\n", "Order", "Size", "Count", "Last PFNs (descending)");
    printf("  %-6s  %-8s  %-10s  %s\n", "-----", "----", "-----", "----------------------");

    int total_free_pages = 0;
    for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++) {
        int count       = (int)k.free_areas[o].size();
        int pages_order = count * (1 << o);
        total_free_pages += pages_order;
        int size_kb = (PAGE_SIZE * (1 << o)) / 1024;
        printf("  %-6d  %-5d KB  %-10d  ", o, size_kb, count);

        // copy into vector, print last 8 in reverse order, then "..."
        std::vector<int> pfns(k.free_areas[o].begin(), k.free_areas[o].end());
        int start = std::max(0, (int)pfns.size() - 8);
        for (int i = (int)pfns.size() - 1; i >= start; i--)
            printf("%d ", pfns[i]);
        if (start > 0) printf("...");
        printf("\n");
    }
    printf("  Total free pages tracked by free_areas: %d\n", total_free_pages);
    printf("  Total free pages from mem_map (accurate): %d\n\n", k.count_free_pages());
}


void print_used_areas(const BuddyAllocator& k, const char* label) {
    printf("\n=== Used Areas%s%s ===\n", label ? " [" : "", label ? label : "");
    printf("  %-6s  %-8s  %-10s  %-10s  %-10s  %s\n",
           "Order", "Size", "Count", "Movable", "Unmov", "Head PFNs");
    printf("  %-6s  %-8s  %-10s  %-10s  %-10s  %s\n",
           "-----", "----", "-----", "-------", "------", "---------");

    int total_used_pages = 0;
    for (int o = 0; o <= BuddyAllocator::MAX_ORDER; o++) {
        int count = (int)k.used_areas[o].size();
        int movable = 0;
        int unmovable = 0;
        int pages_order = count * (1 << o);
        total_used_pages += pages_order;
        int size_kb = (PAGE_SIZE * (1 << o)) / 1024;

        for (int pfn : k.used_areas[o]) {
            if (pfn >= 0 && pfn < k.total_pages && k.mem_map[pfn].is_movable)
                movable++;
            else
                unmovable++;
        }

        printf("  %-6d  %-5d KB  %-10d  %-10d  %-10d  ",
               o, size_kb, count, movable, unmovable);

        int shown = 0;
        for (int pfn : k.used_areas[o]) {
            if (shown++ >= 8) { printf("..."); break; }
            const char suffix = (pfn >= 0 && pfn < k.total_pages && !k.mem_map[pfn].is_movable) ? 'X' : ' ';
            printf("%d%c ", pfn, suffix);
        }
        printf("\n");
    }
    printf("  Total used pages tracked by used_areas: %d\n", total_used_pages);
    printf("  Total used pages from mem_map (accurate): %d\n\n",
           k.total_pages - k.count_free_pages());
}


void print_page_walk(const BuddyAllocator& k, int pages, const char* label) {
    printf("\n=== Page Walk%s%s (first %d pages) ===\n", label ? " [" : "", label ? label : "", pages);
    printf("  %-6s  %-5s  %-5s  %-4s  %-6s  %-5s\n", "PFN", "Free", "Mov", "Ord", "Head?", "HeadOf");
    printf("  %-6s  %-5s  %-5s  %-4s  %-6s  %-5s\n", "---", "----", "---", "---", "-----", "------");

    int i = 0;
    while (i < pages && i < k.total_pages) {
        const auto& pg = k.mem_map[i];
        int end = i;
        if (pg.is_head && pg.order > 0) end = i + (1 << pg.order) - 1;
        if (end != i) printf("  %d-%d", i, end);
        else          printf("  %-6d", i);

        printf("  %-5s  %-5s  %-4d  %-6s  %-5d\n",
               pg.is_free ? "FREE" : "used", pg.is_movable ? "yes" : "NO",
               pg.order, pg.is_head ? "HEAD" : (pg.is_tail ? "tail" : "ord0"), pg.head_index);

        if (pg.is_head && pg.order > 0) i += 1 << pg.order;
        else                            i++;
    }
    putchar('\n');
}
