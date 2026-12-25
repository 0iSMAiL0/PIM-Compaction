#!/usr/bin/env python3
"""
plot_breakdown.py - per-implementation wall-time decomposition (% stacked).

Reads CSV produced by tools/collect_breakdown.sh and emits one stacked-bar
figure per config. Each bar is normalised to 100% so all variants are
visually comparable regardless of scale; the total wall time (us) is printed
on top of each bar.

Usage:
    python3 tools/plot_breakdown.py results/breakdown.csv

Bucket model:
  CPU baseline       : scan, copy
  mig-offload        : transfer (launch + retrieve), scan, poll, wait,
                       dpu_critical (wall - host buckets, attributable to DPU)
  full-offload       : transfer (h2d + d2h), scan, copy, metadata-update

The dpu_critical bucket captures DPU execution time that exceeded the
overlapping host scan. The simulator's host-time breakdown only records
host CPU activity, so any DPU work that ran longer than host scan extends
wall time without showing up in a host bucket.
"""

import pathlib
import sys
import pandas as pd
import matplotlib.pyplot as plt
import numpy as np


# Implementation display order (full_target intentionally omitted)
IMPL_DISPLAY_ORDER = [
    'cpu',
    'mig_b32',
    'mig_b128',
    'mig_oneshot',
    'full_compact',
]

IMPL_LABEL = {
    'cpu':           'CPU',
    'mig_b32':       'mig b=32',
    'mig_b128':      'mig b=128',
    'mig_oneshot':   'mig oneshot',
    'full_compact':  'full-offload',
}

CONFIG_TITLE = {
    'defaults':  'fill=0.5  unmov=0.0  frag=rnd          alloc=fixed0',
    'fixed5':    'fill=0.5  unmov=0.0  frag=rnd          alloc=fixed5',
    'clu16_f0':  'fill=0.5  unmov=0.0  frag=clustered16  alloc=fixed0',
    'clu16_f5':  'fill=0.5  unmov=0.0  frag=clustered16  alloc=fixed5',
}

# Unified bucket colors
COLORS = {
    'transfer':         '#7fb3d5',
    'scan':             '#16537e',
    'copy':             '#f4d03f',
    'poll':             '#cdb4db',
    'wait':             '#e74c3c',
    'metadata update':  '#af7ac5',
    'DPU active':       '#27ae60',
}


def buckets_for_row(impl, row):
    """Return ordered list of (name, value_us) for the given impl row."""
    def get(col):
        v = row.get(col, np.nan)
        return 0.0 if pd.isna(v) else float(v)

    if impl == 'cpu':
        return [
            ('scan', get('cpu_scan_us')),
            ('copy', get('cpu_copy_us')),
        ]

    if impl.startswith('mig'):
        host_sum = (get('mig_launch_us') + get('mig_scan_us')
                    + get('mig_poll_us') + get('mig_retrieve_us')
                    + get('mig_wait_us'))
        wall = get('wall_us') if get('wall_us') > 0 else host_sum
        dpu_extra = max(0.0, wall - host_sum)
        return [
            ('transfer',   get('mig_launch_us') + get('mig_retrieve_us')),
            ('scan',       get('mig_scan_us')),
            ('poll',       get('mig_poll_us')),
            ('wait',       get('mig_wait_us')),
            ('DPU active', dpu_extra),
        ]

    if impl == 'full_compact':
        return [
            ('transfer',        get('full_h2d_us') + get('full_d2h_us')),
            ('scan',            get('full_scan_us')),
            ('copy',            get('full_copy_us')),
            ('metadata update', get('full_apply_us')),
        ]

    return []


def plot_one(df_cfg, cfg_label, out_path):
    impls = [i for i in IMPL_DISPLAY_ORDER if i in df_cfg['impl'].values]
    x = np.arange(len(impls))

    fig, ax = plt.subplots(figsize=(11, 6))

    legend_seen = set()

    for i, impl in enumerate(impls):
        row = df_cfg[df_cfg['impl'] == impl].iloc[0]
        spec = buckets_for_row(impl, row)
        total = sum(v for _, v in spec)
        if total <= 0:
            continue

        bottom = 0.0
        for name, v in spec:
            if v <= 0:
                continue
            pct = 100.0 * v / total
            label = name if name not in legend_seen else None
            ax.bar(x[i], pct, bottom=bottom,
                   color=COLORS.get(name, 'gray'),
                   edgecolor='black', linewidth=0.4, label=label)
            legend_seen.add(name)

            if pct >= 4.0:
                ax.text(x[i], bottom + pct / 2,
                        f'{name}\n{pct:.1f}%',
                        ha='center', va='center', fontsize=8.5)
            bottom += pct

        # Total wall time annotation on top
        ax.text(x[i], 101, f'{total:.0f} us',
                ha='center', va='bottom', fontsize=10, fontweight='bold')

    ax.set_xticks(x)
    ax.set_xticklabels([IMPL_LABEL.get(i, i) for i in impls], fontsize=10)
    ax.set_ylabel('Share of wall time (%)')
    ax.set_ylim(0, 115)
    ax.set_yticks([0, 25, 50, 75, 100])
    ax.set_title(f'Time breakdown — {cfg_label}\n{CONFIG_TITLE.get(cfg_label, "")}',
                 fontsize=11)
    ax.legend(loc='lower right', fontsize=8, ncol=3, framealpha=0.9)
    ax.grid(True, axis='y', alpha=0.3)

    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


def main():
    if len(sys.argv) != 2:
        print('usage: plot_breakdown.py <path/to/breakdown.csv>')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    df = pd.read_csv(csv_path)
    for c in df.columns:
        if c in ('impl', 'config'):
            continue
        df[c] = pd.to_numeric(df[c], errors='coerce')

    print(f'loaded {len(df)} rows from {csv_path}')

    for cfg in df['config'].unique():
        df_cfg = df[df['config'] == cfg]
        plot_one(df_cfg, cfg, out_dir / f'breakdown_{cfg}.png')

    print(f'\ndone. figures in {out_dir}/')


if __name__ == '__main__':
    main()
