import pathlib, subprocess, sys, tempfile
binary = str(pathlib.Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'src').mkdir()
    (root / 'keywords.txt').write_text('foo\nbar\n')
    (root / 'src' / 'a.txt').write_text('zero\none foo\ntwo\nthree\nfour\nfive bar foo\r\nsix\n')
    (root / 'src' / 'b.txt').write_text('bar\n')
    (root / 'src' / 'c.txt').write_text('nothing\n')
    def run(*args, env=None):
        r = subprocess.run([binary, 'src', *args], cwd=root, capture_output=True, text=True, timeout=10, env=env)
        assert r.returncode in (0, 1), r.stderr
        return r.stdout

    # Grouped output, whole lines, merged context with separators, summary footer and legend.
    out = run('--format', 'pretty', '--color', 'never', '-C', '1')
    assert out.startswith('src/a.txt\n'
                   '  1- zero\n'
                   '  2:5: one foo\n'
                   '  3- two\n'
                   '  --\n'
                   '  5- four\n'
                   '  6:6: five bar foo\n'
                   '  7- six\n'
                   '\n'
                   'src/b.txt\n'
                   '  1:1: bar\n'
                   '\n'
                   '4 matches in 2 files (3 files searched, '), out[:400]
    tail = out.splitlines()
    assert tail[-1] in ('  bar 2 foo 2', '  foo 2 bar 2'), tail
    # -C implies pretty when --format is not given; -A/-B are one-sided.
    assert run('-C', '1').startswith('src/a.txt\n  1- zero\n')
    assert '  3- two\n' in run('-A', '1') and '  1- zero\n' not in run('-A', '1')
    # Colour highlights each keyword with its own colour and resets.
    coloured = run('--format', 'pretty', '--color', 'always')
    assert '\x1b[1;31mfoo\x1b[0m' in coloured and '\x1b[1;33mbar\x1b[0m' in coloured, coloured
    # Long lines are trimmed around the match when the width is known.
    (root / 'src' / 'c.txt').write_text('x' * 300 + ' foo ' + 'y' * 300 + '\n')
    env = {'COLUMNS': '60', 'PATH': '/usr/bin:/bin'}
    wide = [l for l in run('--format', 'pretty', '--color', 'never', env=env).splitlines() if 'foo' in l and 'c.txt' not in l and l.startswith('  1:')]
    assert wide and all(len(l) <= 60 for l in wide) and '…' in wide[0], wide
    # Control bytes never reach the terminal raw.
    (root / 'src' / 'c.txt').write_text('foo \x1b]0;pwned\x07 \x1b[2J\n')
    raw = run('--format', 'pretty', '--color', 'never')
    assert '\x1b' not in raw and '\x07' not in raw and 'foo ?]0;pwned? ?[2J' in raw, raw
    # Pipes keep the one-record-per-line text format, with control characters escaped.
    (root / 'src' / 'c.txt').write_text('a\nfoo\nb\n')
    text = run()
    assert len(text.splitlines()) == 5 and all(l.startswith('src/') for l in text.splitlines()), text
    assert '\\n' in text
    # Count and file lists.
    assert run('--count') == 'src/a.txt:3\nsrc/b.txt:1\nsrc/c.txt:1\n'
    assert run('-l') == 'src/a.txt\nsrc/b.txt\nsrc/c.txt\n'
    # No matches: pretty prints a footer, exit code 1.
    r = subprocess.run([binary, 'src', '--format', 'pretty', '--keywords', 'keywords.txt', '--extension', 'md'], cwd=root, capture_output=True, text=True)
    assert r.returncode == 1 and r.stdout.startswith('No matches (0 files searched'), r
    # Errors.
    for args, message in [(['--format', 'json', '-C', '1'], 'requires --format pretty'), (['--watch', '-c'], 'do not support --watch'),
                          (['-c', '-l'], 'Choose --count'), (['--watch', '--format', 'pretty'], 'Use text, editor, or jsonl')]:
        r = subprocess.run([binary, 'src', *args], cwd=root, capture_output=True, text=True, timeout=5)
        assert r.returncode == 2 and message in r.stderr, (args, r.stderr)
    r = subprocess.run([binary, 'missing'], cwd=root, capture_output=True, text=True)
    assert r.returncode == 2 and 'No such directory: missing' in r.stderr, r.stderr
print('Pretty output, context, count and help tests passed')
