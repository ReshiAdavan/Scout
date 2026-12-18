"""One-shot fast paths must print exactly what the full pipeline prints.

A run with --cache goes through the full pipeline: every match is fingerprinted, located,
given context and UTF-16 ranges, kept, sorted and then printed. One-shot runs skip whatever
their output does not print, stream results as files finish and use the SIMD prefilter for small
keyword sets; the reference runs with SCOUT_MATCHER=dfa. This test compares the two on random
corpora across formats, tokenizers, options and thread counts.
"""
import json, os, pathlib, random, re, subprocess, sys, tempfile

binary = str(pathlib.Path(sys.argv[1]).resolve())
rng = random.Random(37)
PIECES = ['foo', 'Foo', 'FOO', 'foobar', 'bar', 'getUserName', 'get_user_name', 'GET-USER-NAME', 'café',
          'CAFÉ', 'ß', 'straße', '\U0001f600', ' ', '  ', '\n', '\r\n', '\r', '\t', '.', '_', '-',
          'ab', 'aba', 'abab', 'x' * 40, 'İ', 'k', 'K']


def untimed(output):
    return re.sub(rb' searched, [0-9.]+ ?m?s\)', b' searched)', output)


def text(n):
    return ''.join(rng.choice(PIECES) for _ in range(n))


with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    data = root / 'data'
    (data / 'sub' / 'deeper').mkdir(parents=True)
    names = ['a.txt', 'b.cpp', 'sub/c.txt', 'sub/deeper/d.txt', 'sub/e.cpp', 'z.txt', 'A.txt', 'sub-x.txt', 'sub.txt']
    for name in names:
        (data / name).write_bytes(text(rng.randint(0, 300)).encode())
    (data / 'bad.txt').write_bytes(b'foo \xff\xfe bar \xc3 foo\r\nab\x00aba')
    (data / 'big.txt').write_bytes(text(6000).encode())  # several 1 KB slices
    (data / 'empty.txt').write_bytes(b'')
    (data / 'huge.txt').write_bytes(('foo bar ab ' * 120000).encode())  # over --max-file-mb 1
    keyword_sets = [
        ['foo', 'bar', 'foobar'],
        ['ab', 'aba', 'b', 'abab'],
        ['getUserName', 'café', 'straße'],
        ['\U0001f600', 'x' * 40, 'k'],
        ['nomatch-at-all'],
        [rng.choice(PIECES).strip() + rng.choice(PIECES).strip() + str(i % 7) for i in range(80)] + ['foo', 'ab'],  # > 64: automaton only
    ]
    keyword_sets[-1] = [w for w in dict.fromkeys(keyword_sets[-1]) if w]
    assert len(keyword_sets[-1]) > 64, len(keyword_sets[-1])
    cache = root / 'reference.cache'
    checked = 0
    for case in range(200):
        words = rng.choice(keyword_sets)
        (root / 'keywords.txt').write_text('\n'.join(words) + '\n')
        args = ['data']
        fmt = rng.choice(['text', 'editor', 'json', 'jsonl', 'csv', 'lsp', 'pretty'])
        args += ['--format', fmt]
        if fmt == 'pretty' and rng.random() < .5: args += ['-C', rng.choice(['0', '1', '2'])]
        summary = rng.choice([[], [], ['-c'], ['-l'], ['-c', '-l']])
        args += summary
        args += ['--tokenizer', rng.choice(['bytes', 'bytes', 'unicode', 'ident'])]
        if rng.random() < .4: args.append('--ignore-case')
        if rng.random() < .3: args.append('--whole-word')
        if '--tokenizer' in args and args[args.index('--tokenizer') + 1] == 'ident' and rng.random() < .3: args.append('--subword')
        args += ['--match-mode', rng.choice(['all', 'longest-per-start', 'leftmost-longest'])]
        if rng.random() < .2: args += ['--require-all', words[0]] + (['--require-all', words[1]] if len(words) > 1 else [])
        elif rng.random() < .2: args += ['--require-any', words[-1]]
        if rng.random() < .15: args.append('--stats')
        if rng.random() < .2: args += ['--extension', 'txt']
        if rng.random() < .3: args += ['--max-file-mb', '1']
        if rng.random() < .2: args += ['--color', 'always']
        args += ['--threads', rng.choice(['1', '3', '4']), '--slice-kb', rng.choice(['1', '8192'])]
        if cache.exists(): cache.unlink()
        # The reference also uses the automaton for every keyword set, so it checks the SIMD prefilter too.
        reference = subprocess.run([binary, *args, '--cache', str(cache)], cwd=root, capture_output=True, timeout=30,
                                   env={**os.environ, 'SCOUT_MATCHER': 'dfa'})
        fast = subprocess.run([binary, *args], cwd=root, capture_output=True, timeout=30)
        assert fast.returncode == reference.returncode, (args, fast, reference)
        assert untimed(fast.stdout) == untimed(reference.stdout), (args, fast.stdout[:2000], reference.stdout[:2000])
        if '--stats' in args and fast.returncode != 2:  # statistics agree except for what only a cache retains
            a = json.loads(fast.stderr.decode().splitlines()[-1])['statistics']
            b = json.loads(reference.stderr.decode().splitlines()[-1])['statistics']
            for key in ('occurrences', 'matchingFiles', 'files', 'keywords', 'scannedFiles', 'readFiles'):
                assert a[key] == b[key], (args, key, a[key], b[key])
            assert a['retainedIndexBytes'] == 0, (args, a)
            assert b['retainedIndexBytes'] > 0 or fast.returncode == 1, (args, b)
        checked += 1
    # Golden cases: fixed outputs a shared bug in both paths could not hide.
    (root / 'keywords.txt').write_text('foo\nbar\n')
    gold = root / 'gold'; gold.mkdir()
    (gold / 'a.txt').write_text('foo bar\nfoo\n'); (gold / 'b.txt').write_text('none\n')
    def run(*extra):
        return subprocess.run([binary, 'gold', *extra], cwd=root, capture_output=True, timeout=30).stdout.decode()
    assert run('-l') == 'gold/a.txt\n', run('-l')
    assert run('-c') == 'gold/a.txt:3\n', run('-c')
    late = root / 'late'; late.mkdir()
    (late / 'hit.txt').write_text('x' * 20_000 + '\nfoo\n'); (late / 'miss.txt').write_text('x' * 20_000 + '\n')
    for threads in ('1', '3'):
        out = subprocess.run([binary, 'late', '-l', '--slice-kb', '1', '--threads', threads], cwd=root, capture_output=True, timeout=30).stdout.decode()
        assert out == 'late/hit.txt\n', (threads, out)
    unknown = subprocess.run([binary, 'gold', '--format', 'json', '--require-all', 'nosuch'], cwd=root, capture_output=True, timeout=30)
    assert unknown.returncode == 2 and unknown.stdout == b'', unknown
    for fmt, empty in (('json', '{"matches":[]}\n'), ('csv', None)):
        (root / 'keywords.txt').write_text('absent\n')
        out = run('--format', fmt)
        assert out == empty if empty else out.count('\n') == 1, (fmt, out)
    (root / 'keywords.txt').write_text('foo\nbar\n')
    assert run('--format', 'editor') == 'gold/a.txt:1:1:foo\ngold/a.txt:1:5:bar\ngold/a.txt:2:1:foo\n', run('--format', 'editor')
print(f'Fast-path differential tests passed ({checked} cases)')
