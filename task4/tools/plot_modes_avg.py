#!/usr/bin/env python3
"""
plot_modes_avg.py - fig1b-style speedup bar chart, one figure per config.

Reads breakdown_avg.csv (produced by collect_breakdown_avg.sh), averages each
implementation's wall time across seeds, and plots speedup over the CPU
baseline for the 4 implementations (mig b=32, mig b=128, mig oneshot,
full-offload).  One PNG per config.

Speedup = mean(cpu wall) / mean(impl wall).  Bars are annotated with the mean
wall time, matching the old fig1b look (which annotated time / pages / us-page;
this CSV has no page counts, so we annotate time only).

Usage:
    python3 tools/plot_modes_avg.py results/breakdown_avg.csv

Output (in results/figures/):
    fig_modes_avg_<config>.png   (one per config)
"""

import pathlib
import sys
import pandas as pd
import matplotlib.pyplot as plt
import numpy as np


# Implementations shown as bars (CPU is the baseline line, not a bar)
BAR_IMPLS = ['mig_b32', 'mig_b128', 'mig_oneshot', 'full_compact']

IMPL_LABEL = {
    'mig_b32':       'mig b=32',
    'mig_b128':      'mig b=128',
    'mig_oneshot':   'mig oneshot',
    'full_compact':  'full-offload',
}

IMPL_COLOR = {
    'mig_b32':       'tab:blue',
    'mig_b128':      'tab:purple',
    'mig_oneshot':   'tab:orange',
    'full_compact':  'tab:green',
}

CONFIG_LABEL = {
    'defaults':  'Random / fixed0',
    'fixed5':    'Random / fixed5',
    'clu16_f0':  'Clustered / fixed0',
    'clu16_f5':  'Clustered / fixed5',
}


def finite_number(v):
    return pd.notna(v) and np.isfinite(v)


def add_headroom(ax, values, factor=1.35):
    valid = [v for v in values if finite_number(v)]
    ymax = max(valid) * factor if valid and max(valid) > 0 else 1.5
    ax.set_ylim(0, ymax)


def plot_config(mean_cfg, cfg, dpu_label, out_path):
    # mean_cfg: dict impl -> mean wall_us
    cpu_wall = mean_cfg.get('cpu')
    if not finite_number(cpu_wall) or cpu_wall <= 0:
        print(f'  [skip] no CPU baseline for {cfg}')
        return

    impls = [i for i in BAR_IMPLS if finite_number(mean_cfg.get(i))]
    if not impls:
        print(f'  [skip] no impl data for {cfg}')
        return

    speedups = [cpu_wall / mean_cfg[i] for i in impls]
    walls    = [mean_cfg[i] for i in impls]
    labels   = [IMPL_LABEL.get(i, i) for i in impls]
    colors   = [IMPL_COLOR.get(i, 'gray') for i in impls]

    fig, ax = plt.subplots(figsize=(11, 7.5))
    bars = ax.bar(labels, speedups, color=colors, edgecolor='black', linewidth=0.6)

    ax.axhline(1.0, color='red', linestyle='--', linewidth=1.4,
               label=f'CPU baseline (1.0x, {cpu_wall / 1000.0:.2f} ms)')

    # Annotate each bar: speedup value + mean wall time (ms)
    for bar, sp, w in zip(bars, speedups, walls):
        h = bar.get_height()
        ax.text(bar.get_x() + bar.get_width() / 2, h,
                f'{sp:.2f}x\n{w / 1000.0:.2f} ms',
                ha='center', va='bottom', fontsize=17, fontweight='bold')

    nice = CONFIG_LABEL.get(cfg, cfg)
    ax.set_ylabel('Speedup over CPU (x)', fontsize=19)
    ax.set_title(f'Speedup over CPU — {nice}  ({dpu_label})', fontsize=23, pad=16)
    ax.tick_params(axis='x', labelsize=18)
    ax.tick_params(axis='y', labelsize=17)
    ax.legend(loc='upper left', fontsize=16)
    ax.grid(True, axis='y', alpha=0.3)
    add_headroom(ax, speedups, factor=1.4)

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


def main():
    if len(sys.argv) not in (2, 3):
        print('usage: plot_modes_avg.py <path/to/breakdown_avg.csv> [out_suffix]')
        print('  out_suffix: optional tag appended to figure names, e.g. "4dpu"')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    suffix = f'_{sys.argv[2]}' if len(sys.argv) > 2 else ''
    # Derive a presentation-friendly DPU label from the suffix.
    dpu_label = '4 DPUs' if '4dpu' in suffix else '1 DPU'

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    df = pd.read_csv(csv_path)
    df['wall_us']  = pd.to_numeric(df['wall_us'], errors='coerce')
    df['total_us'] = pd.to_numeric(df['total_us'], errors='coerce')
    if 'seed' in df.columns:
        df['seed'] = pd.to_numeric(df['seed'], errors='coerce')

    # Fall back to total_us when wall_us is missing. For full-offload the phases
    # are serial on the critical path, so the bucket sum (total_us) equals wall
    # time; for CPU total_us == wall_us by construction.
    df['wall_us'] = df['wall_us'].fillna(df['total_us'])

    print(f'loaded {len(df)} rows  ({dpu_label})')

    # mean wall_us per (impl, config)
    mean_df = df.groupby(['impl', 'config'], as_index=False)['wall_us'].mean()

    for cfg in mean_df['config'].unique():
        sub = mean_df[mean_df['config'] == cfg]
        mean_cfg = dict(zip(sub['impl'], sub['wall_us']))
        plot_config(mean_cfg, cfg, dpu_label, out_dir / f'fig_modes_avg_{cfg}{suffix}.png')

    print(f'\ndone. figures in {out_dir}/')


if __name__ == '__main__':
    main()
