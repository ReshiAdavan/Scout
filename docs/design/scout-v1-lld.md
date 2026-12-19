# Scout v1: low-level design

**Status:** approved (2026-12-18) · **Owner:** Reshi · **Ticket:** SC-36 · **Describes:** `main` at `5bd0759` (after SC-31 to SC-35) with the SC-44 fixes (#44)

This document describes how Scout works after SC-23 to SC-35, a state named **v1**: what each component does, the data it owns, how a search round flows, which invariants hold and where the limits are. Single decisions keep their own ADRs (ADR-001, outside the repository, and [ADR-002](../adrs/ADR-002-tokenizers.md)), and each change is written up in [`docs/changes/`](../changes/). Diagrams are Mermaid: GitHub renders them, and so does VS Code with the recommended *Markdown Preview Mermaid Support* extension.

---

## 1. Context

Scout (`mfind`) is a C++17 tool that finds many literal keywords at once in a source tree. It is built for migration and audit work, such as "find every call to these 300 deprecated APIs, in every spelling, and tell me when a new one appears".

### 1.1 Goals

1. Exact results: matches depend only on file contents and the query, never on thread count, slice size, cache state or watch history.
2. One read per changed file per round, and none for unchanged files while retained results fit in `--index-mb` (sections 6.7, 17.2).
3. Matching in time linear in input size plus total keyword length.
4. Working memory of about one file buffer per worker, plus the matcher table and the round's result records, which grow with the number of matches (sections 11.2, 17.14).
5. No silent loss: skipped files are named, and an unreadable file, or one that changes during its read, fails a one-shot run (exit 2) instead of being dropped. Watch retries it next round.
6. No runtime dependencies beyond C++17, POSIX and CoreServices on macOS.
7. Exact coordinates: byte offset, line, column and UTF-16 ranges an editor can use, even when matching ran on normalized text.

### 1.2 Non-goals for v1

Regular expressions, fuzzy matching or ranking; full Unicode case folding and word segmentation; a language server; a hard process-wide memory cap; power-loss durability of the cache; Windows.

---

## 2. System overview

### 2.1 Component map

| Layer | Component | File(s) | Responsibility |
|---|---|---|---|
| Entry | main loop | `mfind/mfind.cpp` | Parse options, pick mode (one-shot, watch, browse), run rounds, print, exit codes |
| Config | CLI and profiles | `helpers/cli.h` | `Options`, `KeywordRule`, argument parsing, profile file, precedence |
| Config | Reload | `helpers/configReload.h` | `Config`, transactional reload, `runRound`, `reloadAndRun` |
| Inventory | Traversal | `helpers/ignoreRules.{h,cpp}` | Recursive walk with scoped `.gitignore` and `.scoutignore` |
| Core | Matcher | `core/ahoCorasick.h` | Trie to dense DFA compile; `scan(data, size, emit)` |
| Core | Prefilter | `core/teddy.h` | SIMD literal prefilter for up to 16 keywords of 3 bytes or more; hands costly buffers to the automaton |
| Output | Streaming printer | `helpers/stream.h` | One-shot runs: orders, selects, labels and formats each file's hits as it finishes, in path order; per-file counts in dense arrays |
| Core | Session | `core/searchSession.h` | Per-file cache, worker pool, large-file path, retention, snapshots |
| Core | Parallel helpers | `core/parallel.h` | `parallelFor`, block-parallel FNV-1a fingerprint |
| Core | Result type | `core/match.h` | `Match`, `matchLength`, `extractContext` |
| I/O | File snapshot | `helpers/fileSnapshot.h` | `FileStat`, `statFile`, `readSnapshot`, `trustedStat` |
| I/O | Cache safety | `helpers/cacheSafety.h` | Validate `--cache` destination; own-file identity |
| Text | Tokenizers | `helpers/tokenizers.h`, `unicodeTables.h`, `unicode.h` | Normalize text and keywords, run-length offset map, boundary tests |
| Text | Ranges | `helpers/ranges.h` | `RangeWalker`, `rangeSync`, UTF-16 line/character annotation |
| Query | Selection | `helpers/matchView.h` | `all`, `longest-per-start`, `leftmost-longest` |
| Query | Predicates and stats | `helpers/statistics.h` | `--require-all/any`, `--stats` |
| Watch | Change gate | `helpers/fsWatch.h` | inotify / FSEvents watcher, `Gate` deciding whether a round runs |
| Output | Formats | `helpers/output.h`, `watchOutput.h`, `pretty.h` | text, editor, json, jsonl, csv, lsp, pretty; watch deltas |
| Output | Browse | `helpers/browse.h` | Full-screen TUI model, renderer and event loop |
| Editor | VS Code | `editors/vscode/` | Runs `mfind --watch --format jsonl`, publishes diagnostics |
| Release | CI and release | `.github/workflows/`, `mfind/Makefile` | Build, test, tag-driven release archives and `.vsix` |

About 3,600 lines of C++ and JavaScript in total, of which 600 are generated Unicode tables.

### 2.2 One round, end to end

```mermaid
flowchart TD
    A[mfind.cpp main loop] -->|watch or browse| G{fswatch::Gate.shouldScan}
    G -->|no change| P[pause: sleep or wake on event]
    P --> A
    G -->|change, first round, lost events, 30 s| R
    A -->|one-shot| R[reloadAndRun]
    R --> C[reloadConfig: parse, settle 50 ms, confirm]
    C --> RR[runRound]
    RR --> S[SearchSession::scan]
    S --> I[collectFiles + extension filter + own-file exclusion]
    I --> W[worker pool: stat pre-check, read once, fingerprint, match]
    W --> L[large files: one at a time on all threads]
    L --> M[merge slots into per-file entries]
    M --> E[evict over --index-mb, save snapshot]
    E --> SEL[selectMatches: match mode]
    SEL --> LAB[apply profile labels id/tag]
    LAB --> Q[queryFiles: require-all/any]
    Q --> O{mode}
    O -->|one-shot| F[printResults / pretty / count / files]
    O -->|watch| D[printChanges: added/removed]
    O -->|browse| B[browse::update + render]
```

The session's **canonical result** for a file is every raw match (mode `all`, no labels, no predicates). Match mode, labels and predicates are views computed after the scan, so the cache serves every mode without rescanning.

## 3. Data model

### 3.1 `Match` (`core/match.h`)

| Field | Type | Meaning |
|---|---|---|
| `file` | string | Path as produced by traversal: the root as given, joined with the relative path |
| `byteOffset` | size_t | 0-based offset of the first original byte |
| `length` | size_t | Original bytes matched; `0` means `keyword.size()` (raw path) |
| `keyword` | string | The configured literal (never the normalized form) |
| `text` | string | Original bytes `[byteOffset, byteOffset + length)` |
| `context` | string | Up to 30 bytes each side, wrapped in `...` |
| `line`, `column` | size_t | 1-based; lines split on `\n` only; column counts bytes |
| `startLine`, `startCharacter`, `endLine`, `endCharacter` | size_t | 0-based; lines split on `\n`, `\r\n`, `\r`; characters in UTF-16 code units |
| `validUtf8` | bool | False if the file is invalid UTF-8 before the match or a range endpoint is not a character boundary |
| `id`, `tag` | string | Profile labels, filled after selection |

Equality (`operator==`) is `(file, byteOffset, keyword)`. Ordering of the result list is `(file, byteOffset, keyword)`. Watch identity is stricter: the full exported JSON record (section 9.4).

### 3.2 Session state (`core/searchSession.h`)

```text
SearchSession
  entries         : map<path, Entry>          // ordered by path; this is the match cache
  Entry           = { hash: u64, matches: vector<Match>, stat: FileStat }
  signature       : string                    // query identity (section 8.1)
  matcher         : unique_ptr<AhoCorasick>   // reused while words/case/tokenizer are unchanged
  matcherWords, matcherIgnoreCase, matcherKind
  counters        : readFiles, readBytes, scannedFiles, scannedBytes, cacheHits,
                    retainedBytes, evictedFiles, matcherBuilds, oversizedFiles[]
```

`FileStat` = `{device, inode, size, mtimeSec, mtimeNsec, ctimeSec, ctimeNsec}`. An all-zero `FileStat` means "not trusted" (section 6.3).

### 3.3 Matcher tables (`core/ahoCorasick.h`)

```text
trie        : vector<TrieNode{ vector<pair<u8, u32>> children; vector<u32> terminal }>   // build input only
classOf     : array<u16, 256>     // byte -> class; class 0 = bytes used by no pattern
delta       : unique_ptr<u32[]>    // states x classes; each entry is the next state's row offset (rank x classes)
startRow    : u32                  // row offset of the root
firstOutputState, firstOutputRow : u32   // states at or past this rank (row) have outputs
outStart    : vector<u32>          // output states + 1 offsets into outIds, indexed by rank - firstOutputState
outIds      : vector<u32>          // pattern ids per output state: own terminals, then inherited via fail link
keywords    : vector<string>       // pattern id -> pattern as scanned (normalized if the tokenizer normalizes)
```

### 3.4 Normalized text (`helpers/tokenizers.h`)

```text
Normalized
  text : string                    // what the matcher scans
  runs : vector<Run>               // 16 bytes each
  Run  = { norm: u64,              // first normalized byte of the run
           packed: u64 }           // orig_start << 6 | origUnit << 3 | normUnit   (units 1..4)
```

A run covers consecutive characters that are adjacent in the original and have the same encoded width on both sides. `from(k)` and `to(k)` binary-search the runs for the original span of normalized byte `k`.

### 3.5 Configuration

```text
Options      : every CLI flag with its default, plus explicitOptions (flags given on the command line)
KeywordRule  : { id, tag, pattern }                   // profile `keyword "id" "tag" "literal"`
Config       : { Options options; vector<string> words }   // words = unique patterns in order
```

Pattern id `i` in the matcher always indexes `Config::words[i]`. Profile rules may give several ids to one literal; the literal is still one pattern.

## 4. Configuration and rounds

### 4.1 Precedence

Explicit flags win over profile settings (`--config FILE --profile NAME`, format `version 1`, profile `root` relative to the config file), which win over the defaults in section 13. `--keywords FILE` replaces the profile's keywords: one literal per line, CR stripped, empty lines and duplicates dropped, order kept.

### 4.2 Transactional reload (`reloadAndRun`)

Watch and browse reload arguments, profile and keywords every round. The first round is strict: any error exits 2. Later rounds activate a changed `configKey` only if it parses identically again after 50 ms and a full round with it succeeds. The 50 ms settle is a heuristic: it catches an editor's two-step save, not a writer that pauses for longer. Otherwise the previous configuration is restored; on `RetryScan` it is restored and the exception propagates. Errors are reported once per distinct message.

This protects **configuration changes only**. Any other error in a round reaches `main`: `--watch` exits 2, and browse shows it in the title bar (section 17).

```mermaid
sequenceDiagram
    participant L as watch loop
    participant R as reloadConfig
    participant F as config / keyword files
    participant S as runRound
    L->>R: round N (not the first)
    R->>F: parse candidate
    alt same configKey as active
        R-->>L: Unchanged
        L->>S: runRound(active)
    else parse error or empty keywords
        R-->>L: Failed (report once, keep active)
        L->>S: runRound(active)
    else changed
        R->>R: sleep 50 ms
        R->>F: parse again
        alt differs from candidate (still being written)
            R-->>L: Unchanged, try next round
        else identical
            R-->>L: Changed, active = candidate
            L->>S: runRound(candidate)
            alt round succeeds
                S-->>L: matches (report "configuration recovered" if needed)
            else RetryScan
                L->>L: restore previous, rethrow, retry next round
            else other error
                L->>L: restore previous, report once
                L->>S: runRound(previous)
            end
        end
    end
```

### 4.3 Main loop (`mfind.cpp`)

```text
session; previous = []; active = loadConfig(strict)
loop while running:
    # shouldScan runs on every watch round, the first included, so the watcher
    # starts before the first scan and nothing written during it is missed
    if watch and not gate.shouldScan(target) and not firstRound: pause(); continue
    try   matches = reloadAndRun(...)
    catch RetryScan: if not watch: rethrow (exit 2)
                     else: report, gate.requestScan(), pause(), continue
    report oversized files when the set changes
    watch    -> printChanges(previous, matches); previous = matches
    count/-l -> summary lines
    pretty   -> grouped output + footer
    else     -> printResults
    --stats  -> JSON on stderr
    one-shot -> return matches.empty() ? 1 : 0
    pause()
```

`--browse` runs the same round logic (section 10.3). SIGINT and SIGTERM end watch and browse with exit 0 at the next check; a one-shot run stops at once with the signal's status (section 10.2).

## 5. Inventory

### 5.1 Traversal (`collectFiles`)

- A recursive walk in which each directory adds its own `.gitignore` to a copy of its parent's rules. Root `.scoutignore` applies everywhere and cannot re-include. Globs (`*`, `**`, `?`, classes, anchors, `!` negation) compile to `std::regex`, and ignored directories are pruned.
- Symlinks, `.git`, `.cache`, `.match_index` and non-regular files are skipped silently. Global git excludes are not read.
- Output is sorted by path, which fixes the order of work and results. A missing root, a non-directory root or an iteration error is an error, never a partial list.

### 5.2 Filtering

`scan` then drops files outside `--extension`, Scout's own keyword, config and cache files (compared by device and inode), and cache entries for paths no longer listed.

---

## 6. The scan pipeline (`SearchSession::scan`)

### 6.1 Query identity and matcher reuse

```text
signature = quoted(abs(root)) ignoreCase wholeWord tokenizer subword quoted(word)...
```

A new signature clears `entries` and loads the `--cache` snapshot for it. The matcher is cached on `(words, ignoreCase, tokenizer)`, so a watch round with an unchanged query builds nothing.

### 6.2 Worker pool

```text
files[]            sorted inventory
slots[files.size]  per-file result: hit, scanned, read, oversized, bytes, stat, trusted, entry
next               atomic index
workers            = min(--threads, files.size), the calling thread is one of them

worker():
    buffer, normalized          # reused across files: one allocation per worker, grown as needed
    while not failed and (i = next++) < files.size:
        cur = statFile(files[i])                     # RetryScan on ENOENT
        if cur.size > maxFileBytes: slot.oversized; continue        # never read
        if cached and not verifyContent and cached.stat.valid and cached.stat == cur:
            slot.hit; continue                                      # zero bytes read
        if threads > 1 and cur.size > sliceBytes: defer to `large`; continue
        process(i, buffer, normalized, threads = 1)
```

The first exception stops the pool and is rethrown after every thread joins. Each slot is written only by its own worker, so only the deferred list and the first failure need a lock.

`process` reads, fingerprints and, if the fingerprint changed, matches:

```text
process(i, buffer, normalized, threads):
    readStart = now()
    slot.stat    = readSnapshot(file, buffer, threads)
    slot.trusted = trustedStat(slot.stat, readStart)
    hash = fingerprintBytes(buffer, threads)
    if cached and cached.hash == hash: slot.hit; return     # content unchanged (e.g. touch)
    slot.entry = { hash, matchBuffer(file, buffer, ...), slot.trusted }
```

Deferred large files then run one at a time on every thread (section 6.6). Slots merge in path order: oversized files lose their entry, hits refresh their stat, and scanned files replace their entry.

Phases of one round with 4 threads. Each phase ends with a join before the next starts:

```mermaid
flowchart LR
    T["traversal + filter<br/>(main thread)"] --> F1(("fork"))
    F1 --> W0["worker 0: small files"]
    F1 --> W1["worker 1: small files"]
    F1 --> W2["worker 2: small files"]
    F1 --> W3["worker 3: small files"]
    W0 --> J1(("join"))
    W1 --> J1
    W2 --> J1
    W3 --> J1
    J1 --> LF["each deferred large file in path order:<br/>read, hash, normalize, scan, lines, ranges<br/>each step parallelFor over slices on 4 threads"]
    LF --> MG["merge, evict, save snapshot<br/>(main thread)"]
    MG --> VW["views + output<br/>(main thread)"]
```

### 6.3 Single read and snapshot coherence (`readSnapshot`)

- One `open`, an `fstat`, a read into the reused buffer, and an `fstat` again. A changed size or mtime, or a short or long read, throws `RetryScan`. Fingerprint, matches, lines, ranges and context all come from this one buffer, so a result describes one version of the file.
- An EOF probe uses a 4 KiB stack buffer, so the common case allocates once. With `threads > 1` (large files only), files above 4 MiB are read in parallel 1 MiB `pread` blocks.
- `mmap` was rejected in SC-32: it gave no RSS gain, and truncation raises SIGBUS instead of `RetryScan`.

**Racily clean files.** `trustedStat` does not store a stat whose mtime or ctime is within 2 s of the read start (as git does), so the file is read again next round. ctime counts because `cp -p` or `rsync -t` can set mtime into the past (SC-44). A future mtime is never trusted.

### 6.4 Change detection

| Layer | Check | Cost | Catches |
|---|---|---|---|
| 1 | `FileStat` equal (dev, ino, size, mtime ns, ctime ns) | one `stat` | almost every edit; ctime catches `utime` restoring mtime |
| 2 | 64-bit fingerprint equal | read + hash | `touch`, rewrite with identical content |
| 3 | `--verify-content` | read + hash every file | turns off layer 1 |

The fingerprint is FNV-1a up to 1 MiB. Above that it is FNV-1a over the size and each 1 MiB block's hash, so blocks hash in parallel and the value does not depend on thread count. It detects change; it is not an integrity check. Layer 2 assumes edits are not adversarial: a different file with the same size and fingerprint would be taken as unchanged.

### 6.5 Matching one buffer (`matchBuffer`)

Input: the original text, the matcher, the tokenizer, options and a thread count. Output: the file's canonical matches in `(start, pattern id)` order.

1. **Slices.** One slice up to `--slice-kb`, otherwise `ceil(size / sliceBytes)` rounded up to a multiple of `threads`. Each bound moves forward to a position a range walk visits, never inside a UTF-8 sequence or a `\r\n`.
2. **Candidates.** On the raw path (`bytes`, or `unicode` without `-i`), each slice scans `maxLen - 1` bytes past its end and keeps hits that start inside it. On the normalized path (`ident`, `unicode -i`), each slice is normalized separately and also scans a seam into the next parts; seam hits are kept only if they end in a later part. The normalizer reads the whole buffer, so separator rules at a bound see the bytes on both sides. Every candidate must pass `acceptSpan` for `--whole-word` and `--subword`, tested on the **original** text.
3. **Lines.** A parallel pass summarizes each slice's newlines and range-walker state, and a serial prefix gives each slice its starting line and state.
4. **Build** the matches per slice in parallel, then concatenate the slices in order.

Per-thread vectors are moved into place after the join, because writing adjacent vector headers made parallel normalization slower than serial before SC-33. The output is the same for any slice size and thread count; `tests/test_split_files.py` checks 72 combinations.

Raw path: each slice scans a little past its end and keeps only matches that start inside it.

```mermaid
flowchart LR
    subgraph F["file bytes"]
        direction LR
        S0["slice 0<br/>[0, b1)"] --- S1["slice 1<br/>[b1, b2)"] --- S2["slice 2<br/>[b2, b3)"] --- S3["slice 3<br/>[b3, n)"]
    end
    S0 -. "scan to b1 + maxLen - 1,<br/>keep start < b1" .-> S1
    S1 -. "scan to b2 + maxLen - 1" .-> S2
    S2 -. "scan to b3 + maxLen - 1" .-> S3
```

Normalized path: slices are normalized separately, so a match can cross parts. Each part also scans a short seam that starts inside it and runs into the next parts.

```mermaid
flowchart LR
    P0["part 0<br/>normalized"] --> SEAM0["seam 0 =<br/>last maxLen-1 bytes of part 0<br/>+ first bytes of parts 1..k"]
    P1["part 1<br/>normalized"] --> SEAM1["seam 1"]
    P2["part 2<br/>normalized"]
    SEAM0 --> K0{"start in part 0<br/>and end in a later part?"}
    K0 -->|yes| KEEP["keep, map back with<br/>from() / to() of each part"]
    K0 -->|no| DROP["drop: found by a<br/>part scan already"]
```

### 6.6 Large files

Changed files above `--slice-kb` (8 MiB) are deferred when `--threads > 1`. After the pool they run in path order, one at a time, with every thread on each step. Only one large file is in memory at once, so the per-worker bound holds. With one thread they are processed in the pool, still sliced.

### 6.7 Retention and eviction

`entryBytes` estimates each entry from string sizes, not capacities, so a snapshot gives the same estimate after loading (SC-44). Above `--index-mb` (64), an entry larger than the whole budget is evicted first. Then entries are evicted in path order, first those whose content did not change this round; a file read again only because it was evicted last round does not count as changed. Results are assembled **before** eviction, so it only causes rescans. The estimate covers retained payload, not RSS.

### 6.8 Errors

| Condition | One-shot | Watch / browse |
|---|---|---|
| File vanished, changed during read (`RetryScan`), or `filesystem_error` ENOENT | exit 2 | no output for this round; forced retry next round; last results kept |
| File larger than `--max-file-mb` | skipped, named on stderr, counted in `--stats`; not an error | same, message repeats only when the set changes |
| Unreadable file, traversal error (including a removed root), bad cache destination | exit 2 | watch: exit 2, unless the error comes from a configuration change in this round (then the previous configuration is kept, section 4.2); browse: shown in the title bar, last results kept |
| Matcher table over 64M entries | exit 2 | only reachable through a configuration change: previous configuration kept |

---

## 7. Matching

### 7.1 Dense Aho-Corasick DFA (`core/ahoCorasick.h`)

**Build.** Each distinct folded byte in a pattern gets a class and every other byte gets class 0, so ASCII case folding costs nothing at scan time. The table is capped at 64M entries (256 MiB). The cap does not cover `outIds`, which grows with the number of keywords that end at each state. Failure links and output flags are computed on the sparse trie. States are then renumbered: states without output first, then states with output, each group in BFS order, so that one compare against `firstOutputRow` tells whether a state has output. The table is filled once in BFS order, each row copied from its fail state's finished row and then overwritten with its own children. Entries hold the next state's row offset, not its number. A state's outputs are its own terminals followed by its fail state's, flattened into `outStart` and `outIds` for output states only.

**Scan** (hot loop):

```cpp
row = table[row + classOf[byte]];
if (row >= firstOutputRow)                        // rare: one compare, no extra load otherwise
    for (k = outStart[row / classes - firstOutputState]; ...; ++k)
        emit(i + 1 - keywords[outIds[k]].size(), outIds[k]);
```

One dependent table load and one add per byte, no fail-link walk, no allocation. Matches arrive in end-offset order; `emit` may return false to stop.

**Prefilter** (`core/teddy.h`). For sets of up to 16 keywords, none shorter than 3 bytes, `SearchSession::scanText` runs a Teddy-style prefilter first. Nibble tables flag the buckets that may match at each offset, 16 or 32 bytes per shuffle (AVX2, SSSE3 or NEON, picked at run time; a scalar loop otherwise), and flagged offsets are confirmed by comparing whole patterns. Occurrences arrive in start order; every caller sorts by start. Confirming is budgeted against about 8 units per byte of automaton work: when it costs more, the prefilter returns the next candidate's offset and the automaton finishes the buffer from there, so the scan stays O(n + total keyword length + z). Larger sets, sets with a shorter keyword, and `SCOUT_MATCHER=dfa` use the automaton alone.

Example `{ab, bc, abc}`: solid edges are trie edges, and dotted edges are the failure links `build()` folds into the table. Numbers are the renumbered states: 0 to 2 have no output, 3 to 5 do (`firstOutputState` = 3).

```mermaid
flowchart LR
    s0(("0"))
    s1(("1<br/>a"))
    s3(("3<br/>ab<br/>out: ab"))
    s5(("5<br/>abc<br/>out: abc, bc"))
    s2(("2<br/>b"))
    s4(("4<br/>bc<br/>out: bc"))
    s0 -- a --> s1
    s1 -- b --> s3
    s3 -- c --> s5
    s0 -- b --> s2
    s2 -- c --> s4
    s1 -.-> s0
    s3 -.-> s2
    s5 -.-> s4
    s2 -.-> s0
    s4 -.-> s0
```

The dense table, holding row offsets (state x 4 classes). State 5's outputs include `bc` through its failure link. Any entry of 12 or more (`firstOutputRow`) reaches a state with output.

| state | class 0 (other) | `a` | `b` | `c` |
|---|---|---|---|---|
| 0 | 0 | 4 | 8 | 0 |
| 1 (`a`) | 0 | 4 | 12 | 0 |
| 2 (`b`) | 0 | 4 | 8 | 16 |
| 3 (`ab`) | 0 | 4 | 8 | 20 |
| 4 (`bc`) | 0 | 4 | 8 | 0 |
| 5 (`abc`) | 0 | 4 | 8 | 0 |

| | Cost |
|---|---|
| Build time | O(states x classes) |
| Table memory | 4 x states x classes bytes, plus outputs |
| Scan | O(n + z), z = number of emitted matches |

Measured in the v1 benchmark (section 15): 2,000 keywords on one 43 MB file produce 294k matches in 1.15 s end to end, JSONL output included (0.70 s with `--count`).

### 7.2 Tokenizers ([ADR-002](../adrs/ADR-002-tokenizers.md))

| Kind | Normalizes when | Normalization | `--whole-word` test (on original text) |
|---|---|---|---|
| `bytes` | never | ASCII fold via byte classes when `--ignore-case` | no ASCII `[A-Za-z0-9_]` neighbour |
| `unicode` | `--ignore-case` | Scout's UTF-8 decoder, simple case folding (CaseFolding C+S, 1:1 code points), re-encode; invalid bytes pass through | no Unicode word character (L*, M*, Nd, Pc) adjacent |
| `ident` | always | lowercase ASCII; drop `_`/`-` between two ASCII alphanumerics | not joined to an identifier; `--subword` requires camelCase/snake/kebab/acronym/digit edges |

Keywords are normalized by the same function as the text, and one that normalizes to empty is an error. A match at normalized `[s, e)` reports the original `[from(s), to(e-1))` and the keyword as configured. Unicode tables (Unicode 18.0) are generated by `scripts/gen_unicode_tables.py`.

How `ident` maps a match back to original bytes, for the keyword `getUserName` and the text `x = get_user_name;`:

```mermaid
flowchart TB
    O["original: x = get_user_name;<br/>bytes 4..17 = get_user_name"] --> N["normalizeIdent<br/>lowercase, drop _ between alphanumerics"]
    N --> T["normalized: x = getusername;"]
    N --> RM["run map<br/>run A: norm 0..7 = orig 0..7<br/>run B: norm 7..11 = orig 8..12<br/>run C: norm 11.. = orig 13.."]
    K["keyword getUserName"] --> KN["normalized keyword: getusername"]
    KN --> AC["DFA scan of normalized text"]
    T --> AC
    AC --> HIT["hit at normalized 4..15"]
    HIT --> MAP["from(4) = 4, to(14) = 17"]
    RM --> MAP
    MAP --> ACC["acceptSpan on original 4..17<br/>(--whole-word / --subword)"]
    ACC --> M["Match: byteOffset 4, length 13,<br/>text get_user_name, keyword getUserName"]
```

### 7.3 Match selection (`selectMatches`)

Applied to the whole round's canonical list:

| Mode | Rule | `{ab, bc, abc}` on `abc` |
|---|---|---|
| `all` (default) | every match | `ab@0`, `abc@0`, `bc@1` |
| `longest-per-start` | per `(file, start)`, the longest original span; ties by keyword order | `abc@0`, `bc@1` |
| `leftmost-longest` | sort by start, then longest; greedily keep non-overlapping | `abc@0` |

Selection uses the original span, so `ident` spellings of different lengths compare correctly. ADR-001's automaton-level priority became the `longest-per-start` view, which keeps the cache mode-independent.

### 7.4 Labels and predicates

- **Labels.** With a profile, each match is copied once per rule whose pattern equals its keyword, with that rule's `id` and `tag`.
- **Predicates.** `--require-all` keeps files containing every id, and `--require-any` files with at least one. Unknown ids are errors.

## 8. Persistent cache

### 8.1 Snapshot format (`SCOUT4`)

Text, whitespace-separated, strings in `std::quoted` form:

```text
SCOUT4
"<signature>"
<entryCount>
"<path>" <hash> <dev> <ino> <size> <mtimeSec> <mtimeNsec> <ctimeSec> <ctimeNsec> <matchCount>
<byteOffset> <line> <column> "<keyword>" "<context>" "<text>" <startLine> <startChar> <endLine> <endChar> <validUtf8>
...
```

`length` is not stored; it is `text.size()` when that differs from the keyword.

### 8.2 Load rules

Loading is all or nothing. A snapshot is a miss (full rescan) if it is missing or larger than `min(2 x --index-mb, 128 MiB)`, has the wrong magic or signature, fails a bounds or consistency check, or its estimate exceeds `--index-mb`. A snapshot saved after eviction is within budget by the same estimate, so it loads.

### 8.3 Save rules

- Saved when the query changed, a file was scanned, or the entry count changed. It is written through `mkstemp` and `rename`, so an interruption leaves the old or the new snapshot. SIGINT and SIGTERM are held from creating the temporary file to the rename, so no temporary file is left behind. There is no `fsync`.
- The destination must not be the keyword or config file, and an existing one must be a regular file starting with `SCOUT`. This is checked before the scan and again before `rename`; otherwise Scout exits 2. A file swapped in between the two can still be replaced.

---

```mermaid
flowchart TD
    subgraph LOAD["load (when the signature changes)"]
        L1["file exists and size <= min(2 x index, 128 MiB)?"] -->|no| MISS["cache miss: scan everything"]
        L1 -->|yes| L2["magic SCOUT4 and signature equal?"]
        L2 -->|no| MISS
        L2 -->|yes| L3["parse every entry and match<br/>with bounds checks"]
        L3 -->|any check fails| MISS
        L3 -->|all good| USE["entries = loaded"]
    end
    subgraph SAVE["save (after a round that changed something)"]
        V1["validateDestination"] --> T1["mkstemp path.tmp.XXXXXX"]
        T1 --> W1["write through the fd, close"]
        W1 --> V2["validateDestination again"]
        V2 --> RN["rename over destination"]
        V1 -->|unsafe| ERR["exit 2, nothing touched"]
        V2 -->|unsafe| ERR2["remove temp, exit 2"]
    end
```

## 9. Watch mode

### 9.1 Gate (`fswatch::Gate`)

The watcher only answers "did anything relevant change?", and a round still re-inventories the tree. Correctness never depends on event delivery; only latency does.

```text
shouldScan(backend, target):
    backend == poll                       -> true (stop watcher)
    previously unavailable for this target-> true (auto fell back to polling)
    watcher inactive / target changed / needsRestart:
        start watcher; if it fails: events -> error, auto -> mark unavailable
        -> true (first round after a (re)start always runs)
    pending (requestScan)                 -> true
    watcher.consumeChanges()              -> true
    30 s since the watcher (re)started or the last reconciliation
                                          -> true   (fixed 30 s cadence; event-driven rounds do not reset it)
    else                                  -> false
```

`pause` sleeps up to `--poll-ms`. With events it wakes on a relevant change, after a 20 ms debounce and at least 100 ms after the previous round.

The watched `Target` is the root plus the keyword and config files. The cache file and redirected output are ignored, so a round's own writes never trigger another round.

```mermaid
stateDiagram-v2
    [*] --> Starting
    Starting --> Watching: watcher started (round runs)
    Starting --> Polling: auto and watcher unavailable or remote FS
    Starting --> Error: events and watcher unavailable
    Watching --> Round: relevant change
    Watching --> Round: requestScan (failed round, r in browse)
    Watching --> Round: 30 s reconciliation
    Watching --> Starting: overflow, root moved, ignore file changed
    Watching --> Watching: idle poll (no round, 0 bytes read)
    Round --> Watching
    Polling --> Polling: round every --poll-ms
    Error --> [*]
```

### 9.2 Backends

| | Linux (inotify) | macOS (FSEvents) |
|---|---|---|
| Watch set | one watch per directory the search would visit (same ignore rules), plus parents of keyword/config files | one recursive stream; ignored paths filtered per event with cached per-directory rules |
| Events | `CREATE DELETE MODIFY CLOSE_WRITE MOVED_FROM MOVED_TO DELETE_SELF MOVE_SELF`; no `IN_ATTRIB` (reads update atime) | created, removed, renamed, modified; metadata-only events count only when the file's mtime is under 2 s old (a truncation can arrive that way); pre-start events ignored |
| Re-arm (fresh walk) | queue overflow, directory moved out, root moved, `.gitignore`/`.scoutignore` changed; a directory created or moved in gets its watches and forces one more round | root changed, `.gitignore`/`.scoutignore` changed |
| Force a round only | n/a | `MustScanSubDirs`, user/kernel dropped |
| Out of watches | the watcher stops; restarting fails again, so `auto` polls for the rest of the run for that target and `events` exits 2 | n/a |
| Remote filesystems | NFS, SMB/CIFS, FUSE, 9p, Ceph, AFS, GPFS | nfs, smbfs, afpfs, webdav, FUSE |

`auto` polls on remote filesystems and when the watcher cannot start. `events` always watches and exits 2 if it cannot. `poll` never watches.

### 9.3 Delta output

`printChanges` keys both sets by the full JSON record and prints removed records, then added ones: `+ ` and `- ` in text, `{"event":...}` in JSONL. The first round adds everything. A change in context, label or range is a remove plus an add.

### 9.4 Watch consistency

- A round that throws `RetryScan` publishes nothing and forces the next round.
- Each file is one coherent version, but a round is not a point-in-time snapshot of the tree.
- The result set is rebuilt and diffed in full each round, at O(total matches) (section 17).

---

## 10. Outputs and front ends

### 10.1 Formats

| Format | Shape | Coordinates |
|---|---|---|
| `pretty` (default on a TTY outside watch, and whenever `-A/-B/-C` is given without a format) | grouped by file, highlighted source lines, `-C/-A/-B` context, footer `N matches in F files (S files searched, T s)` | 1-based line:column (bytes) |
| `text` (default when piped) | `file:line:column \| keyword \| context`, control chars escaped | 1-based bytes |
| `editor` | `file:line:column:text` | 1-based bytes |
| `json` | `{"matches":[record...]}` | record has `byteOffset`, `line`, `column` and `range` (0-based UTF-16, `null` if not valid UTF-8) |
| `jsonl` | one record per line; watch events | same |
| `csv` | header + one row per match | 1-based bytes |
| `lsp` | array of `{uri, range}` Location objects | 0-based UTF-16; error on invalid UTF-8 boundaries |
| `--count`, `-l` | `file:count` / path | n/a |
| `--stats` | one JSON object on stderr | n/a |

Machine formats never contain ANSI codes. `pretty` re-reads matching files at print time, so it can show a newer line than the one matched.

### 10.2 Exit codes

`0` matches, `1` no matches (including when the only matches are in skipped oversized files), `2` error. Watch and browse exit `0` on SIGINT/SIGTERM. A one-shot run keeps the default signal action, so it stops at once with the signal's status.

### 10.3 Browse (`helpers/browse.h`)

A termios full-screen UI whose model and renderer are pure functions of state, so both are unit-tested. It runs `reloadAndRun` through the same `Gate`, marks new matches for 5 s, keeps the selection across refreshes, filters, and opens `$VISUAL` or `$EDITOR` at the match.

```mermaid
flowchart TD
    K["readKey(100 ms)"] --> H{"key"}
    H -->|j k n N arrows| NAV["handleKey: move selection"]
    H -->|/ text| FIL["filter, regroup"]
    H -->|Enter| ED["openEditor: leave raw mode,<br/>run editor, re-enter"]
    H -->|r| RS["force a round"]
    H -->|q, Ctrl-C| Q["leave terminal, exit 0"]
    T["poll-ms elapsed"] --> G{"Gate.shouldScan"}
    G -->|yes| RR["reloadAndRun"] --> U["update(state): diff, mark fresh 5 s"]
    G -->|no| REN
    NAV --> REN["render(state, width, height)"]
    FIL --> REN
    U --> REN
    RS --> G
    REN --> K
```

### 10.4 VS Code extension (`editors/vscode`)

Plain JavaScript with no dependencies. For each workspace folder it spawns `mfind --watch --format jsonl`, applies each event to a `MatchStore`, and publishes diagnostics from the JSON `range`. It starts only when a profile or `scout.keywords` file is configured, and restarts when settings change.

---

```mermaid
sequenceDiagram
    participant V as VS Code
    participant X as extension.js
    participant M as mfind --watch --format jsonl
    participant S as MatchStore
    V->>X: activate (workspace has profile or scout.keywords)
    X->>M: spawn per workspace folder
    loop every round with changes
        M-->>X: {"event":"added"|"removed","match":{...}} lines
        X->>S: apply(line)
        S-->>X: files touched
        X->>V: diagnostics.set(file, Diagnostic[] from match.range)
        X->>V: status bar "Scout: N"
    end
    V->>X: settings changed
    X->>M: kill, then spawn again
    M-->>X: exit
    X->>V: clear diagnostics
```

## 11. Concurrency and memory model

### 11.1 Threads

| Phase | Threads | Shared state | Synchronization |
|---|---|---|---|
| Traversal | 1 | none | n/a |
| Pool (small files) | `min(--threads, files)` | `next` index, `slots[i]` owned by one worker, `entries` read-only | atomic counter, mutex for deferred list and first error |
| Large file | `--threads` via `parallelFor` | per-slice vectors | each task writes its own index; results moved after join |
| Merge, select, label, output | 1 | everything | n/a |
| Watcher (macOS) | FSEvents dispatch queue | `changed`/`restart` flags, ignore-rule cache | serial queue; teardown drains it before state changes |

`entries` is never written while workers run, and no thread outlives the round. ThreadSanitizer last ran at SC-25 and SC-33. It does not cover the FSEvents path and is not in CI.

### 11.2 Memory

```text
peak ~= max( workers x tokFactor x min(largest small file, sliceBytes),
             tokFactor x largest file <= --max-file-mb )
        + matcher table (<= 256 MiB, usually KBs) + outIds (not capped)
        + retained entries (~ --index-mb) + current round results + previous results (watch)
tokFactor ~= 1 for bytes, up to ~3 for unicode/ident (original + normalized copy + run map)
```

On one 43 MB file with 4 threads, peak RSS is 49 MB for `bytes`, 87 MB for `unicode -i` and 126 MB for `ident`. Dense results dominate: 294k matches peak at 254 MB, even with `--count`.

## 12. Invariants

1. Every reported offset, line, column, range and `text` refers to the original bytes of one coherent read.
2. `matchBuffer` output does not depend on thread count or slice size.
3. A file's canonical matches depend only on its bytes and the query signature.
4. Each match is reported exactly once, across slices and seams.
5. The scan never opens an unchanged, trusted file. `pretty` still opens matching files to print them.
6. `--index-mb` never truncates results; eviction only causes rescans.
7. No regular file is skipped without being named or failing the run.
8. A watch round publishes a complete delta or nothing.
9. Scout replaces only a missing cache or a regular file starting with `SCOUT`, and never searches its own files.
10. `bytes` with default options behaves as it did before the tokenizer work.

| Invariant | Tests |
|---|---|
| 1, 2, 4 | `test_split_files.py`, `test_ranges.py`, `Session_MatchesNaiveSearchAcrossBoundaries`, `Session_IdentSeamsMatchUnsplit` (slices of 1 to 64 bytes), `RangeSync_MatchesFullWalk` |
| 3 | `test_differential.py` |
| 5, 6 | `test_cache_budget.py` (unchanged trusted files are not opened; results equal under a tiny and an unlimited budget) |
| 7 | `test_bounded_memory.py` |
| 9 | `test_cache_safety.py` |
| 8, 10 | none yet |

---

## 13. Configuration reference (defaults)

| Option | Default | Notes |
|---|---|---|
| `ROOT` | `.` | positional |
| `--keywords` | `keywords.txt` | ignored with a profile unless given |
| `--threads` | 4 | total scanning threads |
| `--match-mode` | `all` | |
| `--tokenizer` | `bytes` | `--subword` requires `ident` |
| `--format` | `pretty` on a TTY, else `text` | |
| `--poll-ms` | 1000 | upper bound on the wait with events |
| `--watch-backend` | `auto` | |
| `--index-mb` | 64 | retained payload estimate |
| `--max-file-mb` | 256 | larger files skipped and reported |
| `--slice-kb` | 8192 | split threshold and slice size |
| matcher table cap | 64M entries | compile-time constant |
| debounce / min gap / reconciliation | 20 ms / 100 ms / 30 s | compile-time constants |
| racy-clean window | 2 s | compile-time constant |
| context bytes | 30 each side | compile-time constant |
| prefilter | up to 16 keywords, each 3 bytes or more | compile-time constant; `SCOUT_MATCHER=dfa` turns it off (benchmarks and tests only) |

---

## 14. Build, test and release

- **Build.** `make -C mfind build`: clang++, C++17, `-O2`, two translation units, and CoreServices on macOS.
- **Tests.** `make test` runs the C++ unit suite and every `tests/test_*.py` integration script. These include a differential against an independent oracle, 240 tokenizer cases and 72 split-file combinations. CI runs them on Ubuntu and macOS, with the VS Code extension tests and a benchmark smoke run. `main.yml` also runs a third-party AI review action from `@master` with `write-all` and an API key on every PR (section 17).
- **Release.** A `v*` tag builds and tests on Ubuntu x86_64 and on macOS arm64 and Intel, checks the version, and publishes archives, checksums and the `.vsix`. No tag has been pushed yet.

## 15. Performance (v1 baseline)

Measured on `main` at `5bd0759` against `da52ab0` (before SC-25), on a 4 vCPU Linux container with clang 18 `-O2` and ripgrep 14.1. The corpus is `/usr/include`: 4,296 files, 43.1 MB. "One file" is the tree concatenated. Times are wall clock, best of 3 to 5, with a warm page cache.

| Workload | Before (da52ab0) | v1 | Speed-up | `rg -F` |
|---|---|---|---|---|
| Tree, 5 keywords, cold, 4 threads | 1.44 s | 0.12 s | 12x | 0.021 s |
| Tree, 5 keywords, cold, 1 thread | 2.07 s | 0.31 s | 6.6x | 0.041 s |
| Tree, 5 keywords, warm `--cache` | 0.15 s | 0.073 s | 2x | n/a |
| One file, 2,000 keywords, JSONL (294k matches) | 3.49 s | 1.15 s | 3.0x | 0.85 s (`--json`) |
| One file, 5 keywords, `bytes` | 1.16 s | 0.17 s | 6.8x | 0.021 s |

One 43 MB file, 5 keywords, by tokenizer and threads (time / peak RSS):

| Tokenizer | 1 thread | 4 threads | 1 to 4 |
|---|---|---|---|
| `bytes` | 0.50 s / 48 MB | 0.17 s / 49 MB | 2.9x |
| `unicode --ignore-case` | 0.80 s / 86 MB | 0.31 s / 87 MB | 2.6x |
| `ident` | 0.83 s / 113 MB | 0.34 s / 126 MB | 2.4x |

Watch on the tree, 5 keywords:

| | Bytes read idle | Idle CPU, default 1 s poll | Change latency p50 / p95 (`--poll-ms 50`) |
|---|---|---|---|
| Before | 36.6 MB/s | 15.2% | 241 / 300 ms |
| v1 `poll` | 0 | 7.2% | 126 / 171 ms |
| v1 `auto` (inotify) | 0 | 0.1% | 92 / 123 ms |

Scout trails ripgrep with few keywords, mostly from per-file overhead and full match records. `bench/benchmark.py` passes all 24 exact-result runs.

**Larger tree** (SC-44 review). A Mac, warm page cache, `main` with SC-44. The tree is 10 copies of the macOS SDK headers: 27,510 files, 289 MB. `2,000` is 2,000 identifiers sampled from it. Each one-shot time is one of 3 runs; watch latency is from `bench/watch/latency.py` (SC-42), 20 changes.

| Workload | 5 keywords (760 matches) | 2,000 keywords (324,150 matches) |
|---|---|---|
| One-shot, no cache | 0.84 s | 1.52 to 2.04 s |
| Warm `--cache` | 0.54 s | 1.70 s (11,445 files evicted and rescanned) |
| Warm `--cache` after touching every file (read and fingerprinted; at 2,000 keywords, evicted files are also re-matched) | 0.78 to 1.00 s | 1.85 to 1.97 s |
| Watch latency p50 / p95 | 553 / 584 ms | no event within 30 s |

On the 2,751-file tree (29 MB), watch latency is 123 / 134 ms with 5 keywords and 214 / 223 ms with 2,000 (32,415 matches). The cache pays off only while results fit in `--index-mb`, and the fingerprint layer (6.4) saves nothing measurable over re-matching. All of this is with a warm page cache: the gain on a cold disk, which `--cache` exists for, is not measured.

## 16. Decisions and alternatives

| Decision | Chosen | Rejected | Why |
|---|---|---|---|
| Matcher | Dense DFA over byte classes | Trie with fail links; per-keyword `memmem`; regex engine | One load per byte, keyword-count independent; byte classes keep the table small |
| Prefilter | Teddy for up to 16 keywords of 3 bytes or more, budgeted, automaton finishes | No prefilter; Teddy for up to 64 | About 0.66x the automaton's time on rare keywords; 24 to 40 common words ran up to 1.7x slower without tripping the budget (SC-40) |
| Case folding (`bytes`) | In the class map | Lowercasing the buffer | Zero scan cost, no copy |
| Normalized matching | Normalize, scan, map back (ADR-002) | Fold inside the automaton; link ICU | Handles multi-byte folds and separator removal; no runtime dependency |
| Offset map | Run-length runs, 16 B per run | 2 x `uint32_t` per byte | 412 MB to 120 MB peak on 43 MB `ident`; removes the 4 GiB limit |
| File reading | One `read` into a reused buffer | Streaming chunks; `mmap` | One coherent version; mmap gives no RSS win and SIGBUS on truncate |
| Parallelism | Fixed pool over files; large files split after | Thread per chunk; split every file | No nested threads; one large file in memory at a time |
| Change detection | stat, then fingerprint | mtime only; hash always | Unchanged trees read 0 bytes; ctime and racy-clean rules close the gaps |
| Watching | Events gate rounds, full round as fallback | Event-driven incremental index | Correctness never depends on event delivery |
| Priority modes | Views after the scan | At the automaton (ADR-001 draft) | Cache and snapshot stay mode-independent |
| Cache format | Text, versioned, query-scoped, atomic rename | Binary serialization of internal structs | Inspectable, safely rejectable, no UB on corrupt input |
| Editor integration | Output adapters + VS Code extension over JSONL | Full LSP server | Small surface; the extension owns the protocol |

---

## 17. Known limits and follow-ups

1. **Per-round cost is O(tree) and O(total matches)** even when one file changed: 92 ms p50 on 4,296 files. Follow-up: event-driven inventory and per-file deltas.
2. **Eviction is by path order, not LRU** (changed entries kept first, SC-44). On a tree over budget, the same files are rescanned every round.
3. **The snapshot is rewritten in full, as text,** after any change.
4. **Lines split on `\n` only, while ranges also split on `\r\n` and `\r`.** This is deliberate, but surprising on files with lone CRs.
5. **`ident` is ASCII-only, and `unicode` uses simple folding** (ADR-002).
6. **Ignore globs use `std::regex`**, which is slow on large ignore files. Symlinks are skipped.
7. **No hard memory cap.** The matcher table can reach 256 MiB, and `outIds` is not capped at all.
8. **Stale docs.** The README "Review series" table and `docs/REVIEW.md` describe SC-10 to SC-22.
9. **No release tag yet**, and macOS binaries are not notarized.
10. **Watch exits on non-retryable errors** unless they came from a configuration change. Browse survives them. Follow-up: give watch the browse behaviour.
11. **Exit 1 when the only matches are in skipped oversized files.** The files are named on stderr, but a CI gate that reads only the exit code sees a clean search. Follow-up: a distinct exit code when anything was skipped.
12. **A file that changes during its read holds up its round.** One-shot exits 2 on the first torn read, with no retry; watch publishes nothing and retries next round. Follow-up: retry a few times, then report the file as unstable and finish without it.
13. **`main.yml`** runs a third-party action from a moving branch with `write-all` and a secret. Follow-up: pin and narrow it, or remove it.
14. **Dense results dominate memory.** 294k matches cost about 250 MB, and `--count` and `-l` build full records first.
15. **The fingerprint layer (6.4) does not pay for itself** on the measured trees (section 15). Follow-up: remove it, or keep it only where reading is much cheaper than matching.
16. **Watch at high match counts is not understood.** At 324,150 matches on the larger tree no event arrived within 30 s, although a one-shot run of the same tree takes 1.5 to 2 s (section 15). The cause is not yet diagnosed. Follow-up: time each phase of a watch round.

## 18. Using this document

- A change names the section it alters and updates it in the same PR. Reviewers check it against the invariants in section 12.
- A decision with real alternatives still gets an ADR under `docs/adrs/`.
- Tag `v1.0.0` only after the follow-ups in 17.10, 17.12 and 17.13 have landed.
