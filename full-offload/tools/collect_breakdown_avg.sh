#!/usr/bin/env bash
# collect_breakdown_avg.sh - run the wall-time decomposition for many seeds,
# emitting one CSV with a `seed` column.  Plot script then averages across seeds.
#
# Run INSIDE the container.
#
# Usage:
#   ./tools/collect_breakdown_avg.sh                  # default: 250 seeds (16 .. 265)
#   ./tools/collect_breakdown_avg.sh --seeds 50       # fewer seeds for a quick test
#   ./tools/collect_breakdown_avg.sh --seeds 100 --seed-base 1000
#   ./tools/collect_breakdown_avg.sh --resume         # skip rebuilds, append to existing CSV
#
# Output: results/breakdown_avg.csv  (same columns as collect_breakdown.sh + 'seed')
#         no per-run logs are kept (one fresh run overwrites the temp log) to
#         keep disk usage bounded.

set -uo pipefail
cd "$(dirname "$0")/.."

FULL_DIR="$(pwd)"
MIGRATION_DIR="$(cd ../migration-offload && pwd)"

mkdir -p results
CSV=results/breakdown_avg.csv
TMP_LOG=results/.breakdown_avg_tmp.log

# --------------------------- argument parsing ---------------------------
NUM_SEEDS=250
SEED_BASE=16
RESUME=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --seeds)     NUM_SEEDS="$2"; shift 2;;
        --seed-base) SEED_BASE="$2"; shift 2;;
        --resume)    RESUME=1; shift;;
        *) echo "unknown arg: $1"; exit 1;;
    esac
done

# --------------------------- configs (must match plot_breakdown.py) -----
declare -A CFG_FILL CFG_UNMOV CFG_FRAG CFG_ALLOC
CONFIGS=(defaults fixed5 clu16_f0 clu16_f5)
CFG_FILL[defaults]=0.5;   CFG_UNMOV[defaults]=0.0;   CFG_FRAG[defaults]=rnd;          CFG_ALLOC[defaults]=fixed0
CFG_FILL[fixed5]=0.5;     CFG_UNMOV[fixed5]=0.0;     CFG_FRAG[fixed5]=rnd;            CFG_ALLOC[fixed5]=fixed5
CFG_FILL[clu16_f0]=0.5;   CFG_UNMOV[clu16_f0]=0.0;   CFG_FRAG[clu16_f0]=clustered16;  CFG_ALLOC[clu16_f0]=fixed0
CFG_FILL[clu16_f5]=0.5;   CFG_UNMOV[clu16_f5]=0.0;   CFG_FRAG[clu16_f5]=clustered16;  CFG_ALLOC[clu16_f5]=fixed5

CPU_FREQ_GHZ=3

# --------------------------- helpers (same as collect_breakdown.sh) -----
if [[ "$RESUME" -ne 1 || ! -f "$CSV" ]]; then
    echo 'impl,config,seed,total_us,wall_us,cpu_scan_us,cpu_copy_us,mig_launch_us,mig_scan_us,mig_poll_us,mig_retrieve_us,mig_wait_us,mig_dpu_active_us,full_h2d_us,full_scan_us,full_copy_us,full_d2h_us,full_apply_us' > "$CSV"
fi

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
    local cfg="$1" bmode="$2" seed="$3" log="$4"
    ( cd "$MIGRATION_DIR" && ./bin/host_code \
        --order 10 \
        --fill         "${CFG_FILL[$cfg]}" \
        --unmovable    "${CFG_UNMOV[$cfg]}" \
        --fragpattern  "${CFG_FRAG[$cfg]}" \
        --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel \
        --batch-mode "$bmode" \
        --termination fullcompact \
        --seed "$seed" ) > "$log" 2>&1 || true
}

run_full() {
    local cfg="$1" mode="$2" seed="$3" log="$4"
    local extra=""
    [[ "$mode" == "TARGET" ]] && extra="--target-precompute"
    ( cd "$FULL_DIR" && ./bin/host_code \
        --order 10 \
        --fill         "${CFG_FILL[$cfg]}" \
        --unmovable    "${CFG_UNMOV[$cfg]}" \
        --fragpattern  "${CFG_FRAG[$cfg]}" \
        --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel \
        --compact-mode "$mode" \
        --seed "$seed" $extra ) > "$log" 2>&1 || true
}

parse_cpu_scan_cyc() {
    grep -m1 '\[Done\]' "$1" | grep -oE 'scan=[0-9]+' | head -1 | sed -E 's/scan=([0-9]+)/\1/'
}
parse_cpu_copy_cyc() {
    grep -m1 '\[Done\]' "$1" | grep -oE 'copy=[0-9]+' | head -1 | sed -E 's/copy=([0-9]+)/\1/'
}
parse_mig() {
    grep -m1 -E "\|[[:space:]]+$2[[:space:]]+:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*$2[[:space:]]+:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}
parse_full() {
    grep -m1 -E "\|[[:space:]]+$2.*:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}
parse_mig_dpu_active() {
    grep -E "\|[[:space:]]+DPU [0-9]+:[[:space:]]+[0-9.]+[[:space:]]+us active" "$1" \
        | sed -E "s/.*:[[:space:]]+([0-9.]+)[[:space:]]+us active.*/\1/" \
        | awk 'BEGIN { t = 0 } { t += $1 } END { printf "%.3f", t }'
}
parse_mig_wall_us() {
    grep -m1 -E "Total wall time" "$1" \
        | sed -E 's/.*Total wall time[[:space:]]+:[[:space:]]+([0-9.]+)[[:space:]]+ms.*/\1/' \
        | awk '{ printf "%.3f", $1 * 1000.0 }'
}
parse_full_wall_us() {
    grep -m1 -E "\|[[:space:]]+Total time[[:space:]]" "$1" \
        | sed -E 's/.*Total time[[:space:]]+([0-9.]+)[[:space:]]+ms[[:space:]]+([0-9.]+)[[:space:]]+ms.*/\2/' \
        | awk '{ printf "%.3f", $1 * 1000.0 }'
}
cyc_to_us() {
    local cyc="$1"
    [[ -z "$cyc" ]] && { echo ""; return; }
    awk -v c="$cyc" -v f="$CPU_FREQ_GHZ" 'BEGIN { printf "%.3f", c / (f * 1000.0) }'
}
sum_us() {
    awk -v s="$*" 'BEGIN {
        n = split(s, a, ",");
        t = 0;
        for (i = 1; i <= n; i++) if (a[i] != "") t += a[i];
        printf "%.3f", t
    }'
}

# emit_row impl config seed total wall cpu_s cpu_c m_l m_s m_p m_r m_w m_d f_h f_s f_c f_d f_a
emit_row() {
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$@" >> "$CSV"
}

# --------------------------- main loop ----------------------------------
#
# Builds are expensive. We invert the loop order:
#   for each build variant:
#       build once
#       for each seed:
#           for each config:
#               run, parse, emit
#
# Total builds: 3 (migration-offload b=32, migration-offload b=128, full-offload). Total runs per seed:
#   3 + 2 (full-offload TARGET + COMPACT) = 5 runs per config x 4 configs = 20.
# With 250 seeds that's 5000 runs.

last_seed=$(( SEED_BASE + NUM_SEEDS - 1 ))
echo "Running seeds $SEED_BASE .. $last_seed  ($NUM_SEEDS seeds, 4 configs, 5 runs/seed/config)"
echo

# ---- migration-offload b=32 ----------------------------------------------------
build_migration 32
for seed in $(seq "$SEED_BASE" "$last_seed"); do
    echo "  [mig b=32] seed=$seed"
    for cfg in "${CONFIGS[@]}"; do
        run_migration "$cfg" wave "$seed" "$TMP_LOG"
        m_l=$(parse_mig "$TMP_LOG" Launch)
        m_s=$(parse_mig "$TMP_LOG" Scan)
        m_p=$(parse_mig "$TMP_LOG" Poll)
        m_r=$(parse_mig "$TMP_LOG" Retrieve)
        m_w=$(parse_mig "$TMP_LOG" Wait)
        m_d=$(parse_mig_dpu_active "$TMP_LOG")
        wall=$(parse_mig_wall_us "$TMP_LOG")
        tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
        emit_row mig_b32 "$cfg" "$seed" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""
    done
done

# ---- migration-offload b=128 (and oneshot which reuses this build) -------------
build_migration 128
for seed in $(seq "$SEED_BASE" "$last_seed"); do
    echo "  [mig b=128 / oneshot] seed=$seed"
    for cfg in "${CONFIGS[@]}"; do
        run_migration "$cfg" wave "$seed" "$TMP_LOG"
        m_l=$(parse_mig "$TMP_LOG" Launch)
        m_s=$(parse_mig "$TMP_LOG" Scan)
        m_p=$(parse_mig "$TMP_LOG" Poll)
        m_r=$(parse_mig "$TMP_LOG" Retrieve)
        m_w=$(parse_mig "$TMP_LOG" Wait)
        m_d=$(parse_mig_dpu_active "$TMP_LOG")
        wall=$(parse_mig_wall_us "$TMP_LOG")
        tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
        emit_row mig_b128 "$cfg" "$seed" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""

        run_migration "$cfg" oneshot "$seed" "$TMP_LOG"
        m_l=$(parse_mig "$TMP_LOG" Launch)
        m_s=$(parse_mig "$TMP_LOG" Scan)
        m_p=$(parse_mig "$TMP_LOG" Poll)
        m_r=$(parse_mig "$TMP_LOG" Retrieve)
        m_w=$(parse_mig "$TMP_LOG" Wait)
        m_d=$(parse_mig_dpu_active "$TMP_LOG")
        wall=$(parse_mig_wall_us "$TMP_LOG")
        tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
        emit_row mig_oneshot "$cfg" "$seed" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""
    done
done

# ---- full-offload ------------------------------------------------
build_full
for seed in $(seq "$SEED_BASE" "$last_seed"); do
    echo "  [full-offload] seed=$seed"
    for cfg in "${CONFIGS[@]}"; do
        for mode in TARGET COMPACT; do
            impl=$([[ "$mode" == "TARGET" ]] && echo full_target || echo full_compact)
            run_full "$cfg" "$mode" "$seed" "$TMP_LOG"
            f_h=$(parse_full "$TMP_LOG" 'H2D \(map')
            f_s=$(parse_full "$TMP_LOG" 'Scan \(Phase 0\)')
            f_c=$(parse_full "$TMP_LOG" 'Copy \(Phase 1\)')
            f_d=$(parse_full "$TMP_LOG" 'D2H \(res')
            f_a=$(parse_full "$TMP_LOG" 'Apply \(')
            wall=$(parse_full_wall_us "$TMP_LOG")
            tot=$(sum_us "$f_h,$f_s,$f_c,$f_d,$f_a")
            emit_row "$impl" "$cfg" "$seed" "$tot" "$wall" "" "" "" "" "" "" "" "" "$f_h" "$f_s" "$f_c" "$f_d" "$f_a"

            if [[ "$mode" == "COMPACT" ]]; then
                cs_cyc=$(parse_cpu_scan_cyc "$TMP_LOG")
                cc_cyc=$(parse_cpu_copy_cyc "$TMP_LOG")
                cs_us=$(cyc_to_us "$cs_cyc")
                cc_us=$(cyc_to_us "$cc_cyc")
                tot_cpu=$(sum_us "$cs_us,$cc_us")
                emit_row cpu "$cfg" "$seed" "$tot_cpu" "$tot_cpu" "$cs_us" "$cc_us" "" "" "" "" "" "" "" "" "" "" ""
            fi
        done
    done
done

rm -f "$TMP_LOG"

echo
echo "Done."
echo "  CSV: $CSV"
echo
echo "Now run outside the container:"
echo "  python3 tools/plot_breakdown_avg.py $CSV"
