#include "fragmentation.h"
#include "visualization.h"
#include "compact_cpu.h"
#include "compact_dpu.h"
#include "compare.h"

#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include <dpu.h>
#include <dpu_log.h>
#include "../support/common.h"
}

#ifndef DPU_BINARY
#define DPU_BINARY "./bin/dpu_code"
#endif

struct FragConfig {
    FragStyle style;
    int cluster_chunk;
    std::string label;
};

struct AllocPatternConfig {
    int max_order;
    std::string label;
};

static std::string lowercase(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static FragConfig parse_frag_pattern(const std::string& s)
{
    std::string p = lowercase(s);
    if (p == "rnd" || p == "random") return {FragStyle::RANDOM, 16, "rnd"};
    if (p == "checkerboard" || p == "checker") {
        return {FragStyle::CHECKERBOARD, 16, "checkerboard"};
    }
    if (p == "clustered") return {FragStyle::CLUSTERED, 16, "clustered16"};
    if (p.rfind("clustered", 0) == 0 && p.size() > 9) {
        try {
            int chunk = std::stoi(p.substr(9));
            if (chunk > 0) return {FragStyle::CLUSTERED, chunk, "clustered" + std::to_string(chunk)};
        } catch (...) {
        }
    }
    if (p == "half" || p == "halfandhalf" || p == "half_and_half") {
        return {FragStyle::HALF_AND_HALF, 16, "half_and_half"};
    }

    fprintf(stderr, "warning: unknown --fragpattern '%s', defaulting to rnd\n", s.c_str());
    return {FragStyle::RANDOM, 16, "rnd"};
}

static AllocPatternConfig parse_alloc_pattern(const std::string& s)
{
    std::string p = lowercase(s);
    if (p == "pages" || p == "order0") return {0, "fixed0"};
    if (p.rfind("fixed", 0) == 0 && p.size() > 5) {
        try {
            int order = std::stoi(p.substr(5));
            if (order < 0) order = 0;
            if (order > BuddyAllocator::MAX_ORDER) order = BuddyAllocator::MAX_ORDER;
            return {order, "fixed" + std::to_string(order)};
        } catch (...) {
        }
    }

    fprintf(stderr, "warning: unknown --allocpattern '%s', defaulting to fixed0\n", s.c_str());
    return {0, "fixed0"};
}

int main(int argc, char** argv) {


    // ------------------------------------------------------------------
    //  CPU-only example
    // ------------------------------------------------------------------
    //printf("=== CPU Zone Example (%d MB) ===\n", zone_size_mb);

    //BuddyAllocator cpu_zone(zone_size_mb);
    //apply_fragmentation(cpu_zone, 0.5, FragStyle::RANDOM, 16, UNMOVABLE_PAGES_RATIO);
    //compact_cpu_zone(cpu_zone, target_order, 1, Verbosity::VERBOSE);

    //int pfn = cpu_zone.alloc_pages(target_order);
    //if (pfn >= 0) printf("[ALLOC TEST] alloc_pages(order=%d) => PFN %d\n", target_order, pfn);
    //else          printf("[ALLOC TEST] alloc_pages(order=%d) => FAILED (compaction insufficient)\n", target_order);

    // ------------------------------------------------------------------
    //  DPU section + comparison
    //  Uncomment when DPU hardware or simulator is available.
    // ------------------------------------------------------------------

    struct dpu_set_t dpu_set;
    uint32_t nr_of_dpus;
    DPU_ASSERT(dpu_alloc(NR_DPUS, NULL, &dpu_set));
    DPU_ASSERT(dpu_load(dpu_set, DPU_BINARY, NULL));
    DPU_ASSERT(dpu_get_nr_dpus(dpu_set, &nr_of_dpus));
    printf("DPU loaded. Count: %d\n", nr_of_dpus);

    int target_order = 9;
    const int zone_size_mb = 32;  // DEFAULT_MRAM_PER_DPU_MB
    const int allocations_needed = nr_of_dpus;
    int use_parallel_transfer = true;
    double unmovable_page_ratio = 1.0/128.0;
    double fill_ratio = 0.5;
    const int max_concurrent = nr_of_dpus;
    std::string batch_mode  = "oneshot";    // "wave" (default, BATCH_SIZE-driven) or "oneshot"
    std::string termination = "compact";  // "target" (default) or "fullcompact" / "compact"
    FragConfig frag         = parse_frag_pattern("rnd");
    AllocPatternConfig alloc_pattern = parse_alloc_pattern("fixed3");
    int seed_base = 16;

    // Parse command line arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--order" && i + 1 < argc) {
            target_order = std::stoi(argv[++i]);
        } else if (arg == "--fill" && i + 1 < argc) {
            fill_ratio = std::stod(argv[++i]);
        } else if (arg == "--unmovable" && i + 1 < argc) {
            unmovable_page_ratio = std::stod(argv[++i]);
        } else if (arg == "--transfer" && i + 1 < argc) {
            std::string mode = argv[++i];
            use_parallel_transfer = (mode == "parallel");
        } else if (arg == "--batch-mode" && i + 1 < argc) {
            batch_mode = argv[++i];
        } else if (arg == "--termination" && i + 1 < argc) {
            termination = argv[++i];
        } else if (arg == "--fragpattern" && i + 1 < argc) {
            frag = parse_frag_pattern(argv[++i]);
        } else if (arg == "--allocpattern" && i + 1 < argc) {
            alloc_pattern = parse_alloc_pattern(argv[++i]);
        } else if (arg == "--seed" && i + 1 < argc) {
            seed_base = std::stoi(argv[++i]);
        }
    }

    bool early_exit_on_target = (termination == "target");

    printf("Config: order=%d  zone=%d MB (%d pages)  fill=%.2f  unmovable=%.4f  fragpattern=%s  allocpattern=%s  xfer=%s  batch-mode=%s  termination=%s  seed=%d\n",
           target_order, zone_size_mb, zone_size_mb * 256, fill_ratio, unmovable_page_ratio,
           frag.label.c_str(), alloc_pattern.label.c_str(), use_parallel_transfer ? "parallel" : "serial",
           batch_mode.c_str(), termination.c_str(), seed_base);

    
    std::vector<BuddyAllocator> banks;
    for (uint32_t i = 0; i < nr_of_dpus; i++)
        banks.emplace_back(zone_size_mb);

    for (uint32_t i = 0; i < nr_of_dpus; i++)
        apply_fragmentation(banks[i], fill_ratio, frag.style, seed_base + (int)i,
                            unmovable_page_ratio, frag.cluster_chunk,
                            alloc_pattern.max_order);

    //apply_fragmentation(banks[0], 0.7, FragStyle::RANDOM, 16, 0.01 );
    //print_heatmap(banks[0], banks[0].mem_map.size() );

    //compact_cpu_zone(banks[0], target_order, 2 );

    //print_heatmap(banks[0], banks[0].mem_map.size() );
    
    compare_cpu_vs_dpu(banks, dpu_set, nr_of_dpus, target_order, allocations_needed, use_parallel_transfer, max_concurrent, batch_mode, early_exit_on_target, Verbosity::VERBOSE);

    //print_heatmap(banks[0], banks[0].mem_map.size() );


    DPU_ASSERT(dpu_free(dpu_set));


    return 0;
}
