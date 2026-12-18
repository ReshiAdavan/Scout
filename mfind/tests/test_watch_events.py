# SC-31: an idle --watch reads nothing; real changes are picked up with either backend.
import json, os, pathlib, signal, subprocess, sys, tempfile, time
binary = str(pathlib.Path(sys.argv[1]).resolve())


def wait_for(predicate, what, proc, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None: raise AssertionError('watcher exited while waiting for ' + what + ': ' + proc.stderr_text())
        if predicate(): return
        time.sleep(.05)
    raise AssertionError('timed out waiting for ' + what)


def complete_lines(path):
    # The watcher may be mid-write: ignore a last line without its newline.
    text = path.read_text()
    return text.splitlines() if text.endswith('\n') else text.splitlines()[:-1]


def stats(root):
    lines = complete_lines(root / 'errors')
    return [json.loads(x)['statistics'] for x in lines if x.startswith('{"statistics"')]


def run_watch(root, backend, extra=()):
    out = (root / 'events').open('w'); err = (root / 'errors').open('w')
    proc = subprocess.Popen([binary, 'data', '--watch', '--poll-ms', '50', '--format', 'jsonl', '--stats',
                             '--watch-backend', backend, *extra], cwd=root, stdout=out, stderr=err, text=True)
    proc.stderr_text = lambda: (root / 'errors').read_text()
    return proc, out, err


def events(root):
    # Flatten {"event": ..., "match": {...}} so checks read e['file'], e['keyword'].
    return [{'event': x['event'], **x['match']} for x in map(json.loads, complete_lines(root / 'events'))]


def stop(proc, out, err):
    try:
        proc.send_signal(signal.SIGINT); assert proc.wait(timeout=3) == 0
    finally:
        if proc.poll() is None: proc.kill(); proc.wait()
        out.close(); err.close()


def make_tree(root):
    (root / 'data' / 'sub').mkdir(parents=True)
    for i in range(20): (root / 'data' / f'f{i}.txt').write_text('nothing\n' * 50)
    (root / 'data' / 'a.txt').write_text('foo one\n')
    (root / 'keywords.txt').write_text('foo\n')
    backdate(root / 'data')


def backdate(top):
    # Files changed in the last 2 s are "racily clean": their stat is not trusted yet (SC-31).
    # That counts ctime too, which cannot be set back, so wait out the window as well.
    old = time.time() - 60
    for p in top.rglob('*'): os.utime(p, (old, old))
    time.sleep(2.1)


for backend in ['poll', 'auto', 'events']:
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory); make_tree(root)
        # fseventsd can hand out events for writes made just before the stream started with ids
        # after it; let them drain so "idle" really means nothing changed since startup.
        if sys.platform == 'darwin': time.sleep(1.5)
        proc, out, err = run_watch(root, backend)
        try:
            wait_for(lambda: len(stats(root)) >= 1, 'first round', proc)
            first = stats(root)[0]
            assert first['readFiles'] == 21, first
            time.sleep(.6)
            idle = stats(root)[1:]
            if backend == 'poll':
                assert idle, 'poll backend should keep running rounds'
            else:
                assert not idle, f'{backend}: idle rounds ran without changes: {idle}'
            assert all(s['readFiles'] == 0 and s['readBytes'] == 0 for s in idle), idle
            before = len(stats(root))

            # Modify an existing file.
            (root / 'data' / 'f3.txt').write_text('a foo appears\n')
            wait_for(lambda: any(e.get('file', '').endswith('f3.txt') for e in events(root)), 'modified file', proc)
            wait_for(lambda: any(s['readFiles'] for s in stats(root)[before:]), 'stats of the round that read it', proc)
            changed = [s for s in stats(root)[before:] if s['readFiles']]
            assert changed and all(s['readFiles'] == 1 for s in changed), changed

            # Create a file in a new directory created after the watch started.
            (root / 'data' / 'new' / 'deep').mkdir(parents=True)
            (root / 'data' / 'new' / 'deep' / 'n.txt').write_text('foo\n')
            wait_for(lambda: any(e.get('file', '').endswith('n.txt') for e in events(root)), 'file in new directory', proc)

            # Rename and delete.
            os.rename(root / 'data' / 'a.txt', root / 'data' / 'sub' / 'b.txt')
            wait_for(lambda: any(e.get('file', '').endswith('b.txt') for e in events(root)), 'renamed file', proc)
            (root / 'data' / 'f3.txt').unlink()
            wait_for(lambda: any(e.get('event') == 'removed' and e.get('file', '').endswith('f3.txt') for e in events(root)), 'deleted file', proc)

            # Keyword file edits are seen without touching the tree.
            (root / 'keywords.txt').write_text('foo\nnothing\n')
            wait_for(lambda: any(e.get('keyword') == 'nothing' for e in events(root)), 'keyword change', proc)
        finally:
            stop(proc, out, err)

# A same-size rewrite that restores mtime is still noticed (ctime changes), and
# --verify-content hashes every file each round.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); make_tree(root)
    target = root / 'data' / 'f5.txt'
    st = os.stat(target)
    proc, out, err = run_watch(root, 'poll')
    try:
        wait_for(lambda: len(stats(root)) >= 2, 'two rounds', proc)
        assert stats(root)[1]['readFiles'] == 0, stats(root)[1]
        target.write_text(('foo' + 'nothing\n' * 50)[:len('nothing\n') * 50])
        os.utime(target, ns=(st.st_atime_ns, st.st_mtime_ns))
        wait_for(lambda: any(e.get('file', '').endswith('f5.txt') for e in events(root)), 'same-size edit', proc)
    finally:
        stop(proc, out, err)
    proc, out, err = run_watch(root, 'poll', ['--verify-content'])
    try:
        wait_for(lambda: len(stats(root)) >= 2, 'two rounds', proc)
        assert stats(root)[1]['readFiles'] == 21 and stats(root)[1]['scannedFiles'] == 0, stats(root)[1]
    finally:
        stop(proc, out, err)

# Warm --cache startup: an unchanged tree is served from stored stats without reading files.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); make_tree(root)
    args = [binary, 'data', '--cache', '.cache/index', '--stats', '--format', 'jsonl']
    cold = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=15)
    warm = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=15)
    s = json.loads(warm.stderr.splitlines()[-1])['statistics']
    assert cold.returncode == warm.returncode == 0 and cold.stdout == warm.stdout, (cold, warm)
    assert s['readFiles'] == 0 and s['cacheHits'] == 21, s

# A cache inside the watched tree must not trigger rounds when Scout writes it.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); make_tree(root)
    proc, out, err = run_watch(root, 'auto', ['--cache', 'data/.scout/index'])
    try:
        wait_for(lambda: len(stats(root)) >= 1, 'first round', proc)
        (root / 'data' / 'f1.txt').write_text('foo\n')
        wait_for(lambda: any(e.get('file', '').endswith('f1.txt') for e in events(root)), 'change with cache in tree', proc)
        # FSEvents may report one write in two batches (one extra cheap round); after that the
        # cache writes Scout makes must not keep triggering rounds.
        time.sleep(.5)
        rounds = len(stats(root)); time.sleep(.6)
        assert len(stats(root)) == rounds, stats(root)[rounds:]
    finally:
        stop(proc, out, err)

# Racily clean: a file modified within 2 s of being read is hashed again rather than trusted.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir(); (root / 'keywords.txt').write_text('foo\n')
    (root / 'data' / 'new.txt').write_text('foo\n')
    args = [binary, 'data', '--cache', '.cache/index', '--stats', '--format', 'jsonl']
    subprocess.run(args, cwd=root, capture_output=True, timeout=15)
    fresh = json.loads(subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=15).stderr.splitlines()[-1])['statistics']
    assert fresh['readFiles'] == 1 and fresh['cacheHits'] == 1, fresh
    backdate(root / 'data')
    subprocess.run(args, cwd=root, capture_output=True, timeout=15)  # stores the now-trusted stat
    settled = json.loads(subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=15).stderr.splitlines()[-1])['statistics']
    assert settled['readFiles'] == 0, settled

# Ignored paths and Scout's own output inside the tree cause no rounds; changing .gitignore
# re-arms the watcher so a directory that stops being ignored is searched and watched.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); make_tree(root)
    (root / 'data' / '.gitignore').write_text('build/\n'); (root / 'data' / 'build').mkdir()
    log = (root / 'data' / 'log.txt').open('w')
    out = (root / 'events').open('w')
    proc = subprocess.Popen([binary, 'data', '--watch', '--poll-ms', '50', '--format', 'jsonl', '--stats', '--watch-backend', 'events'],
                            cwd=root, stdout=out, stderr=log, text=True)
    proc.stderr_text = lambda: (root / 'data' / 'log.txt').read_text()
    rounds = lambda: (root / 'data' / 'log.txt').read_text().count('"statistics"')
    try:
        wait_for(lambda: rounds() >= 1, 'first round', proc)
        time.sleep(.3)
        start = rounds()
        for i in range(10): (root / 'data' / 'build' / f'o{i}.txt').write_text('foo\n'); time.sleep(.02)
        time.sleep(.5)
        assert rounds() == start, f'ignored writes or own --stats output caused {rounds() - start} rounds'
        (root / 'data' / '.gitignore').write_text('')
        wait_for(lambda: any(e.get('file', '').endswith('build/o3.txt') for e in events(root)), 'unignored directory searched', proc)
        (root / 'data' / 'build' / 'late.txt').write_text('foo\n')
        wait_for(lambda: any(e.get('file', '').endswith('build/late.txt') for e in events(root)), 'unignored directory watched', proc)
    finally:
        stop(proc, out, log)

# Bad backend name is a usage error.
bad = subprocess.run([binary, '--watch-backend', 'magic'], capture_output=True, text=True)
assert bad.returncode == 2 and 'Watch backend' in bad.stderr, bad
print('watch events tests passed')
