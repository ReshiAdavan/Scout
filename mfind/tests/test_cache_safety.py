import json, os, pathlib, subprocess, sys, tempfile
binary = str(pathlib.Path(sys.argv[1]).resolve())


def setup(root):
    (root / 'data').mkdir()
    (root / 'data' / 'a').write_text('foo here\n')
    (root / 'data' / 'b.txt').write_text('nothing\n')
    (root / 'keywords.txt').write_text('foo\n')
    (root / 'notes.txt').write_text('unrelated user file\n')
    (root / 'scout.conf').write_text('version 1\nprofile p\nroot "data"\nkeyword "k" "t" "foo"\n')


def run(root, *args):
    return subprocess.run([binary, *args], cwd=root, text=True, capture_output=True, timeout=15)


def snapshot(root):
    return {p: p.read_bytes() for p in root.rglob('*') if p.is_file() and not p.is_symlink()}


with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    setup(root)
    os.symlink('keywords.txt', root / 'kw-link')
    os.link(root / 'keywords.txt', root / 'kw-hard')
    os.symlink('notes.txt', root / 'notes-link')
    rejected = [
        ('data', '--cache', 'keywords.txt'),
        ('data', '--cache', './data/../keywords.txt'),
        ('data', '--cache', str(root / 'keywords.txt')),
        ('data', '--cache', 'kw-link'),
        ('data', '--cache', 'kw-hard'),
        ('data', '--cache', 'data/a'),
        ('data', '--cache', 'data/b.txt'),
        ('data', '--cache', 'notes.txt'),
        ('data', '--cache', 'notes-link'),
        ('data', '--cache', 'data'),
        ('--config', 'scout.conf', '--profile', 'p', '--cache', 'scout.conf'),
    ]
    for args in rejected:
        before = snapshot(root)
        result = run(root, *args)
        assert result.returncode == 2, (args, result)
        assert 'cache' in result.stderr.lower(), (args, result.stderr)
        assert snapshot(root) == before, ('files changed after rejected write', args)
        assert not list(root.rglob('*.tmp.*')), ('temporary file left behind', args)
    assert os.path.islink(root / 'kw-link') and os.path.islink(root / 'notes-link')

    # Valid destinations still work: create, then atomically replace a Scout snapshot.
    for args in [('data', '--cache', '.cache/index', '--format', 'json'),
                 ('data', '--cache', '.cache/index', '--format', 'json')]:
        result = run(root, *args)
        assert result.returncode == 0, result.stderr
        assert json.loads(result.stdout)['matches'][0]['file'] == 'data/a'
    assert (root / '.cache' / 'index').read_bytes().startswith(b'SCOUT3')
    (root / 'data' / 'a').write_text('foo foo\n')
    result = run(root, 'data', '--cache', '.cache/index', '--format', 'json')
    assert result.returncode == 0 and len(json.loads(result.stdout)['matches']) == 2, result
    # A malformed Scout snapshot is a cache miss and is replaced.
    (root / '.cache' / 'index').write_bytes(b'SCOUT3 garbage')
    assert run(root, 'data', '--cache', '.cache/index').returncode == 0
    assert (root / '.cache' / 'index').read_bytes().startswith(b'SCOUT3\n')
    # A cache inside the searched root is created, then never searched.
    result = run(root, 'data', '--cache', 'data/scout.index', '--format', 'json')
    assert result.returncode == 0, result.stderr
    result = run(root, 'data', '--cache', 'data/scout.index', '--format', 'json')
    assert all(m['file'] != 'data/scout.index' for m in json.loads(result.stdout)['matches'])
print('Cache destination safety tests passed')
