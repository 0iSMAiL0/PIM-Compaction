#include "compare.h"
#include "compact_cpu.h"
#include "compact_dpu.h"
#include <cstdio>
#include <algorithm>
#include <chrono>

CompactionMetrics compact_cpu_multi_zone(std::vector<BuddyAllocator>& banks, int target_order, const std::vector<int>& allocs_per_zone_vec, int copy_mode, bool early_exit_on_target, Verbosity verb) {

    uint32_t n = (uint32_t)banks.size();
    uint64_t total_scan = 0, total_copy = 0, total_cycles = 0;
    double total_energy = 0.0;
    int total_pages_mig = 0;
    int allocations_done = 0;
    std::vector<PageFormationEvent> timeline;

    if (verb >= Verbosity::NORMAL)
        printf("\n=== CPU Multi-Zone Compaction (%u zones, target order=%d, termination=%s) ===\n",
               n, target_order, early_exit_on_target ? "target" : "fullcompact");
        


    for (uint32_t i = 0; i < n; i++) {
        int zone_target = allocs_per_zone_vec[i];
        // FULLCOMPACT mode: still process zones with zero quota (compact the whole bank anyway).
        if (zone_target == 0 && early_exit_on_target) continue;

        if (verb >= Verbosity::NORMAL)
            printf("\n--- CPU Zone %u (target: %d block(s)) ---\n", i, zone_target);

        SimResult r = compact_cpu_zone(banks[i], target_order, zone_target, copy_mode, early_exit_on_target, verb);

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


void compare_cpu_vs_dpu(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order, int total_allocations_needed, bool use_parallel_xfer, int max_concurrent, const std::string& batch_mode, bool early_exit_on_target, Verbosity verb) {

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

    const char *term_label = early_exit_on_target ? "target" : "fullcompact";

    printf("\n");
    printf("================================================================\n");
    printf("|  CPU vs DPU COMPARISON\n");
    printf("|  %u zones | target order=%d | goal=%d blocks | %s xfer | batch-mode=%s | termination=%s\n",
           nr_dpus, target_order, total_allocations_needed, use_parallel_xfer ? "parallel" : "serial",
           batch_mode.c_str(), term_label);
    printf("|  Per-zone targets: ");
    for (uint32_t i = 0; i < nr_dpus; i++) printf("zone%u:%d ", i, allocs_per_zone[i]);
    printf("\n");
    printf("================================================================\n");

    //if (verb >= Verbosity::NORMAL) print_heatmap

    // Run CPU path (mirrors the DPU termination so wave/oneshot vs CPU is apples-to-apples)
    printf("\n--- Running CPU compaction (sequential, %u zones, termination=%s) ---\n", nr_dpus, term_label);
    CompactionMetrics cpu_m = compact_cpu_multi_zone(cpu_banks, target_order, allocs_per_zone, 1, early_exit_on_target, verb);

    // Run DPU path: dispatch on batch_mode (axis 1) and termination (axis 2)
    CompactionMetrics dpu_m;
    if (batch_mode == "oneshot") {
        printf("\n--- Running DPU compaction (oneshot, termination=%s, %u DPUs) ---\n", term_label, nr_dpus);
        dpu_m = compact_dpu_oneshot(dpu_banks, dpu_set, nr_dpus, target_order, total_allocations_needed, use_parallel_xfer, early_exit_on_target, verb);
    } else {
        printf("\n--- Running DPU compaction (wave, termination=%s, %u DPUs) ---\n", term_label, nr_dpus);
        dpu_m = compact_dpu_distributed(dpu_banks, dpu_set, nr_dpus, target_order, total_allocations_needed, use_parallel_xfer, max_concurrent, early_exit_on_target, verb);
    }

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
