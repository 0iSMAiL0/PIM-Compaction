#include "compare.h"
#include "compact_cpu.h"
#include "compact_cpu_fulloffload.h"
#include "compact_dpu.h"
#include "compact_dpu_fulloffload.h"
#include <cstdio>
#include <algorithm>
#include <chrono>

CompactionMetrics compact_cpu_multi_zone(std::vector<BuddyAllocator>& banks, int target_order, const std::vector<int>& allocs_per_zone_vec, int copy_mode, Verbosity verb) {

    uint32_t n = (uint32_t)banks.size();
    uint64_t total_scan = 0, total_copy = 0, total_cycles = 0;
    double total_energy = 0.0;
    int total_pages_mig = 0;
    int allocations_done = 0;
    std::vector<PageFormationEvent> timeline;

    if (verb >= Verbosity::NORMAL)
        printf("\n=== CPU Multi-Zone Compaction (%u zones, target order=%d) ===\n", n, target_order);


    for (uint32_t i = 0; i < n; i++) {
        int zone_target = allocs_per_zone_vec[i];
        if (zone_target == 0) continue;   // nothing to do for this zone

        if (verb >= Verbosity::NORMAL)
            printf("\n--- CPU Zone %u (target: %d block(s)) ---\n", i, zone_target);

        SimResult r = compact_cpu_zone(banks[i], target_order, zone_target, copy_mode, verb);

        total_scan   += r.scan_cycles;
        total_copy   += r.copy_cycles;
        total_cycles += r.cycles;
        total_energy += r.energy_uj;

        uint64_t cost = (copy_mode == 0) ? COST_CPU_COPY_4KB_CYCLES : COST_CPU_COPY_HOT_CYCLES;
        int pages_mig = (cost > 0) ? (int)(r.copy_cycles / cost) : 0;
        total_pages_mig += pages_mig;

        int zone_allocs = std::min(zone_target, banks[i].count_allocatable(target_order));
        allocations_done += zone_allocs;

        double time_ms = (double)r.cycles / ((double)CPU_FREQ_GHZ * 1.0e6);
        for (int a = 0; a < zone_allocs; a++)
            timeline.push_back({(int)i, time_ms});
    }

    double sim_ms = (double)total_cycles / ((double)CPU_FREQ_GHZ * 1.0e6);

    int total_goal = 0;
    for (int t : allocs_per_zone_vec) total_goal += t;

    if (verb >= Verbosity::SUMMARY) {
        printf("\n  === CPU MULTI-ZONE RESULT ===========================\n");
        printf("  |  Zones compacted   : %u\n", n);
        printf("  |  Allocations done  : %d / %d\n", allocations_done, total_goal);
        printf("  |  Total pages migrated: %d\n", total_pages_mig);
        printf("  |  Simulated time    : %.3f ms\n", sim_ms);
        printf("  |  Total energy      : %.4f uJ\n", total_energy);
        printf("  =======================================================\n");
    }

    return {total_cycles, total_scan, 0, 0, total_energy, total_pages_mig, timeline, sim_ms};
}


void compare_cpu_vs_dpu(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, int total_allocations_needed, bool use_parallel_xfer, int max_concurrent, Verbosity verb) {

    // Deep-copy the banks so CPU and DPU start from identical state.
    std::vector<BuddyAllocator> cpu_banks = banks;
    std::vector<BuddyAllocator> dpu_banks = banks;

    std::vector<int> allocs_per_zone(nr_dpus, 0);
    {
        int base    = total_allocations_needed / (int)nr_dpus;
        int surplus = total_allocations_needed % (int)nr_dpus;
        for (uint32_t i = 0; i < nr_dpus; i++)
            allocs_per_zone[i] = base + (i < (uint32_t)surplus ? 1 : 0);
    }

    printf("\n");
    printf("================================================================\n");
    printf("|  CPU vs DPU COMPARISON\n");
    printf("|  %u zones | target order=%d | goal=%d blocks | %s xfer\n",
           nr_dpus, target_order, total_allocations_needed, use_parallel_xfer ? "parallel" : "serial");
    printf("|  Per-zone targets: ");
    for (uint32_t i = 0; i < nr_dpus; i++) printf("zone%u:%d ", i, allocs_per_zone[i]);
    printf("\n");
    printf("================================================================\n");

    // Run CPU path
    printf("\n--- Running CPU compaction (sequential, %u zones) ---\n", nr_dpus);
    //Verbosity inner_verb = (verb >= Verbosity::VERBOSE) ? Verbosity::SUMMARY : Verbosity::SILENT;
    CompactionMetrics cpu_m = compact_cpu_multi_zone(cpu_banks, target_order, allocs_per_zone, 1, verb);

    // Run DPU path
    printf("\n--- Running DPU compaction (distributed, %u DPUs, %d blocks total) ---\n", nr_dpus, total_allocations_needed);
    CompactionMetrics dpu_m = compact_dpu_distributed(dpu_banks, dpu_set, nr_dpus, target_order, total_allocations_needed, use_parallel_xfer, max_concurrent, verb);

    // Print comparison table
    printf("\n  === COMPARISON RESULTS =====================================\n");
    printf("  |\n");
    printf("  |  %-30s  %-16s  %-16s\n", "Metric", "CPU", "DPU");
    printf("  |  %-30s  %-16s  %-16s\n", "------------------------------", "----------------", "----------------");

    char buf_cpu[64], buf_dpu[64];

    snprintf(buf_cpu, 64, "%.3f ms", cpu_m.absolute_total_time_ms);
    snprintf(buf_dpu, 64, "%.3f ms", dpu_m.absolute_total_time_ms);
    printf("  |  %-30s  %-16s  %-16s\n", "Total time", buf_cpu, buf_dpu);

    snprintf(buf_cpu, 64, "%d", cpu_m.total_pages_migrated);
    snprintf(buf_dpu, 64, "%d", dpu_m.total_pages_migrated);
    printf("  |  %-30s  %-16s  %-16s\n", "Pages migrated", buf_cpu, buf_dpu);

    snprintf(buf_cpu, 64, "%.4f uJ", cpu_m.total_energy_uj);
    snprintf(buf_dpu, 64, "%.4f uJ", dpu_m.total_energy_uj);
    printf("  |  %-30s  %-16s  %-16s\n", "Energy", buf_cpu, buf_dpu);

    int cpu_success = (int)cpu_m.page_formation_times_ms.size();
    int dpu_success = (int)dpu_m.page_formation_times_ms.size();
    snprintf(buf_cpu, 64, "%d / %d", cpu_success, total_allocations_needed);
    snprintf(buf_dpu, 64, "%d / %d", dpu_success, total_allocations_needed);
    printf("  |  %-30s  %-16s  %-16s\n", "Allocations formed", buf_cpu, buf_dpu);

    printf("  |\n");
    if (dpu_m.absolute_total_time_ms > 0.0 && cpu_m.absolute_total_time_ms > 0.0) {
        double speedup = cpu_m.absolute_total_time_ms / dpu_m.absolute_total_time_ms;
        printf("  |  DPU speedup over CPU: %.2fx\n", speedup);
        if (cpu_m.total_energy_uj > 0.0 && dpu_m.total_energy_uj > 0.0) {
            double energy_ratio = cpu_m.total_energy_uj / dpu_m.total_energy_uj;
            printf("  |  Energy efficiency  : %.2fx\n", energy_ratio);
        }
    }
    printf("  =================================================================\n\n");
}


static const char* fo_mode_name(uint32_t mode)
{
    switch (mode) {
    case DPU_MODE_FIXED:   return "FIXED";
    case DPU_MODE_TARGET:  return "TARGET";
    case DPU_MODE_COMPACT: return "COMPACT";
    default:               return "UNKNOWN";
    }
}

void compare_cpu_vs_dpu_fulloffload(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, uint32_t mode, const std::vector<uint32_t>& max_pairs_per_bank, bool use_parallel_xfer, Verbosity verb)
{
    std::vector<BuddyAllocator> cpu_banks = banks;
    std::vector<BuddyAllocator> dpu_banks = banks;

    int total_goal = (int)nr_dpus;  // per-zone goal = 1 block of target_order

    printf("\n");
    printf("================================================================\n");
    printf("|  CPU vs DPU FULL-OFFLOAD COMPARISON\n");
    printf("|  %u zones | target order=%d | mode=%s | %s xfer\n",
           nr_dpus, target_order, fo_mode_name(mode),
           use_parallel_xfer ? "parallel" : "serial");
    printf("|  max_pairs per zone: ");
    for (uint32_t i = 0; i < nr_dpus; i++) printf("%u ", max_pairs_per_bank[i]);
    printf("\n");
    printf("|  Per-zone goal: 1 block of order-%d\n", target_order);
    printf("================================================================\n");


    printf("\n--- Running CPU full-offload compaction (sequential, %u zones) ---\n", nr_dpus);
    CompactionMetrics cpu_m = compact_cpu_fulloffload(cpu_banks, target_order, mode, max_pairs_per_bank, 1, verb);


    printf("\n--- Running DPU full-offload compaction (%u DPU(s)) ---\n", nr_dpus);
    CompactionMetrics dpu_m = compact_dpu_fulloffload(dpu_banks, dpu_set, nr_dpus, target_order, mode, max_pairs_per_bank, use_parallel_xfer, verb);



    printf("\n  === COMPARISON RESULTS (CPU vs DPU FULL-OFFLOAD) ===========\n");
    printf("  |\n");
    printf("  |  %-30s  %-16s  %-16s\n", "Metric", "CPU", "DPU Full-Offload");
    printf("  |  %-30s  %-16s  %-16s\n",
           "------------------------------", "----------------", "----------------");

    char buf_cpu[64], buf_dpu[64];

    snprintf(buf_cpu, 64, "%.3f ms", cpu_m.absolute_total_time_ms);
    snprintf(buf_dpu, 64, "%.3f ms", dpu_m.absolute_total_time_ms);
    printf("  |  %-30s  %-16s  %-16s\n", "Total time", buf_cpu, buf_dpu);

    snprintf(buf_cpu, 64, "%d", cpu_m.total_pages_migrated);
    snprintf(buf_dpu, 64, "%d", dpu_m.total_pages_migrated);
    printf("  |  %-30s  %-16s  %-16s\n", "Pages migrated", buf_cpu, buf_dpu);

    snprintf(buf_cpu, 64, "%.4f uJ", cpu_m.total_energy_uj);
    snprintf(buf_dpu, 64, "%.4f uJ", dpu_m.total_energy_uj);
    printf("  |  %-30s  %-16s  %-16s\n", "Energy", buf_cpu, buf_dpu);

    int cpu_ok = (int)cpu_m.page_formation_times_ms.size();
    int dpu_ok = (int)dpu_m.page_formation_times_ms.size();
    snprintf(buf_cpu, 64, "%d / %d", cpu_ok, total_goal);
    snprintf(buf_dpu, 64, "%d / %d", dpu_ok, total_goal);
    printf("  |  %-30s  %-16s  %-16s\n", "Blocks formed", buf_cpu, buf_dpu);

    printf("  |\n");
    if (dpu_m.absolute_total_time_ms > 0.0 && cpu_m.absolute_total_time_ms > 0.0) {
        double speedup = cpu_m.absolute_total_time_ms / dpu_m.absolute_total_time_ms;
        printf("  |  DPU speedup over CPU : %.2fx\n", speedup);
        if (cpu_m.total_energy_uj > 0.0 && dpu_m.total_energy_uj > 0.0) {
            double eratio = cpu_m.total_energy_uj / dpu_m.total_energy_uj;
            printf("  |  Energy efficiency   : %.2fx\n", eratio);
        }
    }
    printf("  =================================================================\n\n");
}
