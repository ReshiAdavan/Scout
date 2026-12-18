"""Change-to-output latency of --watch: time from writing or deleting one file to the matching
added/removed event on stdout. Usage: latency.py TREE KEYWORDS BINARY [extra mfind args...]
Prints p50/p95 over 20 changes, plus the match count of the tree."""
import os, pathlib, select, subprocess, sys, tempfile, time

tree, keywords, binary, extra = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
with tempfile.TemporaryDirectory() as directory:
    words = pathlib.Path(directory) / 'keywords.txt'
    words.write_text(pathlib.Path(keywords).read_text() + 'scoutlatencymarker\n')
    extra = [a.replace('{tmp}', directory) for a in extra]
    matches = len(subprocess.run([binary, tree, '--keywords', str(words), '--format', 'jsonl'], capture_output=True).stdout.splitlines())
    proc = subprocess.Popen([binary, tree, '--keywords', str(words), '--watch', '--poll-ms', '50', '--format', 'jsonl', *extra],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    def read(seconds):
        ready, _, _ = select.select([proc.stdout], [], [], seconds)
        if not ready: return None
        chunk = os.read(proc.stdout.fileno(), 1 << 22)
        if not chunk: raise RuntimeError('watch exited')
        return chunk
    def drain():  # until the watcher has been quiet for a second
        while read(1.0) is not None: pass
    def wait_for(text, seconds):
        deadline, tail = time.monotonic() + seconds, b''
        while time.monotonic() < deadline:
            chunk = read(0.01)
            if chunk is None: continue
            tail = tail[-64:] + chunk
            if text in tail: return True
        return False
    read(120); drain()
    target = pathlib.Path(tree) / 'scout-latency-probe.txt'
    times = []
    try:
        for i in range(20):
            start = time.perf_counter()
            if i % 2 == 0: target.write_text('scoutlatencymarker\n'); event = b'"added"'
            else: target.unlink(); event = b'"removed"'
            assert wait_for(event, 30), i
            times.append((time.perf_counter() - start) * 1000)
            drain()
    finally:
        proc.terminate(); proc.wait()
        if target.exists(): target.unlink()
    times.sort()
    print(f'{binary} {" ".join(extra)}: {matches} matches; p50 {times[9]:.0f} ms, p95 {times[18]:.0f} ms; raw {[round(t) for t in times]}')
