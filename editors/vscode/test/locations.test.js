'use strict';
// Runs real `mfind --watch --format jsonl` on files with Unicode paths, astral characters,
// CRLF/CR line endings and invalid UTF-8, feeds the events through MatchStore and checks
// that every editor range (UTF-16, like VS Code) selects exactly the matched text.
// Usage: node test/locations.test.js path/to/mfind
const assert = require('assert');
const cp = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { MatchStore, LineSplitter, editorRange, describe } = require('../matches');

const binary = path.resolve(process.argv[2] || 'mfind');
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'scout-vscode-'));
const dir = path.join(root, 'src', 'ünïcødé 目录');
fs.mkdirSync(dir, { recursive: true });
fs.writeFileSync(path.join(root, 'keywords.txt'), 'TODO\ncafé\n😀x\n');
const files = {
  [path.join(dir, 'emoji 😀.txt')]: '😀😀 TODO\r\n𝒳 café 😀x\rnext TODO\n',
  [path.join(root, 'src', 'plain.txt')]: 'a TODO\n\tTODO',
};
for (const [file, text] of Object.entries(files)) fs.writeFileSync(file, text);
const bad = path.join(root, 'src', 'bad.txt');
fs.writeFileSync(bad, Buffer.concat([Buffer.from('ok TODO\n'), Buffer.from([0xff]), Buffer.from(' TODO\n')]));

function lineAt(text, line) { return text.split(/\r\n|\r|\n/)[line]; }
function selected(text, range) {
  assert.strictEqual(range.start.line, range.end.line);
  return lineAt(text, range.start.line).slice(range.start.character, range.end.character);
}

const store = new MatchStore(root);
const proc = cp.spawn(binary, ['src', '--watch', '--format', 'jsonl', '--poll-ms', '50'], { cwd: root });
const splitter = new LineSplitter((line) => store.apply(line));
proc.stdout.setEncoding('utf8');
proc.stdout.on('data', (chunk) => splitter.push(chunk));
let stderr = '';
proc.stderr.on('data', (chunk) => { stderr += chunk; });

function waitFor(predicate, what) {
  const deadline = Date.now() + 8000;
  return new Promise((resolve, reject) => {
    const tick = () => {
      if (predicate()) return resolve();
      if (Date.now() > deadline) return reject(new Error(`timed out waiting for ${what}; stderr: ${stderr}`));
      setTimeout(tick, 25);
    };
    tick();
  });
}

(async () => {
  try {
    await waitFor(() => store.count() === 8, 'initial matches');
    for (const [file, text] of Object.entries(files)) {
      const matches = store.matches(file);
      assert.ok(matches.length > 0, file);
      for (const m of matches) {
        assert.ok(m.range, 'valid UTF-8 files carry a UTF-16 range');
        assert.strictEqual(selected(text, editorRange(m)), m.text, `${file} ${JSON.stringify(m)}`);
      }
    }
    // Astral characters count two UTF-16 units: TODO after "😀😀 " starts at character 5.
    const emoji = store.matches(path.join(dir, 'emoji 😀.txt'));
    assert.deepStrictEqual(emoji.find((m) => m.byteOffset === 9).range.start, { line: 0, character: 5 });
    // After invalid UTF-8 the range is null and the byte line/column fallback is used.
    const invalid = store.matches(bad).find((m) => m.line === 2);
    assert.strictEqual(invalid.range, null);
    assert.deepStrictEqual(editorRange(invalid).start, { line: 1, character: 2 });
    assert.strictEqual(describe(invalid), 'TODO');

    // Live updates: removing a match and adding one in a new Unicode-named file.
    fs.writeFileSync(path.join(root, 'src', 'plain.txt'), 'a TODO\n');
    const added = path.join(dir, 'nouveau ✨.txt');
    fs.writeFileSync(added, '✨ café\n');
    await waitFor(() => store.matches(path.join(root, 'src', 'plain.txt')).length === 1 && store.matches(added).length === 1, 'updates');
    assert.strictEqual(selected('✨ café\n', editorRange(store.matches(added)[0])), 'café');
    fs.unlinkSync(added);
    await waitFor(() => !store.files().includes(added), 'deleted file');
    console.log('VS Code location tests passed');
  } finally {
    proc.kill('SIGINT');
    fs.rmSync(root, { recursive: true, force: true });
  }
})().catch((error) => { console.error(error); process.exitCode = 1; });
