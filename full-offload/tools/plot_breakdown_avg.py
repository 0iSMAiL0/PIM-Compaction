#!/usr/bin/env python3
"""
plot_breakdown_avg.py - same figure as plot_breakdown.py, but averaged across
many seeds.

Reads the CSV produced by tools/collect_breakdown_avg.sh (which has an extra
'seed' column), groups by (impl, config), averages every numeric column, then
emits the percentage-stacked figure per config.

Usage:
    python3 tools/plot_breakdown_avg.py results/breakdown_avg.csv
"""

import pathlib
import sys
import pandas as pd
import matplotlib.pyplot as plt
import numpy as np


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

CONFIG_LABEL = {
    'defaults':  'Random / fixed0',
    'fixed5':    'Random / fixed5',
    'clu16_f0':  'Clustered / fixed0',
    'clu16_f5':  'Clustered / fixed5',
}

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


def plot_one(df_cfg_mean, cfg_label, dpu_label, out_path):
    impls = [i for i in IMPL_DISPLAY_ORDER if i in df_cfg_mean['impl'].values]
    x = np.arange(len(impls))

    fig, ax = plt.subplots(figsize=(11, 7.5))

    legend_seen = set()

    for i, impl in enumerate(impls):
        row = df_cfg_mean[df_cfg_mean['impl'] == impl].iloc[0]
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
                   edgecolor='black', linewidth=0.5, label=label)
            legend_seen.add(name)

            if pct >= 5.0:
                ax.text(x[i], bottom + pct / 2,
                        f'{name}\n{pct:.0f}%',
                        ha='center', va='center', fontsize=14, fontweight='bold')
            bottom += pct

        ax.text(x[i], 101, f'{total:.0f} µs',
                ha='center', va='bottom', fontsize=16, fontweight='bold')

    nice = CONFIG_LABEL.get(cfg_label, cfg_label)
    ax.set_xticks(x)
    ax.set_xticklabels([IMPL_LABEL.get(i, i) for i in impls], fontsize=18)
    ax.set_ylabel('Share of wall time (%)', fontsize=19)
    ax.set_ylim(0, 118)
    ax.set_yticks([0, 25, 50, 75, 100])
    ax.tick_params(axis='y', labelsize=17)
    ax.set_title(f'Time breakdown — {nice}  ({dpu_label})', fontsize=23, pad=16)
    ax.legend(loc='upper center', bbox_to_anchor=(0.5, -0.08),
              fontsize=15, ncol=len(legend_seen), framealpha=0.9)
    ax.grid(True, axis='y', alpha=0.3)

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


GRID_CONFIG_ORDER = ['defaults', 'fixed5', 'clu16_f0', 'clu16_f5']
GRID_IMPLS = ['cpu', 'mig_oneshot', 'full_compact']
GRID_IMPL_LABEL = {
    'cpu':          'CPU',
    'mig_oneshot':  'migration\noneshot',
    'full_compact': 'full-\noffload',
}


def _panel(ax, df_cfg_mean, cfg_label, impls):
    impls = [i for i in impls if i in df_cfg_mean['impl'].values]
    x = np.arange(len(impls))
    for i, impl in enumerate(impls):
        row = df_cfg_mean[df_cfg_mean['impl'] == impl].iloc[0]
        spec = buckets_for_row(impl, row)
        total = sum(v for _, v in spec)
        if total <= 0:
            continue
        bottom = 0.0
        for name, v in spec:
            if v <= 0:
                continue
            pct = 100.0 * v / total
            ax.bar(x[i], pct, bottom=bottom, color=COLORS.get(name, 'gray'),
                   edgecolor='black', linewidth=0.5)
            if pct >= 8.0:
                ax.text(x[i], bottom + pct / 2, f'{pct:.0f}%',
                        ha='center', va='center', fontsize=15, fontweight='bold')
            bottom += pct
        ax.text(x[i], 102, f'{total:.0f} µs',
                ha='center', va='bottom', fontsize=16, fontweight='bold')

    ax.set_title(CONFIG_LABEL.get(cfg_label, cfg_label), fontsize=22, pad=10)
    ax.set_xticks(x)
    ax.set_xticklabels([GRID_IMPL_LABEL.get(i, i) for i in impls], fontsize=18)
    ax.set_ylim(0, 120)
    ax.set_yticks([0, 25, 50, 75, 100])
    ax.tick_params(axis='y', labelsize=16)
    ax.grid(True, axis='y', alpha=0.3)


def plot_grid(mean_df, dpu_label, out_path, impls=GRID_IMPLS):
    """One figure, 2x2 panels: how the time breakdown shifts with the
    fragmentation pattern (columns = allocation granularity, rows = regularity)."""
    cfgs = [c for c in GRID_CONFIG_ORDER if c in mean_df['config'].values]
    if len(cfgs) < 2:
        print('  [skip] not enough configs for the breakdown grid')
        return

    fig, axes = plt.subplots(2, 2, figsize=(15, 12), sharey=True)
    axes = axes.flatten()
    for k, cfg in enumerate(cfgs[:4]):
        _panel(axes[k], mean_df[mean_df['config'] == cfg], cfg, impls)
    for k in range(len(cfgs), 4):
        axes[k].axis('off')
    axes[0].set_ylabel('Share of wall time (%)', fontsize=20)
    axes[2].set_ylabel('Share of wall time (%)', fontsize=20)

    # shared legend (bucket colors that actually appear)
    seen = []
    for cfg in cfgs:
        for impl in impls:
            sub = mean_df[(mean_df['config'] == cfg) & (mean_df['impl'] == impl)]
            if sub.empty:
                continue
            for name, v in buckets_for_row(impl, sub.iloc[0]):
                if v > 0 and name not in seen:
                    seen.append(name)
    handles = [plt.Rectangle((0, 0), 1, 1, color=COLORS.get(n, 'gray'),
                             ec='black', lw=0.5) for n in seen]
    fig.legend(handles, seen, loc='lower center', ncol=len(seen),
               fontsize=17, framealpha=0.9, bbox_to_anchor=(0.5, -0.02))

    fig.suptitle(f'Where compaction time goes, by fragmentation pattern ({dpu_label})',
                 fontsize=25, y=0.99)
    plt.tight_layout(rect=[0, 0.04, 1, 0.97])
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


def main():
    if len(sys.argv) not in (2, 3):
        print('usage: plot_breakdown_avg.py <path/to/breakdown_avg.csv> [out_suffix]')
        print('  out_suffix: optional tag appended to figure names, e.g. "4dpu"')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    suffix = f'_{sys.argv[2]}' if len(sys.argv) > 2 else ''
    dpu_label = '4 DPUs' if '4dpu' in suffix else '1 DPU'

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    df = pd.read_csv(csv_path)
    for c in df.columns:
        if c in ('impl', 'config'):
            continue
        df[c] = pd.to_numeric(df[c], errors='coerce')

    print(f'loaded {len(df)} rows from {csv_path}  ({dpu_label})')

    numeric_cols = [c for c in df.columns if c not in ('impl', 'config')]
    # mean across seeds per (impl, config)
    mean_df = df.groupby(['impl', 'config'], as_index=False)[numeric_cols].mean()

    for cfg in mean_df['config'].unique():
        df_cfg = mean_df[mean_df['config'] == cfg]
        plot_one(df_cfg, cfg, dpu_label, out_dir / f'breakdown_avg_{cfg}{suffix}.png')

    # presentation-style cross-pattern comparison in one figure
    plot_grid(mean_df, dpu_label, out_dir / f'breakdown_grid{suffix}.png')

    print(f'\ndone. figures in {out_dir}/')


if __name__ == '__main__':
    main()
