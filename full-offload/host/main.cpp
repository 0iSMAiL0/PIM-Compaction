#include "fragmentation.h"
#include "visualization.h"
#include "compact_cpu.h"
#include "compact_dpu.h"
#include "compact_dpu_fulloffload.h"
#include "compare.h"
#include "estimate.h"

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

static uint32_t parse_compact_mode(const std::string& s)
{
    if (s == "fixed"   || s == "FIXED")   return DPU_MODE_FIXED;
    if (s == "target"  || s == "TARGET")  return DPU_MODE_TARGET;
    if (s == "compact" || s == "COMPACT") return DPU_MODE_COMPACT;
    fprintf(stderr, "warning: unknown --compact-mode '%s', defaulting to COMPACT\n",
            s.c_str());
    return DPU_MODE_COMPACT;
}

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

    struct dpu_set_t dpu_set;
    uint32_t nr_of_dpus;
    DPU_ASSERT(dpu_alloc(NR_DPUS, NULL, &dpu_set));
    DPU_ASSERT(dpu_load(dpu_set, DPU_BINARY, NULL));
    DPU_ASSERT(dpu_get_nr_dpus(dpu_set, &nr_of_dpus));
    printf("DPU loaded. Count: %u\n", nr_of_dpus);

    
    int      target_order          = 10;
    int      zone_size_mb          = ZONE_MB;//ZONE_MB;   
    int      allocations_needed    = 1;          // splitoffload only 
    bool     use_parallel_transfer = true;
    double   unmovable_page_ratio  = 0.0;
    double   fill_ratio            = 0.5;
    int      max_concurrent        = (int)nr_of_dpus;  // splitoffload only
    uint32_t compact_mode          = DPU_MODE_TARGET; // fulloffload
    uint32_t max_pairs             = 0;                // fulloffload
    bool     target_precompute     = true;          // host-planned TARGET (see --target-precompute)
    FragConfig frag                 = parse_frag_pattern("rnd");
    AllocPatternConfig alloc_pattern = parse_alloc_pattern("fixed0");
    int seed_base = 16;
    // "fulloffload"  = full-offload (DPU scans, DPU copies)
    // "splitoffload" = migration-offload (CPU scans, DPU copies)
    std::string mode = "fulloffload";

    // CLI parsing 
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if      (arg == "--order"        && i + 1 < argc) target_order        = std::stoi(argv[++i]);
        else if (arg == "--fill"         && i + 1 < argc) fill_ratio          = std::stod(argv[++i]);
        else if (arg == "--unmovable"    && i + 1 < argc) unmovable_page_ratio= std::stod(argv[++i]);
        else if (arg == "--allocs"       && i + 1 < argc) allocations_needed  = std::stoi(argv[++i]);
        else if (arg == "--transfer"     && i + 1 < argc) {
            std::string m = argv[++i];
            use_parallel_transfer = (m == "parallel");
        }
        else if (arg == "--mode"         && i + 1 < argc) mode = argv[++i];
        else if (arg == "--compact-mode" && i + 1 < argc) compact_mode = parse_compact_mode(argv[++i]);
        else if (arg == "--max-pairs"    && i + 1 < argc) max_pairs   = (uint32_t)std::stoul(argv[++i]);
        else if (arg == "--fragpattern"  && i + 1 < argc) frag = parse_frag_pattern(argv[++i]);
        else if (arg == "--allocpattern" && i + 1 < argc) alloc_pattern = parse_alloc_pattern(argv[++i]);
        else if (arg == "--seed"         && i + 1 < argc) seed_base = std::stoi(argv[++i]);
        else if (arg == "--target-precompute") target_precompute = true;
    }

    printf("Config: order=%d  zone=%d MB (%d pages)  fill=%.2f  unmovable=%.4f  fragpattern=%s  allocpattern=%s  allocs=%d  xfer=%s  mode=%s  seed=%d",
           target_order, zone_size_mb, zone_size_mb * 256, fill_ratio, unmovable_page_ratio,
           frag.label.c_str(), alloc_pattern.label.c_str(), allocations_needed, use_parallel_transfer ? "parallel" : "serial",
           mode.c_str(), seed_base);
    if (mode == "fulloffload") {
        const char *cmname = (compact_mode == DPU_MODE_FIXED)   ? "FIXED"
                           : (compact_mode == DPU_MODE_TARGET)  ? "TARGET"
                           : (compact_mode == DPU_MODE_COMPACT) ? "COMPACT"
                           : "UNKNOWN";
        printf("  compact-mode=%s  max-pairs=%u", cmname, max_pairs);
        if (target_precompute) printf("  target-precompute=ON");
    }
    printf("\n");

    // Create fragmented banks 
    std::vector<BuddyAllocator> banks;
    for (uint32_t i = 0; i < nr_of_dpus; i++)
        banks.emplace_back(zone_size_mb);

    for (uint32_t i = 0; i < nr_of_dpus; i++)
        apply_fragmentation(banks[i], fill_ratio, frag.style, seed_base + (int)i,
                            unmovable_page_ratio, frag.cluster_chunk,
                            alloc_pattern.max_order);

    // Run the selected comparison
    if (mode == "fulloffload") {
        // Build per-bank max_pairs. Default: same value (max_pairs) for every bank.
        // If --target-precompute is set and mode == TARGET, replace TARGET with FIXED
        // and use the host estimator to pick max_pairs for each bank individually.
        std::vector<uint32_t> max_pairs_per_bank(nr_of_dpus, max_pairs);

        if (target_precompute && compact_mode == DPU_MODE_TARGET) {
            for (uint32_t i = 0; i < nr_of_dpus; i++) {
                int est = estimate_pairs_for_target(banks[i], target_order);
                max_pairs_per_bank[i] = (est < 0) ? 0u : (uint32_t)est;
            }
            compact_mode = DPU_MODE_FIXED;
            printf("target-precompute=ON: switched mode to FIXED, max_pairs per bank: ");
            for (uint32_t i = 0; i < nr_of_dpus; i++) printf("%u ", max_pairs_per_bank[i]);
            printf("\n");
        }

        compare_cpu_vs_dpu_fulloffload(banks, dpu_set, nr_of_dpus, target_order, compact_mode, max_pairs_per_bank, use_parallel_transfer, Verbosity::TRACE);
    } else {
        // splitoffload: migration-offload style CPU-scan + DPU-copy 
        compare_cpu_vs_dpu(banks, dpu_set, nr_of_dpus, target_order, allocations_needed, use_parallel_transfer, max_concurrent, Verbosity::NORMAL);
    }

    DPU_ASSERT(dpu_free(dpu_set));
    return 0;
}
