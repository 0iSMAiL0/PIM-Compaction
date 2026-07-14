#!/usr/bin/env python3
"""
plot_sweep.py - generate report figures from a sweep.sh CSV.

Usage:
    python3 tools/plot_sweep.py results/sweep_<TS>.csv

Output: PNG files in <csv_dir>/figures/

Figures produced:
  fig1a_modes_target.png            - speedup of all modes (target termination)
  fig1b_modes_fullcompact.png       - speedup of all modes (fullcompact termination)
  fig2a_dpus_target.png             - speedup vs nr_dpus, parallel+serial (target)
  fig2b_dpus_fullcompact.png        - speedup vs nr_dpus, parallel+serial (fullcompact)
  fig3_fragmentation.png            - time vs fill x unmovable (15 combos)
  fig4_fill_effect.png              - speedup vs fill ratio, lines per unmovable level
  fig5_unmovable_effect.png         - speedup vs unmovable ratio, X marks for failures
  fig6_speedup_heatmap.png          - 2D heatmap speedup(fill x unmovable), mig vs full
  fig7_alloc_pattern.png            - speedup per allocation pattern
  fig8a_frag_patterns_scan_time.png     - fragmentation pattern heatmaps (scan time)
  fig8b_frag_patterns_scan_uspage.png   - fragmentation pattern heatmaps (scan us/page)
"""

import sys
import pathlib
import pandas as pd
import matplotlib.pyplot as plt
from matplotlib.colors import TwoSlopeNorm
import numpy as np


# Default sweep slice for figures that fix everything except one axis
DEFAULTS = dict(
    nr_dpus=1,
    transfer='parallel',
    fill=0.5,
    unmovable=0.0,
    frag_pattern='rnd',
    alloc_pattern='fixed0',
    target_order=10,
)

# All fill and unmovable levels used in the sweep
ALL_FILLS  = [0.3, 0.4, 0.5, 0.6, 0.7]
ALL_UNMOVS = [0.0, 0.002, 0.005, 0.010, 0.020]

NUMERIC_COLS = [
    'nr_dpus', 'fill', 'unmovable', 'batch_size', 'target_order',
    'cpu_time_ms', 'off_time_ms', 'cpu_pages', 'off_pages',
    'cpu_energy_uj', 'off_energy_uj', 'speedup', 'energy_ratio',
    'dpu_scan_us', 'dpu_copy_us', 'dpu_total_us', 'h2d_us', 'd2h_us', 'apply_us',
]


def load_csv(path):
    df = pd.read_csv(path)
    for c in NUMERIC_COLS:
        if c in df.columns:
            df[c] = pd.to_numeric(df[c], errors='coerce')
    return df


def filter_rows(df, **filters):
    out = df
    for k, v in filters.items():
        if v is None or k not in out.columns:
            continue
        out = out[out[k] == v]
    return out


def finite_number(value):
    return pd.notna(value) and np.isfinite(value)


def format_pages(value, suffix=' pages'):
    if not finite_number(value):
        return 'n/a'
    return f'{int(round(value)):,}{suffix}'


def avg_us_per_page(time_ms, pages):
    if not finite_number(time_ms) or not finite_number(pages) or pages <= 0:
        return np.nan
    return (time_ms * 1000.0) / pages


def mean_ignore_nan(values):
    valid = [v for v in values if finite_number(v)]
    return float(np.mean(valid)) if valid else np.nan


def detailed_metric_label(time_ms, pages, multiline=True):
    time_text = f'{time_ms:.3f} ms' if finite_number(time_ms) else 'n/a ms'
    page_text = format_pages(pages)
    avg = avg_us_per_page(time_ms, pages)
    avg_text = f'{avg:.3f} us/page' if finite_number(avg) else 'n/a us/page'
    sep = '\n' if multiline else ' / '
    return sep.join([time_text, page_text, avg_text])


def annotate_bars_with_details(ax, bars, times_ms, pages, *, fontsize=8,
                               rotation=0, multiline=True):
    for bar, time_ms, nr_pages in zip(bars, times_ms, pages):
        height = bar.get_height()
        if not finite_number(height):
            continue
        if rotation:
            label = detailed_metric_label(time_ms, nr_pages, multiline=False)
        else:
            label = detailed_metric_label(time_ms, nr_pages, multiline=multiline)
        ax.text(bar.get_x() + bar.get_width() / 2, height, label,
                ha='center', va='bottom', fontsize=fontsize, rotation=rotation)


def add_label_headroom(ax, values, factor=1.35):
    valid = [v for v in values if finite_number(v)]
    ymax = max(valid) * factor if valid and max(valid) > 0 else 1.5
    ax.set_ylim(0, ymax)


def blocks_succeeded(value):
    if pd.isna(value):
        return None
    parts = str(value).replace('"', '').split('/')
    if len(parts) != 2:
        return None
    try:
        return int(parts[0]) >= int(parts[1])
    except ValueError:
        return None


def status_text(value):
    ok = blocks_succeeded(value)
    if ok is None:
        return 'n/a'
    return 'OK' if ok else 'FAIL'


# Color map per variant — consistent across all figures
VARIANT_COLORS = {
    'migoffload_b32':             'tab:blue',
    'migoffload_b64':             'tab:cyan',
    'migoffload_b128':            'tab:purple',
    'migoffload_oneshot':         'tab:orange',
    'fulloffload_target':         'tab:green',

    'migoffload_b32_compact':     'tab:blue',
    'migoffload_b64_compact':     'tab:cyan',
    'migoffload_b128_compact':    'tab:purple',
    'migoffload_oneshot_compact': 'tab:orange',
    'fulloffload_compact':        'tab:green',
}

VARIANT_LABEL = {
    'migoffload_b32':             'mig-offload (batch=32)',
    'migoffload_b64':             'mig-offload (batch=64)',
    'migoffload_b128':            'mig-offload (batch=128)',
    'migoffload_oneshot':         'mig-offload oneshot',
    'fulloffload_target':         'full-offload (target)',

    'migoffload_b32_compact':     'mig-offload (batch=32)',
    'migoffload_b64_compact':     'mig-offload (batch=64)',
    'migoffload_b128_compact':    'mig-offload (batch=128)',
    'migoffload_oneshot_compact': 'mig-offload oneshot',
    'fulloffload_compact':        'full-offload',
}


# =============================================================================
#  Figure 1: per-mode speedup at fixed defaults (1 DPU, fill=0.5, unmov=0.0)
# =============================================================================
def plot_modes(df, term, out_path):
    if term == 'target':
        variants = ['migoffload_b32', 'migoffload_b64', 'migoffload_b128',
                    'migoffload_oneshot', 'fulloffload_target']
        title = ('Speedup of each mode  (TARGET termination)\n'
                 '1 DPU, target_order=10, parallel, fill=0.5, unmovable=0.0')
    else:
        variants = ['migoffload_b32_compact', 'migoffload_b64_compact',
                    'migoffload_b128_compact', 'migoffload_oneshot_compact',
                    'fulloffload_compact']
        title = ('Speedup of each mode  (FULLCOMPACT termination)\n'
                 '1 DPU, target_order=10, parallel, fill=0.5, unmovable=0.0')

    sub = filter_rows(df, **DEFAULTS)
    rows = [sub[sub['variant'] == v].iloc[0]
            for v in variants if not sub[sub['variant'] == v].empty]

    if not rows:
        print(f'  [skip] no data for {term} mode plot')
        return

    speedups = [r['speedup'] for r in rows]
    times    = [r['off_time_ms'] for r in rows]
    pages    = [r['off_pages'] for r in rows]
    cpu_time  = rows[0]['cpu_time_ms']
    cpu_pages = rows[0]['cpu_pages']
    labels   = [VARIANT_LABEL.get(r['variant'], r['variant']) for r in rows]
    colors   = [VARIANT_COLORS.get(r['variant'], 'gray') for r in rows]

    fig, ax = plt.subplots(figsize=(11, 7))
    bars = ax.bar(labels, speedups, color=colors, edgecolor='black', linewidth=0.5)

    cpu_avg = avg_us_per_page(cpu_time, cpu_pages)
    cpu_avg_text = f'{cpu_avg:.3f} us/page' if finite_number(cpu_avg) else 'n/a us/page'
    ax.axhline(1.0, color='red', linestyle='--', linewidth=0.8,
               label=(f'CPU baseline (1.0x, {cpu_time:.3f} ms, '
                      f'{format_pages(cpu_pages)}, {cpu_avg_text})'))
    ax.set_xlabel('Mode')
    ax.set_ylabel('Speedup over CPU (x)')
    ax.set_title(title)
    ax.legend(loc='upper left')
    ax.grid(True, axis='y', alpha=0.3)
    annotate_bars_with_details(ax, bars, times, pages, fontsize=8)
    add_label_headroom(ax, speedups)

    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 2: speedup vs NR_DPUS
# =============================================================================
def plot_dpus(df, term, out_path):
    if term == 'target':
        variants = ['migoffload_b32', 'migoffload_oneshot', 'fulloffload_target']
        title = ('Speedup vs NR_DPUS  (TARGET termination)\n'
                 'target_order=10, fill=0.5, unmovable=0.0')
    else:
        variants = ['migoffload_b32_compact', 'migoffload_oneshot_compact', 'fulloffload_compact']
        title = ('Speedup vs NR_DPUS  (FULLCOMPACT termination)\n'
                 'target_order=10, fill=0.5, unmovable=0.0')

    fig, ax = plt.subplots(figsize=(11, 6.5))
    transfer_style = {
        'parallel': dict(marker='o', linestyle='-',  alpha=1.0),
        'serial':   dict(marker='s', linestyle='--', alpha=0.85),
    }

    plotted_any = False
    for v in variants:
        for t in ('parallel', 'serial'):
            sub = filter_rows(df, fill=0.5, unmovable=0.0, frag_pattern='rnd',
                              alloc_pattern='fixed0', target_order=10, transfer=t)
            sub = sub[sub['variant'] == v].sort_values('nr_dpus')
            if sub.empty:
                continue
            plotted_any = True
            ax.plot(sub['nr_dpus'], sub['speedup'],
                    color=VARIANT_COLORS.get(v, 'gray'),
                    label=f'{VARIANT_LABEL.get(v, v)}  ({t})',
                    **transfer_style[t])
            color = VARIANT_COLORS.get(v, 'gray')
            y_offset = 6 if t == 'parallel' else -11
            va = 'bottom' if t == 'parallel' else 'top'
            for _, row in sub.iterrows():
                if not finite_number(row['speedup']):
                    continue
                ax.annotate(format_pages(row['off_pages'], suffix='p'),
                            (row['nr_dpus'], row['speedup']),
                            textcoords='offset points', xytext=(0, y_offset),
                            ha='center', va=va, fontsize=7, color=color)

    if not plotted_any:
        print(f'  [skip] no data for {term} dpus plot')
        plt.close()
        return

    ax.axhline(1.0, color='red', linestyle=':', linewidth=0.7, alpha=0.6)
    ax.set_xlabel('NR_DPUS  (= number of allocations needed)')
    ax.set_ylabel('Speedup over CPU (x)')
    ax.set_title(title)
    ax.set_xscale('log', base=2)
    ax.set_xticks([1, 2, 4, 8, 16, 32])
    ax.set_xticklabels([1, 2, 4, 8, 16, 32])
    ax.legend(loc='best', fontsize=9)
    ax.grid(True, alpha=0.3, which='both')

    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 3: time across all (fill x unmovable) fragmentation severity combos
# =============================================================================
def plot_fragmentation(df, out_path):
    combos = [(f, u) for f in ALL_FILLS for u in ALL_UNMOVS]

    bar_specs = [
        ('CPU (avg)', 'tab:gray', None),
        ('mig-offload b32',    VARIANT_COLORS['migoffload_b32'],     'migoffload_b32'),
        ('mig-offload oneshot', VARIANT_COLORS['migoffload_oneshot'], 'migoffload_oneshot'),
        ('full-offload',        VARIANT_COLORS['fulloffload_target'], 'fulloffload_target'),
    ]

    n_bars = len(bar_specs)
    bar_width = 0.8 / n_bars
    x = np.arange(len(combos))

    bar_data  = [[] for _ in bar_specs]
    page_data = [[] for _ in bar_specs]

    for fill, unmov in combos:
        sub = filter_rows(df, nr_dpus=1, transfer='parallel', frag_pattern='rnd',
                          alloc_pattern='fixed0', fill=fill, unmovable=unmov,
                          target_order=10)

        t3 = sub[sub['variant'].isin(['migoffload_b32', 'migoffload_b64',
                                      'migoffload_b128', 'migoffload_oneshot'])]['cpu_time_ms'].mean()
        t4 = sub[sub['variant'] == 'fulloffload_target']['cpu_time_ms'].mean()
        bar_data[0].append(mean_ignore_nan([t3, t4]))
        p3 = sub[sub['variant'].isin(['migoffload_b32', 'migoffload_b64',
                                      'migoffload_b128', 'migoffload_oneshot'])]['cpu_pages'].mean()
        p4 = sub[sub['variant'] == 'fulloffload_target']['cpu_pages'].mean()
        page_data[0].append(mean_ignore_nan([p3, p4]))

        for i, (_, _, vname) in enumerate(bar_specs[1:], start=1):
            row = sub[sub['variant'] == vname]
            bar_data[i].append(row['off_time_ms'].iloc[0] if not row.empty else np.nan)
            page_data[i].append(row['off_pages'].iloc[0] if not row.empty else np.nan)

    fig, ax = plt.subplots(figsize=(22, 8))
    for i, (label, color, _) in enumerate(bar_specs):
        offset = (i - (n_bars - 1) / 2) * bar_width
        bars = ax.bar(x + offset, bar_data[i], bar_width,
                      label=label, color=color, edgecolor='black', linewidth=0.4)
        annotate_bars_with_details(ax, bars, bar_data[i], page_data[i],
                                   fontsize=5.5, rotation=90)

    tick_labels = [f'fill={f}\nunmov={u}' for f, u in combos]
    ax.set_xticks(x)
    ax.set_xticklabels(tick_labels, fontsize=7)
    ax.set_xlabel('Fragmentation severity (fill × unmovable)')
    ax.set_ylabel('Wall time (ms)')
    ax.set_title('Effect of fill ratio and unmovable ratio on compaction time\n'
                 '1 DPU, target_order=10, parallel, frag=rnd, TARGET termination')
    ax.legend(loc='upper left')
    ax.grid(True, axis='y', alpha=0.3)
    add_label_headroom(ax, [v for series in bar_data for v in series], factor=1.65)

    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 4: speedup vs fill ratio, lines per unmovable level
# =============================================================================
def plot_fill_effect(df, out_path):
    mig_variants  = ['migoffload_b128', 'migoffload_oneshot']
    full_variants = ['fulloffload_target']

    all_variants = mig_variants + full_variants
    unmov_colors = plt.cm.viridis(np.linspace(0.1, 0.9, len(ALL_UNMOVS)))

    fig, axes = plt.subplots(1, 2, figsize=(14, 6), sharey=True)
    panel_specs = [
        (axes[0], mig_variants,  'Mig-offload'),
        (axes[1], full_variants, 'Full-offload'),
    ]

    for ax, variants, panel_title in panel_specs:
        plotted_any = False
        for ui, unmov in enumerate(ALL_UNMOVS):
            for v in variants:
                sub = filter_rows(df, nr_dpus=1, transfer='parallel',
                                  frag_pattern='rnd', alloc_pattern='fixed0',
                                  unmovable=unmov, target_order=10)
                sub = sub[sub['variant'] == v].sort_values('fill')
                if sub.empty:
                    continue
                plotted_any = True
                style = '--' if 'oneshot' in v else '-'
                ax.plot(sub['fill'], sub['speedup'],
                        color=unmov_colors[ui], linestyle=style,
                        marker='o', markersize=4,
                        label=f'unmov={unmov}  {VARIANT_LABEL.get(v, v)}')

        ax.axhline(1.0, color='red', linestyle=':', linewidth=0.8, alpha=0.7)
        ax.set_xlabel('Fill ratio')
        ax.set_ylabel('Speedup over CPU (x)')
        ax.set_title(panel_title)
        ax.set_xticks(ALL_FILLS)
        ax.grid(True, alpha=0.3)
        if plotted_any:
            ax.legend(fontsize=7, loc='best')

    fig.suptitle('Speedup vs fill ratio — broken down by unmovable ratio\n'
                 '1 DPU, target_order=10, parallel, frag=rnd, TARGET termination',
                 fontsize=13)
    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 5: speedup vs unmovable ratio, X marks for failures
# =============================================================================
def plot_unmovable_effect(df, out_path):
    variants = ['migoffload_oneshot', 'fulloffload_target']
    fill_colors = plt.cm.plasma(np.linspace(0.1, 0.85, len(ALL_FILLS)))

    fig, axes = plt.subplots(1, len(variants), figsize=(14, 6), sharey=True)
    if len(variants) == 1:
        axes = [axes]

    for ax, v in zip(axes, variants):
        plotted_any = False
        for fi, fill in enumerate(ALL_FILLS):
            sub = filter_rows(df, nr_dpus=1, transfer='parallel',
                              frag_pattern='rnd', alloc_pattern='fixed0',
                              fill=fill, target_order=10)
            sub = sub[sub['variant'] == v].sort_values('unmovable')
            if sub.empty:
                continue
            plotted_any = True
            xs, ys, xs_fail, ys_fail = [], [], [], []
            for _, row in sub.iterrows():
                sp = row['speedup']
                um = row['unmovable']
                ok = blocks_succeeded(row.get('off_blocks'))
                if ok is False:
                    xs_fail.append(um)
                    ys_fail.append(sp if finite_number(sp) else 0)
                else:
                    xs.append(um)
                    ys.append(sp)

            color = fill_colors[fi]
            label = f'fill={fill}'
            ax.plot(xs, ys, color=color, marker='o', markersize=4,
                    linestyle='-', label=label)
            if xs_fail:
                ax.scatter(xs_fail, ys_fail, color=color, marker='x',
                           s=80, linewidths=2, zorder=5)

        ax.axhline(1.0, color='red', linestyle=':', linewidth=0.8, alpha=0.7)
        ax.set_xlabel('Unmovable page ratio')
        ax.set_ylabel('Speedup over CPU (x)')
        ax.set_title(VARIANT_LABEL.get(v, v))
        ax.set_xticks(ALL_UNMOVS)
        ax.set_xticklabels([str(u) for u in ALL_UNMOVS], rotation=30, fontsize=8)
        ax.grid(True, alpha=0.3)
        if plotted_any:
            ax.legend(fontsize=8, loc='best')

    fig.suptitle('Speedup vs unmovable ratio  (X = allocation failure)\n'
                 '1 DPU, target_order=10, parallel, frag=rnd, TARGET termination',
                 fontsize=13)
    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 6: 2D heatmap speedup(fill x unmovable), mig-offload vs full-offload
# =============================================================================
def plot_speedup_heatmap(df, out_path):
    panels = [
        ('migoffload_oneshot',  'Mig-offload oneshot'),
        ('fulloffload_target',  'Full-offload (target)'),
    ]

    fig, axes = plt.subplots(1, 2, figsize=(14, 6))

    for ax, (vname, title) in zip(axes, panels):
        grid = np.full((len(ALL_UNMOVS), len(ALL_FILLS)), np.nan)
        for ri, unmov in enumerate(ALL_UNMOVS):
            for ci, fill in enumerate(ALL_FILLS):
                sub = filter_rows(df, nr_dpus=1, transfer='parallel',
                                  frag_pattern='rnd', alloc_pattern='fixed0',
                                  fill=fill, unmovable=unmov, target_order=10)
                row = sub[sub['variant'] == vname]
                if not row.empty:
                    grid[ri, ci] = row.iloc[0]['speedup']

        masked = np.ma.masked_invalid(grid)
        vmin, vmax = 0.5, max(2.0, float(np.nanmax(grid)) if not np.all(np.isnan(grid)) else 2.0)
        norm = TwoSlopeNorm(vmin=vmin, vcenter=1.0, vmax=vmax)
        im = ax.imshow(masked, cmap='RdYlGn', aspect='auto', norm=norm, origin='lower')

        ax.set_xticks(np.arange(len(ALL_FILLS)))
        ax.set_xticklabels(ALL_FILLS)
        ax.set_yticks(np.arange(len(ALL_UNMOVS)))
        ax.set_yticklabels(ALL_UNMOVS)
        ax.set_xlabel('Fill ratio')
        ax.set_ylabel('Unmovable ratio')
        ax.set_title(title)

        for ri in range(len(ALL_UNMOVS)):
            for ci in range(len(ALL_FILLS)):
                val = grid[ri, ci]
                if finite_number(val):
                    color = 'white' if abs(val - 1.0) > 0.5 else 'black'
                    ax.text(ci, ri, f'{val:.2f}', ha='center', va='center',
                            fontsize=8, color=color)

        fig.colorbar(im, ax=ax, label='Speedup over CPU (x)', shrink=0.85)

    fig.suptitle('Speedup heatmap: fill × unmovable\n'
                 '1 DPU, target_order=10, parallel, frag=rnd, TARGET termination',
                 fontsize=13)
    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 7: speedup per allocation pattern
# =============================================================================
def plot_alloc_pattern(df, out_path):
    alloc_patterns = ['fixed0', 'fixed1', 'fixed2', 'fixed5']
    variants = ['migoffload_b128', 'migoffload_oneshot', 'fulloffload_target']

    n_bars = len(variants)
    bar_width = 0.7 / n_bars
    x = np.arange(len(alloc_patterns))

    fig, ax = plt.subplots(figsize=(10, 6))

    plotted_any = False
    for bi, v in enumerate(variants):
        speedups, times, pages = [], [], []
        for alloc in alloc_patterns:
            sub = filter_rows(df, nr_dpus=1, transfer='parallel',
                              fill=0.5, unmovable=0.0, frag_pattern='rnd',
                              alloc_pattern=alloc, target_order=10)
            row = sub[sub['variant'] == v]
            if row.empty:
                speedups.append(np.nan)
                times.append(np.nan)
                pages.append(np.nan)
            else:
                speedups.append(row.iloc[0]['speedup'])
                times.append(row.iloc[0]['off_time_ms'])
                pages.append(row.iloc[0]['off_pages'])

        if any(finite_number(s) for s in speedups):
            plotted_any = True
            offset = (bi - (n_bars - 1) / 2) * bar_width
            bars = ax.bar(x + offset, speedups, bar_width,
                          label=VARIANT_LABEL.get(v, v),
                          color=VARIANT_COLORS.get(v, 'gray'),
                          edgecolor='black', linewidth=0.5)
            annotate_bars_with_details(ax, bars, times, pages, fontsize=7)

    if not plotted_any:
        print('  [skip] no data for alloc pattern plot')
        plt.close()
        return

    ax.axhline(1.0, color='red', linestyle='--', linewidth=0.8, alpha=0.8)
    ax.set_xticks(x)
    ax.set_xticklabels(alloc_patterns)
    ax.set_xlabel('Allocation pattern')
    ax.set_ylabel('Speedup over CPU (x)')
    ax.set_title('Speedup by allocation pattern\n'
                 '1 DPU, target_order=10, parallel, fill=0.5, unmov=0.0, frag=rnd, TARGET')
    ax.legend(loc='best')
    ax.grid(True, axis='y', alpha=0.3)
    all_speedups = [s for ss in [speedups] for s in ss if finite_number(s)]
    add_label_headroom(ax, all_speedups)

    plt.tight_layout()
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
#  Figure 8: fragmentation style x severity heatmaps
# =============================================================================
def cell_text(scan_us, pages, blocks, color_metric):
    scan_per_page = avg_us_per_page(
        scan_us / 1000.0 if finite_number(scan_us) else np.nan, pages)
    scan_text = f'{scan_us:.2f} us' if finite_number(scan_us) else 'n/a us'
    avg_text  = f'{scan_per_page:.3f} us/p' if finite_number(scan_per_page) else 'n/a us/p'
    if color_metric == 'scan_us':
        return scan_text, f'{format_pages(pages, suffix="p")}\n{avg_text}, {status_text(blocks)}'
    return avg_text, f'{scan_text}\n{format_pages(pages, suffix="p")}, {status_text(blocks)}'


def first_valid(series):
    series = series.dropna()
    return series.iloc[0] if not series.empty else np.nan


def estimate_cpu_scan_us(time_ms, pages):
    if not finite_number(time_ms) or not finite_number(pages):
        return np.nan
    copy_us = (pages * 2000.0) / (3.0 * 1000.0)
    return max(0.0, time_ms * 1000.0 - copy_us)


def collect_pattern_cell(sub, vname, cpu_variants=None):
    if vname is None:
        if cpu_variants is None:
            cpu_variants = ['migoffload_b32_compact', 'migoffload_b64_compact',
                            'migoffload_b128_compact', 'migoffload_oneshot_compact',
                            'fulloffload_compact']
        rows = sub[sub['variant'].isin(cpu_variants)]
        if rows.empty:
            return np.nan, np.nan, np.nan
        scan_values = [estimate_cpu_scan_us(r['cpu_time_ms'], r['cpu_pages'])
                       for _, r in rows.iterrows()]
        return mean_ignore_nan(scan_values), rows['cpu_pages'].mean(), first_valid(rows['cpu_blocks'])

    row = sub[sub['variant'] == vname]
    if row.empty:
        return np.nan, np.nan, np.nan
    row = row.iloc[0]
    return row['dpu_scan_us'], row['off_pages'], row['off_blocks']


def percent_delta_from_mean(values):
    valid = values[np.isfinite(values)]
    if valid.size == 0:
        return np.full_like(values, np.nan, dtype=float), 20.0
    mean = float(np.mean(valid))
    if mean == 0.0:
        return np.full_like(values, np.nan, dtype=float), 20.0
    pct = ((values - mean) / mean) * 100.0
    valid_pct = pct[np.isfinite(pct)]
    max_abs = float(np.max(np.abs(valid_pct))) if valid_pct.size else 0.0
    pct_limit = max(20.0, float(np.ceil(max_abs / 5.0) * 5.0))
    return pct, pct_limit


def plot_fragmentation_patterns(df, out_path, color_metric):
    if 'frag_pattern' not in df.columns:
        print(f'  [skip] no frag_pattern column for {out_path.name}')
        return

    patterns = ['rnd', 'checkerboard', 'clustered8', 'clustered16', 'clustered32']
    pattern_labels = {p: p for p in patterns}
    pattern_labels['rnd'] = 'random'

    # Use representative severity combos (not all 30 — too many columns)
    severities = [
        (0.5, 0.0),
        (0.5, 0.010),
        (0.7, 0.0),
        (0.7, 0.010),
    ]
    panels = [
        ('CPU', None),
        ('DPU full-offload', 'fulloffload_compact'),
    ]
    cpu_variants = ['migoffload_b32_compact', 'migoffload_b64_compact',
                    'migoffload_b128_compact', 'migoffload_oneshot_compact',
                    'fulloffload_compact']

    panel_values, panel_labels_list = [], []
    any_values = False

    for _, vname in panels:
        values = np.full((len(patterns), len(severities)), np.nan)
        labels = [['' for _ in severities] for _ in patterns]
        for r, pattern in enumerate(patterns):
            for c, (fill, unmov) in enumerate(severities):
                sub = filter_rows(df, nr_dpus=1, transfer='parallel',
                                  fill=fill, unmovable=unmov,
                                  frag_pattern=pattern, alloc_pattern='fixed0',
                                  target_order=10)
                scan_us, pages, blocks = collect_pattern_cell(sub, vname, cpu_variants)
                scan_per_page = avg_us_per_page(
                    scan_us / 1000.0 if finite_number(scan_us) else np.nan, pages)
                value = scan_us if color_metric == 'scan_us' else scan_per_page
                values[r, c] = value
                labels[r][c] = cell_text(scan_us, pages, blocks, color_metric)
                if finite_number(value):
                    any_values = True
        panel_values.append(values)
        panel_labels_list.append(labels)

    if not any_values:
        print(f'  [skip] no data for {out_path.name}')
        return

    metric_label = 'Scan time (us)' if color_metric == 'scan_us' else 'Scan us/page'
    title_metric = 'scan time' if color_metric == 'scan_us' else 'scan time per migrated page'

    fig, axes = plt.subplots(1, 2, figsize=(15, 7.5), constrained_layout=True)
    for ax, (title, _), values, labels in zip(axes, panels, panel_values, panel_labels_list):
        pct_values, pct_limit = percent_delta_from_mean(values)
        masked = np.ma.masked_invalid(pct_values)
        norm = TwoSlopeNorm(vmin=-pct_limit, vcenter=0.0, vmax=pct_limit)
        image = ax.imshow(masked, cmap='RdYlGn_r', aspect='auto', norm=norm)
        ax.set_title(title)
        ax.set_xticks(np.arange(len(severities)))
        ax.set_xticklabels([f'fill={f}\nunmov={u}' for f, u in severities], fontsize=9)
        ax.set_yticks(np.arange(len(patterns)))
        ax.set_yticklabels([pattern_labels[p] for p in patterns])

        for r in range(len(patterns)):
            for c in range(len(severities)):
                pct_val = pct_values[r, c]
                color = 'white' if finite_number(pct_val) and abs(pct_val) / pct_limit > 0.62 else 'black'
                primary, secondary = labels[r][c]
                ax.text(c, r - 0.16, primary,   ha='center', va='center',
                        fontsize=8.8, fontweight='bold', color=color)
                ax.text(c, r + 0.18, secondary, ha='center', va='center',
                        fontsize=6.4, color=color)

        fig.colorbar(image, ax=ax, shrink=0.82,
                     label=f'% vs {title} avg ({metric_label})')

    fig.suptitle(f'Fragmentation pattern effect on {title_metric}\n'
                 '1 DPU, target_order=10, parallel, FULLCOMPACT termination',
                 fontsize=14)
    plt.savefig(out_path, dpi=120)
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
def main():
    if len(sys.argv) != 2:
        print('usage: plot_sweep.py <path/to/sweep_<TS>.csv>')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    print(f'loading {csv_path} ...')
    df = load_csv(csv_path)
    print(f'  {len(df)} rows, variants: {sorted(df["variant"].unique())}')

    print('plotting fig1a (modes, target):')
    plot_modes(df, 'target',      out_dir / 'fig1a_modes_target.png')
    print('plotting fig1b (modes, fullcompact):')
    plot_modes(df, 'fullcompact', out_dir / 'fig1b_modes_fullcompact.png')
    print('plotting fig2a (dpus, target):')
    plot_dpus(df, 'target',       out_dir / 'fig2a_dpus_target.png')
    print('plotting fig2b (dpus, fullcompact):')
    plot_dpus(df, 'fullcompact',  out_dir / 'fig2b_dpus_fullcompact.png')
    print('plotting fig3 (fragmentation severity):')
    plot_fragmentation(df,        out_dir / 'fig3_fragmentation.png')
    print('plotting fig4 (fill effect):')
    plot_fill_effect(df,          out_dir / 'fig4_fill_effect.png')
    print('plotting fig5 (unmovable effect):')
    plot_unmovable_effect(df,     out_dir / 'fig5_unmovable_effect.png')
    print('plotting fig6 (speedup heatmap):')
    plot_speedup_heatmap(df,      out_dir / 'fig6_speedup_heatmap.png')
    print('plotting fig7 (alloc pattern):')
    plot_alloc_pattern(df,        out_dir / 'fig7_alloc_pattern.png')
    print('plotting fig8a (frag patterns, scan time):')
    plot_fragmentation_patterns(df, out_dir / 'fig8a_frag_patterns_scan_time.png', 'scan_us')
    print('plotting fig8b (frag patterns, scan us/page):')
    plot_fragmentation_patterns(df, out_dir / 'fig8b_frag_patterns_scan_uspage.png', 'scan_us_per_page')

    print(f'done. figures in {out_dir}/')


if __name__ == '__main__':
    main()
