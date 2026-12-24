#!/usr/bin/env python3
"""Collect the README benchmark results (Linux): time and peak RSS for each
allocator, preloaded with LD_PRELOAD, as JSON for plot_benchmarks.py.

  doc/run_benchmarks.py --alloc Hoard=build/libhoard.so \
      --alloc mimalloc=/path/libmimalloc.so --alloc jemalloc=/path/libjemalloc.so \
      --alloc glibc= --bench benchmarks --ci benchmarks/ci/build \
      --numa-node 1 --threads 1,2,4,8,16,32,64,96 -o doc/bench_results.json

Runs are interleaved across allocators (trial-major) and the median is kept.
"""
import argparse, json, os, re, statistics, subprocess, sys, tempfile, time, platform

def run(cmd, lib, node):
    env = dict(os.environ)
    if lib:
        env['LD_PRELOAD'] = lib
    with tempfile.NamedTemporaryFile('r') as tf:
        pre = ['/usr/bin/time', '-o', tf.name, '-f', '%e %M']
        if node is not None:
            pre += ['numactl', '-N', str(node), '-m', str(node)]
        p = subprocess.run(pre + cmd, env=env, capture_output=True, text=True)
        wall, rss = tf.read().split()[-2:]
    out = p.stdout + p.stderr
    if p.returncode != 0:
        return None
    v = {'wall': float(wall), 'rss_mb': int(rss) / 1024.0}
    m = re.search(r'Throughput\s*=\s*([0-9.]+)', out) or re.search(r'throughput: ([0-9.]+)', out)
    if m:
        v['throughput'] = float(m.group(1))
    m = (re.search(r'time=([0-9.]+)', out) or re.search(r'Time elapsed = ([0-9.]+)', out)
         or re.search(r'Average execution time = ([0-9.]+)', out))
    if m:
        v['time'] = float(m.group(1))
    return v

def median_of(trials):
    ok = [t for t in trials if t]
    if not ok:
        return None
    return {k: statistics.median(t[k] for t in ok if k in t) for k in ok[0]}

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--alloc', action='append', required=True, help='Name=path (empty path = system malloc)')
    ap.add_argument('--bench', required=True, help='benchmarks/ directory (larson, threadtest, linux-scalability)')
    ap.add_argument('--ci', required=True, help='directory of built benchmarks/ci programs')
    ap.add_argument('--prodcons', help='prodcons binary (default: BENCH/prodcons/prodcons)')
    ap.add_argument('--numa-node', type=int)
    ap.add_argument('--threads', default='1,2,4,8,16,32,64,96')
    ap.add_argument('--trials', type=int, default=3)
    ap.add_argument('-o', '--output', required=True)
    a = ap.parse_args()
    allocs = [tuple(x.split('=', 1)) for x in a.alloc]
    B, C = a.bench, a.ci
    PC = a.prodcons or f'{B}/prodcons/prodcons'
    threads = [int(t) for t in a.threads.split(',')]

    sweeps = {
        'larson':            lambda t: [f'{B}/larson/larson', '5', '8', '1000', '5000', '100', '4141', str(t)],
        'threadtest':        lambda t: [f'{B}/threadtest/threadtest', str(t), '10000', '100000', '0', '8'],
        'linux-scalability': lambda t: [f'{B}/linux-scalability/linux-scalability', '8', '5000000', str(t)],
    }
    suite = {
        'larson-8t':        [f'{B}/larson/larson', '10', '7', '8', '1000', '10000', '1', '8'],
        'larson-wide-64t':  [f'{B}/larson/larson', '5', '16', '4096', '1000', '10000', '1', '64'],
        'threadtest-64':    [f'{B}/threadtest/threadtest', '64', '300000', '10000', '0', '8'],
        'linux-scal-50':    [f'{B}/linux-scalability/linux-scalability', '8', '5000000', '50'],
        'sh6bench':         [f'{C}/sh6bench', '30000000'],
        'sh8bench-16':      [f'{C}/sh8bench', '16'],
        'cfrac':            [f'{C}/cfrac', '50000000'],
        'xmalloc-32':       [f'{C}/xmalloc_test', '32', '2000000'],
        'alloc_test-64':    [f'{C}/alloc_test', '64'],
        'mstress-16':       [f'{C}/mstress', '16', '50', '20'],
        'rptest-16':        [f'{C}/rptest', '16'],
        'rptest-64':        [f'{C}/rptest', '64'],
        'malloc_large':     [f'{C}/malloc_large', '2000000'],
        'prodcons-16':      [PC, '16', '16', '5000000', '16', '256', '1000000'],
        'prodcons-wide':    [PC, '32', '32', '3000000', '16', '32768', '20000', '64'],
        'cache-scratch-64': [f'{C}/cache_scratch', '64', '1000', '8', '100000'],
        'cache-thrash-64':  [f'{C}/cache_thrash', '64', '50000', '8', '100000'],
    }
    res = {'meta': {'date': time.strftime('%Y-%m-%d'), 'host': platform.processor() or platform.machine(),
                    'cpu': subprocess.run(['sh', '-c', "lscpu | sed -n 's/^Model name: *//p'"], capture_output=True, text=True).stdout.strip(),
                    'numa_node': a.numa_node, 'trials': a.trials, 'allocators': [n for n, _ in allocs],
                    'threads': threads},
           'sweeps': {}, 'suite': {}}
    for name, mk in sweeps.items():
        res['sweeps'][name] = {}
        for t in threads:
            tr = {n: [] for n, _ in allocs}
            for _ in range(a.trials):
                for n, lib in allocs:
                    tr[n].append(run(mk(t), lib, a.numa_node))
            res['sweeps'][name][t] = {n: median_of(v) for n, v in tr.items()}
            print(name, t, {n: res['sweeps'][name][t][n] for n in tr}, flush=True)
    for name, cmd in suite.items():
        tr = {n: [] for n, _ in allocs}
        for _ in range(a.trials):
            for n, lib in allocs:
                tr[n].append(run(cmd, lib, a.numa_node))
        res['suite'][name] = {n: median_of(v) for n, v in tr.items()}
        print(name, res['suite'][name], flush=True)
    with open(a.output, 'w') as f:
        json.dump(res, f, indent=1)

if __name__ == '__main__':
    main()
