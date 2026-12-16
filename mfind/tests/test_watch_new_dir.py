"""A file written into a brand-new directory is reported at once, not at the 30 s reconciliation.

On Linux the file can land before the new directory's watch is armed, so arming it must also
start a round that walks the directory."""
import json, os, pathlib, select, signal, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    (root / 'data').mkdir(); (root / 'data' / 'seed.txt').write_text('nothing\n')
    (root / 'keywords.txt').write_text('needle\n')
    proc = subprocess.Popen([binary, 'data', '--keywords', 'keywords.txt', '--watch', '--watch-backend', 'events',
                             '--format', 'jsonl', '--poll-ms', '50'], cwd=root, stdout=subprocess.PIPE)
    try:
        time.sleep(1)
        for i in range(5):
            nested = root / 'data' / f'new{i}' / 'deeper'
            nested.mkdir(parents=True); (nested / 'hit.txt').write_text('needle\n')
            deadline, seen = time.time() + 5, False
            while not seen and time.time() < deadline:
                if select.select([proc.stdout], [], [], 0.2)[0]:
                    line = proc.stdout.readline()
                    seen = f'new{i}/deeper/hit.txt' in line.decode()
            assert seen, f'no event within 5 s for new directory {i}'
    finally:
        proc.send_signal(signal.SIGINT); proc.wait(timeout=5)
print('New directory watch tests passed')
