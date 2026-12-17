"""Streamed one-shot output stays well-formed on errors and bounded in memory.

An unreadable file ends the run with exit 2 after earlier files were printed: the json
document must still be closed. A large file that sorts first must not make the printer hold
every later file's output until it is done.
"""
import json, os, pathlib, random, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    data = root / 'data'; data.mkdir()
    (root / 'keywords.txt').write_text('foo\n')
    (data / 'a.txt').write_text('foo\n')
    (data / 'z.txt').write_text('foo\n')
    (data / 'z.txt').chmod(0)
    if os.geteuid() != 0:
        for threads in ['1', '4']:
            r = subprocess.run([binary, 'data', '--format', 'json', '--threads', threads], cwd=root, capture_output=True, text=True, timeout=30)
            assert r.returncode == 2, r
            assert [m['file'] for m in json.loads(r.stdout)['matches']] == ['data/a.txt'], r.stdout
    (data / 'z.txt').chmod(0o644)
    r = subprocess.run([binary, 'missing', '--format', 'json'], cwd=root, capture_output=True, text=True, timeout=30)
    assert (r.returncode, r.stdout) == (2, ''), r

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    data = root / 'data'; data.mkdir()
    rng = random.Random(38)
    words = [f'w{i:02d}' for i in range(50)]
    (root / 'keywords.txt').write_text('\n'.join(words) + '\n')
    line = ' '.join(rng.choice(words) for _ in range(30)) + '\n'
    for i in range(60):
        (data / f'f{i:02d}.txt').write_text(line * (100_000 // len(line)))

    def peak_rss():
        child = subprocess.Popen([binary, 'data', '--format', 'jsonl', '--slice-kb', '1024'], cwd=root, stdout=subprocess.DEVNULL)
        _, status, usage = os.wait4(child.pid, 0)
        assert os.waitstatus_to_exitcode(status) == 0
        return usage.ru_maxrss

    # Peak RSS varies run to run with allocator and scheduling, so compare the best run with the
    # large file against the worst without it. Deferring the large file made it about 3x.
    small_only = max(peak_rss() for _ in range(3))
    (data / 'a_big.txt').write_text(('x' * 99 + '\n') * 20_000)  # above --slice-kb, sorts first
    with_large = min(peak_rss() for _ in range(3))
    assert with_large < 2 * small_only, (with_large, small_only)

    # A reader that starts late: workers must stop taking files once 16 MiB wait, not buffer it all.
    (data / 'a_big.txt').unlink()
    for i in range(60, 120): (data / f'f{i:03d}.txt').write_text(line * (100_000 // len(line)))
    child = subprocess.Popen([binary, 'data', '--format', 'jsonl'], cwd=root, stdout=subprocess.PIPE)
    time.sleep(1)
    printed = sum(len(chunk) for chunk in iter(lambda: child.stdout.read(1 << 20), b''))
    _, status, usage = os.wait4(child.pid, 0)
    assert os.waitstatus_to_exitcode(status) == 0
    rss = usage.ru_maxrss * (1 if sys.platform == 'darwin' else 1024)
    assert printed > 500 << 20 and rss < printed // 2, (printed, rss)

print('streaming: ok')
