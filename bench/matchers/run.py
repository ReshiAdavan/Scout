"""Times matchers on one corpus for each keyword file here, with and without --ignore-case: each
binary in turn, plus the last one with SCOUT_MATCHER=dfa (automaton only), interleaved per run.
Usage: run.py CORPUS BINARY...  Prints the median and range of 9 runs after a warm-up."""
import os, pathlib, platform, subprocess, sys, time

here = pathlib.Path(__file__).parent
corpus, binaries = sys.argv[1], sys.argv[2:]
runs = [(b, b, {}) for b in binaries] + [(binaries[-1] + ' (dfa)', binaries[-1], {'SCOUT_MATCHER': 'dfa'})]
print('machine:', platform.platform(), os.cpu_count(), 'cpus; corpus', corpus, '; -c, 4 threads, interleaved, 1 warm-up then 9 runs')
for keywords in sorted(here.glob('*.txt')):
    for extra in ([], ['--ignore-case']):
        times, outputs = {label: [] for label, _, _ in runs}, set()
        for round in range(10):
            for label, binary, env in runs:
                cmd = [binary, corpus, '--keywords', str(keywords), '-c', '--threads', '4', *extra]
                start = time.perf_counter()
                result = subprocess.run(cmd, capture_output=True, env={**os.environ, **env})
                if round: times[label].append(time.perf_counter() - start)
                outputs.add(result.stdout)
        line = [keywords.stem + (' -i' if extra else '')]
        for label, values in times.items():
            values.sort()
            line.append(f'{label}: median {values[4]:.4f} ({values[0]:.4f} to {values[-1]:.4f})')
        print(' | '.join(line), '| same output' if len(outputs) == 1 else '| OUTPUT DIFFERS')
