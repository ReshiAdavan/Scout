'use strict';
// Turns `mfind --watch --format jsonl` events into per-file match lists. No VS Code API here,
// so it can be tested with plain Node (test/locations.test.js).
const path = require('path');

class MatchStore {
  constructor(root) {
    this.root = root;
    this.byFile = new Map();  // absolute path -> Map(identity -> match)
  }

  // Applies one JSONL line. Returns the absolute paths whose matches changed.
  apply(line) {
    line = line.trim();
    if (!line) return [];
    const event = JSON.parse(line);
    if (!event || (event.event !== 'added' && event.event !== 'removed') || !event.match) return [];
    const file = path.resolve(this.root, event.match.file);
    // mfind identifies a match by its whole exported record; use the same identity.
    const identity = JSON.stringify(event.match);
    let matches = this.byFile.get(file);
    if (event.event === 'added') {
      if (!matches) this.byFile.set(file, matches = new Map());
      matches.set(identity, event.match);
    } else if (matches) {
      matches.delete(identity);
      if (matches.size === 0) this.byFile.delete(file);
    }
    return [file];
  }

  matches(file) { return [...(this.byFile.get(file) || new Map()).values()]; }
  files() { return [...this.byFile.keys()]; }
  count() { let n = 0; for (const m of this.byFile.values()) n += m.size; return n; }
  clear() { const files = this.files(); this.byFile.clear(); return files; }
}

// Editor range for a match: mfind's 0-based line and UTF-16 character range when the file is
// valid UTF-8 up to the match, otherwise its 1-based line and byte column as a best effort.
function editorRange(match) {
  if (match.range) return match.range;
  const line = Math.max(0, match.line - 1), character = Math.max(0, match.column - 1);
  return { start: { line, character }, end: { line, character: character + Math.max(1, (match.text || '').length) } };
}

function describe(match) {
  const label = match.id && match.id !== match.keyword ? `${match.id}: ` : '';
  const tag = match.tag ? ` [${match.tag}]` : '';
  return `${label}${match.keyword}${tag}`;
}

// Splits a stream of chunks into complete lines.
class LineSplitter {
  constructor(onLine) { this.onLine = onLine; this.rest = ''; }
  push(chunk) {
    const parts = (this.rest + chunk).split('\n');
    this.rest = parts.pop();
    for (const part of parts) this.onLine(part);
  }
}

module.exports = { MatchStore, LineSplitter, editorRange, describe };
