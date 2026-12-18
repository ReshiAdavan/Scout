"""Writes id100.txt ... id50000.txt here: random identifiers of 6+ characters from the .h files under CORPUS, seed = count."""
import pathlib, random, re, sys

here = pathlib.Path(__file__).parent
words = set()
for path in pathlib.Path(sys.argv[1]).rglob('*.h'):
    if path.is_file(): words.update(re.findall(rb'[A-Za-z_][A-Za-z0-9_]{5,}', path.read_bytes()))
words = sorted(words)
for n in (100, 2000, 10000, 50000):
    (here / f'id{n}.txt').write_bytes(b'\n'.join(random.Random(n).sample(words, n)) + b'\n')
