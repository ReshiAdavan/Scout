"""--index-mb keeps what fits, and what it keeps is used on the next run.

A snapshot saved after eviction must load again (its size estimate must not grow on load), and
over budget, files whose retained entry changed this round are kept before the rest. An
entry larger than the whole budget is dropped on its own and never pushes out entries that fit.
Eviction never changes the results, and unchanged, trusted files are not opened.
"""
import json, pathlib, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())

def stats(root, *args):
    r = subprocess.run([binary, 'data', '--stats', '--cache', '.cache/index', *args], cwd=root, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    statistics = json.loads(r.stderr.splitlines()[-1])['statistics']
    statistics.pop('files'); return statistics

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('needle\n')
    for i in range(400): (root / 'data' / f'f{i:03d}.txt').write_text('needle ' * 40)
    first = stats(root, '--index-mb', '2')
    assert first['evictedFiles'] > 0, first
    for _ in range(2):
        again = stats(root, '--index-mb', '2')
        assert again['cacheHits'] == 400 - first['evictedFiles'], (first, again)

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('a\n')
    a, b = root / 'data' / 'a', root / 'data' / 'b'
    a.write_text('a' * 2000); b.write_text('a' * 2500)  # one fits in 1 MB, both do not
    assert stats(root, '--index-mb', '1')['evictedFiles'] == 1
    a.write_text('a' * 1999 + '\n')
    assert stats(root, '--index-mb', '1')['evictedFiles'] == 1
    # With no edits, a file rescanned only because it was evicted is not treated as edited,
    # so the same file stays evicted instead of the two taking turns.
    runs = [stats(root, '--index-mb', '1')['scannedBytes'] for _ in range(3)]
    assert len(set(runs)) == 1, runs

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('a\n')
    for i in range(50): (root / 'data' / f's{i:02d}').write_text('a' * 20)
    (root / 'data' / 'z').write_text('a' * 8000)  # alone over 1 MB of results
    unlimited = stats(root, '--index-mb', '64')['occurrences']
    time.sleep(2.5)  # past the racy window, so the stats stored next are trusted
    for run in range(3):
        st = stats(root, '--index-mb', '1')
        assert st['occurrences'] == unlimited, (st, unlimited)
        if run: assert st['cacheHits'] == 50 and st['scannedFiles'] == 1 and st['readFiles'] == 1, st  # unchanged files are not opened
print('cache budget tests passed')
