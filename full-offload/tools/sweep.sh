#!/usr/bin/env bash
# sweep.sh - parameter sweep for the report.
#
# Compares per-config:
#   - full-offload, mode=TARGET (with --target-precompute)
#   - full-offload, mode=COMPACT
#   - migration-offload, BATCH_SIZE in {32, 64, 128, 8192}
#     (8192 = 'infinite' batch for ZONE_MB=32, scan completes in one wave)
#
# Sweep grid (everything below sweeps over the cartesian product):
#   NR_DPUS    : 1 2 4 8 16 32
#   transfer   : parallel
#   fill ratio : 0.3 0.4 0.5 0.6 0.7
#   unmovable  : 0.0 0.002 0.005 0.010 0.020
#   fragpattern: rnd checkerboard clustered8 clustered16 clustered32
#   allocpattern: fixed0 fixed1 fixed2 fixed5
#
# Fixed: ZONE_MB=32, target_order=10, NR_TASKLETS=1.
# allocations_needed and max_concurrent (splitoffload) follow nr_dpus
# automatically (migration-offload sets them to nr_of_dpus internally).
#
# Run from inside the docker container, from full-offload/:
#     ./tools/sweep.sh
#
# Output: results/sweep_<TS>.csv  (one row per run, ready for pandas)
#         results/sweep_<TS>.log  (build logs + per-run summaries)
#
# To make sweeps faster and logs much smaller, change Verbosity::TRACE on
# line 115 of host/main.cpp to Verbosity::SUMMARY before running. The parser
# only reads the summary block, so any verbosity works.

set -uo pipefail
cd "$(dirname "$0")/.."

FULL_DIR="$(pwd)"
MIGRATION_DIR="$(cd ../migration-offload && pwd)"

TS=$(date +%Y%m%d_%H%M%S)
CSV="results/sweep_${TS}.csv"
LOG="results/sweep_${TS}.log"
mkdir -p results

# Header
echo 'variant,nr_dpus,transfer,fill,unmovable,frag_pattern,alloc_pattern,batch_size,target_order,cpu_time_ms,off_time_ms,cpu_pages,off_pages,cpu_blocks,off_blocks,cpu_energy_uj,off_energy_uj,speedup,energy_ratio,dpu_scan_us,dpu_copy_us,dpu_total_us,h2d_us,d2h_us,apply_us' > "$CSV"
: > "$LOG"

NR_DPUS_LIST=(1 2 4 8 16 32)
TRANSFERS=(parallel)
FILLS=(0.3 0.4 0.5 0.6 0.7)
UNMOVS=(0.0 0.002 0.005 0.010 0.020)
FRAG_PATTERNS=(rnd checkerboard clustered8 clustered16 clustered32)
ALLOC_PATTERNS=(fixed0 fixed1 fixed2 fixed5)
BATCH_SIZES=(32 64 128)        # wave-mode batch sizes; oneshot is a runtime variant on the BATCH_SIZE=128 build
TARGET_ORDER=10

# --------------------------------------------------------------
# Helpers

log() { echo "$*" | tee -a "$LOG"; }

build_full() {
    local dpus="$1"
    log "==== build full-offload  NR_DPUS=$dpus ZONE_MB=32 NR_TASKLETS=1 ===="
    ( cd "$FULL_DIR" && make clean && make NR_DPUS="$dpus" NR_TASKLETS=1 ZONE_MB=32 ) >>"$LOG" 2>&1 \
        || { log "    !! full-offload build failed"; return 1; }
}

build_migration() {
    local dpus="$1" batch="$2"
    log "==== build migration-offload  NR_DPUS=$dpus NR_TASKLETS=1 BATCH_SIZE=$batch ===="
    ( cd "$MIGRATION_DIR" && make clean && make NR_DPUS="$dpus" NR_TASKLETS=1 BATCH_SIZE="$batch" ) >>"$LOG" 2>&1 \
        || { log "    !! migration-offload build failed"; return 1; }
}

# parse_run logfile -> echoes csv tail (everything after the fixed prefix columns)
# CPU/DPU side-by-side metrics are scoped to the "COMPARISON RESULTS" block to
# avoid matching same-named lines in the per-function summaries above (e.g.
# full-offload's compact_dpu_fulloffload prints its own "Blocks formed : N / M" with
# a colon that breaks naive field extraction).
# The fo_* metrics (scan/copy/h2d/d2h) come from full-offload's compact_dpu_fulloffload
# summary block; they're full-offload only and stay empty for split runs.
parse_run() {
    local f="$1"
    local cmp; cmp=$(sed -n '/COMPARISON RESULTS/,$p' "$f")

    local cpu_time dpu_time cpu_pages dpu_pages cpu_e dpu_e cpu_blk dpu_blk
    local speedup eratio scan_us copy_us tot_us h2d_us d2h_us

    cpu_time=$(echo "$cmp" | awk '/\|  Total time/ {print $4; exit}')
    dpu_time=$(echo "$cmp" | awk '/\|  Total time/ {print $6; exit}')
    cpu_pages=$(echo "$cmp" | awk '/\|  Pages migrated/ {print $4; exit}')
    dpu_pages=$(echo "$cmp" | awk '/\|  Pages migrated/ {print $5; exit}')
    cpu_e=$(echo "$cmp" | awk '/\|  Energy /         {print $3; exit}')
    dpu_e=$(echo "$cmp" | awk '/\|  Energy /         {print $5; exit}')
    cpu_blk=$(echo "$cmp" | awk '/Blocks formed/ || /Allocations formed/ {printf "%s/%s", $4,$6; exit}')
    dpu_blk=$(echo "$cmp" | awk '/Blocks formed/ || /Allocations formed/ {printf "%s/%s", $7,$9; exit}')
    speedup=$(echo "$cmp" | awk '/DPU speedup over CPU/ {gsub("x","",$NF); print $NF; exit}')
    eratio=$(echo "$cmp"  | awk '/Energy efficiency/    {gsub("x","",$NF); print $NF; exit}')

    # Full-offload-only metrics: come from compact_dpu_fulloffload's own summary,
    # which sits BEFORE the comparison block, so search the full file.
    scan_us=$(awk '/\|    Scan \(Phase 0\)/ {print $(NF-1); exit}' "$f")
    copy_us=$(awk '/\|    Copy \(Phase 1\)/ {print $(NF-1); exit}' "$f")
    tot_us=$(awk  '/\|    Total active/     {print $(NF-1); exit}' "$f")
    h2d_us=$(awk  '/\|    H2D \(map/         {print $(NF-1); exit}' "$f")
    d2h_us=$(awk  '/\|    D2H \(res/         {print $(NF-1); exit}' "$f")
    apply_us=$(awk '/\|    Apply \(/ {print $(NF-1); exit}' "$f")

    printf '%s,%s,%s,%s,"%s","%s",%s,%s,%s,%s,%s,%s,%s,%s,%s,%s' \
        "${cpu_time:-}" "${dpu_time:-}" "${cpu_pages:-}" "${dpu_pages:-}" \
        "${cpu_blk:-}" "${dpu_blk:-}" "${cpu_e:-}" "${dpu_e:-}" \
        "${speedup:-}" "${eratio:-}" \
        "${scan_us:-}" "${copy_us:-}" "${tot_us:-}" "${h2d_us:-}" "${d2h_us:-}" \
        "${apply_us:-}"
}

# Run full-offload once, append a CSV row.
# Args: mode dpus transfer fill unmov frag_pattern alloc_pattern
run_full() {
    local mode="$1" dpus="$2" transfer="$3" fill="$4" unmov="$5" frag="$6" alloc="$7"
    local tmp="results/.tmp_run.log"
    local variant="fulloffload_${mode}"

    log "---- run $variant  dpus=$dpus  xfer=$transfer  fill=$fill  unmov=$unmov  frag=$frag  alloc=$alloc"

    ( cd "$FULL_DIR" && ./bin/host_code --order "$TARGET_ORDER" --fill "$fill" --unmovable "$unmov" --fragpattern "$frag" --allocpattern "$alloc" --transfer "$transfer" --compact-mode "$mode" --target-precompute ) > "$tmp" 2>&1 || true

    # Append summary block to the master log
    awk '/COMPARISON RESULTS/,/={5,}/' "$tmp" >> "$LOG"
    echo "" >> "$LOG"

    local tail; tail=$(parse_run "$tmp")
    printf '%s,%s,%s,%s,%s,%s,%s,,%s,%s\n' "$variant" "$dpus" "$transfer" "$fill" "$unmov" "$frag" "$alloc" "$TARGET_ORDER" "$tail" >> "$CSV"
}

# Run migration-offload once, append a CSV row.
# Args: dpus batch transfer fill unmov frag_pattern alloc_pattern batch_mode termination
#   batch_mode  = "wave" | "oneshot"          (dispatch axis)
#   termination = "target" | "fullcompact"    (stopping axis)
run_migration() {
    local dpus="$1" batch="$2" transfer="$3" fill="$4" unmov="$5" frag="$6" alloc="$7" bmode="$8" term="$9"
    local tmp="results/.tmp_run.log"

    # Variant naming:
    #   wave    + target      -> migoffload_b{N}
    #   wave    + fullcompact -> migoffload_b{N}_compact
    #   oneshot + target      -> migoffload_oneshot
    #   oneshot + fullcompact -> migoffload_oneshot_compact
    local variant
    if [[ "$bmode" == "oneshot" ]]; then
        variant="migoffload_oneshot"
    else
        variant="migoffload_b${batch}"
    fi
    if [[ "$term" != "target" ]]; then variant="${variant}_compact"; fi

    log "---- run $variant  dpus=$dpus  xfer=$transfer  fill=$fill  unmov=$unmov  frag=$frag  alloc=$alloc"

    ( cd "$MIGRATION_DIR" && ./bin/host_code --order "$TARGET_ORDER" --fill "$fill" --unmovable "$unmov" --fragpattern "$frag" --allocpattern "$alloc" --transfer "$transfer" --batch-mode "$bmode" --termination "$term" ) > "$tmp" 2>&1 || true

    awk '/COMPARISON RESULTS/,/={5,}/' "$tmp" >> "$LOG"
    echo "" >> "$LOG"

    # batch_size column: numeric only for wave runs; blank for oneshot (BATCH_SIZE is irrelevant)
    local batch_col="$batch"
    if [[ "$bmode" == "oneshot" ]]; then batch_col=""; fi

    local tail; tail=$(parse_run "$tmp")
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$variant" "$dpus" "$transfer" "$fill" "$unmov" "$frag" "$alloc" "$batch_col" "$TARGET_ORDER" "$tail" >> "$CSV"
}

# --------------------------------------------------------------
# Main loop

for dpus in "${NR_DPUS_LIST[@]}"; do

    # full-offload builds once per nr_dpus
    if build_full "$dpus"; then
        for transfer in "${TRANSFERS[@]}"; do
            for fill in "${FILLS[@]}"; do
                for unmov in "${UNMOVS[@]}"; do
                    for frag in "${FRAG_PATTERNS[@]}"; do
                        for alloc in "${ALLOC_PATTERNS[@]}"; do
                            run_full target  "$dpus" "$transfer" "$fill" "$unmov" "$frag" "$alloc"
                            run_full compact "$dpus" "$transfer" "$fill" "$unmov" "$frag" "$alloc"
                        done
                    done
                done
            done
        done
    fi

    # migration-offload wave variants: rebuild per BATCH_SIZE; for each build, run both terminations.
    for batch in "${BATCH_SIZES[@]}"; do
        if build_migration "$dpus" "$batch"; then
            for transfer in "${TRANSFERS[@]}"; do
                for fill in "${FILLS[@]}"; do
                    for unmov in "${UNMOVS[@]}"; do
                        for frag in "${FRAG_PATTERNS[@]}"; do
                            for alloc in "${ALLOC_PATTERNS[@]}"; do
                                run_migration "$dpus" "$batch" "$transfer" "$fill" "$unmov" "$frag" "$alloc" wave target
                                run_migration "$dpus" "$batch" "$transfer" "$fill" "$unmov" "$frag" "$alloc" wave fullcompact
                            done
                        done
                    done
                done
            done
        fi
    done

    # Oneshot variants: BATCH_SIZE is irrelevant; reuse the BATCH_SIZE=128 build.
    for transfer in "${TRANSFERS[@]}"; do
        for fill in "${FILLS[@]}"; do
            for unmov in "${UNMOVS[@]}"; do
                for frag in "${FRAG_PATTERNS[@]}"; do
                    for alloc in "${ALLOC_PATTERNS[@]}"; do
                        run_migration "$dpus" 128 "$transfer" "$fill" "$unmov" "$frag" "$alloc" oneshot target
                        run_migration "$dpus" 128 "$transfer" "$fill" "$unmov" "$frag" "$alloc" oneshot fullcompact
                    done
                done
            done
        done
    done
done

rm -f results/.tmp_run.log

echo
echo "Sweep done."
echo "  CSV: $CSV"
echo "  LOG: $LOG"
echo
echo "Quick look:"
column -t -s, "$CSV" | head -n 12
echo "..."
echo "Total rows: $(($(wc -l < "$CSV") - 1))"
