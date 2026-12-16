"""python3 bench/cache_layers.py BINARY TREE KEYWORDS

One-shot times, 3 runs each: no cache, a warm --cache, and a warm --cache after touching every
file (so each file is read and fingerprinted, but not re-matched). Prints the run statistics too."""
import json, pathlib, subprocess, sys, tempfile, time
binary, tree, keywords = sys.argv[1:4]
cache = str(pathlib.Path(tempfile.mkdtemp()) / 'c.cache')
def run(*extra):
    started = time.perf_counter()
    proc = subprocess.run([binary, tree, '--keywords', keywords, '--format', 'jsonl', '--stats', *extra], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    seconds = time.perf_counter() - started
    stats = json.loads(proc.stderr.decode().strip().splitlines()[-1])['statistics']
    return seconds, {k: stats[k] for k in ('occurrences', 'readFiles', 'scannedFiles', 'cacheHits')}
def touch_all():
    subprocess.run(['find', tree, '-type', 'f', '-exec', 'touch', '{}', '+'], check=True)
    time.sleep(2.5)  # past the 2 s racy window, so the new stats are trusted
for label, before, extra in [('no cache', None, ()), ('warm --cache', None, ('--cache', cache)), ('touch all, --cache', touch_all, ('--cache', cache))]:
    if extra: run(*extra)
    for _ in range(3):
        if before: before()
        seconds, stats = run(*extra)
        print(f'{label}: {seconds:.3f} s {stats}', flush=True)
