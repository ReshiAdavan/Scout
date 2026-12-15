import json, os, pathlib, signal, subprocess, sys, tempfile, time
binary = str(pathlib.Path(sys.argv[1]).resolve())


def wait_for(predicate, what, proc, timeout=5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None: raise AssertionError('Watcher exited while waiting for ' + what)
        if predicate(): return
        time.sleep(.05)
    raise AssertionError('Timed out waiting for ' + what)


def watch(root, args, check):
    with (root / 'events').open('w') as out, (root / 'errors').open('w') as err:
        proc = subprocess.Popen([binary, *args, '--watch', '--poll-ms', '50', '--format', 'jsonl'],
                                cwd=root, stdout=out, stderr=err, text=True)
        events = lambda: [json.loads(x) for x in (root / 'events').read_text().splitlines()]
        errors = lambda: (root / 'errors').read_text()
        try:
            check(proc, events, errors)
            proc.send_signal(signal.SIGINT); assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()


with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'data' / 'a').write_text('foo bar baz\n')
    kw = root / 'keywords.txt'; kw.write_text('foo\n')

    def plain(proc, events, errors):
        wait_for(lambda: len(events()) == 1, 'initial event', proc)
        # Missing keyword file: keep last configuration, one diagnostic, no events.
        kw.unlink(); time.sleep(.4)
        assert proc.poll() is None and len(events()) == 1
        assert errors().count('keeping last valid configuration') == 1, errors()
        # Empty (mid-write) file is not activated.
        kw.write_text(''); time.sleep(.4)
        assert len(events()) == 1, events()
        # Recovery by atomic replacement activates the new list.
        tmp = root / 'kw.tmp'; tmp.write_text('bar\n'); os.replace(tmp, kw)
        wait_for(lambda: len(events()) == 3, 'swap events', proc)
        assert sorted((e['event'], e['match']['keyword']) for e in events()[1:]) == [('added', 'bar'), ('removed', 'foo')]
        assert 'configuration recovered' in errors()
        # Rapid rewrites settle to the final content.
        for word in ['qux', 'zzz', 'baz']: kw.write_text(word + '\n')
        wait_for(lambda: any(e['event'] == 'added' and e['match']['keyword'] == 'baz' for e in events()), 'baz', proc)
    watch(root, ['data'], plain)

    conf = root / 'scout.conf'
    good = 'version 1\nprofile p\nroot "data"\nkeyword "k1" "t" "foo"\n'
    conf.write_text(good)

    def profile(proc, events, errors):
        wait_for(lambda: len(events()) == 1, 'initial profile event', proc)
        conf.write_text('version 1\nprofile p\nroot "data"\nbogus "x"\nkeyword "k1" "t" "foo"\n'); time.sleep(.4)
        assert len(events()) == 1 and errors().count('Unknown profile setting') == 1, errors()
        conf.write_text(good.replace('"foo"', '"baz"'))
        wait_for(lambda: len(events()) == 3, 'profile swap', proc)
    watch(root, ['--config', 'scout.conf', '--profile', 'p'], profile)

    # Changes that only fail when a round runs (missing root, unknown query ID) are rolled back.
    conf.write_text(good)
    def round_failures(proc, events, errors):
        wait_for(lambda: len(events()) == 1, 'initial event', proc)
        conf.write_text(good.replace('root "data"', 'root "nope"')); time.sleep(.5)
        assert proc.poll() is None and len(events()) == 1, errors()
        assert errors().count('No such directory') == 1, errors()
        conf.write_text(good.replace('keyword "k1" "t" "foo"', 'keyword "k2" "t" "bar"')); time.sleep(.5)
        assert proc.poll() is None and len(events()) == 1 and 'Unknown query keyword ID: k1' in errors(), errors()
        conf.write_text(good.replace('"foo"', '"baz"'))
        wait_for(lambda: len(events()) == 3, 'valid change after failures', proc)
        assert 'configuration recovered' in errors()
    watch(root, ['--config', 'scout.conf', '--profile', 'p', '--require-all', 'k1'], round_failures)

    # Startup stays strict, and one-shot errors are unchanged.
    kw.unlink()
    r = subprocess.run([binary, 'data', '--watch'], cwd=root, capture_output=True, text=True, timeout=5)
    assert r.returncode == 2 and 'Cannot read keywords' in r.stderr, r
print('Transactional watch configuration reload tests passed')
