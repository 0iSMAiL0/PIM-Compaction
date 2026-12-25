#!/usr/bin/env bash
# collect_breakdown.sh - gather wall-time decomposition data for each
# implementation across three fixed configs.  Run this INSIDE the container.
#
# Output: results/breakdown.csv  (columns documented below)
#
# Configs:
#   defaults    fill=0.5 unmov=0.0 frag=rnd          alloc=fixed0
#   fixed5      fill=0.5 unmov=0.0 frag=rnd          alloc=fixed5
#   clu16_f5    fill=0.5 unmov=0.0 frag=clustered16  alloc=fixed5
#
# Implementations:
#   cpu              (CPU baseline; numbers come from any migration-offload run's "[Done]" line)
#   mig_b32          migration-offload wave   BATCH_SIZE=32  --termination target
#   mig_b128         migration-offload wave   BATCH_SIZE=128 --termination target
#   mig_oneshot      migration-offload oneshot (reuses BATCH_SIZE=128 build)
#   full_target      full-offload  --compact-mode TARGET --target-precompute
#   full_compact     full-offload  --compact-mode COMPACT
#
# CSV columns:
#   impl, config, total_us,
#   cpu_scan_us, cpu_copy_us,           (CPU baseline only; blank elsewhere)
#   mig_launch_us, mig_scan_us, mig_poll_us, mig_retrieve_us, mig_wait_us,
#   full_h2d_us, full_scan_us, full_copy_us, full_d2h_us, full_apply_us

set -uo pipefail
cd "$(dirname "$0")/.."

FULL_DIR="$(pwd)"
MIGRATION_DIR="$(cd ../migration-offload && pwd)"

mkdir -p results
CSV=results/breakdown.csv
LOGDIR=results/breakdown_logs
mkdir -p "$LOGDIR"

echo 'impl,config,total_us,wall_us,cpu_scan_us,cpu_copy_us,mig_launch_us,mig_scan_us,mig_poll_us,mig_retrieve_us,mig_wait_us,mig_dpu_active_us,full_h2d_us,full_scan_us,full_copy_us,full_d2h_us,full_apply_us' > "$CSV"

CPU_FREQ_GHZ=3

# Config name -> args
declare -A CFG_FILL CFG_UNMOV CFG_FRAG CFG_ALLOC
CONFIGS=(defaults fixed5 clu16_f0 clu16_f5)
CFG_FILL[defaults]=0.5;   CFG_UNMOV[defaults]=0.0;   CFG_FRAG[defaults]=rnd;          CFG_ALLOC[defaults]=fixed0
CFG_FILL[fixed5]=0.5;     CFG_UNMOV[fixed5]=0.0;     CFG_FRAG[fixed5]=rnd;            CFG_ALLOC[fixed5]=fixed5
CFG_FILL[clu16_f0]=0.5;   CFG_UNMOV[clu16_f0]=0.0;   CFG_FRAG[clu16_f0]=clustered16;  CFG_ALLOC[clu16_f0]=fixed0
CFG_FILL[clu16_f5]=0.5;   CFG_UNMOV[clu16_f5]=0.0;   CFG_FRAG[clu16_f5]=clustered16;  CFG_ALLOC[clu16_f5]=fixed5

# --------------------------------------------------------------------------
build_migration() {
    local batch="$1"
    echo "    building migration-offload BATCH_SIZE=$batch ..."
    ( cd "$MIGRATION_DIR" && make clean && make NR_DPUS=1 NR_TASKLETS=1 ZONE_MB=32 BATCH_SIZE="$batch" ) >/dev/null
}

build_full() {
    echo "    building full-offload ..."
    ( cd "$FULL_DIR" && make clean && make NR_DPUS=1 NR_TASKLETS=1 ZONE_MB=32 ) >/dev/null
}

run_migration() {
    local cfg="$1" bmode="$2" log="$3"
    ( cd "$MIGRATION_DIR" && ./bin/host_code \
        --order 10 \
        --fill         "${CFG_FILL[$cfg]}" \
        --unmovable    "${CFG_UNMOV[$cfg]}" \
        --fragpattern  "${CFG_FRAG[$cfg]}" \
        --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel \
        --batch-mode "$bmode" \
        --termination fullcompact ) > "$log" 2>&1 || true
}

run_full() {
    local cfg="$1" mode="$2" log="$3"
    local extra=""
    [[ "$mode" == "TARGET" ]] && extra="--target-precompute"
    ( cd "$FULL_DIR" && ./bin/host_code \
        --order 10 \
        --fill         "${CFG_FILL[$cfg]}" \
        --unmovable    "${CFG_UNMOV[$cfg]}" \
        --fragpattern  "${CFG_FRAG[$cfg]}" \
        --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel \
        --compact-mode "$mode" $extra ) > "$log" 2>&1 || true
}

# --------------------------------------------------------------------------
# Parsers (POSIX awk: no 3-arg match, no gensub) - each prints a single number or empty.
# Strategy: grep + sed instead of awk-only regex captures.
parse_cpu_scan_cyc() {
    grep -m1 '\[Done\]' "$1" | grep -oE 'scan=[0-9]+' | head -1 | sed -E 's/scan=([0-9]+)/\1/'
}
parse_cpu_copy_cyc() {
    grep -m1 '\[Done\]' "$1" | grep -oE 'copy=[0-9]+' | head -1 | sed -E 's/copy=([0-9]+)/\1/'
}

parse_mig() {
    # $1 log, $2 field (Launch|Scan|Poll|Retrieve|Wait)
    grep -m1 -E "\|[[:space:]]+$2[[:space:]]+:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*$2[[:space:]]+:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}

parse_full() {
    # $1 log, $2 unescaped pattern fragment (e.g. 'H2D \(map')
    grep -m1 -E "\|[[:space:]]+$2.*:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}

# Sum DPU active times across all DPUs in a migration-offload log:
#   "  |    DPU 0: 34.68 us active  (4.0%)"
parse_mig_dpu_active() {
    grep -E "\|[[:space:]]+DPU [0-9]+:[[:space:]]+[0-9.]+[[:space:]]+us active" "$1" \
        | sed -E "s/.*:[[:space:]]+([0-9.]+)[[:space:]]+us active.*/\1/" \
        | awk 'BEGIN { t = 0 } { t += $1 } END { printf "%.3f", t }'
}

# Total wall time in us (migration-offload prints "Total wall time : 0.867 ms")
parse_mig_wall_us() {
    grep -m1 -E "Total wall time" "$1" \
        | sed -E 's/.*Total wall time[[:space:]]+:[[:space:]]+([0-9.]+)[[:space:]]+ms.*/\1/' \
        | awk '{ printf "%.3f", $1 * 1000.0 }'
}

# Full-offload wall time in us (from compare.cpp's "Total time")
# but easier: take "Simulated time" of DPU side. Look for the second
# "Simulated time" line or the DPU side's "Total time" in compare table.
parse_full_wall_us() {
    grep -m1 -E "\|[[:space:]]+Total time[[:space:]]" "$1" \
        | sed -E 's/.*Total time[[:space:]]+([0-9.]+)[[:space:]]+ms[[:space:]]+([0-9.]+)[[:space:]]+ms.*/\2/' \
        | awk '{ printf "%.3f", $1 * 1000.0 }'
}

# Helper: cycles -> us via CPU_FREQ_GHZ (integer GHz)
cyc_to_us() {
    local cyc="$1"
    [[ -z "$cyc" ]] && { echo ""; return; }
    awk -v c="$cyc" -v f="$CPU_FREQ_GHZ" 'BEGIN { printf "%.3f", c / (f * 1000.0) }'
}

# Sum a comma-separated list of numbers (blanks treated as 0)
sum_us() {
    awk -v s="$*" 'BEGIN {
        n = split(s, a, ",");
        t = 0;
        for (i = 1; i <= n; i++) if (a[i] != "") t += a[i];
        printf "%.3f", t
    }'
}

emit_row() {
    # 17 fields: impl,config,total_us,wall_us, cpu_*, mig_* (incl dpu_active), full_*
    local impl="$1" cfg="$2"
    local total="$3" wall="$4"
    local cpu_s="$5" cpu_c="$6"
    local m_l="$7" m_s="$8" m_p="$9" m_r="${10}" m_w="${11}" m_d="${12}"
    local f_h="${13}" f_s="${14}" f_c="${15}" f_d="${16}" f_a="${17}"
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$impl" "$cfg" "$total" "$wall" \
        "$cpu_s" "$cpu_c" \
        "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" \
        "$f_h" "$f_s" "$f_c" "$f_d" "$f_a" >> "$CSV"
}

# --------------------------------------------------------------------------
# Main loop
# For each migration-offload batch-size build, we run all three configs back-to-back to
# amortise build cost. Same for full-offload.

# ---- migration-offload b=32 -----------------------------------------------------
# (mig runs use --termination fullcompact so they are directly comparable to
#  CPU baseline / full_compact instead of stopping after the first target block.)
build_migration 32
for cfg in "${CONFIGS[@]}"; do
    log="$LOGDIR/mig_b32_${cfg}.log"
    echo "  running mig_b32 / $cfg ..."
    run_migration "$cfg" wave "$log"

    m_l=$(parse_mig "$log" Launch)
    m_s=$(parse_mig "$log" Scan)
    m_p=$(parse_mig "$log" Poll)
    m_r=$(parse_mig "$log" Retrieve)
    m_w=$(parse_mig "$log" Wait)
    m_d=$(parse_mig_dpu_active "$log")
    wall=$(parse_mig_wall_us "$log")
    tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
    emit_row mig_b32 "$cfg" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""
done

# ---- migration-offload b=128 (target & oneshot reuse this build) ---------------
build_migration 128
for cfg in "${CONFIGS[@]}"; do
    log="$LOGDIR/mig_b128_${cfg}.log"
    echo "  running mig_b128 / $cfg ..."
    run_migration "$cfg" wave "$log"
    m_l=$(parse_mig "$log" Launch)
    m_s=$(parse_mig "$log" Scan)
    m_p=$(parse_mig "$log" Poll)
    m_r=$(parse_mig "$log" Retrieve)
    m_w=$(parse_mig "$log" Wait)
    m_d=$(parse_mig_dpu_active "$log")
    wall=$(parse_mig_wall_us "$log")
    tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
    emit_row mig_b128 "$cfg" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""

    log="$LOGDIR/mig_oneshot_${cfg}.log"
    echo "  running mig_oneshot / $cfg ..."
    run_migration "$cfg" oneshot "$log"
    m_l=$(parse_mig "$log" Launch)
    m_s=$(parse_mig "$log" Scan)
    m_p=$(parse_mig "$log" Poll)
    m_r=$(parse_mig "$log" Retrieve)
    m_w=$(parse_mig "$log" Wait)
    m_d=$(parse_mig_dpu_active "$log")
    wall=$(parse_mig_wall_us "$log")
    tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
    emit_row mig_oneshot "$cfg" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""
done

# ---- full-offload (only COMPACT mode is shown in the figure) -----
# We still run TARGET for completeness so the CSV is self-contained.
build_full
for cfg in "${CONFIGS[@]}"; do
    for mode in TARGET COMPACT; do
        impl=$([[ "$mode" == "TARGET" ]] && echo full_target || echo full_compact)
        log="$LOGDIR/${impl}_${cfg}.log"
        echo "  running $impl / $cfg ..."
        run_full "$cfg" "$mode" "$log"

        f_h=$(parse_full "$log" 'H2D \(map')
        f_s=$(parse_full "$log" 'Scan \(Phase 0\)')
        f_c=$(parse_full "$log" 'Copy \(Phase 1\)')
        f_d=$(parse_full "$log" 'D2H \(res')
        f_a=$(parse_full "$log" 'Apply \(')
        wall=$(parse_full_wall_us "$log")
        tot=$(sum_us "$f_h,$f_s,$f_c,$f_d,$f_a")
        emit_row "$impl" "$cfg" "$tot" "$wall" "" "" "" "" "" "" "" "" "$f_h" "$f_s" "$f_c" "$f_d" "$f_a"

        # The COMPACT-mode run is also the source of the CPU baseline number,
        # because it runs the CPU full-compaction path (compact_cpu_fulloffload).
        if [[ "$mode" == "COMPACT" ]]; then
            cs_cyc=$(parse_cpu_scan_cyc "$log")
            cc_cyc=$(parse_cpu_copy_cyc "$log")
            cs_us=$(cyc_to_us "$cs_cyc")
            cc_us=$(cyc_to_us "$cc_cyc")
            tot_cpu=$(sum_us "$cs_us,$cc_us")
            emit_row cpu "$cfg" "$tot_cpu" "$tot_cpu" "$cs_us" "$cc_us" "" "" "" "" "" "" "" "" "" "" ""
        fi
    done
done

echo
echo "Done."
echo "  CSV : $CSV"
echo "  logs: $LOGDIR/"
echo
echo "Now copy $CSV out of the container and run:"
echo "  python3 tools/plot_breakdown.py $CSV"
