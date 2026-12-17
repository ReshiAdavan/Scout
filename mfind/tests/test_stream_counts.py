"""Streamed one-shot counts must equal the collected path's (--cache): per-file and per-key counts
for --stats and --require-*, with profile rules that label one literal with two ids."""
import json, pathlib, random, subprocess, sys, tempfile

binary = str(pathlib.Path(sys.argv[1]).resolve())
rng = random.Random(41)
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    data = root / 'data'; data.mkdir()
    for i in range(60):
        (data / f'f{i:02d}.txt').write_text(' '.join(rng.choice(['old_api', 'foo', 'bar', 'x', 'y']) for _ in range(rng.randrange(0, 12))) + '\n')
    (root / 'keywords.txt').write_text('old_api\nfoo\nbar\nabsent\n')
    (root / 'scout.conf').write_text('version 1\nprofile p\nroot "data"\n'
                                     'keyword "legacy" "c" "old_api"\nkeyword "audit" "c" "old_api"\nkeyword "f" "c" "foo"\n')
    plain = ['data', '--keywords', 'keywords.txt']
    profile = ['--config', 'scout.conf', '--profile', 'p']
    cases = [(plain, []), (plain, ['--require-all', 'foo', '--require-all', 'old_api']), (plain, ['--require-any', 'bar', '--require-any', 'absent']),
             (profile, []), (profile, ['--require-all', 'legacy', '--require-all', 'f']), (profile, ['--require-any', 'audit'])]
    checked = 0
    for base, predicate in cases:
        for fmt in (['--format', 'json'], ['-c']):
            for threads in ('1', '4'):
                args = [*base, *predicate, *fmt, '--stats', '--threads', threads]
                cache = root / 'c.cache'
                if cache.exists(): cache.unlink()
                streamed = subprocess.run([binary, *args], cwd=root, capture_output=True, text=True, timeout=30)
                collected = subprocess.run([binary, *args, '--cache', str(cache)], cwd=root, capture_output=True, text=True, timeout=30)
                assert streamed.returncode == collected.returncode and streamed.stdout == collected.stdout, (args, streamed, collected)
                if streamed.returncode == 0:
                    a, b = (json.loads(r.stderr.splitlines()[-1])['statistics'] for r in (streamed, collected))
                    for key in ('occurrences', 'matchingFiles', 'files', 'keywords'):
                        assert a[key] == b[key], (args, key, a[key], b[key])
                    checked += 1
    assert checked >= 16, checked
print('Streamed count tests passed')
