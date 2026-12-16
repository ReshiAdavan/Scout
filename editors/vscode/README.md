# Scout for VS Code

Shows Scout matches in the Problems panel and keeps them live while you edit. The extension runs `mfind --watch --format jsonl` in each workspace folder; mfind does all the searching.

## Setup

1. Install `mfind` (see the main README) so it is on your `PATH`, or set `scout.path`.
2. Add a `keywords.txt` to the folder, or set `scout.config` and `scout.profile` to use a profile.
3. Install the extension: download `scout-vscode-<version>.vsix` from a release, then run **Extensions: Install from VSIX...**.

Watching starts by itself when `scout.config` and `scout.profile` are set, or `scout.keywords` is set explicitly in settings, and the file exists (`scout.autoStart`); a bare `keywords.txt` alone does not start a watcher. Otherwise run **Scout: Start Watching**. mfind only watches directories a search visits, so gitignored trees such as `node_modules` use no file watches. Use **Scout: Start Watching**, **Stop Watching**, **Restart** and **Show Output** from the command palette; the status bar shows the match count.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `scout.path` | `mfind` | mfind binary |
| `scout.root` | `.` | directory to search, relative to the folder |
| `scout.keywords` | `keywords.txt` | keyword file |
| `scout.config`, `scout.profile` | empty | use a profile instead of a keyword file |
| `scout.tokenizer` | `bytes` | `bytes`, `unicode` or `ident` |
| `scout.pollMs` | 1000 | longest wait between checks; filesystem events start a round sooner |
| `scout.severity` | `information` | Problems panel severity |
| `scout.extraArgs` | `[]` | more mfind arguments, for example `["--ignore-case"]` |

## Locations

Ranges come from mfind's `range` field: 0-based lines and UTF-16 columns, so astral characters such as emoji count as two columns, as VS Code expects. Lines end at `\n`, `\r\n` or `\r`. If a file has invalid UTF-8 before a match, mfind reports no range and the extension falls back to the byte line and column.

## Development

No build step and no dependencies. Tests use plain Node and a real mfind binary:

```sh
node test/locations.test.js ../../mfind/mfind
node test/activate.test.js ../../mfind/mfind
npx @vscode/vsce package --no-dependencies
```
