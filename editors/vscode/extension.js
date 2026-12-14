// The whole client: start `pure lsp` and let it do the work (docs/tooling.md).
const vscode = require('vscode');
const { LanguageClient } = require('vscode-languageclient/node');
let client;
function activate(context) {
  const exe = vscode.workspace.getConfiguration('pure').get('path') || 'pure';
  client = new LanguageClient('pure', 'Pure', { command: exe, args: ['lsp'] }, { documentSelector: [{ scheme: 'file', language: 'pure' }] });
  client.start();
  context.subscriptions.push(client);
}
function deactivate() { return client && client.stop(); }
module.exports = { activate, deactivate };
