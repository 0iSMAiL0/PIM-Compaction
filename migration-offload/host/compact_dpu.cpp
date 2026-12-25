#include "compact_dpu.h"
#include "visualization.h"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <deque>
#include <set>
#include <string>

extern "C" {
#include <dpu.h>
#include <dpu_log.h>
}

#ifndef DPU_BINARY
#define DPU_BINARY "./bin/dpu_code"
#endif

static int command_pages(const std::vector<copy_cmd_t>& cmds)
{
    return (int)cmds.size();
}

static std::set<int> source_page_set(const std::vector<int>& src_heads,
                                     const std::vector<int>& orders)
{
    std::set<int> pages;
    for (size_t i = 0; i < src_heads.size(); i++) {
        int count = 1 << orders[i];
        for (int p = 0; p < count; p++) pages.insert(src_heads[i] + p);
    }
    return pages;
}

// Scans a DPU's memory zone, saves the scanned lists in DPUTracker, and marks "batch_ready" as true.
int scan_batch_for_dpu(BuddyAllocator& bank, DPUTracker& dpu, uint64_t& scan_cycles_acc, Verbosity verb, int dpu_idx) {
    if (dpu.exhausted || dpu.completed) return 0;

    uint64_t cyc = 0;
    auto migrations =
        bank.isolate_migration_batch(dpu.migrate_pfn, dpu.free_pfn, COMPACT_CLUSTER_MAX,
                                     cyc, dpu.scan_scratch);
    scan_cycles_acc += cyc;

    int pairs = (int)migrations.size();

    if (pairs > 0) {
        dpu.staged_cmds.clear();
        dpu.staged_src_pfns.clear();
        dpu.staged_dst_pfns.clear();
        dpu.staged_orders.clear();
        for (int p = 0; p < pairs; p++) {
            const auto& m = migrations[p];
            dpu.staged_src_pfns.push_back(m.src_pfn);
            dpu.staged_dst_pfns.push_back(m.dst_pfn);
            dpu.staged_orders.push_back(m.order);
            for (int page = 0; page < (1 << m.order); page++) {
                dpu.staged_cmds.push_back({(uint32_t)(m.src_pfn + page) * PAGE_SIZE,
                                           (uint32_t)(m.dst_pfn + page) * PAGE_SIZE});
            }
        }
        dpu.batch_ready = true;

        if (verb >= Verbosity::VERBOSE) {
            int pages = 0;
            for (const auto& m : migrations) pages += 1 << m.order;
            printf("      DPU %d: %d block records / %d page-copy commands | migrate_pfn=%d free_pfn=%d | cyc=%lu\n",
                   dpu_idx, pairs, pages, dpu.migrate_pfn, dpu.free_pfn, cyc);
            if (verb >= Verbosity::TRACE) {
                printf("        blocks: ");
                for (const auto& m : migrations) printf("%d->%d(o%d) ", m.src_pfn, m.dst_pfn, m.order);
                printf("\n");
            }
        }
    } else {
        // pairs == 0, We couldn't complete the scanning and form lists (src or dst)
        dpu.exhausted   = true;
        dpu.batch_ready = false;
        if (verb >= Verbosity::VERBOSE)
            printf("      DPU %d: EXHAUSTED (scanners crossed at migrate=%d free=%d)\n", dpu_idx, dpu.migrate_pfn, dpu.free_pfn);
    }
    return pairs;
}

// ============================================================
//  compact_dpu_distributed
// ============================================================

CompactionMetrics compact_dpu_distributed(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order,
                            int total_allocations_needed, bool use_parallel_xfer, int max_concurrent, bool early_exit_on_target, Verbosity verb) {

    const char *term_label = early_exit_on_target ? "TARGET" : "FULLCOMPACT";

    // ── Header ──
    if (verb >= Verbosity::NORMAL) {
        printf("\n=================================================================\n");
        printf("==  DPU COMPACTION  [ASYNC LAUNCH | %s xfer | termination=%s]\n", use_parallel_xfer ? "parallel" : "serial", term_label);
        printf("==  target order=%d (%d pages = %d KB)  |  goal=%d block(s)  |  %u DPU(s)  |  max_concurrent=%d\n",
               target_order, 1 << target_order, (PAGE_SIZE * (1 << target_order)) / 1024, total_allocations_needed, nr_dpus, max_concurrent);
        printf("===================================================================\n\n");
    }

    //  Init trackers 
    std::vector<DPUTracker> dpus(nr_dpus);

    // Distribute total_allocations_needed across DPUs.  Use floor division so that
    // the first (total_allocations_needed % nr_dpus) DPUs each get one extra.
    // E.g. 2 allocations, 1 DPU  → allocs_per_dpu[0] = 2.
    //      3 allocations, 2 DPUs → allocs_per_dpu = {2, 1}.
    std::vector<int> allocs_per_dpu(nr_dpus, 0);
    std::vector<int> allocs_found_per_dpu(nr_dpus, 0);

    {
        int base    = (int)total_allocations_needed / (int)nr_dpus;
        int surplus = (int)total_allocations_needed % (int)nr_dpus;
        for (uint32_t i = 0; i < nr_dpus; i++)
            allocs_per_dpu[i] = base + (i < (uint32_t)surplus ? 1 : 0);
    }
    if (verb >= Verbosity::NORMAL) {
        printf("[ALLOCS_PER_DPU] ");
        for (uint32_t i = 0; i < nr_dpus; i++) printf("DPU%u:%d ", i, allocs_per_dpu[i]);
        printf("\n");
    }

    for (uint32_t i = 0; i < nr_dpus; i++) {
        dpus[i].migrate_pfn = 0;
        dpus[i].free_pfn    = banks[i].total_pages - 1;
        // DPUs with a zero quota have nothing to do.
        if (allocs_per_dpu[i] == 0) dpus[i].completed = true;
        if (verb >= Verbosity::VERBOSE)
            printf("[INIT] DPU %u: total_pages=%d  migrate_pfn=%d  free_pfn=%d  target_allocs=%d\n",
                   i, banks[i].total_pages, dpus[i].migrate_pfn, dpus[i].free_pfn, allocs_per_dpu[i]);
        if (verb >= Verbosity::NORMAL) {
            print_heatmap(banks[i], banks[i].total_pages, ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_free_areas(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_free_areas_tail(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_used_areas(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
        }
    }

    //  Simulation state
    std::vector<HostEvent> host_timeline;
    std::vector<PageFormationEvent> page_timeline;
    int allocations_completed = 0;
    double current_time_us = 0.0;
    uint64_t total_bus_bytes = 0;
    int wave_num = 0;

    std::deque<int> pending_dpus;
    for (uint32_t dpu_idx = 0; dpu_idx < nr_dpus; dpu_idx++)
        if (!dpus[dpu_idx].completed)   // skip zero-quota DPUs
            pending_dpus.push_back((int)dpu_idx);

    //  Pre-scan 
    {
        int first_wave_size = std::min((int)nr_dpus, (int)max_concurrent);
        if (verb >= Verbosity::NORMAL)
            printf("[PRE-SCAN] Building initial batches for first %d DPUs...\n", first_wave_size);

        double pre_scan_start_us = current_time_us;
        uint64_t pre_scan_cyc = 0;
        for (int k = 0; k < first_wave_size; k++) {
            int idx = pending_dpus[k];
            int pairs = scan_batch_for_dpu(banks[idx], dpus[idx], pre_scan_cyc, verb, idx);
            if (verb >= Verbosity::NORMAL)
                printf("  DPU %d: %d pairs%s\n", idx, pairs, pairs == 0 ? " (EXHAUSTED on first scan)" : "");
        }
        current_time_us += (double)pre_scan_cyc / (CPU_FREQ_GHZ * 1000.0);
        host_timeline.push_back({HostActionType::SCAN, -1, pre_scan_start_us, current_time_us, first_wave_size});
        if (verb >= Verbosity::NORMAL)
            printf("[PRE-SCAN] complete in %.2f us\n\n", current_time_us);
    }

    // ======================================
    //  MAIN WAVE LOOP
    // ======================================
    // FULLCOMPACT: drop the allocations-met early exit; only stop when all DPUs exhausted.
    while ((!early_exit_on_target || allocations_completed < total_allocations_needed) && !pending_dpus.empty()) {

        // === PREPARING PHASE: Picking the DPUs that we will target for our next wave ===

        // contains the indexes of the DPUs activated in the current (upcoming) wave
        std::vector<int> current_wave;
        for (int idx : pending_dpus)
            if (dpus[idx].batch_ready && (int)current_wave.size() < std::min((int)nr_dpus, (int)max_concurrent) ) current_wave.push_back(idx);

        if (current_wave.empty()) {
            if (verb >= Verbosity::NORMAL) printf("[WAVE] No DPUs have a batch ready — all exhausted. Stopping.\n");
            break;
        }

        wave_num++;

        if (verb >= Verbosity::NORMAL) {
            printf("\n=======================================================\n");
            printf("  WAVE %d  |  DPUs: ", wave_num);
            for (int idx : current_wave) printf("%d ", idx);
            printf(" |  T=%.2f us\n", current_time_us);
            printf("=========================================================\n");
        }

        double wave_launch_start_us = current_time_us;
        double wave_hw_start_us = 0.0;
        double wave_hw_expected_finish_us = 0.0;

        // === PHASE A: LAUNCH ===
        {
            if (verb >= Verbosity::NORMAL)
                printf("  [A] LAUNCH [%s]\n", use_parallel_xfer ? "parallel" : "serial");

            int total_pages_in_wave = 0;
            int max_pages_in_wave   = 0;

            uint64_t total_cmd_bytes = 0;
            uint64_t total_arg_bytes = 0;

            for (int idx : current_wave) {
                // The stages cmd lists formed by isolate funcs are now "active" and prepared for migration
                dpus[idx].active_cmds     = std::move(dpus[idx].staged_cmds);
                dpus[idx].active_src_pfns = std::move(dpus[idx].staged_src_pfns);
                dpus[idx].active_dst_pfns = std::move(dpus[idx].staged_dst_pfns);
                dpus[idx].active_orders   = std::move(dpus[idx].staged_orders);
                dpus[idx].batch_ready     = false;

                int pages_for_this_dpu = command_pages(dpus[idx].active_cmds);
                total_pages_in_wave += pages_for_this_dpu;
                max_pages_in_wave = std::max(max_pages_in_wave, pages_for_this_dpu);
                total_cmd_bytes += (uint64_t)dpus[idx].active_cmds.size() * sizeof(copy_cmd_t);
                total_arg_bytes += sizeof(dpu_arguments_t);
            }

            double h2d_us = 0.0;

            if (use_parallel_xfer) {
                // This padding is necessary because in parallel transfer all DPUs need to recieve same size inputs. it's a HW constraint
                const size_t padded_count = (size_t)std::max(max_pages_in_wave, 1);
                const size_t padded_cmd_bytes = padded_count * sizeof(copy_cmd_t);
                //std::vector<std::vector<copy_cmd_t>> padded_cmds(current_wave.size(), std::vector<copy_cmd_t>(COMPACT_CLUSTER_MAX, {0, 0}));
                std::vector<dpu_arguments_t> args_buf(current_wave.size());

                std::vector<int> real_sizes(current_wave.size());

                for (size_t k = 0; k < current_wave.size(); k++) {
                    int idx = current_wave[k];
                    real_sizes[k] = (int)dpus[idx].active_cmds.size();
                    //int cmds_size = (int)dpus[idx].active_cmds.size();
                    dpus[idx].active_cmds.resize(padded_count, {0, 0});
                    //for (int i = 0; i < cmds_size; i++) padded_cmds[k][i] = dpus[idx].active_cmds[i];
                    args_buf[k] = {(uint32_t)real_sizes[k], OP_COMPACT};
                }

                // Parallel H2D: command lists
                {
                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) {
                        auto it = std::find(current_wave.begin(), current_wave.end(), (int)each_idx);
                        if (it == current_wave.end()) continue;
                        size_t k = (size_t)(it - current_wave.begin());
                        DPU_ASSERT(dpu_prepare_xfer(target_dpu, dpus[current_wave[k]].active_cmds.data()));
                    }
                    DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU, "DPU_CMD_BUFFER", 0, padded_cmd_bytes, DPU_XFER_DEFAULT));
                }
                // Parallel H2D: arguments
                {
                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) {
                        auto it = std::find(current_wave.begin(), current_wave.end(), (int)each_idx);
                        if (it == current_wave.end()) continue;
                        size_t k = (size_t)(it - current_wave.begin());
                        DPU_ASSERT(dpu_prepare_xfer(target_dpu, &args_buf[k]));
                    }
                    DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU, "DPU_INPUT_ARGUMENTS", 0, sizeof(dpu_arguments_t), DPU_XFER_DEFAULT));
                }

                // Restore original sizes
                for (size_t k = 0; k < current_wave.size(); k++)
                    dpus[current_wave[k]].active_cmds.resize(real_sizes[k]);

                std::vector<uint64_t> padded_bytes(current_wave.size(), padded_cmd_bytes);
                //h2d_us  = compute_wave_xfer_us(padded_bytes, use_parallel_xfer);
                h2d_us  = estimate_small_transfer_latency( ( padded_cmd_bytes + sizeof(dpu_arguments_t) ) * current_wave.size(), current_wave.size(), use_parallel_xfer);
                //h2d_us += compute_wave_xfer_us(arg_bytes_per_dpu, use_parallel_xfer);
                //h2d_us += estimate_small_transfer_latency(sizeof(dpu_arguments_t) * current_wave.size(), current_wave.size(), use_parallel_xfer);
                total_bus_bytes += padded_cmd_bytes * current_wave.size() + sizeof(dpu_arguments_t) * current_wave.size();

                for (int idx : current_wave) {
                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) if (each_idx == (uint32_t)idx) break;
                    DPU_ASSERT(dpu_launch(target_dpu, DPU_ASYNCHRONOUS));
                }
            } else {
                // Serial transfer path
                for (int idx : current_wave) {
                    int cmds_size = (int)dpus[idx].active_cmds.size();
                    uint32_t list_size = cmds_size * (uint32_t)sizeof(copy_cmd_t);

                    total_bus_bytes += list_size + sizeof(dpu_arguments_t);

                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) if (each_idx == (uint32_t)idx) break;
                    DPU_ASSERT(dpu_copy_to(target_dpu, "DPU_CMD_BUFFER", 0, dpus[idx].active_cmds.data(), list_size));

                    dpu_arguments_t args = {(uint32_t)cmds_size, OP_COMPACT};
                    DPU_ASSERT(dpu_copy_to(target_dpu, "DPU_INPUT_ARGUMENTS", 0, &args, sizeof(args)));
                    DPU_ASSERT(dpu_launch(target_dpu, DPU_ASYNCHRONOUS));
                    
                }
                //h2d_us  = compute_wave_xfer_us(cmd_bytes_per_dpu, false);
                //h2d_us += compute_wave_xfer_us(arg_bytes_per_dpu, false);
                h2d_us  = estimate_small_transfer_latency(total_cmd_bytes + total_arg_bytes, current_wave.size(), use_parallel_xfer);
                //h2d_us += estimate_small_transfer_latency(total_arg_bytes, current_wave.size(), use_parallel_xfer);
            }

            if (verb >= Verbosity::NORMAL) {
                for (int idx : current_wave) {
                    int cmds_size = (int)dpus[idx].active_cmds.size();
                    printf("    DPU %d: %d page-copy commands launched", idx, cmds_size);
                    if (verb >= Verbosity::VERBOSE) {
                        printf("  [");
                        for (auto& cmd : dpus[idx].active_cmds)
                            printf("%d->%d ", cmd.src_offset / PAGE_SIZE, cmd.dst_offset / PAGE_SIZE);
                        printf("]");
                    }
                    printf("\n");
                }
            }

            current_time_us += h2d_us;
            wave_hw_start_us = current_time_us;
            wave_hw_expected_finish_us = wave_hw_start_us + estimate_hw_exec_us(max_pages_in_wave);
            for (int idx : current_wave) dpus[idx].hw_start_us = wave_hw_start_us;
            host_timeline.push_back({HostActionType::LAUNCH, current_wave[0], wave_launch_start_us, current_time_us, total_pages_in_wave});

            if (verb >= Verbosity::NORMAL)
                printf("    launch + data transfer overhead=%.2f us | hw_start=%.2f us | est_exec=%.2f us | est_finish=%.2f us\n",
                       h2d_us, wave_hw_start_us, wave_hw_expected_finish_us - wave_hw_start_us, wave_hw_expected_finish_us);
        }

        // === PHASE B: SCAN (overlaps DPU execution) ===
        {
            if (verb >= Verbosity::NORMAL) printf("  [B] SCAN (while DPUs execute)\n");

            std::set<int> wave_set(current_wave.begin(), current_wave.end());
            std::vector<int> next_to_scan;

            for (int idx : pending_dpus)
                // Schedule for scan if dpu is:
                // not in current wave && doesn't already have a batch scanned && isn't exhausted && we didn't already hit the nr of allocations needed for it && we already scheduled max_concurrent dpus
                if (!wave_set.count(idx) && !dpus[idx].batch_ready && !dpus[idx].exhausted && !dpus[idx].completed && (int)next_to_scan.size() < std::min((int)nr_dpus, (int)max_concurrent))
                    next_to_scan.push_back(idx);

            for (int idx : current_wave) {
                if (dpus[idx].exhausted || dpus[idx].completed) continue;

                if (early_exit_on_target) {
                    std::set<int> pending_free = source_page_set(dpus[idx].active_src_pfns, dpus[idx].active_orders);

                    // Skip pre-scan only if the in-flight migration alone will satisfy the goal.
                    if (banks[idx].can_allocate_speculative(target_order, allocs_per_dpu[idx], pending_free)) {
                        if (verb >= Verbosity::VERBOSE) printf("    DPU %d: speculative check PASS — skipping pre-scan\n", idx);
                    } else {
                        next_to_scan.push_back(idx);
                        if (verb >= Verbosity::VERBOSE) printf("    DPU %d: speculative check FAIL — pre-scanning next round\n", idx);
                    }
                } else {
                    // FULLCOMPACT: always pre-scan; we keep going until exhaustion.
                    next_to_scan.push_back(idx);
                }
            }

            double scan_start_us = current_time_us;
            uint64_t scan_cyc = 0;
            for (int idx : next_to_scan) {
                int pairs = scan_batch_for_dpu(banks[idx], dpus[idx], scan_cyc, verb, idx);
                if (verb >= Verbosity::NORMAL) printf("    DPU %d: %d pairs%s\n", idx, pairs, pairs == 0 ? " (exhausted)" : "");
            }
            double scan_us = (double)scan_cyc / (CPU_FREQ_GHZ * 1000.0);
            current_time_us = scan_start_us + scan_us;
            double est_exec_us = wave_hw_expected_finish_us - wave_hw_start_us;
            double overlap_us = std::min(scan_us, est_exec_us);
            host_timeline.push_back({HostActionType::SCAN, -1, scan_start_us, current_time_us, (int)next_to_scan.size()});
            if (verb >= Verbosity::NORMAL)
                printf("    scan_us=%.2f | est_exec_us=%.2f | overlap_saved=%.2f us\n", scan_us, est_exec_us, overlap_us);
        }

        // === PHASE C: WAIT / POLL ===
        // On the simulator, DPU_ASYNCHRONOUS doesn't truly run the DPU asynchronously —
        // execution is triggered by the next blocking SDK call.  dpu_status() is that call.
        // We keep the polling loop solely for that side-effect; we do NOT advance
        // current_time_us here because dpu_status() always returns done=true on the simulator
        // after a single round, giving a meaningless latency.  All timing is resolved in
        // Phase D from the actual perfcounter cycles read back from the DPU.
        //
        // On real hardware this loop would correctly spin until the DPU finishes, and the
        // wait/poll timing below (commented out) would be meaningful.
        if (verb >= Verbosity::NORMAL) printf("  [C] POLL (triggers DPU execution on simulator; timing resolved via actual cycles in Phase D)\n");
        {
            bool all_done = false;
            while (!all_done) {
                all_done = true;
                for (int idx : current_wave) {
                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) if (each_idx == (uint32_t)idx) break;
                    bool done = false, fault = false;
                    DPU_ASSERT(dpu_status(target_dpu, &done, &fault));
                    //current_time_us += DPU_STATUS_POLL_US;
                    if (!done) all_done = false;
                }
            }
        }
        host_timeline.push_back({HostActionType::POLL, -1, current_time_us, current_time_us, 1});

        // ---- Timing skeleton for real hardware deployment --------------------------------
        // if (current_time_us < wave_hw_expected_finish_us) {
        //     host_timeline.push_back({HostActionType::WAIT, -1, current_time_us, wave_hw_expected_finish_us, 0});
        //     current_time_us = wave_hw_expected_finish_us;
        // }
        // (poll rounds would also add DPU_STATUS_POLL_US + POLL_INTERVAL_US to current_time_us)
        // ---------------------------------------------------------------------------------

        // === PHASE D: RETRIEVE ===
        {
            if (verb >= Verbosity::NORMAL) printf("  [D] RETRIEVE [%s]\n", use_parallel_xfer ? "parallel" : "serial");

            double retrieve_phase_start_us = current_time_us;
            std::vector<dpu_results_t> results_buf(current_wave.size());

            if (use_parallel_xfer) {
                struct dpu_set_t target_dpu; uint32_t each_idx;
                DPU_FOREACH(dpu_set, target_dpu, each_idx) {
                    auto it = std::find(current_wave.begin(), current_wave.end(), (int)each_idx);
                    if (it == current_wave.end()) continue;
                    size_t k = (size_t)(it - current_wave.begin());
                    DPU_ASSERT(dpu_prepare_xfer(target_dpu, &results_buf[k]));
                }
                DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_FROM_DPU, "DPU_RESULTS", 0, sizeof(dpu_results_t), DPU_XFER_DEFAULT));
                std::vector<uint64_t> res_bytes(current_wave.size(), sizeof(dpu_results_t));
                if (COUNT_D2H_RESULTS_TRANSFER) {
                    current_time_us += estimate_small_transfer_latency(sizeof(dpu_results_t), current_wave.size(), use_parallel_xfer);
                    total_bus_bytes += sizeof(dpu_results_t) * current_wave.size();
                }    
            } else {
                for (size_t k = 0; k < current_wave.size(); k++) {
                    int idx = current_wave[k];
                    struct dpu_set_t target_dpu; uint32_t each_idx;
                    DPU_FOREACH(dpu_set, target_dpu, each_idx) if (each_idx == (uint32_t)idx) break;
                    DPU_ASSERT(dpu_copy_from(target_dpu, "DPU_RESULTS", 0, &results_buf[k], sizeof(dpu_results_t)));
                    if (COUNT_D2H_RESULTS_TRANSFER) {
                        current_time_us += estimate_small_transfer_latency(sizeof(dpu_results_t), current_wave.size(), use_parallel_xfer);
                        total_bus_bytes += sizeof(dpu_results_t);
                    }
                }
            }

            // Advance current_time_us to the latest actual DPU finish time in this wave.
            // On the simulator Phase C didn't wait (dpu_status is always done immediately),
            // so current_time_us may still be less than wave_hw_start + real_exec_time.
            // We correct that here using the perfcounter cycles read back from each DPU.
            double max_hw_finish_us = wave_hw_start_us;

            for (size_t k = 0; k < current_wave.size(); k++) {
                int idx = current_wave[k];
                uint64_t hw_cycles = results_buf[k].cycles;
                double hw_exec_us = (double)hw_cycles / DPU_FREQ_MHZ;
                double hw_finish_us = dpus[idx].hw_start_us + hw_exec_us;
                max_hw_finish_us = std::max(max_hw_finish_us, hw_finish_us);
                dpus[idx].total_hw_active_us += hw_exec_us;
                dpus[idx].total_hw_cycles += hw_cycles;
                
                for (size_t s = 0; s < dpus[idx].active_src_pfns.size(); s++)
                    banks[idx].free_block(dpus[idx].active_src_pfns[s], dpus[idx].active_orders[s]);
                if (verb >= Verbosity::VERBOSE)
                    banks[idx].validate_allocator_state("split-offload apply", true);

                // Use count_allocatable (alignment-aware, uses free_areas) to check how
                // many order-target blocks are now available, and compare against this
                // DPU's individual quota rather than using can_allocate (which only checks
                // for >= 1 block regardless of how many we need from this DPU).
                int available = banks[idx].count_allocatable(target_order);
                bool success  = (available >= allocs_per_dpu[idx]);
              //if (available > allocs_found_per_dpu[idx]) {
                //  allocations_completed += (available - allocs_found_per_dpu[idx]);
                //  allocs_found_per_dpu[idx] = available;
              //}
                // ............
                if (available > allocs_found_per_dpu[idx]) {
                    int newly_formed = available - allocs_found_per_dpu[idx];
                    allocations_completed += newly_formed;
        
                    // Record each newly formed block in the timeline
                    for (int f = 0; f < newly_formed; f++) {
                        page_timeline.push_back({idx, current_time_us / 1000.0});
                    }
        
                    allocs_found_per_dpu[idx] = available;
                
                }
                // ..................

                int active_pages = command_pages(dpus[idx].active_cmds);
                dpus[idx].history.push_back({++dpus[idx].batches_processed, wave_launch_start_us, dpus[idx].hw_start_us, hw_finish_us, current_time_us, active_pages});
                dpus[idx].total_pages_migrated += active_pages;
                host_timeline.push_back({HostActionType::RETRIEVE, idx, retrieve_phase_start_us, current_time_us, active_pages});

                if (verb >= Verbosity::NORMAL)
                    printf("    DPU %d: hw_cycles=%lu hw_exec=%.2f us | %d pages freed | count_alloc(order=%d)=%d/%d %s\n",
                           idx, hw_cycles, hw_exec_us, active_pages,
                           target_order, available, allocs_per_dpu[idx], success ? "=> SUCCESS" : "=> need more");

                if (verb >= Verbosity::VERBOSE) {
                    printf("      freed src PFNs: ");
                    for (int pfn : dpus[idx].active_src_pfns) printf("%d ", pfn);
                    printf("\n");
                    print_free_areas(banks[idx], ("DPU " + std::to_string(idx) + " post-retrieve").c_str());
                    print_used_areas(banks[idx], ("DPU " + std::to_string(idx) + " post-retrieve").c_str());
                }

                // TARGET: mark this DPU done as soon as goal is met.
                // FULLCOMPACT: keep going regardless; only `dpu.exhausted` (set inside scan_batch_for_dpu)
                // will stop the DPU on the next wave selection.
                if (early_exit_on_target && success) {
                    dpus[idx].completed = true;
                    if (verb >= Verbosity::NORMAL)
                        printf("  * DPU %d SUCCEEDED: %d order-%d block(s) formed! (%d / %d total done)\n",
                               idx, allocs_per_dpu[idx], target_order, allocations_completed, total_allocations_needed);
                    if (verb >= Verbosity::TRACE)
                        print_heatmap(banks[idx], banks[idx].total_pages, ("DPU " + std::to_string(idx) + " COMPLETE").c_str());
                }

                dpus[idx].active_cmds.clear();
                dpus[idx].active_src_pfns.clear();
                dpus[idx].active_dst_pfns.clear();
                dpus[idx].active_orders.clear();
            }

            // Now that we know the real DPU execution end times, advance the simulation
            // clock to cover the DPU hardware activity (fixes the simulator-always-done issue).
            if (current_time_us < max_hw_finish_us) {
                if (verb >= Verbosity::NORMAL)
                    printf("    [TIMING] advancing clock from %.2f us to actual hw finish %.2f us\n",
                           current_time_us, max_hw_finish_us);
                current_time_us = max_hw_finish_us;
            }
        }

        // === PHASE E: UPDATE PENDING ===
        {
            for (int idx : current_wave)
                pending_dpus.erase(std::find(pending_dpus.begin(), pending_dpus.end(), idx));
            for (int idx : current_wave) {
                if (!dpus[idx].completed && !dpus[idx].exhausted) {
                    pending_dpus.push_back(idx);
                    if (verb >= Verbosity::VERBOSE) printf("  DPU %d re-queued for another round\n", idx);
                }
            }
            if (verb >= Verbosity::NORMAL)
                printf("  [STATUS] allocations=%d/%d | pending=%zu DPUs\n", allocations_completed, total_allocations_needed, pending_dpus.size());
        }

    } // end wave loop

    // === Post-loop cleanup ===
    {
        int cleanup_pages = 0;
        for (uint32_t i = 0; i < nr_dpus; i++) {
            if (dpus[i].staged_dst_pfns.empty() && dpus[i].staged_src_pfns.empty()) continue;
            for (size_t s = 0; s < dpus[i].staged_dst_pfns.size(); s++) {
                banks[i].free_block(dpus[i].staged_dst_pfns[s], dpus[i].staged_orders[s]);
                int order = dpus[i].staged_orders[s];
                int src = dpus[i].staged_src_pfns[s];
                if (!BuddyAllocator::list_contains(banks[i].used_areas[order], src))
                    banks[i].used_areas[order].push_back(src);
                cleanup_pages += 1 << dpus[i].staged_orders[s];
            }
            if (verb >= Verbosity::VERBOSE && !dpus[i].staged_dst_pfns.empty()) {
                printf("[CLEANUP] DPU %u: freed %zu abandoned dst pages: ", i, dpus[i].staged_dst_pfns.size());
                for (int pfn : dpus[i].staged_dst_pfns) printf("%d ", pfn);
                printf("\n");
            }
            dpus[i].staged_cmds.clear();
            dpus[i].staged_src_pfns.clear();
            dpus[i].staged_dst_pfns.clear();
            dpus[i].staged_orders.clear();
            dpus[i].batch_ready = false;
        }
        if (cleanup_pages > 0 && verb >= Verbosity::NORMAL)
            printf("[CLEANUP] Returned %d pages from abandoned staged batches.\n\n", cleanup_pages);
    }

    // === Post-simulation accounting ===
    double total_sim_time_ms = current_time_us / 1000.0;
    double cpu_scan_us = 0, cpu_launch_us = 0, cpu_ret_us = 0, cpu_wait_us = 0, cpu_poll_us = 0;
    for (const auto& ev : host_timeline) {
        double dur = ev.end_us - ev.start_us;
        switch (ev.action) {
            case HostActionType::SCAN:     cpu_scan_us   += dur; break;
            case HostActionType::LAUNCH:   cpu_launch_us += dur; break;
            case HostActionType::RETRIEVE: cpu_ret_us    += dur; break;
            case HostActionType::WAIT:     cpu_wait_us   += dur; break;
            case HostActionType::POLL:     cpu_poll_us   += dur; break;
        }
    }

    int total_pages_mig = 0;
    double total_dpu_active_us = 0.0;
    //std::vector<PageFormationEvent> page_timeline;
    for (uint32_t i = 0; i < nr_dpus; i++) {
        total_pages_mig += dpus[i].total_pages_migrated;
        total_dpu_active_us += dpus[i].total_hw_active_us;
        //if (dpus[i].completed && !dpus[i].history.empty())
            //page_timeline.push_back({(int)i, dpus[i].history.back().retrieve_done_us / 1000.0});
    }

    double total_energy_uj = 0.0;
    total_energy_uj += (cpu_scan_us + cpu_launch_us + cpu_ret_us + cpu_poll_us) * POWER_HOST_CPU_ACTIVE_W;
    total_energy_uj += cpu_wait_us * POWER_HOST_CPU_IDLE_W;
    total_energy_uj += total_dpu_active_us * POWER_UPMEM_DPU_W;
    double dpu_wall_total_us = current_time_us * (double)nr_dpus;
    double dpu_idle_total_us = std::max(0.0, dpu_wall_total_us - total_dpu_active_us);
    total_energy_uj += dpu_idle_total_us * POWER_UPMEM_DPU_IDLE_W;
    total_energy_uj += (double)(total_bus_bytes / 1000) * nJ_per_byte;

    // === Print final summary ===
    if (verb >= Verbosity::NORMAL) {
        printf("\n=======================================================\n");
        printf("  DPU COMPACTION COMPLETE  (%d waves)\n", wave_num);
        printf("=========================================================\n\n");
        for (uint32_t i = 0; i < nr_dpus; i++) {
            printf("  DPU %u: %s | %d batches | %d pages migrated | %.0f DPU cycles | %.2f us DPU active\n",
                   i, dpus[i].completed ? "SUCCESS" : dpus[i].exhausted ? "EXHAUSTED" : "INCOMPLETE",
                   dpus[i].batches_processed, dpus[i].total_pages_migrated, (double)dpus[i].total_hw_cycles, dpus[i].total_hw_active_us);
            for (const auto& ev : dpus[i].history)
                printf("    Batch %2d: %2d pages | hw=[%.2f-%.2f us] (%.2f us) | retrieved at %.2f us\n",
                       ev.batch_id, ev.pages_migrated, ev.hw_start_us, ev.hw_finish_us, ev.hw_finish_us - ev.hw_start_us, ev.retrieve_done_us);
            if (verb >= Verbosity::TRACE) {
                print_heatmap(banks[i], banks[i].total_pages, ("DPU " + std::to_string(i) + " FINAL").c_str());
                print_free_areas(banks[i], ("DPU " + std::to_string(i) + " FINAL").c_str());
                print_used_areas(banks[i], ("DPU " + std::to_string(i) + " FINAL").c_str());
            }
            printf("\n");
        }
    }

    if (verb >= Verbosity::VERBOSE) {
        printf("  Host event timeline:\n");
        printf("  %-8s  %-5s  %-16s  %-16s  %s\n", "Action", "DPU", "Start (us)", "End (us)", "Items");
        for (const auto& ev : host_timeline) {
            const char* act = ev.action == HostActionType::SCAN ? "SCAN" : ev.action == HostActionType::LAUNCH ? "LAUNCH" : ev.action == HostActionType::RETRIEVE ? "RETRIEVE" : ev.action == HostActionType::POLL ? "POLL" : "WAIT";
            if (ev.action == HostActionType::WAIT || ev.action == HostActionType::POLL)
                printf("  %-8s  %-5s  %16.3f  %16.3f  (%s)\n", act, "-", ev.start_us, ev.end_us, ev.action == HostActionType::POLL ? "polling" : "idle");
            else
                printf("  %-8s  %-5d  %16.3f  %16.3f  %d pages\n", act, ev.dpu_id, ev.start_us, ev.end_us, ev.items);
        }
    }

    if (verb >= Verbosity::SUMMARY) {
        char buffer[20];
        for (int i = 0; i < (int) nr_dpus; i++) {
            snprintf(buffer, sizeof(buffer), "DPU %d", i);
            print_heatmap(banks[i], banks[i].mem_map.size(), buffer);
            print_free_areas(banks[i], buffer);
            print_free_areas_tail(banks[i], buffer);
            print_used_areas(banks[i], buffer);
        }
        //if (nr_dpus == 1) print_heatmap(banks[0], banks[0].mem_map.size(), "DPU 0");
        //if (nr_dpus == 1) print_free_areas(banks[0], "DPU 0");
        printf("\n  =====================================================\n");
        printf("  |  Total wall time     : %.3f ms\n", total_sim_time_ms);
        printf("  |  Total waves         : %d\n", wave_num);
        printf("  |  Total pages migrated: %d\n", total_pages_mig);
        printf("  |  Allocations done    : %d / %d\n", allocations_completed, total_allocations_needed);
        printf("  |  Total energy        : %.4f uJ\n", total_energy_uj);
        if (verb >= Verbosity::NORMAL) {
            printf("  |\n");
            printf("  |  Host time breakdown (of %.2f us total):\n", current_time_us);
            printf("  |    Launch   : %8.2f us  (%.1f%%)\n", cpu_launch_us, 100.0 * cpu_launch_us / std::max(current_time_us, 1.0));
            printf("  |    Scan     : %8.2f us  (%.1f%%) - overlaps DPU exec\n", cpu_scan_us, 100.0 * cpu_scan_us / std::max(current_time_us, 1.0));
            printf("  |    Poll     : %8.2f us  (%.1f%%)\n", cpu_poll_us, 100.0 * cpu_poll_us / std::max(current_time_us, 1.0));
            printf("  |    Retrieve : %8.2f us  (%.1f%%)\n", cpu_ret_us, 100.0 * cpu_ret_us / std::max(current_time_us, 1.0));
            printf("  |    Wait     : %8.2f us  (%.1f%%)\n", cpu_wait_us, 100.0 * cpu_wait_us / std::max(current_time_us, 1.0));
            printf("  |\n");
            printf("  |  DPU utilisation (vs %.2f us wall time):\n", current_time_us);
            for (uint32_t i = 0; i < nr_dpus; i++)
                printf("  |    DPU %u: %.2f us active  (%.1f%%)  %.0f cycles\n", i, dpus[i].total_hw_active_us, 100.0 * dpus[i].total_hw_active_us / std::max(current_time_us, 1.0), (double)dpus[i].total_hw_cycles);
            printf("  |\n");
            printf("  |  Block formation timeline:\n");
            for (const auto& ev : page_timeline)
                printf("  |    DPU %d: order-%d block formed at %.3f ms\n", ev.dpu_id, target_order, ev.time_ms);
        }
        printf("  =====================================================\n\n");
    }

    uint64_t total_cycles = (uint64_t)(total_sim_time_ms * 1000.0 * CPU_FREQ_GHZ * 1000.0);
    uint64_t scan_cyc = (uint64_t)(cpu_scan_us * CPU_FREQ_GHZ * 1000.0);
    uint64_t wait_cyc = (uint64_t)(cpu_wait_us * CPU_FREQ_GHZ * 1000.0);

    return {total_cycles, scan_cyc, wait_cyc, 0, total_energy_uj, total_pages_mig, page_timeline, total_sim_time_ms};
}

// ============================================================
//  verify_dpu_compaction
// ============================================================

bool verify_dpu_compaction(const std::vector<BuddyAllocator>& banks, uint32_t nr_dpus, int target_order, int total_allocations_needed, const std::vector<int>& pre_free_counts, bool verbose) {
    bool all_ok = true;
    int success_count = 0;

    if (verbose) {
        printf("\n==== CORRECTNESS VERIFICATION ==========================\n");
        printf("|  target_order=%d  allocations_needed=%d  nr_dpus=%u\n", target_order, total_allocations_needed, nr_dpus);
    }

    for (uint32_t i = 0; i < nr_dpus; i++) {
        bool allocatable = const_cast<BuddyAllocator&>(banks[i]).can_allocate(target_order);
        //bool allocatable = banks[i].can_allocate(target_order);
        int free_now  = banks[i].count_free_pages();
        int free_fast = banks[i].count_free_pages_fast();
        bool count_ok = (free_now >= 0) && (free_now <= banks[i].total_pages);
        bool conservative = (free_now >= pre_free_counts[i] - COMPACT_CLUSTER_MAX);
        int delta = free_fast - free_now;
        bool sync_ok = (std::abs(delta) <= COMPACT_CLUSTER_MAX);
        if (allocatable) success_count++;
        bool dpu_ok = count_ok && conservative && sync_ok;
        if (!dpu_ok) all_ok = false;
        if (verbose)
            printf("|  DPU %u: can_allocate=%s  free_pages=%d (was %d)  fast_count=%d  delta=%d  %s\n",
                   i, allocatable ? "YES" : "NO", free_now, pre_free_counts[i], free_fast, delta, dpu_ok ? "OK" : "*** FAIL ***");
    }

    bool count_match = (success_count >= total_allocations_needed);
    if (!count_match) all_ok = false;
    if (verbose) {
        printf("|\n");
        printf("|  Successful DPUs: %d / %d needed  %s\n", success_count, total_allocations_needed, count_match ? "OK" : "*** FAIL ***");
        printf("|  Overall result : %s\n", all_ok ? "PASS" : "FAIL");
        printf("==========================================================\n\n");
    }
    return all_ok;
}

// ============================================================
//  compact_dpu_oneshot
//
//  Per-bank: host scans to completion (chunked, with target-met early
//  exit), accumulates ALL pairs into one big active_cmds list. Then a
//  single H2D + launch + D2H wave dispatches everything at once.
//
//  No wave loop, no per-DPU sync, no speculation. Padding for parallel
//  xfer is dynamic = max(active_cmds.size() across DPUs).
// ============================================================

// Internal chunk size for the oneshot scan loop (host-side). Controls how
// often we re-check whether the target is satisfied. Tied to the build's
// COMPACT_CLUSTER_MAX so that oneshot's CPU vs DPU pages-migrated agrees
// exactly with the CPU comparison side (compact_cpu_zone), which checks
// count_allocatable after every COMPACT_CLUSTER_MAX-sized batch. If you
// want oneshot to stop at exactly the right pair count, drop this to 1
// (per-pair) and apply the same change to compact_cpu_zone for target mode.
#define ONESHOT_SCAN_CHUNK COMPACT_CLUSTER_MAX

CompactionMetrics compact_dpu_oneshot(std::vector<BuddyAllocator>& banks, dpu_set_t dpu_set, uint32_t nr_dpus, int target_order,
                                      int total_allocations_needed, bool use_parallel_xfer, bool early_exit_on_target, Verbosity verb) {

    const char *mode_label = early_exit_on_target ? "ONESHOT" : "FULLCOMPACT";

    if (verb >= Verbosity::NORMAL) {
        printf("\n=================================================================\n");
        printf("==  DPU COMPACTION  [%s | %s xfer]\n", mode_label, use_parallel_xfer ? "parallel" : "serial");
        printf("==  target order=%d (%d pages = %d KB)  |  goal=%d block(s)  |  %u DPU(s)\n",
               target_order, 1 << target_order, (PAGE_SIZE * (1 << target_order)) / 1024, total_allocations_needed, nr_dpus);
        printf("===================================================================\n\n");
    }

    std::vector<DPUTracker> dpus(nr_dpus);
    std::vector<int> allocs_per_dpu(nr_dpus, 0);
    std::vector<int> allocs_found_per_dpu(nr_dpus, 0);
    {
        int base    = (int)total_allocations_needed / (int)nr_dpus;
        int surplus = (int)total_allocations_needed % (int)nr_dpus;
        for (uint32_t i = 0; i < nr_dpus; i++)
            allocs_per_dpu[i] = base + (i < (uint32_t)surplus ? 1 : 0);
    }
    if (verb >= Verbosity::NORMAL) {
        printf("[ALLOCS_PER_DPU] ");
        for (uint32_t i = 0; i < nr_dpus; i++) printf("DPU%u:%d ", i, allocs_per_dpu[i]);
        printf("\n");
    }

    for (uint32_t i = 0; i < nr_dpus; i++) {
        dpus[i].migrate_pfn = 0;
        dpus[i].free_pfn    = banks[i].total_pages - 1;
        if (allocs_per_dpu[i] == 0) dpus[i].completed = true;
        if (verb >= Verbosity::TRACE) {
            print_heatmap(banks[i], banks[i].total_pages, ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_free_areas(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_free_areas_tail(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
            print_used_areas(banks[i], ("DPU " + std::to_string(i) + " INITIAL").c_str());
        }
    }

    std::vector<HostEvent> host_timeline;
    std::vector<PageFormationEvent> page_timeline;
    double current_time_us = 0.0;
    uint64_t total_bus_bytes = 0;

    // === PHASE 0: SCAN every bank to completion on the host ===
    if (verb >= Verbosity::NORMAL) printf("[0] SCAN (host, all banks)\n");

    double scan_phase_start_us = current_time_us;
    uint64_t scan_cyc = 0;
    int max_pairs_in_wave = 0;

    for (uint32_t i = 0; i < nr_dpus; i++) {
        if (dpus[i].completed) continue;

        // ONESHOT: skip if target already satisfiable. FULLCOMPACT: always scan to exhaustion.
        if (early_exit_on_target && banks[i].count_allocatable(target_order) >= allocs_per_dpu[i]) {
            dpus[i].completed = true;
            if (verb >= Verbosity::VERBOSE) printf("  DPU %u: target already satisfied, no scan needed\n", i);
            continue;
        }

        std::set<int> pending_src;
        BuddyAllocator::CompactionScratch scan_scratch;

        while (true) {
            auto migrations =
                banks[i].isolate_migration_batch(dpus[i].migrate_pfn, dpus[i].free_pfn,
                                                 ONESHOT_SCAN_CHUNK, scan_cyc,
                                                 scan_scratch);
            int pairs = (int)migrations.size();

            if (pairs == 0) {
                dpus[i].exhausted = true;
                break;
            }

            for (const auto& m : migrations) {
                dpus[i].active_src_pfns.push_back(m.src_pfn);
                dpus[i].active_dst_pfns.push_back(m.dst_pfn);
                dpus[i].active_orders.push_back(m.order);
                for (int p = 0; p < (1 << m.order); p++) {
                    dpus[i].active_cmds.push_back({(uint32_t)(m.src_pfn + p) * PAGE_SIZE,
                                                   (uint32_t)(m.dst_pfn + p) * PAGE_SIZE});
                    pending_src.insert(m.src_pfn + p);
                }
            }

            // ONESHOT only: target met (post-migration, treating active_src as if already freed)?
            // FULLCOMPACT skips this and runs until pairs == 0 above.
            if (early_exit_on_target && banks[i].can_allocate_speculative(target_order, allocs_per_dpu[i], pending_src)) {
                if (verb >= Verbosity::VERBOSE) printf("  DPU %u: target met after %zu page-copy commands, stopping scan\n", i, dpus[i].active_cmds.size());
                break;
            }
        }

        max_pairs_in_wave = std::max(max_pairs_in_wave, command_pages(dpus[i].active_cmds));

        if (verb >= Verbosity::NORMAL)
            printf("  DPU %u: %zu page-copy commands scanned (migrate=%d free=%d %s)\n",
                   i, dpus[i].active_cmds.size(), dpus[i].migrate_pfn, dpus[i].free_pfn,
                   dpus[i].exhausted ? "EXHAUSTED" : "target");
    }

    current_time_us += (double)scan_cyc / (CPU_FREQ_GHZ * 1000.0);
    host_timeline.push_back({HostActionType::SCAN, -1, scan_phase_start_us, current_time_us, (int)nr_dpus});

    if (verb >= Verbosity::NORMAL)
        printf("  scan complete in %.2f us | max pages across DPUs = %d\n\n", current_time_us - scan_phase_start_us, max_pairs_in_wave);

    // === PHASE A: H2D (single push for all DPUs) ===
    if (verb >= Verbosity::NORMAL) printf("[A] H2D + LAUNCH [%s]\n", use_parallel_xfer ? "parallel" : "serial");

    double wave_launch_start_us = current_time_us;
    int total_pages_in_wave = 0;
    uint64_t total_cmd_bytes = 0;
    uint64_t total_arg_bytes = 0;
    for (uint32_t i = 0; i < nr_dpus; i++) {
        total_pages_in_wave += command_pages(dpus[i].active_cmds);
        total_cmd_bytes += (uint64_t)dpus[i].active_cmds.size() * sizeof(copy_cmd_t);
        total_arg_bytes += sizeof(dpu_arguments_t);
    }

    double h2d_us = 0.0;
    if (use_parallel_xfer) {
        // Pad to max actual size, NOT COMPACT_CLUSTER_MAX. Honest bandwidth measurement.
        // mram dma also requires multiples of 8 bytes (copy_cmd_t is 8 B so any count works).
        size_t padded_count = (size_t)std::max(max_pairs_in_wave, 1);
        size_t padded_cmd_bytes = padded_count * sizeof(copy_cmd_t);
        std::vector<dpu_arguments_t> args_buf(nr_dpus);
        std::vector<int> real_sizes(nr_dpus);

        for (uint32_t i = 0; i < nr_dpus; i++) {
            real_sizes[i] = (int)dpus[i].active_cmds.size();
            dpus[i].active_cmds.resize(padded_count, {0, 0});
            args_buf[i] = {(uint32_t)real_sizes[i], OP_COMPACT};
        }

        struct dpu_set_t target_dpu; uint32_t each_idx;
        DPU_FOREACH(dpu_set, target_dpu, each_idx)
            DPU_ASSERT(dpu_prepare_xfer(target_dpu, dpus[each_idx].active_cmds.data()));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU, "DPU_CMD_BUFFER", 0, padded_cmd_bytes, DPU_XFER_DEFAULT));

        DPU_FOREACH(dpu_set, target_dpu, each_idx)
            DPU_ASSERT(dpu_prepare_xfer(target_dpu, &args_buf[each_idx]));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_TO_DPU, "DPU_INPUT_ARGUMENTS", 0, sizeof(dpu_arguments_t), DPU_XFER_DEFAULT));

        for (uint32_t i = 0; i < nr_dpus; i++) dpus[i].active_cmds.resize(real_sizes[i]);

        h2d_us = estimate_small_transfer_latency((padded_cmd_bytes + sizeof(dpu_arguments_t)) * nr_dpus, nr_dpus, true);
        total_bus_bytes += padded_cmd_bytes * nr_dpus + sizeof(dpu_arguments_t) * nr_dpus;
    } else {
        struct dpu_set_t target_dpu; uint32_t each_idx;
        DPU_FOREACH(dpu_set, target_dpu, each_idx) {
            int cmds_size = (int)dpus[each_idx].active_cmds.size();
            uint32_t list_size = cmds_size * (uint32_t)sizeof(copy_cmd_t);
            if (cmds_size > 0)
                DPU_ASSERT(dpu_copy_to(target_dpu, "DPU_CMD_BUFFER", 0, dpus[each_idx].active_cmds.data(), list_size));
            dpu_arguments_t args = {(uint32_t)cmds_size, OP_COMPACT};
            DPU_ASSERT(dpu_copy_to(target_dpu, "DPU_INPUT_ARGUMENTS", 0, &args, sizeof(args)));
            total_bus_bytes += list_size + sizeof(dpu_arguments_t);
        }
        h2d_us = estimate_small_transfer_latency(total_cmd_bytes + total_arg_bytes, nr_dpus, false);
    }

    current_time_us += h2d_us;
    double wave_hw_start_us = current_time_us;

    // Launch all DPUs (async)
    {
        struct dpu_set_t target_dpu; uint32_t each_idx;
        DPU_FOREACH(dpu_set, target_dpu, each_idx) DPU_ASSERT(dpu_launch(target_dpu, DPU_ASYNCHRONOUS));
        for (uint32_t i = 0; i < nr_dpus; i++) dpus[i].hw_start_us = wave_hw_start_us;
    }
    host_timeline.push_back({HostActionType::LAUNCH, 0, wave_launch_start_us, current_time_us, total_pages_in_wave});

    if (verb >= Verbosity::NORMAL)
        printf("  h2d=%.2f us | hw_start=%.2f us | total pages launched=%d\n", h2d_us, wave_hw_start_us, total_pages_in_wave);

    // === PHASE B: POLL (sim quirk: triggers actual exec) ===
    if (verb >= Verbosity::NORMAL) printf("[B] POLL\n");
    {
        bool all_done = false;
        while (!all_done) {
            all_done = true;
            struct dpu_set_t target_dpu; uint32_t each_idx;
            DPU_FOREACH(dpu_set, target_dpu, each_idx) {
                bool done = false, fault = false;
                DPU_ASSERT(dpu_status(target_dpu, &done, &fault));
                if (!done) all_done = false;
            }
        }
    }
    host_timeline.push_back({HostActionType::POLL, -1, current_time_us, current_time_us, 1});

    // === PHASE C: RETRIEVE + APPLY ===
    if (verb >= Verbosity::NORMAL) printf("[C] RETRIEVE [%s]\n", use_parallel_xfer ? "parallel" : "serial");
    double retrieve_start_us = current_time_us;
    std::vector<dpu_results_t> results_buf(nr_dpus);

    if (use_parallel_xfer) {
        struct dpu_set_t target_dpu; uint32_t each_idx;
        DPU_FOREACH(dpu_set, target_dpu, each_idx)
            DPU_ASSERT(dpu_prepare_xfer(target_dpu, &results_buf[each_idx]));
        DPU_ASSERT(dpu_push_xfer(dpu_set, DPU_XFER_FROM_DPU, "DPU_RESULTS", 0, sizeof(dpu_results_t), DPU_XFER_DEFAULT));
        if (COUNT_D2H_RESULTS_TRANSFER) {
            current_time_us += estimate_small_transfer_latency(sizeof(dpu_results_t), nr_dpus, true);
            total_bus_bytes += sizeof(dpu_results_t) * nr_dpus;
        }
    } else {
        struct dpu_set_t target_dpu; uint32_t each_idx;
        DPU_FOREACH(dpu_set, target_dpu, each_idx) {
            DPU_ASSERT(dpu_copy_from(target_dpu, "DPU_RESULTS", 0, &results_buf[each_idx], sizeof(dpu_results_t)));
            if (COUNT_D2H_RESULTS_TRANSFER) {
                current_time_us += estimate_small_transfer_latency(sizeof(dpu_results_t), nr_dpus, false);
                total_bus_bytes += sizeof(dpu_results_t);
            }
        }
    }

    // Compute timing from cycles, apply migrations to host state
    double max_hw_finish_us = wave_hw_start_us;
    int allocations_completed = 0;
    for (uint32_t i = 0; i < nr_dpus; i++) {
        uint64_t hw_cycles = results_buf[i].cycles;
        double hw_exec_us = (double)hw_cycles / DPU_FREQ_MHZ;
        double hw_finish_us = wave_hw_start_us + hw_exec_us;
        max_hw_finish_us = std::max(max_hw_finish_us, hw_finish_us);
        dpus[i].total_hw_active_us += hw_exec_us;
        dpus[i].total_hw_cycles += hw_cycles;

        // Free the migrated source blocks (this triggers buddy merges)
        for (size_t s = 0; s < dpus[i].active_src_pfns.size(); s++)
            banks[i].free_block(dpus[i].active_src_pfns[s], dpus[i].active_orders[s]);
        if (verb >= Verbosity::VERBOSE)
            banks[i].validate_allocator_state("split-oneshot apply", true);

        int available = banks[i].count_allocatable(target_order);
        bool success = (available >= allocs_per_dpu[i]);
        if (available > allocs_found_per_dpu[i]) {
            int newly_formed = available - allocs_found_per_dpu[i];
            allocations_completed += newly_formed;
            for (int f = 0; f < newly_formed; f++)
                page_timeline.push_back({(int)i, current_time_us / 1000.0});
            allocs_found_per_dpu[i] = available;
        }

        int active_pages = command_pages(dpus[i].active_cmds);
        dpus[i].history.push_back({1, wave_launch_start_us, dpus[i].hw_start_us, hw_finish_us, current_time_us, active_pages});
        dpus[i].batches_processed = 1;
        dpus[i].total_pages_migrated = active_pages;
        host_timeline.push_back({HostActionType::RETRIEVE, (int)i, retrieve_start_us, current_time_us, active_pages});

        if (success) dpus[i].completed = true;

        if (verb >= Verbosity::NORMAL)
            printf("  DPU %u: hw_cycles=%lu hw_exec=%.2f us | %d pages freed | count_alloc(order=%d)=%d/%d %s\n",
                   i, hw_cycles, hw_exec_us, active_pages,
                   target_order, available, allocs_per_dpu[i], success ? "=> SUCCESS" : "=> partial");
    }

    if (current_time_us < max_hw_finish_us) {
        if (verb >= Verbosity::NORMAL)
            printf("  [TIMING] advancing clock from %.2f us to actual hw finish %.2f us\n", current_time_us, max_hw_finish_us);
        current_time_us = max_hw_finish_us;
    }

    // === Post-simulation accounting (mirrors compact_dpu_distributed) ===
    double total_sim_time_ms = current_time_us / 1000.0;
    double cpu_scan_us = 0, cpu_launch_us = 0, cpu_ret_us = 0, cpu_wait_us = 0, cpu_poll_us = 0;
    for (const auto& ev : host_timeline) {
        double dur = ev.end_us - ev.start_us;
        switch (ev.action) {
            case HostActionType::SCAN:     cpu_scan_us   += dur; break;
            case HostActionType::LAUNCH:   cpu_launch_us += dur; break;
            case HostActionType::RETRIEVE: cpu_ret_us    += dur; break;
            case HostActionType::WAIT:     cpu_wait_us   += dur; break;
            case HostActionType::POLL:     cpu_poll_us   += dur; break;
        }
    }

    int total_pages_mig = 0;
    double total_dpu_active_us = 0.0;
    for (uint32_t i = 0; i < nr_dpus; i++) {
        total_pages_mig += dpus[i].total_pages_migrated;
        total_dpu_active_us += dpus[i].total_hw_active_us;
    }

    double total_energy_uj = 0.0;
    total_energy_uj += (cpu_scan_us + cpu_launch_us + cpu_ret_us + cpu_poll_us) * POWER_HOST_CPU_ACTIVE_W;
    total_energy_uj += cpu_wait_us * POWER_HOST_CPU_IDLE_W;
    total_energy_uj += total_dpu_active_us * POWER_UPMEM_DPU_W;
    double dpu_wall_total_us = current_time_us * (double)nr_dpus;
    double dpu_idle_total_us = std::max(0.0, dpu_wall_total_us - total_dpu_active_us);
    total_energy_uj += dpu_idle_total_us * POWER_UPMEM_DPU_IDLE_W;
    total_energy_uj += (double)(total_bus_bytes / 1000) * nJ_per_byte;

    if (verb >= Verbosity::NORMAL) {
        printf("\n=======================================================\n");
        printf("  DPU %s COMPLETE\n", mode_label);
        printf("=========================================================\n\n");
        for (uint32_t i = 0; i < nr_dpus; i++) {
            printf("  DPU %u: %s | %d pages migrated | %.0f DPU cycles | %.2f us DPU active\n",
                   i, dpus[i].completed ? "SUCCESS" : dpus[i].exhausted ? "EXHAUSTED" : "INCOMPLETE",
                   dpus[i].total_pages_migrated, (double)dpus[i].total_hw_cycles, dpus[i].total_hw_active_us);
        }
    }

    if (verb >= Verbosity::SUMMARY) {
        char buffer[20];
        for (uint32_t i = 0; i < nr_dpus; i++) {
            snprintf(buffer, sizeof(buffer), "DPU %u", i);
            print_heatmap(banks[i], banks[i].mem_map.size(), buffer);
            print_free_areas(banks[i], buffer);
            print_free_areas_tail(banks[i], buffer);
            print_used_areas(banks[i], buffer);
        }
        printf("\n  =====================================================\n");
        printf("  |  Mode                : %s (single launch)\n", mode_label);
        printf("  |  Total wall time     : %.3f ms\n", total_sim_time_ms);
        printf("  |  Total pages migrated: %d\n", total_pages_mig);
        printf("  |  Allocations done    : %d / %d\n", allocations_completed, total_allocations_needed);
        printf("  |  Total energy        : %.4f uJ\n", total_energy_uj);
        if (verb >= Verbosity::NORMAL) {
            printf("  |\n");
            printf("  |  Host time breakdown (of %.2f us total):\n", current_time_us);
            printf("  |    Scan     : %8.2f us  (%.1f%%)\n", cpu_scan_us, 100.0 * cpu_scan_us / std::max(current_time_us, 1.0));
            printf("  |    Launch   : %8.2f us  (%.1f%%)\n", cpu_launch_us, 100.0 * cpu_launch_us / std::max(current_time_us, 1.0));
            printf("  |    Poll     : %8.2f us  (%.1f%%)\n", cpu_poll_us, 100.0 * cpu_poll_us / std::max(current_time_us, 1.0));
            printf("  |    Retrieve : %8.2f us  (%.1f%%)\n", cpu_ret_us, 100.0 * cpu_ret_us / std::max(current_time_us, 1.0));
            printf("  |\n");
            printf("  |  DPU utilisation (vs %.2f us wall time):\n", current_time_us);
            for (uint32_t i = 0; i < nr_dpus; i++)
                printf("  |    DPU %u: %.2f us active  (%.1f%%)  %.0f cycles\n",
                       i, dpus[i].total_hw_active_us, 100.0 * dpus[i].total_hw_active_us / std::max(current_time_us, 1.0), (double)dpus[i].total_hw_cycles);
            printf("  |\n");
            printf("  |  Block formation timeline:\n");
            for (const auto& ev : page_timeline)
                printf("  |    DPU %d: order-%d block formed at %.3f ms\n", ev.dpu_id, target_order, ev.time_ms);
        }
        printf("  =====================================================\n\n");
    }

    uint64_t total_cycles = (uint64_t)(total_sim_time_ms * 1000.0 * CPU_FREQ_GHZ * 1000.0);
    uint64_t scan_cyc_total = (uint64_t)(cpu_scan_us * CPU_FREQ_GHZ * 1000.0);
    uint64_t wait_cyc = (uint64_t)(cpu_wait_us * CPU_FREQ_GHZ * 1000.0);

    return {total_cycles, scan_cyc_total, wait_cyc, 0, total_energy_uj, total_pages_mig, page_timeline, total_sim_time_ms};
}
