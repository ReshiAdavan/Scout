"""Differential tests for the hand-built tokenizers against independent Python oracles.

The oracles use Python's own Unicode database and regular expressions; they are
test-only references, never part of Scout.
"""
import json, pathlib, random, re, subprocess, sys, tempfile, unicodedata
binary = str(pathlib.Path(sys.argv[1]).resolve())

# Characters whose case data is stable across Unicode versions shipped with Python 3.8+.
UNICODE_ALPHABET = list('aAbBzZ _-.,1') + list('éÉüÜßẞσΣςдДжЖ中ﬁİı') + ['́']


def simple_fold(c):
    f = c.casefold()
    if len(f) == 1: return f
    low = c.lower()
    return low if len(low) == 1 else c


def is_word(c):
    return unicodedata.category(c)[0] in 'LM' or unicodedata.category(c) in ('Nd', 'Pc')


def unicode_oracle(text, keywords, fold, whole):
    chars, spans, pos = [], [], 0
    for c in text:
        n = len(c.encode())
        chars.append(simple_fold(c) if fold else c); spans.append((pos, pos + n)); pos += n
    norm = ''.join(chars)
    out = set()
    for kw in keywords:
        k = ''.join(simple_fold(c) for c in kw) if fold else kw
        for i in range(len(norm) - len(k) + 1):
            if norm[i:i + len(k)] != k: continue
            if whole and ((i > 0 and is_word(text[i - 1])) or (i + len(k) < len(text) and is_word(text[i + len(k)]))): continue
            out.add((spans[i][0], kw, text[i:i + len(k)]))
    return out


def ident_oracle(text, keywords, whole):
    out = set()
    data = text.encode()
    alnum = lambda b: chr(b).isascii() and chr(b).isalnum()
    for kw in keywords:
        letters = [c for c in kw if c.isalnum()]
        pattern = '[-_]?'.join(re.escape(c) for c in letters)
        for m in re.finditer('(?=(' + pattern + '))', text, re.I | re.A):
            s, e = m.start(1), m.end(1)
            bs, be = len(text[:s].encode()), len(text[:e].encode())
            if whole:
                before = bs > 0 and (alnum(data[bs - 1]) or data[bs - 1] == ord('_') or (data[bs - 1] == ord('-') and bs > 1 and alnum(data[bs - 2])))
                after = be < len(data) and (alnum(data[be]) or data[be] == ord('_') or (data[be] == ord('-') and be + 1 < len(data) and alnum(data[be + 1])))
                if before or after: continue
            out.add((bs, kw, text[s:e]))
    return out


def scout(root, keywords, *args):
    (root / 'keywords.txt').write_text('\n'.join(keywords) + '\n', encoding='utf-8')
    r = subprocess.run([binary, 'data', '--format', 'json', *args], cwd=root, capture_output=True, timeout=20)
    assert r.returncode in (0, 1), r.stderr
    return {(m['byteOffset'], m['keyword'], m['text']) for m in json.loads(r.stdout)['matches']}


rng = random.Random(2026)
cases = 0
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir()
    target = root / 'data' / 'a.txt'
    for round in range(40):
        text = ''.join(rng.choice(UNICODE_ALPHABET) for _ in range(rng.randint(0, 120)))
        keywords = sorted({''.join(rng.choice(UNICODE_ALPHABET[:-1]) for _ in range(rng.randint(1, 3))).strip(' ') or 'a' for _ in range(4)})
        target.write_text(text, encoding='utf-8')
        for fold in (False, True):
            for whole in (False, True):
                args = ['--tokenizer', 'unicode'] + (['--ignore-case'] if fold else []) + (['--whole-word'] if whole else [])
                expected = unicode_oracle(text, keywords, fold, whole)
                assert scout(root, keywords, *args) == expected, (text, keywords, args)
                cases += 1
    IDENT_ALPHABET = list('aAbBuUsSeErR__--  .1')
    for round in range(40):
        text = ''.join(rng.choice(IDENT_ALPHABET) for _ in range(rng.randint(0, 120)))
        words = []
        for _ in range(3):
            parts = [''.join(rng.choice('abuser') for _ in range(rng.randint(1, 3))) for _ in range(rng.randint(1, 3))]
            style = rng.choice(['camel', 'snake', 'kebab', 'upper'])
            if style == 'camel': words.append(parts[0] + ''.join(p.capitalize() for p in parts[1:]))
            elif style == 'snake': words.append('_'.join(parts))
            elif style == 'kebab': words.append('-'.join(parts))
            else: words.append('_'.join(parts).upper())
        keywords = sorted(set(words))
        target.write_text(text)
        for whole in (False, True):
            args = ['--tokenizer', 'ident'] + (['--whole-word'] if whole else [])
            assert scout(root, keywords, *args) == ident_oracle(text, keywords, whole), (text, keywords, args)
            cases += 1

    # Fixed examples, including coordinates through the original bytes.
    target.write_text('x = get_user_name(); y = GetUserName; z = superuser\n')
    (root / 'k').write_text('getUserName\nuser\n')
    r = json.loads(subprocess.run([binary, 'data', '--format', 'json', '--tokenizer', 'ident', '--keywords', 'k', '--subword'], cwd=root, capture_output=True, timeout=5).stdout)
    got = [(x['keyword'], x['column'], x['text']) for x in r['matches']]
    assert got == [('getUserName', 5, 'get_user_name'), ('user', 9, 'user'), ('getUserName', 26, 'GetUserName'), ('user', 29, 'User')], got
    target.write_text('Ünïcödé ÜNÏCÖDÉ\r\n😀 straße STRASSE\n', encoding='utf-8')
    (root / 'k').write_text('ünïcödé\nstraße\n', encoding='utf-8')
    r = json.loads(subprocess.run([binary, 'data', '--format', 'json', '--tokenizer', 'unicode', '--ignore-case', '--keywords', 'k'], cwd=root, capture_output=True, timeout=5).stdout)
    assert [(x['line'], x['text']) for x in r['matches']] == [(1, 'Ünïcödé'), (1, 'ÜNÏCÖDÉ'), (2, 'straße')], r  # simple folding: no ß -> ss
    lsp = json.loads(subprocess.run([binary, 'data', '--format', 'lsp', '--tokenizer', 'unicode', '--ignore-case', '--keywords', 'k'], cwd=root, capture_output=True, timeout=5).stdout)
    assert lsp[2]['range'] == {'start': {'line': 1, 'character': 3}, 'end': {'line': 1, 'character': 9}}, lsp[2]
    # The tokenizer is part of the cache identity.
    target.write_text('get_user_name\n'); (root / 'k').write_text('getUserName\n')
    count = lambda *a: len(json.loads(subprocess.run([binary, 'data', '--format', 'json', '--keywords', 'k', '--cache', '.cache/i', *a], cwd=root, capture_output=True, timeout=5).stdout)['matches'])
    assert (count('--tokenizer', 'ident'), count(), count('--tokenizer', 'ident')) == (1, 0, 1)
    # Errors.
    for args, message in [(['--tokenizer', 'nope'], 'Unknown tokenizer'), (['--subword'], '--subword requires')]:
        r = subprocess.run([binary, 'data', *args], cwd=root, capture_output=True, text=True, timeout=5)
        assert r.returncode == 2 and message in r.stderr, r.stderr
print(f'{cases} tokenizer differential cases passed against independent oracles')
