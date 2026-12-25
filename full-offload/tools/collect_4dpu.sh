#!/usr/bin/env bash
# collect_4dpu.sh - speedup + time-breakdown data at NR_DPUS=4, for the four
# fixed configs.  Run INSIDE the container.
#
#   rnd configs  (defaults, fixed5) : repeated over N seeds, averaged later.
#   clu16 configs (clu16_f0, clu16_f5): run ONCE (clustered layout is
#                                       deterministic, so seed variation is
#                                       negligible).
#
# Seed model (matches host_code: --seed S => DPUs use S, S+1, S+2, S+3):
#   rnd trial k uses --seed (SEED_BASE + 4*k)  -> non-overlapping DPU seeds.
#   clu16        uses --seed SEED_BASE         -> single run.
#
# Usage:
#   ./tools/collect_4dpu.sh                 # 250 seeds for rnd configs
#   ./tools/collect_4dpu.sh --seeds 25      # quick test
#   ./tools/collect_4dpu.sh --no-build      # reuse existing NR_DPUS=4 binaries
#
# Outputs (both carry a 'seed' column; clu16 rows appear once with seed=base):
#   results/breakdown_4dpu.csv   (same columns as breakdown_avg.csv)
#   results/speedup_4dpu.csv     (same columns as speedup_avg.csv)

set -uo pipefail
cd "$(dirname "$0")/.."

FULL_DIR="$(pwd)"
MIGRATION_DIR="$(cd ../migration-offload && pwd)"

mkdir -p results
BREAKDOWN_CSV=results/breakdown_4dpu.csv
SPEEDUP_CSV=results/speedup_4dpu.csv
TMP_LOG=results/.4dpu_tmp.log

NR_DPUS=4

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

# --------------------------- configs ------------------------------------
declare -A CFG_FILL CFG_UNMOV CFG_FRAG CFG_ALLOC CFG_REPEAT
# CFG_REPEAT=1 => average over seeds; CFG_REPEAT=0 => single run.
RND_CONFIGS=(defaults fixed5)
CLU_CONFIGS=(clu16_f0 clu16_f5)

CFG_FILL[defaults]=0.5;  CFG_UNMOV[defaults]=0.0;  CFG_FRAG[defaults]=rnd;         CFG_ALLOC[defaults]=fixed0; CFG_REPEAT[defaults]=1
CFG_FILL[fixed5]=0.5;    CFG_UNMOV[fixed5]=0.0;    CFG_FRAG[fixed5]=rnd;           CFG_ALLOC[fixed5]=fixed5;   CFG_REPEAT[fixed5]=1
CFG_FILL[clu16_f0]=0.5;  CFG_UNMOV[clu16_f0]=0.0;  CFG_FRAG[clu16_f0]=clustered16; CFG_ALLOC[clu16_f0]=fixed0; CFG_REPEAT[clu16_f0]=0
CFG_FILL[clu16_f5]=0.5;  CFG_UNMOV[clu16_f5]=0.0;  CFG_FRAG[clu16_f5]=clustered16; CFG_ALLOC[clu16_f5]=fixed5; CFG_REPEAT[clu16_f5]=0

CPU_FREQ_GHZ=3
ORDER=10

echo 'impl,config,seed,total_us,wall_us,cpu_scan_us,cpu_copy_us,mig_launch_us,mig_scan_us,mig_poll_us,mig_retrieve_us,mig_wait_us,mig_dpu_active_us,full_h2d_us,full_scan_us,full_copy_us,full_d2h_us,full_apply_us' > "$BREAKDOWN_CSV"
echo 'variant,nr_dpus,seed,cpu_time_ms,off_time_ms,cpu_pages,off_pages,cpu_blocks,off_blocks,speedup' > "$SPEEDUP_CSV"

# --------------------------- build helpers ------------------------------
build_migration() {
    local batch="$1"
    [[ $DO_BUILD -eq 0 ]] && return
    echo "    building migration-offload NR_DPUS=$NR_DPUS BATCH_SIZE=$batch ..."
    ( cd "$MIGRATION_DIR" && make clean && make NR_DPUS="$NR_DPUS" NR_TASKLETS=1 ZONE_MB=32 BATCH_SIZE="$batch" ) >/dev/null
}
build_full() {
    [[ $DO_BUILD -eq 0 ]] && return
    echo "    building full-offload NR_DPUS=$NR_DPUS ..."
    ( cd "$FULL_DIR" && make clean && make NR_DPUS="$NR_DPUS" NR_TASKLETS=1 ZONE_MB=32 ) >/dev/null
}

run_migration() {
    local cfg="$1" bmode="$2" seed="$3" log="$4"
    ( cd "$MIGRATION_DIR" && ./bin/host_code \
        --order "$ORDER" --fill "${CFG_FILL[$cfg]}" --unmovable "${CFG_UNMOV[$cfg]}" \
        --fragpattern "${CFG_FRAG[$cfg]}" --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel --batch-mode "$bmode" --termination fullcompact \
        --seed "$seed" ) > "$log" 2>&1 || true
}
run_full() {
    local cfg="$1" mode="$2" seed="$3" log="$4"
    local extra=""
    [[ "$mode" == "TARGET" ]] && extra="--target-precompute"
    ( cd "$FULL_DIR" && ./bin/host_code \
        --order "$ORDER" --fill "${CFG_FILL[$cfg]}" --unmovable "${CFG_UNMOV[$cfg]}" \
        --fragpattern "${CFG_FRAG[$cfg]}" --allocpattern "${CFG_ALLOC[$cfg]}" \
        --transfer parallel --compact-mode "$mode" \
        --seed "$seed" $extra ) > "$log" 2>&1 || true
}

# --------------------------- parsers ------------------------------------
# CPU is sequential over zones: there is one [Done] line PER ZONE, so the
# aggregate CPU cost is the SUM of scan= (and copy=) across all [Done] lines.
# (Grabbing only the first line counts a single zone -> 1/N of the real time.)
parse_cpu_scan_cyc() {
    grep '\[Done\]' "$1" | grep -oE 'scan=[0-9]+' | sed -E 's/scan=//' \
        | awk 'BEGIN{t=0}{t+=$1}END{print t}'
}
parse_cpu_copy_cyc() {
    grep '\[Done\]' "$1" | grep -oE 'copy=[0-9]+' | sed -E 's/copy=//' \
        | awk 'BEGIN{t=0}{t+=$1}END{print t}'
}
parse_mig() {
    grep -m1 -E "\|[[:space:]]+$2[[:space:]]+:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*$2[[:space:]]+:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}
parse_full() {
    grep -m1 -E "\|[[:space:]]+$2.*:[[:space:]]+[0-9.]+[[:space:]]+us" "$1" \
        | sed -E "s/.*:[[:space:]]+([0-9.]+)[[:space:]]+us.*/\1/"
}
# Full-offload: DPUs scan+copy in PARALLEL, so the wall-time contribution is
# the SLOWEST DPU's (scan+copy), not the sum.  The "Scan (Phase 0)" /
# "Copy (Phase 1)" lines are sums across DPUs (see the printout's own
# "sum across DPUs" label), so we instead read the per-DPU lines:
#   |    DPU 0: scan=12.34 us  copy=5.67 us  total=18.01 us (4.0%)  1632 cycles
# and return the scan,copy of the DPU with the largest (scan+copy).
parse_full_maxdpu() {
    grep -E "\|[[:space:]]+DPU [0-9]+: scan=" "$1" | awk '
        {
            sc = cp = 0
            for (i = 1; i <= NF; i++) {
                if ($i ~ /^scan=/) { s = $i; sub(/scan=/, "", s); sc = s + 0 }
                if ($i ~ /^copy=/) { c = $i; sub(/copy=/, "", c); cp = c + 0 }
            }
            if (sc + cp >= best) { best = sc + cp; bs = sc; bc = cp }
        }
        END { printf "%.3f,%.3f", bs, bc }'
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
# parse_metric: COMPARISON RESULTS table; $2=needle substring, $3/$4=cpu/dpu field
parse_metric() {
    awk -v needle="$2" -v cf="$3" -v df="$4" '
        /COMPARISON RESULTS/ { inblk = 1; next }
        inblk && index($0, needle) > 0 { print $cf "|" $df; exit }
    ' "$1"
}
parse_speedup() {
    awk '/COMPARISON RESULTS/ { inblk = 1 }
         inblk && /DPU speedup over CPU/ { gsub("x", "", $NF); print $NF; exit }' "$1"
}
cyc_to_us() {
    local cyc="$1"; [[ -z "$cyc" ]] && { echo ""; return; }
    awk -v c="$cyc" -v f="$CPU_FREQ_GHZ" 'BEGIN { printf "%.3f", c / (f * 1000.0) }'
}
sum_us() {
    awk -v s="$*" 'BEGIN { n = split(s, a, ","); t = 0; for (i = 1; i <= n; i++) if (a[i] != "") t += a[i]; printf "%.3f", t }'
}

emit_bd()  { printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$@" >> "$BREAKDOWN_CSV"; }
emit_sp()  { printf '%s,%s,%s,%s,%s,%s,%s,"%s","%s",%s\n' "$@" >> "$SPEEDUP_CSV"; }

# --------------------------- per-run recorders --------------------------
# These parse $TMP_LOG (the just-finished run) and append to both CSVs.

record_mig() {
    local variant_bd="$1" variant_sp="$2" cfg="$3" seed="$4"
    local m_l m_s m_p m_r m_w m_d wall
    m_l=$(parse_mig "$TMP_LOG" Launch);   m_s=$(parse_mig "$TMP_LOG" Scan)
    m_p=$(parse_mig "$TMP_LOG" Poll);     m_r=$(parse_mig "$TMP_LOG" Retrieve)
    m_w=$(parse_mig "$TMP_LOG" Wait);     m_d=$(parse_mig_dpu_active "$TMP_LOG")
    wall=$(parse_mig_wall_us "$TMP_LOG")
    local tot; tot=$(sum_us "$m_l,$m_s,$m_p,$m_r,$m_w")
    emit_bd "$variant_bd" "$cfg" "$seed" "$tot" "$wall" "" "" "$m_l" "$m_s" "$m_p" "$m_r" "$m_w" "$m_d" "" "" "" "" ""

    # speedup CSV row
    local tm pm bk sp
    tm=$(parse_metric "$TMP_LOG" "Total time" 4 6)
    pm=$(parse_metric "$TMP_LOG" "Pages migrated" 4 5)
    bk=$(awk '/COMPARISON RESULTS/ { inblk=1 } inblk && (/Blocks formed/||/Allocations formed/) { printf "%s/%s|%s/%s",$4,$6,$7,$9; exit }' "$TMP_LOG")
    sp=$(parse_speedup "$TMP_LOG")
    emit_sp "$variant_sp" "$NR_DPUS" "$seed" "${tm%%|*}" "${tm##*|}" "${pm%%|*}" "${pm##*|}" "${bk%%|*}" "${bk##*|}" "${sp:-}"
}

record_full() {
    local cfg="$1" seed="$2"
    local f_h f_s f_c f_d f_a wall maxdpu
    f_h=$(parse_full "$TMP_LOG" 'H2D \(map')
    f_d=$(parse_full "$TMP_LOG" 'D2H \(res')
    f_a=$(parse_full "$TMP_LOG" 'Apply \(')
    # scan/copy = slowest DPU's values (parallel critical path), NOT the sum.
    maxdpu=$(parse_full_maxdpu "$TMP_LOG")
    f_s="${maxdpu%%,*}"; f_c="${maxdpu##*,}"
    wall=$(parse_full_wall_us "$TMP_LOG")
    # With parallel scan/copy + sequential apply, buckets now sum to wall:
    #   h2d + max(scan+copy) + d2h + sum(apply) = wall
    local tot; tot=$(sum_us "$f_h,$f_s,$f_c,$f_d,$f_a")
    emit_bd full_compact "$cfg" "$seed" "$tot" "$wall" "" "" "" "" "" "" "" "" "$f_h" "$f_s" "$f_c" "$f_d" "$f_a"

    # speedup CSV row
    local tm pm bk sp
    tm=$(parse_metric "$TMP_LOG" "Total time" 4 6)
    pm=$(parse_metric "$TMP_LOG" "Pages migrated" 4 5)
    bk=$(awk '/COMPARISON RESULTS/ { inblk=1 } inblk && (/Blocks formed/||/Allocations formed/) { printf "%s/%s|%s/%s",$4,$6,$7,$9; exit }' "$TMP_LOG")
    sp=$(parse_speedup "$TMP_LOG")
    emit_sp fulloffload_compact "$NR_DPUS" "$seed" "${tm%%|*}" "${tm##*|}" "${pm%%|*}" "${pm##*|}" "${bk%%|*}" "${bk##*|}" "${sp:-}"

    # CPU baseline (from this COMPACT run's [Done] line)
    local cs cc cs_us cc_us tot_cpu
    cs=$(parse_cpu_scan_cyc "$TMP_LOG"); cc=$(parse_cpu_copy_cyc "$TMP_LOG")
    cs_us=$(cyc_to_us "$cs");            cc_us=$(cyc_to_us "$cc")
    tot_cpu=$(sum_us "$cs_us,$cc_us")
    emit_bd cpu "$cfg" "$seed" "$tot_cpu" "$tot_cpu" "$cs_us" "$cc_us" "" "" "" "" "" "" "" "" "" "" ""
}

# config_seeds CFG -> echoes the list of --seed values to use for that config
config_seeds() {
    local cfg="$1"
    if [[ "${CFG_REPEAT[$cfg]}" -eq 1 ]]; then
        local k
        for ((k = 0; k < NUM_SEEDS; k++)); do
            echo $(( SEED_BASE + 4 * k ))      # step by NR_DPUS=4, non-overlapping
        done
    else
        echo "$SEED_BASE"                       # single deterministic run
    fi
}

ALL_CONFIGS=("${RND_CONFIGS[@]}" "${CLU_CONFIGS[@]}")

# --------------------------- main ---------------------------------------
echo "NR_DPUS=$NR_DPUS  rnd configs averaged over $NUM_SEEDS seeds (step 4); clu16 run once."
echo

# ---- migration-offload b=32 ----
build_migration 32
for cfg in "${ALL_CONFIGS[@]}"; do
    echo "  [mig b=32] $cfg"
    for seed in $(config_seeds "$cfg"); do
        run_migration "$cfg" wave "$seed" "$TMP_LOG"
        record_mig mig_b32 migoffload_b32_compact "$cfg" "$seed"
    done
done

# ---- migration-offload b=128 + oneshot ----
build_migration 128
for cfg in "${ALL_CONFIGS[@]}"; do
    echo "  [mig b=128 / oneshot] $cfg"
    for seed in $(config_seeds "$cfg"); do
        run_migration "$cfg" wave "$seed" "$TMP_LOG"
        record_mig mig_b128 migoffload_b128_compact "$cfg" "$seed"
        run_migration "$cfg" oneshot "$seed" "$TMP_LOG"
        record_mig mig_oneshot migoffload_oneshot_compact "$cfg" "$seed"
    done
done

# ---- full-offload (COMPACT; also yields CPU baseline) ----
build_full
for cfg in "${ALL_CONFIGS[@]}"; do
    echo "  [full-offload] $cfg"
    for seed in $(config_seeds "$cfg"); do
        run_full "$cfg" COMPACT "$seed" "$TMP_LOG"
        record_full "$cfg" "$seed"
    done
done

rm -f "$TMP_LOG"

echo
echo "Done."
echo "  breakdown CSV: $BREAKDOWN_CSV"
echo "  speedup CSV  : $SPEEDUP_CSV"
echo
echo "Now run outside the container (the '4dpu' suffix keeps these separate"
echo "from the 1-DPU figures):"
echo "  python3 tools/plot_breakdown_avg.py $BREAKDOWN_CSV 4dpu"
echo "  python3 tools/plot_modes_avg.py     $BREAKDOWN_CSV 4dpu"
