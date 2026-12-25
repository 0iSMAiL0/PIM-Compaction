#!/usr/bin/env bash
# collect_speedup_avg.sh - sweep variants x nr_dpus x seeds for the two
# speedup figures (fullcompact termination), then average over seeds.
#
# Outputs a sweep-style CSV with a 'seed' column.  Run INSIDE the container.
#
# Usage:
#   ./tools/collect_speedup_avg.sh                        # 250 seeds
#   ./tools/collect_speedup_avg.sh --seeds 25             # quick test
#   ./tools/collect_speedup_avg.sh --seeds 250 --no-build # reuse existing binaries
#
# Two figures are produced from this CSV by plot_speedup_avg.py:
#   fig_modes_fullcompact_avg.png   - 1 DPU bar chart of all 5 modes
#   fig_dpus_fullcompact_avg.png    - speedup vs nr_dpus, 3 variants
#
# Slice fixed for both figures: fill=0.5, unmovable=0.0, frag=rnd,
#                               alloc=fixed0, target_order=10, parallel.

set -uo pipefail
cd "$(dirname "$0")/.."

FULL_DIR="$(pwd)"
MIGRATION_DIR="$(cd ../migration-offload && pwd)"

mkdir -p results
CSV=results/speedup_avg.csv
TMP_LOG=results/.speedup_avg_tmp.log

# --------------------------- args ---------------------------------------
NUM_SEEDS=250
SEED_BASE=16
DO_BUILD=1
while [[ $# -gt 0 ]]; do
    case "$1" in
        --seeds)     NUM_SEEDS="$2"; shift 2;;
        --seed-base) SEED_BASE="$2"; shift 2;;
        --no-build)  DO_BUILD=0; shift;;
        *) echo "unknown arg: $1"; exit 1;;
    esac
done

# --------------------------- sweep grid ---------------------------------
# Figure 1 needs 1 DPU only, all 5 variants
# Figure 2 needs 6 dpu counts, 3 variants (mig_b32, mig_oneshot, full_compact)
NR_DPUS_LIST=(1 2 4 8 16 32)

# Fixed parameters for both figures
FILL=0.5
UNMOV=0.0
FRAG=rnd
ALLOC=fixed0
ORDER=10

last_seed=$(( SEED_BASE + NUM_SEEDS - 1 ))

echo "Sweep: nr_dpus={${NR_DPUS_LIST[*]}}  seeds=${SEED_BASE}..${last_seed} (${NUM_SEEDS}) "
echo "       fill=$FILL unmov=$UNMOV frag=$FRAG alloc=$ALLOC order=$ORDER  parallel  fullcompact"
echo

echo 'variant,nr_dpus,seed,cpu_time_ms,off_time_ms,cpu_pages,off_pages,cpu_blocks,off_blocks,speedup' > "$CSV"

# --------------------------- helpers ------------------------------------
build_migration() {
    local dpus="$1" batch="$2"
    [[ $DO_BUILD -eq 0 ]] && return
    echo "    building migration-offload NR_DPUS=$dpus BATCH_SIZE=$batch ..."
    ( cd "$MIGRATION_DIR" && make clean && make NR_DPUS="$dpus" NR_TASKLETS=1 ZONE_MB=32 BATCH_SIZE="$batch" ) >/dev/null
}

build_full() {
    local dpus="$1"
    [[ $DO_BUILD -eq 0 ]] && return
    echo "    building full-offload NR_DPUS=$dpus ..."
    ( cd "$FULL_DIR" && make clean && make NR_DPUS="$dpus" NR_TASKLETS=1 ZONE_MB=32 ) >/dev/null
}

run_migration() {
    local seed="$1" bmode="$2" log="$3"
    ( cd "$MIGRATION_DIR" && ./bin/host_code \
        --order "$ORDER" --fill "$FILL" --unmovable "$UNMOV" \
        --fragpattern "$FRAG" --allocpattern "$ALLOC" \
        --transfer parallel --batch-mode "$bmode" --termination fullcompact \
        --seed "$seed" ) > "$log" 2>&1 || true
}

run_full() {
    local seed="$1" log="$2"
    ( cd "$FULL_DIR" && ./bin/host_code \
        --order "$ORDER" --fill "$FILL" --unmovable "$UNMOV" \
        --fragpattern "$FRAG" --allocpattern "$ALLOC" \
        --transfer parallel --compact-mode COMPACT \
        --seed "$seed" ) > "$log" 2>&1 || true
}

# Parses the "COMPARISON RESULTS" table.
# Same field layout as sweep.sh's parse_run.
parse_metric() {
    # $1 log, $2 substring to match (e.g. "Total time"), $3 field number for CPU, $4 for DPU
    local log="$1" needle="$2" cf="$3" df="$4"
    awk -v needle="$needle" -v cf="$cf" -v df="$df" '
        /COMPARISON RESULTS/ { inblk = 1; next }
        inblk && index($0, needle) > 0 { print $cf "|" $df; exit }
    ' "$log"
}

parse_speedup() {
    awk '/COMPARISON RESULTS/ { inblk = 1 }
         inblk && /DPU speedup over CPU/ { gsub("x", "", $NF); print $NF; exit }' "$1"
}

emit() {
    # variant nr_dpus seed cpu_time off_time cpu_pages off_pages cpu_blk off_blk speedup
    printf '%s,%s,%s,%s,%s,%s,%s,"%s","%s",%s\n' "$@" >> "$CSV"
}

# Run one (variant, nr_dpus, seed) and append a CSV row.
record_migration() {
    local variant="$1" dpus="$2" seed="$3" bmode="$4"
    run_migration "$seed" "$bmode" "$TMP_LOG"

    local tm; tm=$(parse_metric "$TMP_LOG" "Total time" 4 6)
    local pm; pm=$(parse_metric "$TMP_LOG" "Pages migrated" 4 5)
    local bk; bk=$(awk '/COMPARISON RESULTS/ { inblk = 1 }
                        inblk && (/Blocks formed/ || /Allocations formed/) {
                            printf "%s/%s|%s/%s", $4, $6, $7, $9; exit }' "$TMP_LOG")
    local sp; sp=$(parse_speedup "$TMP_LOG")

    local cpu_t="${tm%%|*}" off_t="${tm##*|}"
    local cpu_p="${pm%%|*}" off_p="${pm##*|}"
    local cpu_b="${bk%%|*}" off_b="${bk##*|}"
    emit "$variant" "$dpus" "$seed" "${cpu_t:-}" "${off_t:-}" \
         "${cpu_p:-}" "${off_p:-}" "${cpu_b:-}" "${off_b:-}" "${sp:-}"
}

record_full() {
    local dpus="$1" seed="$2"
    run_full "$seed" "$TMP_LOG"

    local tm; tm=$(parse_metric "$TMP_LOG" "Total time" 4 6)
    local pm; pm=$(parse_metric "$TMP_LOG" "Pages migrated" 4 5)
    local bk; bk=$(awk '/COMPARISON RESULTS/ { inblk = 1 }
                        inblk && (/Blocks formed/ || /Allocations formed/) {
                            printf "%s/%s|%s/%s", $4, $6, $7, $9; exit }' "$TMP_LOG")
    local sp; sp=$(parse_speedup "$TMP_LOG")

    local cpu_t="${tm%%|*}" off_t="${tm##*|}"
    local cpu_p="${pm%%|*}" off_p="${pm##*|}"
    local cpu_b="${bk%%|*}" off_b="${bk##*|}"
    emit fulloffload_compact "$dpus" "$seed" "${cpu_t:-}" "${off_t:-}" \
         "${cpu_p:-}" "${off_p:-}" "${cpu_b:-}" "${off_b:-}" "${sp:-}"
}

# --------------------------- main ---------------------------------------
# For each nr_dpus we need 3 migration-offload builds (b=32, 64, 128) and 1 full-offload build.
# At nr_dpus=1 we also need b=64 because Figure 1 includes mig b=64.

for dpus in "${NR_DPUS_LIST[@]}"; do
    echo "==== NR_DPUS=$dpus ===="

    # ---- migration-offload b=32 ----
    build_migration "$dpus" 32
    for seed in $(seq "$SEED_BASE" "$last_seed"); do
        record_migration migoffload_b32_compact "$dpus" "$seed" wave
    done
    echo "  migration-offload b=32 done"

    # ---- migration-offload b=64 (figure 1 only, nr_dpus=1) ----
    if [[ "$dpus" -eq 1 ]]; then
        build_migration "$dpus" 64
        for seed in $(seq "$SEED_BASE" "$last_seed"); do
            record_migration migoffload_b64_compact "$dpus" "$seed" wave
        done
        echo "  migration-offload b=64 done"
    fi

    # ---- migration-offload b=128 + oneshot ----
    build_migration "$dpus" 128
    for seed in $(seq "$SEED_BASE" "$last_seed"); do
        # b=128 needed only for Figure 1 (nr_dpus=1); skip otherwise to save time
        if [[ "$dpus" -eq 1 ]]; then
            record_migration migoffload_b128_compact "$dpus" "$seed" wave
        fi
        record_migration migoffload_oneshot_compact "$dpus" "$seed" oneshot
    done
    echo "  migration-offload b=128 + oneshot done"

    # ---- full-offload, COMPACT ----
    build_full "$dpus"
    for seed in $(seq "$SEED_BASE" "$last_seed"); do
        record_full "$dpus" "$seed"
    done
    echo "  full-offload compact done"
done

rm -f "$TMP_LOG"

echo
echo "Done."
echo "  CSV: $CSV"
echo
echo "Now run outside the container:"
echo "  python3 tools/plot_speedup_avg.py $CSV"
