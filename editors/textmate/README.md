# Blood for VS Code

Syntax highlighting (`source.blood`) and bracket/comment editing rules for the Blood programming language, backed by TextMate (`blood.tmLanguage.json`).

Works in VS Code, Cursor, Windsurf, and VSCodium.

## Features

- TextMate syntax highlighting for `.blood` files (keywords, contextual concurrency expressions, raw identifiers, scalars, nested `${...}` interpolation, line-aligned `"""` block strings, `r"..."`/`r#"..."#` raw strings, `b"..."`/`c"..."` literals, `0b`/`0o`/`0x` integer literals, attributes, and `//`/`///` comments).
- Auto-closing brackets and quotes, `//` line-comment toggling, and brace indentation rules.
- Language server support (`blood lsp`) is planned for a follow-up release; this package provides syntax highlighting only.

## Install

### Package and install a `.vsix`

```sh
cd editors/textmate
bunx @vscode/vsce package
code --install-extension blood-0.1.0.vsix
```

Substitute `cursor`, `windsurf`, or `codium` for `code` as needed.

### Local symlink (development)

```sh
ln -s "$(pwd)/editors/textmate" ~/.vscode/extensions/blood
```

Reload the editor window after creating the symlink.

### Using the grammar elsewhere (Shiki, etc.)

`blood.tmLanguage.json` is a standalone TextMate grammar with scope `source.blood` and can be loaded directly into Shiki or any compatible highlighter. For Sublime Text (which reads XML plist `.tmLanguage` files instead of JSON), see [`editors/sublime/`](../sublime/README.md).

## License

MIT — see [LICENSE](./LICENSE).
