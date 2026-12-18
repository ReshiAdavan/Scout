"""An interrupted one-shot search ends with the signal's status, never exit 0 with no output."""
import os, pathlib, signal, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    (root / 'data').mkdir()
    (root / 'data' / 'big.txt').write_bytes(b'foo bar\n' * (5 << 20))  # 40 MB: still matching when the signal arrives
    (root / 'keywords.txt').write_text('foo\n')
    proc = subprocess.Popen([binary, 'data', '--keywords', 'keywords.txt', '--threads', '1'], cwd=root, stdout=subprocess.DEVNULL)
    time.sleep(0.3)  # past start-up, inside the scan
    proc.send_signal(signal.SIGINT)
    code = proc.wait(timeout=30)
    assert code == -signal.SIGINT, code
print('Interrupt tests passed')

# An interrupt while the cache is being saved never leaves the temporary file behind.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    (root / 'data').mkdir()
    for i in range(200): (root / 'data' / f'f{i:03d}.txt').write_text('foo bar\n' * 2000)
    (root / 'keywords.txt').write_text('foo\nbar\n')
    run = [binary, 'data', '--keywords', 'keywords.txt', '--cache', 'scout.cache', '--index-mb', '200']
    started = time.perf_counter(); subprocess.run(run, cwd=root, stdout=subprocess.DEVNULL, check=True)
    whole = time.perf_counter() - started
    (root / 'scout.cache').unlink()
    for step in range(10):
        proc = subprocess.Popen(run, cwd=root, stdout=subprocess.DEVNULL)
        time.sleep(whole * step / 10)
        proc.send_signal(signal.SIGINT); proc.wait(timeout=30)
        assert not list(root.glob('scout.cache.tmp.*')), step
print('Interrupted cache save tests passed')
