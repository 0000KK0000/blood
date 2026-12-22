# Editor support for Blood

Syntax grammars and editor extensions for Blood.

## Layout

| Path | Purpose |
| --- | --- |
| `editors/tree-sitter/` | Tree-sitter grammar (`grammar.js`), hand-written external scanner (`src/scanner.c`), and queries (`queries/*.scm`). Generated parser artifacts (`src/parser.c`, ABI 15) live in [`anomalyco/tree-sitter-blood`](https://github.com/anomalyco/tree-sitter-blood). |
| `editors/textmate/` | TextMate grammar (`source.blood` in `blood.tmLanguage.json`), `language-configuration.json`, VS Code extension manifest (`package.json`), `README.md`, and `LICENSE`. |
| `editors/sublime/` | Sublime Text XML plist grammar (`blood.tmLanguage`, generated from `editors/textmate/blood.tmLanguage.json` with `fileTypes: ["blood"]`) and `README.md`. |
| `editors/zed/` | Zed extension (`extension.toml`) and language configuration (`languages/blood/`). The `*.scm` query files are plain byte-identical copies of `editors/tree-sitter/queries/`. |
| `editors/nvim/` | Neovim filetype detection (`ftdetect/blood.lua`) and `nvim-treesitter` setup instructions (`README.md`). |

## Tree-sitter

`editors/tree-sitter/` stores the authoring grammar (`grammar.js`), hand-written external scanner (`src/scanner.c`), and queries (`queries/*.scm`). The generated parser artifacts (`src/parser.c`, `src/grammar.json`, `src/node-types.json`, and `src/tree_sitter/*.h`, ABI 15) are gitignored here and published to [`https://github.com/anomalyco/tree-sitter-blood`](https://github.com/anomalyco/tree-sitter-blood) so editors such as Zed and Neovim can compile the parser directly with a C compiler.

After editing `editors/tree-sitter/grammar.js`, regenerate and verify locally inside `editors/tree-sitter/` (with `tree-sitter-cli` installed, or `bunx tree-sitter-cli`):

```sh
npx tree-sitter generate
npx tree-sitter parse -q -s ../../compiler/syntax/*.blood
```

### Query sync rule

`editors/tree-sitter/queries/*.scm` is the single authoring copy. Whenever you edit a query there, copy it verbatim into `editors/zed/languages/blood/` (plain copies rather than symlinks, for cross-platform compatibility) and verify zero diff:

```sh
diff -ru editors/tree-sitter/queries/ editors/zed/languages/blood/ --exclude=config.toml
```

### Known deviations

- **Newline leniency.** Blood treats newlines as statement separators. Whitespace stays in `extras`, while `src/scanner.c` enforces the compiler's line-break guards for line-leading `[`, `(`, `.Variant`, and `.{` (including generic calls and applied member accesses), so comma-less `match` arms, list literals, and inferred struct literals do not merge into the previous line while multiline `.method()` chains keep working. Line-leading `-`, `|`, and `{` remain lenient.
- **Contextual identifiers.** `_ident` covers Blood's contextual words (`ContextWord`, `view`, `dyn`, and `ExprHead` forms), and declaration/field/label positions also accept `r#` raw identifiers.
- **Standalone generic-applied expressions.** Expressions with explicit type arguments (`f<T>(...)`, `f<T>.x`, `T<U> { ... }`) are supported when followed by `(`, `.`, or `{`; bare applied values without a following call, member, or constructor (e.g. `Option.None<E>`) remain unparsed to avoid colliding with `<` / `>` comparisons.
- **Paren-less trailing-block calls.** `call_block_expr` requires an explicit call (`f(...) { ... }` or `f<T>(...) { ... }`); bare `f { x => ... }` or `f<T> { x => ... }` without `()` stays separate to avoid conflicting with struct construction (`S { field: expr }`).
- **Block string interpolation in Tree-sitter.** `block_string` is still scanned as a single flat token in Tree-sitter (deferred to scanner work); the TextMate grammar highlights escapes, `$$`, and nested `${...}` inside `"""` blocks.

## TextMate / VS Code

`editors/textmate/` is a standalone VS Code extension providing `source.blood` highlighting (`blood.tmLanguage.json`) and bracket/comment rules (`language-configuration.json`). It also works in Cursor, Windsurf, VSCodium, and any TextMate-compatible highlighter (such as Shiki).

See [editors/textmate/README.md](./textmate/README.md) for local symlink and `.vsix` packaging instructions (`bunx @vscode/vsce package`).

## Sublime Text

`editors/sublime/blood.tmLanguage` is a legacy `.tmLanguage` XML plist derived from `editors/textmate/blood.tmLanguage.json` with `fileTypes: ["blood"]` (checked for drift by `compiler/syntax/editor_drift_tests.blood`). See [editors/sublime/README.md](./sublime/README.md) for installation and regeneration steps.

## Zed

`editors/zed/extension.toml` points `[grammars.blood]` at `https://github.com/anomalyco/tree-sitter-blood`, which holds the generated `src/parser.c` at its repository root. Language server configuration (`blood lsp`) is planned for a follow-up release; this extension provides syntax highlighting and language configuration only.

### SHA-pinning flow

Whenever the grammar changes:

1. Merge the change to `dev`. The `.github/workflows/sync-tree-sitter.yml` workflow regenerates `src/parser.c` and pushes the updated grammar to `https://github.com/anomalyco/tree-sitter-blood` (or regenerate locally with `npx tree-sitter generate` and update the mirror manually if needed).
2. In a follow-up commit, bump `rev` in `editors/zed/extension.toml` to that new 40-character commit SHA.

To test locally in Zed:

1. Regenerate `src/parser.c` locally with `npx tree-sitter generate` and commit it in a local clone of `tree-sitter-blood` (or a scratch git repository containing `editors/tree-sitter/`).
2. Temporarily set `repository` in `editors/zed/extension.toml` to that local repository's `file://` URL and `rev` to the commit containing `src/parser.c`.
3. In Zed, run **zed: install dev extension** and select `editors/zed/`.

## Neovim

See [editors/nvim/README.md](./nvim/README.md) for filetype detection (`ftdetect/blood.lua`) and `nvim-treesitter` registration.
