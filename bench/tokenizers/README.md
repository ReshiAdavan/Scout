# Tokenizer comparison harness

`compare.py` checks Scout's hand-built `unicode` and `ident` tokenizers (ADR-002) against off-the-shelf implementations and compares speed. The references run only here; `mfind` never links or calls them.

```sh
make -C mfind build
python3 bench/tokenizers/compare.py --binary mfind/mfind --mb 4 --json tokenizer-report.json
```

| Tokenizer | References | What must agree |
| --- | --- | --- |
| `unicode --ignore-case` | Python `str.casefold` reduced to simple folding; ripgrep `-F -i` (Unicode simple folding); ICU `foldCase` via PyICU when installed | (byte offset, matched text) for every keyword |
| `ident` | Python `re` and ripgrep, each with a generated pattern that allows one `_` or `-` between ASCII alphanumerics, case-insensitive | same |

ripgrep's `--only-matching` reports non-overlapping matches, so Scout's results are reduced to leftmost non-overlapping matches before comparing with it. Each run prints MB/s per implementation, how many keywords agree, and up to five disagreements per keyword and reference. Timings are end-to-end (process start, output and parsing included) on dense corpora with roughly one match per 25 bytes, so they are output-heavy.

Sample run (Linux, 4 cores, 4 MB corpora, 2026-12-05):

| Tokenizer | Scout | Python | ripgrep | Agreement |
| --- | --- | --- | --- | --- |
| `unicode --ignore-case` | 7.2 MB/s | 0.8 MB/s | 25.1 MB/s | 10/10 keywords with both |
| `ident` | 57.2 MB/s | 3.0 MB/s | 212.6 MB/s | 6/6 keywords with both |
| `bytes --ignore-case` (baseline) | 16.6 MB/s | n/a | n/a | n/a |
