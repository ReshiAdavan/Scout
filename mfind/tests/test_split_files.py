# SC-33: a file split into slices gives exactly the single-slice result, for every tokenizer,
# option and thread count. Slices are forced tiny (--slice-kb 1) so many boundaries land on
# multibyte characters, \r\n pairs, invalid bytes, identifier separators and keyword matches.
import itertools, json, pathlib, random, subprocess, sys, tempfile
binary = str(pathlib.Path(sys.argv[1]).resolve())
rng = random.Random(3301)
long_word = 'Long_' + 'xY' * 700  # 1,405 bytes: a match spans more than one 1 KB slice
pieces = ['get', 'User', 'Name', '_', '-', ' ', '\n', '\r\n', '\r', 'café', 'CAFÉ', 'Σσ', 'K',
          '中文', '\U0001F600', 'foo', 'FOO', 'getUserName', 'get_user_name', 'GET-USER-NAME', 'x', '9']
words = ['getUserName', 'foo', 'café', 'σ', 'k', 'user', 'e_n', long_word]


def corpus(size):
    out = bytearray()
    while len(out) < size:
        roll = rng.random()
        if roll < 0.01: out += long_word.encode()
        elif roll < 0.02: out += bytes([rng.choice([0xff, 0xc3, 0x80, 0xe4, 0xf0])])  # invalid or truncated UTF-8
        else: out += rng.choice(pieces).encode()
    return bytes(out)


def run(root, *args):
    r = subprocess.run([binary, 'data', '--format', 'json', *args], cwd=root, capture_output=True, timeout=60)
    assert r.returncode in (0, 1), r.stderr.decode()
    return json.loads(r.stdout)['matches']


with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    (root / 'keywords.txt').write_text('\n'.join(words) + '\n')
    for i in range(3): (root / 'data' / f'f{i}.txt').write_bytes(corpus(24000 + i * 7919))
    (root / 'data' / 'small.txt').write_bytes(corpus(500))
    cases = 0
    for tokenizer, ignore, whole, mode in itertools.product(['bytes', 'unicode', 'ident'], [False, True], [False, True],
                                                            ['all', 'leftmost-longest']):
        flags = ['--tokenizer', tokenizer, '--match-mode', mode] + (['--ignore-case'] if ignore else []) + (['--whole-word'] if whole else [])
        if tokenizer == 'ident' and whole and not ignore: flags += ['--subword']
        expected = run(root, *flags)
        assert expected, flags
        for threads in ['1', '3', '4']:
            got = run(root, *flags, '--slice-kb', '1', '--threads', threads)
            assert got == expected, (flags, threads, len(got), len(expected),
                                     next((a, b) for a, b in zip(got + [None] * len(expected), expected + [None] * len(got)) if a != b))
            cases += 1
    print(f'{cases} split-file cases match the single-slice result')
