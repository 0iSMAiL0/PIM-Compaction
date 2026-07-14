#!/usr/bin/env python3
"""
plot_speedup_avg.py - average-over-seeds versions of fig1b (modes) and
fig2b (dpus) from plot_sweep.py.

Reads the CSV produced by tools/collect_speedup_avg.sh (which has a 'seed'
column).  Groups by (variant, nr_dpus), averages cpu_time_ms, off_time_ms,
cpu_pages, off_pages, speedup across seeds, then plots.

Usage:
    python3 tools/plot_speedup_avg.py results/speedup_avg.csv

Output (in results/figures/):
    fig_modes_fullcompact_avg.png
    fig_dpus_fullcompact_avg.png
"""

import pathlib
import sys
import pandas as pd
import matplotlib.pyplot as plt
import numpy as np

# Large, paper-legible fonts. Titles are kept short on purpose --- the specifics
# (order, fill, seed count, ...) belong in the LaTeX \caption, not the PNG.
plt.rcParams.update({
    'font.size':        18,
    'axes.titlesize':   28,
    'axes.labelsize':   23,
    'xtick.labelsize':  20,
    'ytick.labelsize':  20,
    'legend.fontsize':  18,
})


VARIANT_COLORS = {
    'migoffload_b32_compact':     'tab:blue',
    'migoffload_b64_compact':     'tab:cyan',
    'migoffload_b128_compact':    'tab:purple',
    'migoffload_oneshot_compact': 'tab:orange',
    'fulloffload_compact':        'tab:green',
}

VARIANT_LABEL = {
    'migoffload_b32_compact':     'migration-offload (batch=32)',
    'migoffload_b64_compact':     'migration-offload (batch=64)',
    'migoffload_b128_compact':    'migration-offload (batch=128)',
    'migoffload_oneshot_compact': 'migration-offload oneshot',
    'fulloffload_compact':        'full-offload',
}


def finite_number(v):
    return pd.notna(v) and np.isfinite(v)


def format_pages(v, suffix=' pages'):
    if not finite_number(v):
        return 'n/a'
    return f'{int(round(v)):,}{suffix}'


def avg_us_per_page(time_ms, pages):
    if not finite_number(time_ms) or not finite_number(pages) or pages <= 0:
        return np.nan
    return (time_ms * 1000.0) / pages


def detailed_metric_label(time_ms, pages, multiline=True):
    time_text = f'{time_ms:.3f} ms' if finite_number(time_ms) else 'n/a ms'
    page_text = format_pages(pages)
    avg = avg_us_per_page(time_ms, pages)
    avg_text = f'{avg:.3f} us/page' if finite_number(avg) else 'n/a us/page'
    return ('\n' if multiline else ' / ').join([time_text, page_text, avg_text])


def annotate_bars(ax, bars, times_ms, pages, fontsize=8):
    for bar, t, p in zip(bars, times_ms, pages):
        h = bar.get_height()
        if not finite_number(h):
            continue
        ax.text(bar.get_x() + bar.get_width() / 2, h,
                detailed_metric_label(t, p),
                ha='center', va='bottom', fontsize=fontsize)


def add_headroom(ax, values, factor=1.35):
    valid = [v for v in values if finite_number(v)]
    ymax = max(valid) * factor if valid and max(valid) > 0 else 1.5
    ax.set_ylim(0, ymax)


# =============================================================================
def plot_modes_fullcompact_avg(mean_df, n_seeds, out_path):
    variants = ['migoffload_b32_compact', 'migoffload_b64_compact',
                'migoffload_b128_compact', 'migoffload_oneshot_compact',
                'fulloffload_compact']

    sub = mean_df[mean_df['nr_dpus'] == 1]
    rows = [sub[sub['variant'] == v].iloc[0]
            for v in variants if not sub[sub['variant'] == v].empty]
    if not rows:
        print('  [skip] no data for modes_fullcompact_avg')
        return

    speedups = [r['speedup']      for r in rows]
    times    = [r['off_time_ms']  for r in rows]
    pages    = [r['off_pages']    for r in rows]
    cpu_time  = rows[0]['cpu_time_ms']
    cpu_pages = rows[0]['cpu_pages']

    labels = [VARIANT_LABEL.get(r['variant'], r['variant']) for r in rows]
    colors = [VARIANT_COLORS.get(r['variant'], 'gray')   for r in rows]

    fig, ax = plt.subplots(figsize=(12, 8))
    bars = ax.bar(labels, speedups, color=colors, edgecolor='black', linewidth=0.5)

    cpu_avg = avg_us_per_page(cpu_time, cpu_pages)
    cpu_avg_text = f'{cpu_avg:.3f} us/page' if finite_number(cpu_avg) else 'n/a us/page'
    ax.axhline(1.0, color='red', linestyle='--', linewidth=1.0,
               label=(f'CPU baseline (1.0x, {cpu_time:.3f} ms, '
                      f'{format_pages(cpu_pages)}, {cpu_avg_text})'))

    ax.set_xlabel('Implementation')
    ax.set_ylabel('Speedup over CPU (x)')
    ax.set_xticks(range(len(labels)))
    ax.set_xticklabels(labels, rotation=20, ha='right')
    ax.set_title('Speedup at one DPU', pad=16)
    ax.legend(loc='upper left')
    ax.grid(True, axis='y', alpha=0.3)
    annotate_bars(ax, bars, times, pages, fontsize=13)
    add_headroom(ax, speedups, factor=1.45)

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
def plot_dpus_fullcompact_avg(mean_df, n_seeds, out_path):
    variants = ['migoffload_b32_compact',
                'migoffload_oneshot_compact',
                'fulloffload_compact']

    fig, ax = plt.subplots(figsize=(12, 7.5))
    plotted_any = False

    for v in variants:
        sub = mean_df[mean_df['variant'] == v].sort_values('nr_dpus')
        if sub.empty:
            continue
        plotted_any = True
        ax.plot(sub['nr_dpus'], sub['speedup'],
                color=VARIANT_COLORS.get(v, 'gray'),
                label=VARIANT_LABEL.get(v, v),
                marker='o', linestyle='-', linewidth=2.4, markersize=9)

        # Annotate per-point with mean migrated pages
        color = VARIANT_COLORS.get(v, 'gray')
        for _, row in sub.iterrows():
            if not finite_number(row['speedup']):
                continue
            ax.annotate(format_pages(row['off_pages'], suffix='p'),
                        (row['nr_dpus'], row['speedup']),
                        textcoords='offset points', xytext=(0, 9),
                        ha='center', va='bottom', fontsize=12,
                        fontweight='bold', color=color)

    if not plotted_any:
        print('  [skip] no data for dpus_fullcompact_avg')
        plt.close()
        return

    ax.axhline(1.0, color='red', linestyle=':', linewidth=1.2, alpha=0.7)
    ax.set_xlabel('Number of DPUs (= parallel memory zones)')
    ax.set_ylabel('Speedup over CPU (x)')
    ax.set_title('Speedup vs. number of DPUs', pad=16)
    ax.set_xscale('log', base=2)
    ax.set_xticks([1, 2, 4, 8, 16, 32])
    ax.set_xticklabels([1, 2, 4, 8, 16, 32])
    ax.legend(loc='best')
    ax.grid(True, alpha=0.3, which='both')

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
def main():
    if len(sys.argv) != 2:
        print('usage: plot_speedup_avg.py <path/to/speedup_avg.csv>')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    df = pd.read_csv(csv_path)
    numeric_cols = ['nr_dpus', 'seed', 'cpu_time_ms', 'off_time_ms',
                    'cpu_pages', 'off_pages', 'speedup']
    for c in numeric_cols:
        if c in df.columns:
            df[c] = pd.to_numeric(df[c], errors='coerce')

    n_rows = len(df)
    n_seeds = df['seed'].nunique() if 'seed' in df.columns else 0
    print(f'loaded {n_rows} rows ({n_seeds} distinct seeds)')

    # Average across seeds per (variant, nr_dpus)
    mean_df = (df.groupby(['variant', 'nr_dpus'], as_index=False)
                 [['cpu_time_ms', 'off_time_ms', 'cpu_pages', 'off_pages', 'speedup']]
                 .mean())

    print('plotting fig_modes_fullcompact_avg ...')
    plot_modes_fullcompact_avg(mean_df, n_seeds,
                               out_dir / 'fig_modes_fullcompact_avg.png')
    print('plotting fig_dpus_fullcompact_avg ...')
    plot_dpus_fullcompact_avg(mean_df, n_seeds,
                              out_dir / 'fig_dpus_fullcompact_avg.png')

    print(f'\ndone. figures in {out_dir}/')


if __name__ == '__main__':
    main()
