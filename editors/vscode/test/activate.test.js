'use strict';
// Loads extension.js against a minimal stand-in for the VS Code API, activates it on a temp
// workspace and checks that mfind's matches reach the diagnostics collection.
// Usage: node test/activate.test.js path/to/mfind
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const Module = require('module');

const binary = path.resolve(process.argv[2] || 'mfind');
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'scout-activate-'));
fs.writeFileSync(path.join(root, 'keywords.txt'), 'TODO\n');
fs.writeFileSync(path.join(root, 'a.txt'), 'x TODO\n');

const published = new Map(), commands = new Map(), log = [];
const explicit = new Set();
const config = { path: binary, root: '.', keywords: 'keywords.txt', config: '', profile: '', tokenizer: 'bytes', pollMs: 50,
                 severity: 'warning', extraArgs: [], autoStart: true };
const uri = (p) => ({ fsPath: p, toString: () => 'file://' + p });
const vscode = {
  languages: { createDiagnosticCollection: () => ({ set: (u, list) => published.set(u.fsPath, list), dispose() {} }) },
  window: {
    createOutputChannel: () => ({ appendLine: (l) => log.push(l), show() {}, dispose() {} }),
    createStatusBarItem: () => ({ show() {}, dispose() {} }),
    showErrorMessage: (m) => log.push('error: ' + m),
  },
  workspace: {
    workspaceFolders: [{ uri: uri(root), name: 'tmp' }],
    getConfiguration: () => ({ get: (k) => config[k], inspect: (k) => (explicit.has(k) ? { workspaceValue: config[k] } : {}) }),
    onDidChangeConfiguration: () => ({ dispose() {} }),
    onDidChangeWorkspaceFolders: () => ({ dispose() {} }),
  },
  commands: { registerCommand: (name, fn) => { commands.set(name, fn); return { dispose() {} }; } },
  Uri: { file: uri },
  Range: class { constructor(a, b, c, d) { this.start = { line: a, character: b }; this.end = { line: c, character: d }; } },
  Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
  StatusBarAlignment: { Left: 1 },
};
const load = Module._load;
Module._load = function (request, ...rest) { return request === 'vscode' ? vscode : load.call(this, request, ...rest); };
const extension = require('../extension');

(async () => {
  const context = { subscriptions: [] };
  try {
    extension.activate(context);
    await new Promise((r) => setTimeout(r, 300));
    assert.strictEqual(published.size, 0, 'a bare keywords.txt does not auto-start');
    extension.deactivate();
    explicit.add('keywords');
    extension.activate(context);  // autoStart: scout.keywords set explicitly and the file exists
    const file = path.join(root, 'a.txt');
    const deadline = Date.now() + 8000;
    while (!(published.get(file) || []).length) {
      if (Date.now() > deadline) throw new Error('no diagnostics: ' + log.join('\n'));
      await new Promise((r) => setTimeout(r, 25));
    }
    const [d] = published.get(file);
    assert.deepStrictEqual([d.range.start, d.range.end], [{ line: 0, character: 2 }, { line: 0, character: 6 }]);
    assert.strictEqual(d.message, 'TODO'); assert.strictEqual(d.source, 'Scout'); assert.strictEqual(d.severity, 1);
    for (const name of ['scout.start', 'scout.stop', 'scout.restart', 'scout.showOutput']) assert.ok(commands.has(name), name);
    commands.get('scout.stop')();
    assert.strictEqual(published.get(file), undefined, 'stopping clears diagnostics');
    console.log('VS Code activation test passed');
  } finally {
    extension.deactivate();
    fs.rmSync(root, { recursive: true, force: true });
  }
})().catch((error) => { console.error(error); process.exitCode = 1; });
