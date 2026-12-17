"""Watch rounds limited to the files events named (SC-42) must end in the same state as a full search.

A watcher runs on a tree with nested directories and ignore rules while random edits happen:
creates, rewrites, same-size rewrites, deletes, renames (case-only ones too, where the filesystem
ignores case), files in new directories, symlinks, hard links,
ignored files and keyword edits. Replaying its added/removed events must always give exactly the
matches a fresh one-shot search finds, and most rounds must have looked at only the changed files.
"""
import collections, json, os, pathlib, random, select, signal, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())
if sys.platform not in ('linux', 'darwin'):
    print('incremental watch tests skipped (no filesystem events here)'); sys.exit(0)
rng = random.Random(42)
WORDS = ['alpha', 'beta', 'gamma', 'alphabet']

def body():
    return ' '.join(rng.choice(WORDS + ['x', 'y', 'zeta', '\n']) for _ in range(rng.randint(0, 30)))

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    tree = root / 'tree'
    for d in ['a', 'a/b', 'c', 'ignored']: (tree / d).mkdir(parents=True)
    (tree / '.gitignore').write_text('ignored/\n*.log\n')
    files = [tree / f'{d}/f{i}.txt' for d in ['a', 'a/b', 'c', '.'] for i in range(5)]
    for f in files: f.write_text(body())
    (root / 'keywords.txt').write_text('\n'.join(WORDS[:3]) + '\n')
    proc = subprocess.Popen([binary, 'tree', '--watch', '--poll-ms', '50', '--format', 'jsonl', '--stats'],
                            cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    state = collections.Counter()
    listed = []
    out_buffer = b''; err_buffer = b''

    def pump(seconds):
        global out_buffer, err_buffer
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            ready, _, _ = select.select([proc.stdout, proc.stderr], [], [], 0.02)
            for stream in ready:
                chunk = os.read(stream.fileno(), 1 << 20)
                if not chunk: raise RuntimeError('watch exited')
                if stream is proc.stdout: out_buffer += chunk
                else: err_buffer += chunk
            while b'\n' in out_buffer:
                line, out_buffer = out_buffer.split(b'\n', 1)
                event = json.loads(line)
                key = json.dumps(event['match'], sort_keys=True)
                state[key] += 1 if event['event'] == 'added' else -1
            while b'\n' in err_buffer:
                line, err_buffer = err_buffer.split(b'\n', 1)
                if line.startswith(b'{'): listed.append(json.loads(line)['statistics']['listedFiles'])

    def expected():
        result = subprocess.run([binary, 'tree', '--format', 'jsonl'], cwd=root, capture_output=True, timeout=30)
        return collections.Counter(json.dumps(json.loads(l), sort_keys=True) for l in result.stdout.splitlines() if l)

    def settle():
        # Wait until no new events arrive, then compare with a fresh search.
        pump(0.6)
        actual = +state
        want = expected()
        assert actual == want, (sorted(set(actual) ^ set(want))[:4])

    try:
        pump(1.5); settle()
        for step in range(60):
            action = rng.choice(['write', 'write', 'same-size', 'delete', 'create', 'rename', 'newdir', 'symlink', 'hardlink', 'ignored', 'keywords'])
            live = [f for f in files if f.exists()]
            if action == 'write' and live: rng.choice(live).write_text(body())
            elif action == 'same-size' and live:
                f = rng.choice(live); text = f.read_text()
                if text: f.write_text(text[::-1])
            elif action == 'delete' and live: rng.choice(live).unlink()
            elif action == 'create':
                f = tree / rng.choice(['a', 'a/b', 'c']) / f'n{step}.txt'; f.write_text(body()); files.append(f)
            elif action == 'rename' and live:
                f = rng.choice(live); target = f.with_name(f'r{step}.txt'); f.rename(target); files.append(target)
            elif action == 'newdir':
                d = tree / f'd{step}'; d.mkdir(); f = d / 'inner.txt'; f.write_text(body()); files.append(f)
            elif action == 'hardlink' and live:
                # Later writes through either name must update both (events name only one).
                target = tree / rng.choice(['a', 'c']) / f'h{step}.txt'; os.link(rng.choice(live), target); files.append(target)
            elif action == 'symlink' and live:
                os.symlink(rng.choice(live), tree / f'link{step}.txt')
            elif action == 'ignored':
                (tree / 'ignored' / f'i{step}.txt').write_text('alpha beta'); (tree / f'x{step}.log').write_text('gamma')
            elif action == 'keywords':
                (root / 'keywords.txt').write_text('\n'.join(rng.sample(WORDS, 3)) + '\n')
            if step % 3 == 2: settle()
            else: pump(0.15)
        settle()
        # On a case-insensitive filesystem (default APFS) the old spelling still resolves after a
        # case-only rename, so it must not survive as a second entry until the next reconciliation.
        probe = tree / 'Probe.tmp'; probe.write_text('')
        case_insensitive = (tree / 'probe.tmp').exists(); probe.unlink()
        if case_insensitive:
            for f in [f for f in files if f.exists() and f.name.islower()][:3]:
                f.rename(f.with_name(f.name.upper())); settle()
    finally:
        proc.send_signal(signal.SIGINT); proc.wait(timeout=10)
    small = [n for n in listed if n <= 3]   # rounds limited to the changed files
    full = [n for n in listed if n >= 10]   # rounds that walked the tree: it never holds fewer than 10 files
    assert len(small) >= 20 and len(full) >= 3, listed
print(f'Incremental watch tests passed ({len(listed)} rounds, {len(small)} limited to changed files, {len(full)} full)')
