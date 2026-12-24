#!/usr/bin/env python3
"""Plot the README benchmark graphs from doc/bench_results.json
(collected by doc/run_benchmarks.py).

  python3 doc/plot_benchmarks.py [doc/bench_results.json]

Writes doc/bench_*.png next to this script.
"""
import json, os, sys
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter, NullFormatter

HERE = os.path.dirname(os.path.abspath(__file__))
COLORS = {'Hoard': '#2a9d4b', 'mimalloc': '#2f6db3', 'jemalloc': '#d1495b', 'glibc': '#8a63a8'}
MARKERS = {'Hoard': 'o', 'mimalloc': 's', 'jemalloc': '^', 'glibc': 'D'}

plt.rcParams.update({
    'font.size': 9, 'axes.titlesize': 10, 'axes.labelsize': 9, 'legend.fontsize': 8,
    'xtick.labelsize': 8, 'ytick.labelsize': 8, 'axes.grid': True, 'grid.color': '#dddddd',
    'grid.linewidth': 0.5, 'axes.spines.top': False, 'axes.spines.right': False,
})

def save(fig, name):
    fig.savefig(os.path.join(HERE, f'{name}.png'), dpi=110, bbox_inches='tight', facecolor='white')
    plt.close(fig)

def plain(x, _):
    return f'{x:g}'

def ratio(x, _):
    return f'{x:g}' if x >= 1 else f'1/{1 / x:g}'

def sweep(res, bench, metric, ylabel, title, name, scale=1.0, logy=True):
    data = res['sweeps'][bench]
    threads = sorted(int(t) for t in data)
    allocs = res['meta']['allocators']
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8, 2.9))
    for a in allocs:
        ys = [data[str(t)][a][metric] * scale if data[str(t)].get(a) else None for t in threads]
        ms = [data[str(t)][a]['rss_mb'] if data[str(t)].get(a) else None for t in threads]
        kw = dict(color=COLORS.get(a), marker=MARKERS.get(a, 'o'), markersize=4, linewidth=1.6 if a == 'Hoard' else 1.1, label=a)
        ax1.plot(threads, ys, **kw)
        ax2.plot(threads, ms, **kw)
    for ax in (ax1, ax2):
        ax.set_xscale('log', base=2)
        ax.set_xticks(threads)
        ax.xaxis.set_major_formatter(FuncFormatter(plain))
        ax.xaxis.set_minor_formatter(NullFormatter())
        ax.set_xlabel('threads')
    if logy:
        ax1.set_yscale('log')
        ax1.yaxis.set_major_formatter(FuncFormatter(plain))
    ax1.set_ylabel(ylabel)
    ax1.set_title(title)
    ax2.set_ylabel('peak RSS (MB)')
    ax2.set_title('Peak memory (lower is better)')
    ax2.set_ylim(bottom=0)
    ax1.legend(frameon=False, ncol=2)
    fig.tight_layout()
    save(fig, name)

def summary(res, name):
    suite = res['suite']
    allocs = [a for a in res['meta']['allocators'] if a != 'Hoard']
    names = [n for n in suite if suite[n].get('Hoard')]
    def perf(v):  # time-like: lower is better
        return v['time'] if 'time' in v else (1.0 / v['throughput'] if 'throughput' in v else v['wall'])
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8, 0.26 * len(names) + 1.2), sharey=True)
    h = 0.8 / len(allocs)
    for i, a in enumerate(allocs):
        ys = [k + (i - (len(allocs) - 1) / 2) * h for k in range(len(names))]
        t = [perf(suite[n][a]) / perf(suite[n]['Hoard']) if suite[n].get(a) else float('nan') for n in names]
        m = [suite[n][a]['rss_mb'] / suite[n]['Hoard']['rss_mb'] if suite[n].get(a) else float('nan') for n in names]
        ax1.barh(ys, t, height=h, color=COLORS.get(a), label=a)
        ax2.barh(ys, m, height=h, color=COLORS.get(a), label=a)
    for ax, title in ((ax1, 'Time relative to Hoard'), (ax2, 'Peak memory relative to Hoard')):
        ax.set_xscale('log', base=2)
        ax.xaxis.set_major_formatter(FuncFormatter(ratio))
        ax.axvline(1.0, color=COLORS['Hoard'], linewidth=1.5)
        ax.set_title(title + '\n(>1: Hoard is better)')
        ax.grid(axis='y', visible=False)
    ax1.set_yticks(range(len(names)))
    ax1.set_yticklabels(names)
    ax1.invert_yaxis()
    fig.legend(*ax1.get_legend_handles_labels(), frameon=False, loc='lower center', ncol=len(allocs), bbox_to_anchor=(0.5, -0.03))
    fig.tight_layout(rect=(0, 0.03, 1, 1))
    save(fig, name)

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, 'bench_results.json')
    with open(path) as f:
        res = json.load(f)
    sweep(res, 'larson', 'throughput', 'M ops/s', 'Larson throughput (higher is better)', 'bench_larson', scale=1e-6)
    sweep(res, 'threadtest', 'time', 'seconds', 'threadtest time (lower is better)', 'bench_threadtest')
    sweep(res, 'linux-scalability', 'time', 'seconds', 'linux-scalability time (lower is better)', 'bench_linuxscal')
    summary(res, 'bench_summary')

if __name__ == '__main__':
    main()
