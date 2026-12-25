#!/usr/bin/env python3
"""
plot_energy_avg.py - energy-efficiency counterparts of the speedup figures in
plot_speedup_avg.py. Instead of time/speedup, we plot energy efficiency
(cpu_energy / off_energy; >1 means the DPU path uses less energy).

Unlike the speedup figures (which come from the seed-averaged speedup_avg.csv),
the energy columns live in the full sweep CSV, e.g.

    results/sweep_20260526_142351.csv

which has columns: variant, nr_dpus, transfer, fill, unmovable, frag_pattern,
alloc_pattern, batch_size, target_order, ..., cpu_energy_uj, off_energy_uj,
energy_ratio, ...

The script filters that CSV down to the SAME slice used by the scaling figure
so the two are directly comparable, then plots. If the CSV happens to carry a
'seed' column, rows are averaged over seeds per (variant, nr_dpus).

Usage:
    python3 tools/plot_energy_avg.py results/sweep_20260526_142351.csv

Output (in <csv_dir>/figures/):
    fig_energy_dpus_fullcompact_avg.png    energy efficiency vs nr_dpus
    fig_energy_modes_fullcompact_avg.png   1-DPU bar chart, all variants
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


# ---- canonical slice: must match plot_speedup_avg.py / collect_speedup_avg.sh
SLICE = {
    'transfer':      'parallel',
    'fill':          0.5,
    'unmovable':     0.0,
    'frag_pattern':  'rnd',
    'alloc_pattern': 'fixed0',
    'target_order':  10,
}

# fullcompact variants only (mirrors the speedup figures)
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

MODES_ORDER = ['migoffload_b32_compact', 'migoffload_b64_compact',
               'migoffload_b128_compact', 'migoffload_oneshot_compact',
               'fulloffload_compact']
DPUS_ORDER  = ['migoffload_b32_compact', 'migoffload_oneshot_compact',
               'fulloffload_compact']


def finite(v):
    return pd.notna(v) and np.isfinite(v)


def apply_slice(df):
    """Keep only rows matching the canonical slice, for columns that exist."""
    mask = pd.Series(True, index=df.index)
    for col, val in SLICE.items():
        if col not in df.columns:
            continue
        if isinstance(val, float):
            mask &= np.isclose(pd.to_numeric(df[col], errors='coerce'), val)
        elif isinstance(val, int):
            mask &= pd.to_numeric(df[col], errors='coerce') == val
        else:
            mask &= df[col].astype(str).str.strip() == val
    return df[mask]


def ensure_energy_ratio(df):
    """Guarantee an 'energy_ratio' column (compute from energies if missing)."""
    if 'energy_ratio' in df.columns:
        df['energy_ratio'] = pd.to_numeric(df['energy_ratio'], errors='coerce')
    if 'energy_ratio' not in df.columns or df['energy_ratio'].isna().all():
        cpu = pd.to_numeric(df.get('cpu_energy_uj'), errors='coerce')
        off = pd.to_numeric(df.get('off_energy_uj'), errors='coerce')
        df['energy_ratio'] = cpu / off
    return df


# =============================================================================
def plot_modes(mean_df, n_seeds, out_path):
    sub = mean_df[mean_df['nr_dpus'] == 1]
    rows = [sub[sub['variant'] == v].iloc[0]
            for v in MODES_ORDER if not sub[sub['variant'] == v].empty]
    if not rows:
        print('  [skip] no data for energy modes figure')
        return

    ratios = [r['energy_ratio'] for r in rows]
    labels = [VARIANT_LABEL.get(r['variant'], r['variant']) for r in rows]
    colors = [VARIANT_COLORS.get(r['variant'], 'gray') for r in rows]

    fig, ax = plt.subplots(figsize=(11, 7.5))
    bars = ax.bar(labels, ratios, color=colors, edgecolor='black', linewidth=0.5)
    ax.axhline(1.0, color='red', linestyle='--', linewidth=1.0,
               label='CPU baseline (1.0x)')

    for bar, r in zip(bars, ratios):
        if finite(r):
            ax.text(bar.get_x() + bar.get_width() / 2, r, f'{r:.2f}x',
                    ha='center', va='bottom', fontsize=18, fontweight='bold')

    ax.set_xlabel('Implementation')
    ax.set_ylabel('Energy efficiency\n(CPU energy / DPU energy)')
    ax.set_xticks(range(len(labels)))
    ax.set_xticklabels(labels, rotation=20, ha='right')
    ax.set_title('Energy efficiency at one DPU', pad=16)
    ax.legend(loc='upper left')
    ax.grid(True, axis='y', alpha=0.3)
    valid = [r for r in ratios if finite(r)]
    ax.set_ylim(0, max(valid) * 1.28 if valid else 1.5)

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'  saved {out_path}')


# =============================================================================
def plot_dpus(mean_df, n_seeds, out_path):
    fig, ax = plt.subplots(figsize=(12, 7.5))
    plotted = False

    for v in DPUS_ORDER:
        sub = mean_df[mean_df['variant'] == v].sort_values('nr_dpus')
        if sub.empty:
            continue
        plotted = True
        color = VARIANT_COLORS.get(v, 'gray')
        ax.plot(sub['nr_dpus'], sub['energy_ratio'],
                color=color, label=VARIANT_LABEL.get(v, v),
                marker='o', linestyle='-', linewidth=2.4, markersize=9)
        for _, row in sub.iterrows():
            if finite(row['energy_ratio']):
                ax.annotate(f'{row["energy_ratio"]:.1f}x',
                            (row['nr_dpus'], row['energy_ratio']),
                            textcoords='offset points', xytext=(0, 10),
                            ha='center', va='bottom', fontsize=15,
                            fontweight='bold', color=color)

    if not plotted:
        print('  [skip] no data for energy dpus figure')
        plt.close()
        return

    ax.axhline(1.0, color='red', linestyle=':', linewidth=1.2, alpha=0.7)
    ax.set_xlabel('Number of DPUs (= parallel memory zones)')
    ax.set_ylabel('Energy efficiency\n(CPU energy / DPU energy)')
    ax.set_title('Energy efficiency vs. number of DPUs', pad=16)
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
        print('usage: plot_energy_avg.py <path/to/sweep_or_energy.csv>')
        sys.exit(1)

    csv_path = pathlib.Path(sys.argv[1])
    if not csv_path.is_file():
        print(f'error: {csv_path} not found')
        sys.exit(1)

    out_dir = csv_path.parent / 'figures'
    out_dir.mkdir(exist_ok=True)

    df = pd.read_csv(csv_path)
    df = apply_slice(df)
    df = df[df['variant'].isin(VARIANT_COLORS)].copy()
    df['nr_dpus'] = pd.to_numeric(df['nr_dpus'], errors='coerce')
    df = ensure_energy_ratio(df)

    n_seeds = df['seed'].nunique() if 'seed' in df.columns else 1
    print(f'loaded {len(df)} rows in slice ({n_seeds} distinct seed(s))')

    mean_df = (df.groupby(['variant', 'nr_dpus'], as_index=False)['energy_ratio']
                 .mean())

    print('plotting fig_energy_dpus_fullcompact_avg ...')
    plot_dpus(mean_df, n_seeds, out_dir / 'fig_energy_dpus_fullcompact_avg.png')
    print('plotting fig_energy_modes_fullcompact_avg ...')
    plot_modes(mean_df, n_seeds, out_dir / 'fig_energy_modes_fullcompact_avg.png')

    print(f'\ndone. figures in {out_dir}/')


if __name__ == '__main__':
    main()
