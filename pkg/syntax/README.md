# syntax

Zero-C, zero-allocation line-oriented syntax lexer (`namespace syntax`) for 10 languages: Blood, Rust, TypeScript/JS, Python, Shell, JSON, C, SQL, Diff, and plain text.

## Key exports (`syntax.blood`)

- `Lang`, `Tone`, `Run`, `Span` — language tags, highlight tones, and token spans
- `State`, `Lexer` — incremental line-oriented lexer state

## Tests

```sh
blood check pkg/syntax/
blood test pkg/syntax/
```
