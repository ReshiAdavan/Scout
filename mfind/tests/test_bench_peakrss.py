"""bench/peakrss.py times the command alone, not the helper's start-up or a first run of a new
binary, and reports the command's own peak RSS, not the high-water mark of the Python parent."""
import importlib.util, os, pathlib, shutil, statistics, subprocess, sys, time

source = pathlib.Path(__file__).resolve().parents[2] / 'bench' / 'peakrss.py'
spec = importlib.util.spec_from_file_location('peakrss', source)
peakrss = importlib.util.module_from_spec(spec); spec.loader.exec_module(peakrss)
true = shutil.which('true')
if not true or not (shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')):
    if os.environ.get('CI'): sys.exit('peakrss tests need a C compiler in CI')
    print('peakrss tests skipped (no C compiler)'); sys.exit(0)

times = [peakrss.run([true])[1] for _ in range(4)]
assert times[0] < 3 * statistics.median(times[1:]) + 0.005, times

def direct():
    started = time.perf_counter(); subprocess.run([true]); return time.perf_counter() - started
outside = statistics.median(direct() for _ in range(15))
inside = statistics.median(peakrss.run([true])[1] for _ in range(15))
assert inside <= outside + 0.002, (inside, outside)

ballast = bytearray(200 << 20)
for i in range(0, len(ballast), 4096): ballast[i] = 1
code, seconds, rss, _ = peakrss.run([true])
assert code == 0 and seconds > 0 and 0 < rss < 20 << 20, (code, seconds, rss)
print('peakrss tests passed')
