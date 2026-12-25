#!/usr/bin/env bash
# trace_cases.sh - hand-picked configurations chosen to maximize the
# chance of revealing subtle bugs that may not change the final block
# count. Each case writes a full TRACE-level log to results/.
#
# Run from the full-offload/ directory inside the docker container:
#     ./tools/trace_cases.sh
#
# Then open each results/trace_<name>.log and inspect:
#   - Initial heatmap matches "fragmentation seed=N" expectation
#   - Migration pairs are sane (src ascending, dst descending, no overlap,
#     no out-of-range PFNs)
#   - Final heatmap shows expected post-compaction layout
#   - DPU pairs == CPU pairs (or differ only by allowed reasons)
#   - free_areas[] post-apply has no phantom blocks
#     (Total free pages tracked == Total free pages from mem_map)
#   - For TARGET that should not satisfy: NOT FORMED is reported
#   - For FIXED tight budget: pairs migrated == max_pairs exactly
#     unless the next isolated compound block overshoots the page budget.
#   - For multi-tasklet: copy_us drops vs single-tasklet baseline
#   - For multi-DPU: each DPU has independent pairs and consistent state
#   - For clustered patterns: migration records may be fewer than pages
#     migrated, and used compound buddies never merge into one allocation
#   - For allocpattern fixed0/fixedN: same spatial bitmap can produce either
#     independent 4KB used pages or compound used allocations.
#
# NOTE: this script ASSUMES `Verbosity::TRACE` in main.cpp (current default).
# If you've changed it back to SUMMARY, change it to TRACE for these runs.

set -euo pipefail

cd "$(dirname "$0")/.."

# Cases - each is a row of:
#   name | ZONE_MB NR_DPUS NR_TASKLETS | runtime flags (single space-separated string)
CASES=(
  "01_tiny_compact_baseline | 1 1 1 | --order 4 --fill 0.5 --compact-mode compact"
  "02_unmovable_poison      | 2 1 1 | --order 5 --fill 0.6 --unmovable 0.2 --compact-mode compact"
  "03_fixed_tight_budget    | 1 1 1 | --order 3 --fill 0.5 --compact-mode fixed --max-pairs 5"
  "04_target_unsatisfiable  | 1 1 1 | --order 8 --fill 0.7 --compact-mode target --max-pairs 10"
  "05_target_satisfiable    | 4 1 1 | --order 6 --fill 0.5 --compact-mode target --max-pairs 50"
  "06_multi_dpu_independent | 1 4 1 | --order 4 --fill 0.5 --compact-mode compact"
  "07_multi_tasklet_t1      | 4 1 1 | --order 6 --fill 0.5 --compact-mode compact"
  "08_multi_tasklet_t4      | 4 1 4 | --order 6 --fill 0.5 --compact-mode compact"
  "09_large_zone_chunking   | 8 1 1 | --order 7 --fill 0.5 --compact-mode compact"
  "10_almost_full           | 1 1 1 | --order 4 --fill 0.95 --compact-mode compact"
  "11_almost_empty          | 1 1 1 | --order 4 --fill 0.05 --compact-mode compact"
  "12_full_then_empty       | 1 1 1 | --order 4 --fill 1.00 --compact-mode compact"
  "13_cluster8_fixed0       | 2 1 1 | --order 3 --fill 0.50 --fragpattern clustered8 --allocpattern fixed0 --compact-mode fixed --max-pairs 8"
  "14_cluster8_fixed3       | 2 1 1 | --order 3 --fill 0.50 --fragpattern clustered8 --allocpattern fixed3 --compact-mode fixed --max-pairs 8"
  "15_random_fixed4         | 2 1 1 | --order 4 --fill 0.75 --fragpattern rnd --allocpattern fixed4 --compact-mode target --max-pairs 64"
  "16_checker_fixed4        | 2 1 1 | --order 4 --fill 0.50 --fragpattern checkerboard --allocpattern fixed4 --compact-mode compact"
  "17_cluster64_overshoot   | 2 1 1 | --order 6 --fill 0.50 --fragpattern clustered64 --allocpattern fixed6 --compact-mode fixed --max-pairs 32"
)

# Why each case is included (printed at the top of each log for context).
declare -A WHY
WHY[01_tiny_compact_baseline]="256-page bank, single tasklet, baseline. Smallest fully readable run; everything else is judged against this."
WHY[02_unmovable_poison]="20% unmovable pages randomly stamped. Stresses scan_next_migrate's skip-unmovable logic. Watch for: unmovable pages NEVER appearing as src in pair list, scanner not getting stuck."
WHY[03_fixed_tight_budget]="FIXED mode, max_pairs=5. Final heatmap should show EXACTLY 5 migrations done, not 4 or 6. Stops well before scanners cross."
WHY[04_target_unsatisfiable]="TARGET order=8 (256 pages = whole zone) with only 10 migrations allowed. Should report NOT FORMED. Validates failure path and that the loop respects max_pairs even when target unmet."
WHY[05_target_satisfiable]="TARGET order=6 with budget 50 in a 1024-page zone. Should report SUCCESS but stop well before scanners cross. Validates the goal-check path."
WHY[06_multi_dpu_independent]="4 DPUs, each with its own seeded fragmentation. Pair lists must be independent per DPU. Each DPU's heatmap should look correctly compacted on its own. Tests parallel xfer too."
WHY[07_multi_tasklet_t1]="Baseline for next case: 1 tasklet, 4MB zone. Note copy_us value for comparison."
WHY[08_multi_tasklet_t4]="4 tasklets, 4MB zone. copy_us should drop ~4x vs case 07. If it doesn't drop or scan_us changes, work distribution is broken."
WHY[09_large_zone_chunking]="8MB zone = 2048 pages = 8192 bytes -> 4 mram_read chunks. Tests chunking past the 2-chunk boundary. Watch for any pages above PFN ~512 being skipped (would indicate chunking regression)."
WHY[10_almost_full]="fill=0.95: very few free pages. backward scanner has to traverse mostly-occupied memory. Tests scan_next_free's compound-skip and head_index path."
WHY[11_almost_empty]="fill=0.05: very few sources. Forward scanner has to traverse mostly-free compounds. Tests scan_next_migrate skipping large free compounds without splitting unnecessarily."
WHY[12_full_then_empty]="fill=1.00: bank entirely full. ZERO migrations expected (no free destinations). Tests early termination when scanners can't pair."
WHY[13_cluster8_fixed0]="Clustered8 spatial layout with fixed0 allocation pattern. Expect adjacent used pages to remain independent order-0 allocations."
WHY[14_cluster8_fixed3]="Same clustered8 spatial layout, but fixed3 permits one aligned order-3 used block per 8-page cluster when alignment allows."
WHY[15_random_fixed4]="Random spatial layout with fixed4 verifies allocpattern applies beyond clustered cases and only forms larger blocks where aligned runs exist."
WHY[16_checker_fixed4]="Checkerboard with fixed4 should still behave like order-0 used pages because the spatial pattern prevents larger used runs."
WHY[17_cluster64_overshoot]="Clustered64 with fixed6 and max_pairs=32 checks Linux-like page-budget overshoot: one order-6 block may migrate 64 pages despite a 32-page budget."

mkdir -p results

last_zone=""; last_dpus=""; last_tasklets=""

for entry in "${CASES[@]}"; do
    # Split on '|'
    IFS='|' read -r name compile rt <<< "$entry"
    name=$(echo "$name" | xargs)
    compile=$(echo "$compile" | xargs)
    rt=$(echo "$rt" | xargs)

    read -r zone dpus tasklets <<< "$compile"

    # Rebuild only if compile-time params changed
    if [[ "$zone" != "$last_zone" || "$dpus" != "$last_dpus" || "$tasklets" != "$last_tasklets" ]]; then
        echo "==== build  ZONE_MB=$zone  NR_DPUS=$dpus  NR_TASKLETS=$tasklets ===="
        make clean >/dev/null 2>&1
        make ZONE_MB="$zone" NR_DPUS="$dpus" NR_TASKLETS="$tasklets" >/dev/null 2>&1
        last_zone="$zone"; last_dpus="$dpus"; last_tasklets="$tasklets"
    fi

    out="results/trace_${name}.log"
    echo "---- run  ${name}  -> $out"

    {
        echo "######################################################################"
        echo "# Case: $name"
        echo "# Compile: ZONE_MB=$zone NR_DPUS=$dpus NR_TASKLETS=$tasklets"
        echo "# Runtime: $rt"
        echo "# Why:    ${WHY[$name]:-(no commentary)}"
        echo "######################################################################"
        echo
    } > "$out"

    # shellcheck disable=SC2086
    ./bin/host_code $rt --transfer parallel >> "$out" 2>&1 || \
        echo "    !! run failed (see $out)"
done

echo
echo "All trace cases done. Inspect each:"
ls -1 results/trace_*.log
echo
echo "Suggested order: 01 -> 13/14 (compare fixed0 vs fixed3) -> 15 -> 16 -> 17 -> 03 -> 04 -> 05 -> 06 -> 07/08 -> 09 -> 10 -> 11 -> 12 -> 02"
