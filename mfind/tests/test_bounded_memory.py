# SC-32: --max-file-mb skips and reports oversized files; tokenized peak memory stays bounded.
import json, os, pathlib, resource, signal, subprocess, sys, tempfile, time
binary = str(pathlib.Path(sys.argv[1]).resolve())


def run(root, *args):
    return subprocess.run([binary, 'data', *args], cwd=root, capture_output=True, text=True, timeout=30)


with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('needle\n')
    (root / 'data' / 'small.txt').write_text('a needle\n')
    big = root / 'data' / 'big.txt'
    big.write_bytes(b'needle\n' + b'x' * (2 * 1024 * 1024))

    # Default limit (256 MB): both files are searched, nothing reported.
    r = run(root, '--count', '--stats')
    assert r.returncode == 0 and 'skipped' not in r.stderr, r
    assert 'data/big.txt' in r.stdout and json.loads(r.stderr.splitlines()[-1])['statistics']['oversizedFiles'] == 0, r

    # Over the limit: skipped, named on stderr, counted in --stats; other results unchanged.
    r = run(root, '--max-file-mb', '1', '--format', 'jsonl', '--stats')
    lines = r.stderr.splitlines()
    assert r.returncode == 0, r
    assert lines[0] == 'mfind: skipped 1 file(s) larger than --max-file-mb 1: data/big.txt', lines
    assert json.loads(lines[-1])['statistics']['oversizedFiles'] == 1, lines
    assert [json.loads(x)['file'] for x in r.stdout.splitlines()] == ['data/small.txt'], r.stdout

    # Only oversized files matched: exit 1 (no matches), still reported.
    (root / 'data' / 'small.txt').write_text('nothing\n')
    r = run(root, '--max-file-mb', '1')
    assert r.returncode == 1 and 'data/big.txt' in r.stderr, r

    for bad in ['0', 'x', '2000000']:
        r = run(root, '--max-file-mb', bad)
        assert r.returncode == 2, (bad, r)

    # Watch: reported once, again only when the set changes.
    with (root / 'out').open('w') as out, (root / 'err').open('w') as err:
        proc = subprocess.Popen([binary, 'data', '--watch', '--poll-ms', '50', '--watch-backend', 'poll', '--max-file-mb', '1'],
                                cwd=root, stdout=out, stderr=err)
        try:
            time.sleep(.5)
            assert (root / 'err').read_text().count('skipped') == 1, (root / 'err').read_text()
            big.write_bytes(b'needle\n')  # shrinks under the limit
            deadline = time.monotonic() + 5
            while 'big.txt' not in (root / 'out').read_text():
                assert time.monotonic() < deadline, 'shrunk file never searched'
                time.sleep(.05)
            assert (root / 'err').read_text().count('skipped') == 1
        finally:
            proc.send_signal(signal.SIGINT); proc.wait(timeout=5)

# The ident tokenizer's offset map is no longer 8 bytes per input byte. 24 MB of identifier-heavy
# text (a run break at every joining underscore) used to peak near 10x the file; it now stays under 5x.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('getUserName\n')
    line = b'int set_item_count(void); char *itemLabel = itemLabelFor(set_item_count());\n'
    (root / 'data' / 'big.txt').write_bytes(line * (24 * 1024 * 1024 // len(line)))
    size = (root / 'data' / 'big.txt').stat().st_size
    for tokenizer in ['unicode', 'ident']:
        pid = os.fork()
        if pid == 0:  # a fresh child, so ru_maxrss is not inherited from this Python process
            os.chdir(root); fd = os.open(os.devnull, os.O_WRONLY); os.dup2(fd, 1)
            os.execv(binary, [binary, 'data', '--tokenizer', tokenizer, '--ignore-case', '--count'])
        _, status, usage = os.wait4(pid, 0)
        peak = usage.ru_maxrss * (1 if sys.platform == 'darwin' else 1024)
        assert os.waitstatus_to_exitcode(status) == 1, status
        assert peak < 5 * size, (tokenizer, peak, size)
print('bounded memory tests passed')
