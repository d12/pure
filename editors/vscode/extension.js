// The whole client: start `pure lsp` and let it do the work, and run `pure dap` for debugging (docs/tooling.md).
const vscode = require('vscode');
const { LanguageClient } = require('vscode-languageclient/node');
let client;
function exe() { return vscode.workspace.getConfiguration('pure').get('path') || 'pure'; }
function activate(context) {
  client = new LanguageClient('pure', 'Pure', { command: exe(), args: ['lsp'] }, { documentSelector: [{ scheme: 'file', language: 'pure' }] });
  client.start();
  context.subscriptions.push(client);
  context.subscriptions.push(vscode.debug.registerDebugAdapterDescriptorFactory('pure', {
    createDebugAdapterDescriptor: () => new vscode.DebugAdapterExecutable(exe(), ['dap'])
  }));
  // F5 with no launch.json: replay the test under the cursor, or ask for an expression
  context.subscriptions.push(vscode.debug.registerDebugConfigurationProvider('pure', {
    resolveDebugConfiguration: async (folder, config) => {
      if (config.type) return config;
      const ed = vscode.window.activeTextEditor; if (!ed || ed.document.languageId !== 'pure') return undefined;
      const base = { type: 'pure', request: 'launch', name: 'Pure replay', program: ed.document.fileName, cwd: folder ? folder.uri.fsPath : undefined };
      const t = testAt(ed); if (t) return { ...base, test: t };
      const expr = await vscode.window.showInputBox({ prompt: 'Expression to replay', placeHolder: '(f 1 2)' });
      return expr ? { ...base, expr } : undefined;
    }
  }));
  context.subscriptions.push(vscode.commands.registerCommand('pure.debugTest', () => {
    const ed = vscode.window.activeTextEditor; const t = ed && testAt(ed);
    if (!t) { vscode.window.showInformationMessage('Put the cursor on a (test NAME ...) form.'); return; }
    vscode.debug.startDebugging(vscode.workspace.getWorkspaceFolder(ed.document.uri), { type: 'pure', request: 'launch', name: 'Replay ' + t, program: ed.document.fileName, test: t });
  }));
}
function testAt(ed) { // the (test NAME ...) form starting on or above the cursor line
  for (let l = ed.selection.active.line; l >= 0; l--) {
    const m = /^\(test\s+([^\s()]+)/.exec(ed.document.lineAt(l).text);
    if (m) { const mod = /^\s*(?:;[^\n]*\n\s*)*\(module\s+([^\s()]+)\)/.exec(ed.document.getText()); return m[1][0] === '.' && mod ? mod[1] + m[1] : m[1]; }
    if (l < ed.selection.active.line && /^\(/.test(ed.document.lineAt(l).text)) return null;
  }
  return null;
}
function deactivate() { return client && client.stop(); }
module.exports = { activate, deactivate };
