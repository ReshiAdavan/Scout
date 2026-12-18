"""Incremental watch rounds key files by the root as the user spelled it, and a burst of more
changes than the watcher tracks (4,096) ends in one full round; both must match a fresh search.
On Linux each file is its own event, so the burst goes through the 4,096 limit; macOS coalesces
such a burst into a directory event, which also means a full round."""
import json, os, pathlib, select, signal, subprocess, sys, tempfile, time

binary = str(pathlib.Path(sys.argv[1]).resolve())
if sys.platform not in ('linux', 'darwin'):
    print('watch root tests skipped (no filesystem events here)'); sys.exit(0)

def watch(root, spelled):
    proc = subprocess.Popen([binary, spelled, '--watch', '--poll-ms', '50', '--format', 'jsonl', '--stats', '--keywords', 'keywords.txt'],
                            cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out, err, events, listed = b'', b'', [], []
    def pump(until, seconds=15):
        nonlocal out, err
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            ready, _, _ = select.select([proc.stdout, proc.stderr], [], [], 0.05)
            for stream in ready:
                chunk = os.read(stream.fileno(), 1 << 20)
                if not chunk: raise RuntimeError('watch exited: ' + err.decode())
                if stream is proc.stdout: out += chunk
                else: err += chunk
            while b'\n' in out:
                line, out = out.split(b'\n', 1); events.append(json.loads(line))
            while b'\n' in err:
                line, err = err.split(b'\n', 1)
                if line.startswith(b'{'): listed.append(json.loads(line)['statistics']['listedFiles'])
            if until(): return
        raise AssertionError('timed out')
    return proc, pump, events, listed

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory).resolve()
    tree = root / 'tree'; (tree / 'a').mkdir(parents=True)
    for i in range(12): (tree / 'a' / f'f{i}.txt').write_text('x')
    (root / 'keywords.txt').write_text('alpha\n')
    os.symlink(tree, root / 'link')
    for spelled in ['tree', 'tree/', './tree', str(tree), 'link']:
        proc, pump, events, listed = watch(root, spelled)
        try:
            pump(lambda: listed)
            name = f'new-{len(spelled)}-{spelled.count("/")}.txt'
            # The first rounds after start may walk the tree; the second write is an incremental round.
            (tree / 'a' / name).write_text('alpha')
            before = len(listed)
            pump(lambda: any(e['match']['file'].endswith(name) for e in events) and len(listed) > before)
            rounds = len(listed)  # counted once the stats line of the round that saw the file is in
            (tree / 'a' / name).write_text('x alpha')
            pump(lambda: sum(e['match']['file'].endswith(name) and e['event'] == 'added' for e in events) == 2 and len(listed) > rounds)
            event = [e for e in events if e['match']['file'].endswith(name)][-1]
            fresh = subprocess.run([binary, spelled, '--keywords', 'keywords.txt', '--format', 'jsonl'], cwd=root, capture_output=True, text=True)
            assert event['event'] == 'added' and json.dumps(event['match'], sort_keys=True) in {json.dumps(json.loads(l), sort_keys=True) for l in fresh.stdout.splitlines()}, (spelled, event)
            assert listed[-1] <= 3, (spelled, listed)
            (tree / 'a' / name).unlink()
            pump(lambda: sum(e['event'] == 'removed' for e in events) == 2)
        finally:
            proc.send_signal(signal.SIGINT); proc.wait(timeout=10)

    proc, pump, events, listed = watch(root, 'tree')
    try:
        pump(lambda: listed)
        burst = 4200  # above the 4,096 changed paths the watcher tracks
        # Stopped, the watcher cannot consume events, so they all reach one round.
        proc.send_signal(signal.SIGSTOP)
        for i in range(burst): (tree / 'a' / f'b{i}.txt').write_text('alpha')
        proc.send_signal(signal.SIGCONT)
        rounds = len(listed)
        pump(lambda: sum(e['event'] == 'added' for e in events) == burst and len(listed) > rounds, seconds=60)
        assert listed[-1] > burst, listed[rounds:]  # a full round lists the 12 older files too; 4,200 alone would be incremental
        fresh = subprocess.run([binary, 'tree', '--keywords', 'keywords.txt', '-c'], cwd=root, capture_output=True, text=True)
        assert len(fresh.stdout.splitlines()) == burst
    finally:
        proc.send_signal(signal.SIGINT); proc.wait(timeout=10)
print('Watch root spelling and burst tests passed')
