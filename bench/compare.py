#!/usr/bin/env python3
"""Head-to-head: Scout against the literal-search tools installed on this machine.

    python3 bench/compare.py --binary mfind/mfind --corpus /usr/include [--repeat 5]

Each tool runs the same fixed-string search (keywords from a file, recursive, line numbers,
no colour) over the corpus. Keyword sets are sampled deterministically from identifiers in
the corpus itself so every set has real hits. The output of each timed run must agree with
Scout's: the same (file, line) pairs, or for -c the same files with matches. A tool that
disagrees is reported and left out of the table. In -i mode Scout also runs with the unicode
tokenizer and rg with --no-unicode, so each folding rule is compared with its like.

Times are end-to-end wall clock (best and median of --repeat runs, warm page cache), with
output written to a file (not /dev/null, which GNU grep and ugrep treat as -q). Peak
RSS is measured by bench/peakrss.c. Tools that are not installed are skipped. ag needs a
regex alternation instead of a pattern file, so it only runs up to --ag-max keywords;
git grep only runs inside a git work tree and up to --git-max keywords."""
import argparse, json, os, pathlib, platform, random, re, shutil, statistics, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import peakrss

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--binary', default='mfind/mfind')
parser.add_argument('--corpus', default='/usr/include', help='directory to search (for one large file, pass a directory holding only it)')
parser.add_argument('--keywords-from', help='sample keywords from this path instead of the corpus, so two corpora share keyword sets')
parser.add_argument('--sizes', default='5,100,2000,10000', help='keyword-set sizes')
parser.add_argument('--repeat', type=int, default=5)
parser.add_argument('--modes', default='lines,count,ignore-case', help='lines, count, ignore-case')
parser.add_argument('--ag-max', type=int, default=100)
parser.add_argument('--git-max', type=int, default=100)
parser.add_argument('--json', help='also write the raw results here')
args = parser.parse_args()
scout = str(pathlib.Path(args.binary).resolve())
grep_path = shutil.which('ggrep') or ('/usr/bin/grep' if os.path.exists('/usr/bin/grep') else shutil.which('grep'))  # GNU grep is ggrep on macOS
if grep_path:  # macOS ships BSD grep as /usr/bin/grep; say which one ran
    version = subprocess.run([grep_path, '--version'], capture_output=True, text=True).stdout
    print(f'# grep is {grep_path}: ' + ('BSD grep' if 'BSD' in version else 'GNU grep' if 'GNU' in version else 'unknown grep'))
corpus = pathlib.Path(args.corpus).resolve()
if not corpus.is_dir(): parser.error(f'{corpus} is not a directory')


def files_of(root):
    if root.is_file(): yield root; return
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if not d.startswith('.')]
        for f in filenames:
            if not f.startswith('.'): yield pathlib.Path(dirpath, f)

def keyword_sets():
    seen = set(); words = []
    for path in sorted(files_of(pathlib.Path(args.keywords_from).resolve() if args.keywords_from else corpus)):
        try: data = path.read_bytes()
        except OSError: continue
        for w in re.findall(rb'[A-Za-z_][A-Za-z0-9_]{5,24}', data):
            if w not in seen: seen.add(w); words.append(w.decode())
    random.Random(42).shuffle(words)
    sets = {}
    for n in [int(s) for s in args.sizes.split(',')]:
        if n > len(words): print(f'# corpus has only {len(words)} identifiers; skipping {n}', file=sys.stderr); continue
        sets[n] = sorted(words[:n])
    return sets

def tools(keyfile, words, mode):
    """name -> function giving (argv, cwd, env). No shell, so
    timings carry no /bin/sh start-up."""
    icase = mode == 'ignore-case'
    count = mode == 'count'
    root = str(corpus); kf = str(keyfile)
    gi = ['-i'] if icase else []
    def shape(line_flags):
        return ['-c'] if count else line_flags
    c_locale = dict(os.environ, LC_ALL='C')
    out = {}
    out['scout'] = lambda: ([scout, root, '--keywords', kf, '--format', 'text'] + (['--ignore-case'] if icase else []) + shape([]), None, None)
    if icase:  # Scout's bytes tokenizer folds ASCII only; rg and ugrep fold Unicode by default
        out['scout unicode'] = lambda: ([scout, root, '--keywords', kf, '--format', 'text', '--ignore-case', '--tokenizer', 'unicode'] + shape([]), None, None)
    if shutil.which('rg'):
        out['rg'] = lambda: (['rg', '-F', '--no-heading', '--color', 'never'] + gi + shape(['-n']) + ['-f', kf, root], None, None)
        if icase: out['rg ascii'] = lambda: (['rg', '-F', '--no-unicode', '--no-heading', '--color', 'never', '-i'] + shape(['-n']) + ['-f', kf, root], None, None)
    if grep_path:
        out['grep'] = lambda: ([grep_path, '-rF', '--exclude-dir=.git'] + gi + shape(['-n']) + ['-f', kf, root], None, c_locale)
    if shutil.which('ugrep'):
        out['ugrep'] = lambda: (['ugrep', '-rFa', '--exclude-dir=.git', '--color=never'] + gi + shape(['-n']) + ['-f', kf, root], None, None)
    if shutil.which('ag') and len(words) <= args.ag_max:
        alt = '|'.join(re.escape(w) for w in words)
        out['ag'] = lambda: (['ag', '--nocolor', '--nogroup', '-i' if icase else '-s'] + shape([]) + [alt, root], None, None)
    git = shutil.which('git')
    if git and len(words) <= args.git_max and subprocess.run(
            [git, '-C', root, 'rev-parse', '--is-inside-work-tree'], capture_output=True).returncode == 0:
        out['git grep'] = lambda: ([git, 'grep', '-F', '--no-color'] + gi + shape(['-n']) + ['-f', kf], root, None)
    return out

def found(sink, cwd, mode):
    """What the timed run reported, in a form every tool shares: (file, line) pairs for lines and
    -i output, files with a non-zero count for -c (Scout counts occurrences, the others lines)."""
    result = set()
    for line in pathlib.Path(sink).read_bytes().decode('utf-8', 'replace').splitlines():
        m = re.match(r'(.+?):(\d+)(?::|$)', line)
        if not m: continue
        path = pathlib.Path(m.group(1))
        name = os.path.normpath(path if path.is_absolute() else pathlib.Path(cwd or os.getcwd()) / path)
        if mode == 'count':
            if int(m.group(2)) > 0: result.add(name)
        else: result.add((name, int(m.group(2))))
    return result

def measure(spec, sink, mode):
    # Output goes to a real file: GNU grep and ugrep stop at the first match when stdout is /dev/null.
    argv, cwd, env = spec
    runs, reported = [], None
    for _ in range(args.repeat):
        with open(sink, 'wb') as out:
            code, seconds, rss, err = peakrss.run(argv, cwd=cwd, stdout=out, env=env)
        if code not in (0, 1): raise RuntimeError(f'{argv[0]} exited {code}: {err.decode(errors="replace")[:300]}')
        runs.append((seconds, rss))
        if reported is None: reported = found(sink, cwd, mode)
    secs = [s for s, _ in runs]
    return {'best': min(secs), 'median': statistics.median(secs), 'peakRssBytes': max(r for _, r in runs),
            'outputBytes': os.path.getsize(sink), 'runs': secs}, reported

results = []
with tempfile.TemporaryDirectory() as tmp:
    for n, words in keyword_sets().items():
        keyfile = pathlib.Path(tmp, f'kw{n}.txt'); keyfile.write_text('\n'.join(words) + '\n')
        for mode in args.modes.split(','):
            cmds = tools(keyfile, words, mode)
            print(f'\n## {n} keywords, {mode}')
            print(f'  {"tool":13s} {"best":>8s} {"median":>8s} {"peak RSS":>9s}  vs scout')
            row, reference = {}, None
            for name, command in cmds.items():
                timing, reported = measure(command(), pathlib.Path(tmp, 'out'), mode)
                if reference is None: reference = reported  # scout runs first
                elif reported != reference:
                    print(f'  {name:13s} output differs from scout: {len(reported - reference)} extra, {len(reference - reported)} missing; left out')
                    row[name] = {'parity': False, 'extra': len(reported - reference), 'missing': len(reference - reported)}; continue
                row[name] = timing; row[name]['parity'] = True
                ratio = row[name]['median'] / row['scout']['median']
                print(f'  {name:13s} {row[name]["best"]:7.3f}s {row[name]["median"]:7.3f}s {row[name]["peakRssBytes"]/2**20:7.1f}MB  {ratio:5.2f}x')
                sys.stdout.flush()
            results.append({'keywords': n, 'mode': mode, 'reported': len(reference), 'tools': row})
def version(argv):
    try: return subprocess.run(argv, capture_output=True, text=True).stdout.splitlines()[0]
    except (OSError, IndexError): return None

if args.json:
    versions = {name: version(argv) for name, argv in [('scout', [scout, '--version']), ('rg', ['rg', '--version']),
                ('grep', [grep_path or 'grep', '--version']), ('ugrep', ['ugrep', '--version']), ('ag', ['ag', '--version']),
                ('git', ['git', '--version'])]}
    machine = {'platform': platform.platform(), 'cpus': os.cpu_count(), 'argv': sys.argv}
    pathlib.Path(args.json).write_text(json.dumps({'corpus': corpus.name, 'machine': machine, 'versions': versions,
                                                   'results': results}, indent=2) + '\n')
