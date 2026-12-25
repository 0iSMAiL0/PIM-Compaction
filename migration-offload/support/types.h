#ifndef TYPES_H
#define TYPES_H

#include <cstdint>
#include <vector>
#include <string>

extern "C" {
#include "common.h"
}

// ============================================================
//  VERBOSITY CONTROL
// ============================================================
//
//  SILENT  (0)  no output at all
//  SUMMARY (1)  one final summary line per call
//  NORMAL  (2)  per-batch progress + start/end markers
//  VERBOSE (3)  per-batch internals: PFN lists, free_areas, alloc checks
//  TRACE   (4)  everything + heatmaps, page walks, full state dumps
//
enum class Verbosity : int {
    SILENT  = 0,
    SUMMARY = 1,
    NORMAL  = 2,
    VERBOSE = 3,
    TRACE   = 4,
};
inline bool operator>=(Verbosity a, Verbosity b) { return (int)a >= (int)b; }
inline bool operator<(Verbosity a, Verbosity b)  { return (int)a <  (int)b; }

// Compaction batch size
#ifndef COMPACT_CLUSTER_MAX
#define COMPACT_CLUSTER_MAX 32
#endif


// ============================================================
//  SIMULATION CONSTANTS
// ============================================================

// CPU timing
static const uint64_t COST_DRAM_ACCESS_NS       = 60;
static const uint64_t CPU_FREQ_GHZ              = 3;
static const uint64_t BYTES_PER_CACHE_LINE      = 64;
static const uint64_t COST_CPU_COPY_4KB_CYCLES  = (4096 / BYTES_PER_CACHE_LINE) * 2 * COST_DRAM_ACCESS_NS * CPU_FREQ_GHZ;
static const uint64_t COST_CPU_COPY_HOT_CYCLES  = 2000;
static const uint64_t COST_SCAN_PER_PAGE_CYCLES = 40;
static const uint64_t COST_SPLIT_PER_PAGE_CYCLES = 70;

// DPU timing
static const double DPU_FREQ_MHZ           = 400.0;
static const double GLOBAL_LAUNCH_OVERHEAD_US = 15.0;
static const double DPU_MRAM_BW_MBPS       = 7000000.0;  // This nbr doesn't matter because MRAM-WRAM BW is included in perfcounter.
static const bool COUNT_D2H_RESULTS_TRANSFER = false;  // true = include D2H result retrieval in timing model. 
                                                       // For now false, because DPU results are only cycles for simulation adn are not needed in real application
// Power (Watts)
static const double POWER_HOST_CPU_ACTIVE_W = 1.5;
static const double POWER_HOST_CPU_IDLE_W   = 0.1;
static const double POWER_UPMEM_DPU_W      = 0.15;
static const double POWER_UPMEM_DPU_IDLE_W = 0.025;
static const double nJ_per_byte            = 2;



// Defaults
static const int    DEFAULT_TARGET_ORDER    = 10;
static const int    DEFAULT_MRAM_PER_DPU_MB = 64;
static const int    DEFAULT_MAX_CONCURRENT  = 64;
static const double UNMOVABLE_PAGES_RATIO   = 0.000;

// DPU transfer bandwidth constants
static const double SERIAL_BW_MBPS             = 300.0;
static const double PARALLEL_BW_MBPS           = 2000.0;
static const double FIXED_TRANSFER_OVERHEAD_US = 48.0;
static const double SERIAL_PER_DPU_OVERHEAD_US = 5.0;
static const double PARALLEL_SETUP_US          = 8.0;
static const double LAUNCH_OVERHEAD_US         = 15.0;
static const double RETRIEVE_OVERHEAD_US       = 0.5;
static const double DPU_STATUS_POLL_US         = 0.2;
static const double POLL_INTERVAL_US           = 0.5;

// ============================================================
//  CORE DATA STRUCTURES
// ============================================================

struct PageDescriptor {
    int  order;
    int  head_index;
    bool is_free;
    bool is_movable;    
    bool is_head;
    bool is_tail;
    
};

struct SimResult {
    uint64_t cycles;
    uint64_t scan_cycles;
    uint64_t copy_cycles;
    double   energy_uj;
};

struct PageFormationEvent {
    int    dpu_id;
    double time_ms;
};

struct CompactionMetrics {
    uint64_t total_cycles;
    uint64_t total_scan_cycles;
    uint64_t total_stall_cycles;
    uint64_t min_total_cycles;
    double   total_energy_uj;
    int      total_pages_migrated;
    std::vector<PageFormationEvent> page_formation_times_ms;
    double   absolute_total_time_ms;
};

struct BlockTarget {
    int start_pfn;
    int cost;
};

struct CompactionAnalysis {
    bool   possible;
    int    total_viable_blocks;
    int    min_cost;
    int    max_cost;
    int    perfect_free_blocks;
    std::vector<BlockTarget> targets;
};

enum class DPUState   { IDLE, WORKING, EXHAUSTED };
enum class FragStyle  { RANDOM, CHECKERBOARD, CLUSTERED, HALF_AND_HALF };

// ============================================================
//  ASYNC DPU INFRASTRUCTURE
// ============================================================

enum class HostActionType { SCAN, LAUNCH, RETRIEVE, WAIT, POLL };

struct HostEvent {
    HostActionType action;
    int    dpu_id;
    double start_us;
    double end_us;
    int    items;
};

struct DPUEvent {
    int    batch_id;
    double launch_start_us;
    double hw_start_us;
    double hw_finish_us;
    double retrieve_done_us;
    int    pages_migrated;
};

// ============================================================
//  TRANSFER COST HELPERS 
// ============================================================

static inline double compute_wave_xfer_us(const std::vector<uint64_t>& bytes_per_dpu, bool use_parallel) {
    if (bytes_per_dpu.empty()) return 0.0;
    if (use_parallel) {
        uint64_t max_bytes = 0;
        for (uint64_t b : bytes_per_dpu)
            if (b > max_bytes) max_bytes = b;
        uint64_t total_padded = max_bytes * bytes_per_dpu.size();
        return PARALLEL_SETUP_US + (double)total_padded / PARALLEL_BW_MBPS;
    } else {
        double total_us = 0.0;
        for (uint64_t b : bytes_per_dpu) {
            total_us += SERIAL_PER_DPU_OVERHEAD_US;
            total_us += (double)b / SERIAL_BW_MBPS;
        }
        return total_us;
    }
}

static inline double compute_single_xfer_us(uint64_t bytes, bool use_parallel) {
    if (use_parallel) return PARALLEL_SETUP_US + (double)bytes / PARALLEL_BW_MBPS;
    else return SERIAL_PER_DPU_OVERHEAD_US + (double)bytes / SERIAL_BW_MBPS;
}

static inline double estimate_hw_exec_us(int pages) {
    return (double)pages * PAGE_SIZE * 2.0 / DPU_MRAM_BW_MBPS;
}

static inline double estimate_small_transfer_latency(int size_in_bytes, int nr_dpus, bool use_parallel) {
    if (nr_dpus < 1 || nr_dpus > 64) return 0.0;

    double scaling = 1;

    if (use_parallel) scaling += (nr_dpus - 1) * 0.3;

    double variable_time_us = (double)size_in_bytes / (SERIAL_BW_MBPS * scaling);
    
    double transfer_latency = FIXED_TRANSFER_OVERHEAD_US + variable_time_us;

    return transfer_latency;
}

#endif
