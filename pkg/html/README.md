# html

WHATWG HTML character reference decoding, opaque safe-markup wrappers, and context-aware
escapers for HTML text, attributes, JavaScript, CSS, and URLs. Pure Blood (`caps: []`),
no FFI, no C, and no I/O.

```blood
let title = html.decode_entities("Tom &amp; Jerry &notit; &#x20AC; &#128; &#00000065")
let href = html.decode_entities_in("/p?a=1&copy=2&copy1=3&notin;4", .Attribute)
let safe = html.escape_text("<script>alert('x')</script>")
let url = html.escape_url("javascript:alert(1)")
let raw = html.SafeHtml.raw_trusted("<p>trusted</p>")
let _ = (title, href, safe, url, raw.as_str())
```

## Character references

- `decode_entities(s)` decodes HTML character references in `DecodeContext.Data`.
- `decode_entities_in(s, context)` decodes in `DecodeContext.Data` or
  `DecodeContext.Attribute` per WHATWG HTML §13.2.5.72–§13.2.5.80.
- `decode_entities_into(src, context, mut out)` appends decoded bytes into `out`,
  preserving surrounding raw bytes (including ill-formed UTF-8) verbatim.
- `named_entity_into(name, mut dst)` looks up an exact semicolon-terminated WHATWG name
  (without `&` or `;`), writes `1..=6` UTF-8 bytes into `dst`, and returns the byte count
  (`0` if unknown or if `dst` is too small) with zero heap allocations.
- Covers all 2,231 WHATWG `entities.json` entries (2,125 semicolon-terminated names,
  including 93 dual-codepoint entries, plus all 106 semicolon-less names), longest-match
  consumption, decimal and `&#x`/`&#X` hex numeric references (unlimited digits saturating
  at `0x11_0000`, optional `;`), Windows-1252 C1 remapping for `0x80..=0x9F`, and
  `U+FFFD` replacement for `0`, surrogates, and values above `0x10_FFFF`.
- Two entries (`&nGt;` and `&nLt;`) expand from 5 encoded bytes to 6 UTF-8 bytes
  (worst-case output ratio `6/5`); every other entry is `<=` its encoded length.

## Safe wrappers

`SafeHtml`, `SafeCss`, `SafeJs`, `SafeUrl`, and `SafeAttr` each hold a `priv text: str`
field and expose `raw_trusted(move s)`, `as_str(v) -> view str`, and `into_str(move v) -> str`.
They derive `Eq` and `Show`.

## Context escapers

Every `escape_*` helper returns a `str` (except `escape_attr_unquoted_into`); every
`*_into` helper appends into a trailing `mut out: std.bytes.Bytes`.

- `escape_text` / `escape_text_into` and `escape_attr` / `escape_attr_into`: escape
  `&`, `<`, `>`, `"`, `'` to `&amp;`, `&lt;`, `&gt;`, `&quot;`, `&#39;` (matching
  `pkg/http`).
- `escape_attr_unquoted_into`: produces a complete unquoted HTML attribute value (not a
  fragment), escaping HTML specials plus `` ` ``, `=`, `+`, ASCII C0 controls/space, and
  DEL (`NUL` becomes `&#65533;`). An empty string emits `""` so `name=` cannot swallow a
  following attribute name or `>`.
- `escape_js_string` / `escape_js_string_into`: escapes the interior of an existing JS
  `'...'`, `"..."`, or `` `...` `` literal (`\`, `\t`, `\n`, `\r`, quotes, `` ` ``, `$`,
  `{`, `}`, `<`, `>`, `&`, `/`, `=`, `+`, remaining C0/DEL, and `U+2028`/`U+2029`), so
  neither `${...}` nor `{...}` after a literal `$` can start template interpolation.
- `escape_js_value` / `escape_js_value_into`: encodes via `std.json.encode` and escapes
  `<`, `>`, `&`, `U+2028`, and `U+2029` as `\uXXXX`.
- `escape_css_string` / `escape_css_string_into`: escapes the interior of a quoted CSS
  string using 6-hex-digit CSS escapes followed by a single space terminator (`\00003c `)
  per CSS Syntax Level 3 §4.3.7 so neither following hex digits nor whitespace are altered.
- `escape_css_value` / `escape_css_value_into`: strictly allowlists space/comma-separated
  CSS identifiers, numbers/percentages/dimensions, and 3/4/6/8-digit hex colors; emits
  `ZgotmplZ` for anything else.
- `is_safe_url`: allows relative references (no `:` before `/`, `?`, `#`, including `//`)
  and `http`, `https`, or `mailto` after skipping leading ASCII bytes `<= 0x20` without
  stripping embedded controls (matching `pkg/http`).
- `escape_url` / `escape_url_into`: emits `#ZgotmplZ` when `!is_safe_url(s)`, else strips
  leading ASCII bytes `<= 0x20`, preserves valid `%XX` escapes and safe RFC 3986 URL
  bytes, and percent-encodes all other bytes (including `'`, `(`, `)`, `\`, quotes, angle
  brackets, spaces, controls, bare `%`, and non-ASCII bytes). Because `escape_url`
  preserves `&`, `#`, and `;`, wrap it with `escape_attr(escape_url(u))` (or
  `escape_attr_unquoted_into`) before interpolating into HTML markup so entities like
  `&colon;` or `&#58;` cannot decode into a scheme delimiter.
