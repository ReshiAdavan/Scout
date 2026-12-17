"""The walk's file list, own-file exclusion, oversized files and read counts must agree between a
one-shot run and a run through the retaining path (--cache)."""
import json, os, pathlib, subprocess, sys, tempfile

binary = str(pathlib.Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    data = root / 'data'; data.mkdir()
    (data / 'keywords.txt').write_text('foo\n')
    os.link(data / 'keywords.txt', data / 'hard.txt')
    (data / 'soft.txt').symlink_to(data / 'keywords.txt')
    (data / 'a.txt').write_text('foo here\n')
    (data / 'big.txt').write_text('foo ' * 400000)  # 1.6 MB, over --max-file-mb 1
    args = ['data', '--keywords', 'data/keywords.txt', '--max-file-mb', '1', '--stats']
    for extra in ([], ['--cache', str(root / 'c.cache')]):
        run = subprocess.run([binary, *args, *extra], cwd=root, capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, run
        assert run.stdout.splitlines() == ['data/a.txt:1:1 | foo | ...foo here\\n...'], (extra, run.stdout)
        stats = json.loads(run.stderr.splitlines()[-1])['statistics']
        assert stats['oversizedFiles'] == 1 and list(stats['files']) == ['data/a.txt'], (extra, stats)
        assert stats['readFiles'] == 1, (extra, stats)  # the keywords file and its hard link are never read
        assert 'big.txt' in run.stderr, (extra, run.stderr)
    pretty = subprocess.run([binary, 'data', '--keywords', 'data/keywords.txt', '--max-file-mb', '1', '--format', 'pretty'],
                            cwd=root, capture_output=True, text=True, timeout=30)
    assert '(1 file searched' in pretty.stdout, pretty.stdout
print('One-shot read tests passed')
