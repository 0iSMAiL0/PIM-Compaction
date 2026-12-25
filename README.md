# Memory Compaction Acceleration with Processing-in-Memory DPUs

Semester project, SAFARI Research Group, ETH Zürich, Spring 2026.

[Report (PDF)](report/Memory_Compaction_Acceleration_in_Android_Mobile_Devices_Using_Processing_in_Memory_DPUs.pdf) |
[Slides](Presentation/OS-HW%20Co-design%20for%20PIM-based%20Memory%20Defragmentation.pptx)

This repository studies whether **UPMEM DPUs** (Processing-in-Memory) can
accelerate **Linux memory compaction**. Compaction is dominated by page copying
rather than computation, which makes it a natural candidate for offloading to
compute placed next to the data. We build a metadata-accurate simulator around a
faithful Linux-style buddy allocator, implement two DPU-offload designs, and
compare them against a CPU-only baseline across a range of fragmentation
workloads and DPU counts.

## The two offload designs

| Directory | Design | What runs where |
|-----------|--------|-----------------|
| [`migration-offload/`](migration-offload) | **Migration-offload** | The host CPU scans memory and decides which pages move; the DPUs only copy pages. Two dispatch strategies: a pipelined *wave* loop (batched, overlaps host scan with DPU copy) and a single-launch *oneshot* scheme. |
| [`full-offload/`](full-offload) | **Full-offload** | The host ships a compressed page map; each DPU performs both the scan and the copy on-chip and returns the migrations it made. Modes: `FIXED`, `TARGET`, `COMPACT`. |

Both keep the authoritative buddy-allocator state on the host and simulate DPU
page copies through a fake MRAM heap so the copy loop incurs realistic MRAM
traffic. DPU execution time is **measured** from the UPMEM functional
simulator's hardware cycle counters; host time, transfer time, and energy are
**modeled** analytically from published UPMEM figures (see
[`full-offload/support/types.h`](full-offload/support/types.h)).

## Results

Speedup over the CPU baseline when each DPU compacts its own 32 MB zone. DPU
time is measured on the UPMEM simulator; host and transfer time come from the
cost model. Full compaction, order-10 target, half-full memory with random
fragmentation, mean of 75 seeds.

| Design | 1 DPU | 4 DPUs | 32 DPUs |
|--------|------:|-------:|--------:|
| Migration-offload, oneshot | 4.61x | 8.80x | 13.85x |
| Migration-offload, wave (batch of 32) | 0.45x | 1.61x | 7.30x |
| Full-offload | 0.45x | 1.52x | 6.90x |

![Speedup against number of DPUs for the three designs](Overleaf/Memory_Compaction_Acceleration_in_Android_Mobile_Devices_Using_Processing_in_Memory_DPUs/figures/fig_dpus_fullcompact_avg.png)

- The DPUs copy pages quickly. Launching them and moving data to and from them is
  what costs time, so a few large transfers beat many small ones.
- For the wave design on one DPU, going from batches of 32 pages to 128 turns a
  slowdown (0.45x) into a 1.5x speedup.
- Full-offload depends heavily on the fragmentation pattern: from 0.36x to 2.37x
  on one DPU. No single design wins on every pattern.

The energy results and the full parameter sweep are in the report.

## Repository layout

```
report/            Final report (PDF)
Presentation/      Slides
Overleaf/          LaTeX source and figures of the report
container/         Docker/Podman scripts + Dockerfile for the UPMEM SDK toolchain
migration-offload/ Migration-offload (CPU scans, DPU copies)
  host/            Host driver: CPU baseline, DPU dispatch, comparison
  dpu/task.c       DPU kernel (page copy)
  support/         Buddy allocator, shared types, timing, CLI helpers
  Makefile
full-offload/      Full-offload (DPU scans + copies)
  host/            Host driver: compress map, launch, apply migration pairs
  dpu/task.c       DPU kernel (scan + copy + return pairs)
  support/         Buddy allocator, shared types, cost model constants
  tools/           Parameter sweeps + plotting scripts (Python/bash)
  Makefile
```

## Requirements

- The **UPMEM DPU SDK** (provides `dpu-upmem-dpurte-clang` and the functional
  simulator). The included container image installs it; see
  [`container/`](container).
- `make`, a C/C++ toolchain (host side).
- Python 3 with `pandas` and `matplotlib` for the plotting scripts in
  `full-offload/tools/` (optional; only needed to regenerate figures).

## Build and run

Start the toolchain container, then build and run inside it:

```bash
# from the repository root
./container/start_docker.sh          # or ./container/start_podman.sh

# --- Migration-offload ---
cd migration-offload
make NR_DPUS=4                       # compile-time: NR_DPUS, NR_TASKLETS, BATCH_SIZE, ...
./bin/host_code                                            # wave + target
./bin/host_code --batch-mode oneshot --termination fullcompact

# --- Full-offload ---
cd ../full-offload
make NR_DPUS=1 NR_TASKLETS=4 ZONE_MB=32
./bin/host_code --order 6 --compact-mode compact
./bin/host_code --order 6 --compact-mode target --max-pairs 50
```

Compile-time parameters (`NR_DPUS`, `NR_TASKLETS`, `BATCH_SIZE`, `ZONE_MB`, ...)
are passed to `make` and tracked so that changing one triggers a rebuild.
Run-time parameters are CLI flags.

### Common CLI flags

| Flag | Meaning |
|------|---------|
| `--order N` | Target buddy order to form (block size `2^N` pages) |
| `--fill F` | Fraction of occupied frames at start |
| `--unmovable F` | Fraction of occupied pages that are unmovable |
| `--fragpattern P` | `rnd \| checkerboard \| clustered8 \| clustered16 \| clustered32` |
| `--allocpattern P` | `fixed0 \| fixed3 \| ...`: max order of occupied allocations |
| `--transfer parallel\|serial` | Host↔DPU transfer model |
| `--seed N` | Fragmentation RNG seed |
| migration-offload: `--batch-mode wave\|oneshot`, `--termination target\|fullcompact` | dispatch & stop axes |
| full-offload: `--compact-mode fixed\|target\|compact`, `--max-pairs N` | per-DPU mode & budget |

## Reproducing the experiments

The scripts in [`full-offload/tools/`](full-offload/tools) run the parameter sweeps and
produce the figures. Run them **outside** the container (they call the built
binaries and then plot):

```bash
cd full-offload
./tools/collect_speedup_avg.sh          # speedup vs #DPUs sweep -> results/speedup_avg.csv
python3 tools/plot_speedup_avg.py results/speedup_avg.csv
python3 tools/plot_energy_avg.py  results/<sweep>.csv
python3 tools/plot_breakdown_avg.py results/breakdown_avg.csv
```

Generated CSVs, logs, and figures land in `full-offload/results/` and are **not**
tracked by git (see [`.gitignore`](.gitignore)).

## Notes and known limitations

- On the UPMEM **simulator**, `dpu_status()` returns immediately, so timing is
  reconstructed from the perfcounter cycle counts rather than wall-clock waits.
- MRAM DMA transfers are capped at **2048 bytes** per instruction; buffers larger
  than that are transferred in chunks (see the `*_chunked` helpers in the DPU
  kernels).
- `full-offload`'s `--mode splitoffload` path is **not maintained**. Use `migration-offload` for
  migration-offload.
