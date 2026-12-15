#!/usr/bin/env python3
"""Compare Scout's hand-built tokenizers with off-the-shelf implementations.

Reference implementations are used here only, never by mfind:
  * Python's unicodedata/str case mapping (always available)
  * ripgrep (`rg`), whose -i mode applies Unicode simple case folding (if on PATH)
  * ICU via PyICU (if installed)

For each tokenizer the script builds a deterministic corpus, checks that every
implementation reports the same (byte offset, matched text) pairs per keyword,
lists every disagreement, and reports end-to-end MB/s.

Usage: python3 bench/tokenizers/compare.py --binary mfind/mfind [--mb 4] [--json out.json]
"""
import argparse, json, os, pathlib, random, re, shutil, subprocess, sys, tempfile, time

parser = argparse.ArgumentParser()
parser.add_argument('--binary', default='mfind/mfind')
parser.add_argument('--mb', type=float, default=4.0, help='corpus size per tokenizer in MB')
parser.add_argument('--json', help='write the full report here')
args = parser.parse_args()
binary = str(pathlib.Path(args.binary).resolve())
rg = shutil.which('rg')
try:
    import icu  # PyICU, optional
except ImportError:
    icu = None

rng = random.Random(7)
LATIN = 'straße café naïve résumé Ünïcödé façade jalapeño'.split()
GREEK = 'σοφία ΣΟΦΊΑ λόγος ΛΌΓΟΣ ψυχή'.split()
CYRILLIC = 'привет ПРИВЕТ Москва МОСКВА жизнь'.split()
FILLER = 'the of and to in is for on with as by at from'.split()
TEXT_KEYWORDS = ['café', 'NAÏVE', 'Résumé', 'σοφία', 'λόγος', 'привет', 'москва', 'Ünïcödé', 'jalapeño', 'ψυχή']
PARTS = ['user', 'name', 'id', 'http', 'server', 'config', 'get', 'set', 'parse', 'token', 'cache', 'index']
IDENT_KEYWORDS = ['getUserName', 'parse_http_server', 'CACHE_INDEX', 'set-config', 'userId', 'tokenCache']


def random_case(word):
    r = rng.random()
    return word.upper() if r < .2 else word.capitalize() if r < .4 else word


def text_corpus(size):
    words, total = [], 0
    while total < size:
        w = random_case(rng.choice(LATIN + GREEK + CYRILLIC)) if rng.random() < .3 else rng.choice(FILLER)
        words.append(w); total += len(w.encode()) + 1
    return ' '.join(words)


def identifier():
    parts = [rng.choice(PARTS) for _ in range(rng.randint(1, 3))]
    style = rng.choice(['camel', 'pascal', 'snake', 'upper', 'kebab'])
    if style == 'camel': return parts[0] + ''.join(p.capitalize() for p in parts[1:])
    if style == 'pascal': return ''.join(p.capitalize() for p in parts)
    if style == 'snake': return '_'.join(parts)
    if style == 'upper': return '_'.join(parts).upper()
    return '-'.join(parts)


def code_corpus(size):
    lines, total = [], 0
    while total < size:
        line = f'    {identifier()} = {identifier()}({identifier()}, {rng.randint(0, 99)});'
        lines.append(line); total += len(line) + 1
    return '\n'.join(lines)


def timed(cmd, cwd):
    start = time.perf_counter()
    r = subprocess.run(cmd, cwd=cwd, capture_output=True)
    return r, time.perf_counter() - start


def scout(root, keywords, tokenizer, extra=()):
    (root / 'kw.txt').write_text('\n'.join(keywords) + '\n', encoding='utf-8')
    r, seconds = timed([binary, 'data', '--keywords', 'kw.txt', '--format', 'jsonl', '--tokenizer', tokenizer, *extra], root)
    if r.returncode not in (0, 1): raise RuntimeError(r.stderr.decode())
    out = {}
    for line in r.stdout.decode().splitlines():
        m = json.loads(line); out.setdefault(m['keyword'], set()).add((m['byteOffset'], m['text']))
    return out, seconds


def rg_matches(root, pattern_args):
    r, seconds = timed([rg, '--no-filename', '--no-line-number', '--byte-offset', '--only-matching', '--no-config', *pattern_args, 'data'], root)
    if r.returncode not in (0, 1): raise RuntimeError(r.stderr.decode())
    out = set()
    for line in r.stdout.decode().splitlines():
        offset, _, text = line.partition(':'); out.add((int(offset), text))
    return out, seconds


def simple_fold_char(c, full_fold):
    """Simple (1:1) folding of one character derived from a reference full-folding function."""
    f = full_fold(c)
    if len(f) == 1: return f
    low = c.lower()
    return low if len(low) == 1 else c


def python_fold(text, full_fold=str.casefold):
    return ''.join(simple_fold_char(c, full_fold) for c in text)


def leftmost(spans):
    kept, end = set(), -1
    for start, text in sorted(spans):
        if start >= end: kept.add((start, text)); end = start + len(text.encode())
    return kept


def python_unicode(text, keyword, full_fold=str.casefold):
    folded, k = python_fold(text, full_fold), python_fold(keyword, full_fold)
    offsets, pos = [], 0
    for c in text: offsets.append(pos); pos += len(c.encode())
    hits, i = set(), folded.find(k)
    while i >= 0:
        hits.add((offsets[i], text[i:i + len(k)])); i = folded.find(k, i + 1)
    return hits


def ident_regex(keyword):
    letters = [c for c in keyword if c.isalnum()]
    return '[-_]?'.join(re.escape(c) for c in letters)


def python_ident(text, keyword):
    data_offsets, pos = [], 0
    for c in text: data_offsets.append(pos); pos += len(c.encode())
    return {(data_offsets[m.start(1)], m.group(1)) for m in re.finditer('(?=(' + ident_regex(keyword) + '))', text, re.I | re.A)}


def compare(name, tokenizer, corpus, keywords, extra, references):
    report = {'tokenizer': tokenizer, 'bytes': len(corpus.encode()), 'keywords': keywords, 'implementations': {}, 'disagreements': []}
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory); (root / 'data').mkdir()
        (root / 'data' / 'corpus.txt').write_text(corpus, encoding='utf-8')
        ours, seconds = scout(root, keywords, tokenizer, extra)
        report['implementations']['scout'] = {'seconds': seconds, 'mbPerSecond': report['bytes'] / seconds / 1e6, 'matches': sum(map(len, ours.values()))}
        for ref_name, (run_all, run_one) in references.items():
            start = time.perf_counter(); total = run_all(root, corpus, keywords); elapsed = time.perf_counter() - start
            report['implementations'][ref_name] = {'seconds': elapsed, 'mbPerSecond': report['bytes'] / elapsed / 1e6, 'matches': total}
            for kw in keywords:
                theirs = run_one(root, corpus, kw)
                mine = ours.get(kw, set())
                if theirs is None: continue
                if ref_name == 'ripgrep': mine = leftmost(mine)  # rg -o reports non-overlapping matches
                for item in sorted(mine - theirs)[:5]: report['disagreements'].append({'reference': ref_name, 'keyword': kw, 'onlyScout': item})
                for item in sorted(theirs - mine)[:5]: report['disagreements'].append({'reference': ref_name, 'keyword': kw, 'onlyReference': item})
                report['implementations'][ref_name].setdefault('agreeingKeywords', 0)
                report['implementations'][ref_name]['agreeingKeywords'] += int(mine == theirs)
    return report


size = int(args.mb * 1e6)
text, code = text_corpus(size), code_corpus(size)
results = []

unicode_refs = {'python': (lambda root, corpus, kws: sum(len(python_unicode(corpus, k)) for k in kws), lambda root, corpus, k: python_unicode(corpus, k))}
if rg:
    unicode_refs['ripgrep'] = (lambda root, corpus, kws: len(rg_matches(root, ['-F', '-i'] + sum((['-e', k] for k in kws), []))[0]),
                               lambda root, corpus, k: rg_matches(root, ['-F', '-i', '-e', k])[0])
if icu:
    icu_fold = lambda c: str(icu.UnicodeString(c).foldCase())
    unicode_refs['icu'] = (lambda root, corpus, kws: sum(len(python_unicode(corpus, k, icu_fold)) for k in kws),
                           lambda root, corpus, k: python_unicode(corpus, k, icu_fold))
results.append(compare('unicode', 'unicode', text, TEXT_KEYWORDS, ['--ignore-case'], unicode_refs))

ident_refs = {'python-regex': (lambda root, corpus, kws: sum(len(python_ident(corpus, k)) for k in kws), lambda root, corpus, k: python_ident(corpus, k))}
if rg:
    ident_refs['ripgrep'] = (lambda root, corpus, kws: len(rg_matches(root, ['-i'] + sum((['-e', ident_regex(k)] for k in kws), []))[0]),
                             lambda root, corpus, k: rg_matches(root, ['-i', '-e', ident_regex(k)])[0])
results.append(compare('ident', 'ident', code, IDENT_KEYWORDS, [], ident_refs))

# Baseline: the bytes tokenizer on the same corpora for overhead comparison.
with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / 'data').mkdir(); (root / 'data' / 'corpus.txt').write_text(text, encoding='utf-8')
    _, seconds = scout(root, TEXT_KEYWORDS, 'bytes', ['--ignore-case'])
    results.append({'tokenizer': 'bytes (baseline, ASCII folding only)', 'bytes': len(text.encode()), 'implementations': {'scout': {'seconds': seconds, 'mbPerSecond': len(text.encode()) / seconds / 1e6}}, 'disagreements': []})

for r in results:
    print(f"\n{r['tokenizer']}: {r['bytes'] / 1e6:.1f} MB")
    for name, impl in r['implementations'].items():
        agree = f", agrees on {impl['agreeingKeywords']}/{len(r['keywords'])} keywords" if 'agreeingKeywords' in impl else ''
        print(f"  {name:13} {impl['mbPerSecond']:8.1f} MB/s{agree}")
    for d in r['disagreements'][:10]: print('  disagreement:', d)
if args.json: pathlib.Path(args.json).write_text(json.dumps({'python': sys.version.split()[0], 'results': results}, indent=1, ensure_ascii=False))
