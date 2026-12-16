'use strict';
// Scout for VS Code: runs `mfind --watch --format jsonl` per workspace folder and shows the
// matches in the Problems panel. See README.md.
const vscode = require('vscode');
const cp = require('child_process');
const fs = require('fs');
const path = require('path');
const { MatchStore, LineSplitter, editorRange, describe } = require('./matches');

const SEVERITY = { error: 0, warning: 1, information: 2, hint: 3 };
let diagnostics, output, status;
const runs = new Map();  // folder uri -> { proc, store }

function settings(folder) { return vscode.workspace.getConfiguration('scout', folder.uri); }

function commandFor(folder) {
  const cfg = settings(folder);
  const args = [cfg.get('root') || '.', '--watch', '--format', 'jsonl', '--poll-ms', String(cfg.get('pollMs'))];
  const config = cfg.get('config'), profile = cfg.get('profile');
  if (config && profile) args.push('--config', config, '--profile', profile);
  else args.push('--keywords', cfg.get('keywords'));
  if (cfg.get('tokenizer') !== 'bytes') args.push('--tokenizer', cfg.get('tokenizer'));
  args.push(...cfg.get('extraArgs'));
  return { binary: cfg.get('path'), args };
}

// Auto-start only for folders set up for Scout: a profile, or a keyword file named in settings.
// A bare keywords.txt is too common a name to start a recursive watcher on its own.
function hasSearchSetup(folder) {
  const cfg = settings(folder);
  const explicit = (key) => {
    const value = cfg.inspect(key);
    return value && (value.workspaceValue !== undefined || value.workspaceFolderValue !== undefined || value.globalValue !== undefined);
  };
  if (cfg.get('config') && cfg.get('profile')) return fs.existsSync(path.resolve(folder.uri.fsPath, cfg.get('config')));
  return explicit('keywords') && fs.existsSync(path.resolve(folder.uri.fsPath, cfg.get('keywords')));
}

function publish(folder, store, files) {
  const severity = SEVERITY[settings(folder).get('severity')] ?? 2;
  for (const file of files) {
    const list = store.matches(file).map((match) => {
      const r = editorRange(match);
      const d = new vscode.Diagnostic(new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character), describe(match), severity);
      d.source = 'Scout';
      d.code = match.id || match.keyword;
      return d;
    });
    diagnostics.set(vscode.Uri.file(file), list.length ? list : undefined);
  }
  updateStatus();
}

function updateStatus(text) {
  let total = 0;
  for (const run of runs.values()) total += run.store.count();
  status.text = text || `$(search) Scout: ${total}`;
  status.tooltip = runs.size ? 'Scout is watching. Click to restart.' : 'Scout is stopped. Click to start.';
  status.show();
}

function start(folder) {
  stop(folder);
  const { binary, args } = commandFor(folder);
  const store = new MatchStore(folder.uri.fsPath);
  output.appendLine(`[${folder.name}] ${binary} ${args.join(' ')}`);
  const proc = cp.spawn(binary, args, { cwd: folder.uri.fsPath });
  const run = { proc, store };
  runs.set(folder.uri.toString(), run);
  const stdout = new LineSplitter((line) => {
    try { publish(folder, store, store.apply(line)); }
    catch (error) { output.appendLine(`[${folder.name}] unreadable event: ${line}`); }
  });
  const stderr = new LineSplitter((line) => { if (line) output.appendLine(`[${folder.name}] ${line}`); });
  proc.stdout.setEncoding('utf8'); proc.stdout.on('data', (chunk) => stdout.push(chunk));
  proc.stderr.setEncoding('utf8'); proc.stderr.on('data', (chunk) => stderr.push(chunk));
  proc.on('error', (error) => {
    output.appendLine(`[${folder.name}] could not start ${binary}: ${error.message}`);
    vscode.window.showErrorMessage(`Scout: could not start "${binary}". Set scout.path to the mfind binary.`);
  });
  proc.on('exit', (code, signal) => {
    if (runs.get(folder.uri.toString()) !== run) return;  // replaced by a restart
    runs.delete(folder.uri.toString());
    publish(folder, store, store.clear());
    if (code) {
      output.appendLine(`[${folder.name}] mfind exited with code ${code}`);
      updateStatus('$(error) Scout: stopped');
      output.show(true);
    } else updateStatus();
  });
  updateStatus();
}

function stop(folder) {
  const key = folder.uri.toString(), run = runs.get(key);
  if (!run) return;
  runs.delete(key);
  run.proc.kill('SIGINT');
  publish(folder, run.store, run.store.clear());
}

function folders() { return vscode.workspace.workspaceFolders || []; }

function activate(context) {
  diagnostics = vscode.languages.createDiagnosticCollection('scout');
  output = vscode.window.createOutputChannel('Scout');
  status = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 0);
  status.command = 'scout.restart';
  context.subscriptions.push(diagnostics, output, status,
    vscode.commands.registerCommand('scout.start', () => folders().forEach(start)),
    vscode.commands.registerCommand('scout.stop', () => { folders().forEach(stop); updateStatus(); }),
    vscode.commands.registerCommand('scout.restart', () => folders().forEach(start)),
    vscode.commands.registerCommand('scout.showOutput', () => output.show()),
    vscode.workspace.onDidChangeConfiguration((e) => {
      for (const folder of folders()) if (e.affectsConfiguration('scout', folder.uri) && runs.has(folder.uri.toString())) start(folder);
    }),
    vscode.workspace.onDidChangeWorkspaceFolders((e) => {
      e.removed.forEach(stop);
      e.added.filter((f) => settings(f).get('autoStart') && hasSearchSetup(f)).forEach(start);
    }),
    { dispose: () => folders().forEach(stop) });
  for (const folder of folders()) if (settings(folder).get('autoStart') && hasSearchSetup(folder)) start(folder);
  updateStatus();
}

function deactivate() { for (const folder of folders()) stop(folder); }

module.exports = { activate, deactivate };
