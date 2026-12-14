# Pure for VS Code

A thin client for `pure lsp` (see `docs/tooling.md`): every feature lives in the `pure` binary.

    cd editors/vscode && npm install
    ln -s "$PWD" ~/.vscode/extensions/pure-lang   # or: npx @vscode/vsce package, then install the .vsix

Set `pure.path` to the binary (for example `/path/to/pure/build/pure`) unless `pure` is on PATH. Open the
repository root as the workspace: `; load:` lines resolve from it, and the code cache (`.pure-cache`) lives there.
Format on save is on by default for `.pure` files.

Other editors: run `pure lsp` as the language server for `*.pure` (stdio). Neovim:

    vim.lsp.start({ name = 'pure', cmd = { 'pure', 'lsp' }, root_dir = vim.fs.root(0, '.git') })
