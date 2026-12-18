"""Times one-shot searches with many keywords: random identifiers of 6+ characters taken from the
corpus (make_sets.py). Usage: run.py TREE FILE_DIR BINARY...  Binaries run interleaved; prints the
median and range of 15 runs after a warm-up, and checks stdout and --stats counts are identical."""
import json, os, pathlib, platform, subprocess, sys, time
here = pathlib.Path(__file__).parent
bins = sys.argv[3:]
rows = []
for n in (100, 2000, 10000, 50000):
    rows.append((f'Tree, {n} kw, -c', [sys.argv[1], '--keywords', str(here / f'id{n}.txt'), '-c']))
    rows.append((f'One 24 MB file, {n} kw, -c', [sys.argv[2], '--keywords', str(here / f'id{n}.txt'), '-c']))
rows.append(('Tree, 2000 kw, text', [sys.argv[1], '--keywords', str(here / 'id2000.txt')]))
rows.append(('Tree, 10000 kw, --stats -c', [sys.argv[1], '--keywords', str(here / 'id10000.txt'), '-c', '--stats']))
rows.append(('Tree, 2000 kw, --stats -c', [sys.argv[1], '--keywords', str(here / 'id2000.txt'), '-c', '--stats']))

def counts(stderr):
    for line in reversed(stderr.decode().splitlines()):
        if line.startswith('{'):
            stats = json.loads(line).get('statistics', {})
            return json.dumps({k: stats.get(k) for k in ('occurrences', 'matchingFiles', 'files', 'keywords')}, sort_keys=True)
    return ''

print('machine:', platform.platform(), os.cpu_count(), 'cpus; default 4 threads; interleaved, median (min to max) of 15 after 1 warm-up')
for name, args in rows:
    times = {b: [] for b in bins}; outs = set()
    for round in range(16):
        for b in bins:
            start = time.perf_counter(); result = subprocess.run([b, *args], capture_output=True); elapsed = time.perf_counter() - start
            if result.returncode not in (0, 1): sys.exit(f"{b} failed: {result.stderr.decode()}")
            if round: times[b].append(elapsed)
            else: outs.add((result.stdout, counts(result.stderr)))
    line = [name] + [f'{b} {sorted(t)[7]:.4f} ({min(t):.4f} to {max(t):.4f})' for b, t in times.items()]
    print(' | '.join(line), '| same output' if len(outs) == 1 else '| OUTPUT DIFFERS', flush=True)
