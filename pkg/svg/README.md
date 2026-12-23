# svg

Pure-Blood SVG 1.1 parser and analytic anti-aliased RGBA8 CPU renderer (`namespace svg`).

**Status:** alpha · `caps: []` · zero `unsafe` · zero FFI · reuses `pkg/xml`

## Usage

Render an SVG directly to a tightly packed straight RGBA8 `Surface`. Pass `0` for `width` or
`height` to use the document's intrinsic size or `viewBox` (preserving aspect ratio when only one
side is given).

```blood
fn render_icon(doc: [u8]) -> svg.Surface fails { svg.Error } {
    svg.render(doc, 64, 64)?
}
```

To encode the rendered pixels as PNG, hand the straight RGBA8 buffer to `pkg/image`:

```blood
fn render_png(doc: [u8]) -> Vec<u8> fails { svg.Error, image.Error } {
    let surf = svg.render(doc, 256, 256)?
    image.png_encode(image.Image {
        w: surf.width.to_u32(),
        h: surf.height.to_u32(),
        pixels: move surf.pixels,
    })?
}
```

For repeated renders without reallocating scratch buffers, allocate once with
`svg.svg_context_new()` and `svg.canvas_try_new(vp.width, vp.height)`, call
`svg.render_svg_into(...)`, and convert the premultiplied canvas with `svg.canvas_to_rgba8`.

## Supported vs Missing

| Area | Supported | Missing |
|---|---|---|
| **Paths** | SVG 1.1 `d` (`M/L/H/V/C/S/Q/T/A/Z`, absolute and relative, implicit repeats, compact numbers/arc flags, implicit moveto after `Z`, XML entities) | — |
| **Shapes** | `<rect>` (`rx`/`ry`), `<circle>`, `<ellipse>`, `<line>`, `<polyline>`, `<polygon>` | — |
| **Transforms** | `matrix`, `translate`, `scale`, `rotate`, `skewX`, `skewY` with finiteness guards | — |
| **Colors & Fills** | `#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`, `rgb()`, `rgba()`, `transparent`, `none`, `currentColor`, all 148 SVG 1.1 / CSS3 named colors, `fill-opacity`, `fill-rule` (`nonzero`, `evenodd`) | `hsl()` / `hsla()`, `url(#id)` fallback paint |
| **Gradients** | `<linearGradient>` (`userSpaceOnUse`, `objectBoundingBox`, `pad`/`reflect`/`repeat`, `gradientTransform`, `href` inheritance up to 64 hops, `<stop>`) | `<radialGradient>` |
| **Strokes** | `stroke`, `stroke-opacity`, `stroke-width`, `stroke-linecap` (`butt`, `round`, `square`), `stroke-linejoin` (`miter`, `round`, `bevel`), `stroke-miterlimit` | `stroke-dasharray`, `stroke-dashoffset` |
| **Styling** | Presentation attributes, inline `style="..."`, `<g>`/`<svg>`/`<a>` inheritance, `display="none"`, `visibility` | `<style>` CSS stylesheets and selectors |
| **Viewport & Clipping** | `width`/`height` (`px`, `pt`, `pc`, `mm`, `cm`, `in`, `%`), `viewBox`, `preserveAspectRatio`, viewport-bounds raster clipping | `<clipPath>` geometry clipping |
| **Compositing** | Offscreen premultiplied layers for group `opacity` | `<mask>`, `<pattern>`, `<filter>` (blur, drop-shadow, etc.), blend modes |
| **Reuse & Safety** | `<defs>`, `<symbol>`, `<use href="#...">` / `xlink:href` with cycle/ancestor guard, max depth 16; per-render budgets of 1M element visits, 8M path commands and 64M derived path segments (rendering stops there and keeps what is painted); 1,048,576 commands per path and edges per fill; bounded XML 1.0 via `pkg/xml` with duplicate-attribute rejection and 2,097,152 events / 4,194,304 attributes per document; 32,768 side / 256 MiB RGBA8 cap; cubic flattener drain | External references, DTD entity expansion (intentionally disabled) |
| **Text & Media** | — | `<text>` / `<tspan>` / fonts, `<marker>`, `<image>`, animations, scripts |
| **Output** | Straight RGBA8 `Surface`, premultiplied `Canvas`; optional PNG/WebP/JPEG via `pkg/image` | Built-in image file encoders |

## Tests

```sh
blood test pkg/svg/
```
