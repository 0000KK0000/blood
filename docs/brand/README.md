# Blood brand and press kit

<img src="blood-red.svg" alt="Blood" width="360">

Use the red logo for an article, talk or project page. Download the [SVG](blood-red.svg) for scalable artwork or the [transparent PNG](blood-red.png) for slides. On a dark background, use [white](blood-white.svg).

## About Blood

Blood is a systems programming language that compiles to native code and WebAssembly. It checks ownership at compile time and uses typed effects to describe the services a function needs. Blood is in early pre-alpha.

[Website](https://blood-lang.org) · [Project overview](../../README.md) · [Native UI screenshot](../assets/ui.png) · [Security and known limits](../../.github/SECURITY.md)

## Artwork

| Color and background | Logo · 2614 × 742 | Drop · 1024 × 1024 |
| --- | --- | --- |
| Red `#dc1f3a` on light | [SVG](blood-red.svg) · [PNG](blood-red.png) | [SVG](drop-red.svg) · [PNG](drop-red.png) |
| Black `#000000` on light | [SVG](blood-black.svg) · [PNG](blood-black.png) | [SVG](drop-black.svg) · [PNG](drop-black.png) |
| White `#ffffff` on dark | [SVG](blood-white.svg) · [PNG](blood-white.png) | [SVG](drop-white.svg) · [PNG](drop-white.png) |

Use the drop when the name is already visible. The logo and drop have transparent backgrounds.

| App and browser icons | Social preview |
| --- | --- |
| <img src="icon.png" width="96" alt="Blood"> | <img src="share.png" width="240" alt="Blood logo on a dark background"> |
| [SVG](icon.svg) · [512 × 512 PNG](icon.png) · [32 × 32 favicon](favicon.png) | [1200 × 630 PNG](share.png) |

The icon and social preview have a near-black (`#0e0e0e`) background. The icon has transparent corners.

## Using the kit

- Write **Blood** in prose and `blood` for the command.
- Keep the proportions and leave clear space around the artwork. For a linked logo, use “Blood” as the accessible name. Use empty alt text for a decorative repeat.
- The flat logo uses the outlines from the [inked README logo](../assets/blood.svg) without its texture filter. See the [repository license](../../LICENSE).

## For agents

[manifest.json](manifest.json) lists the recommended files, dimensions, colors, backgrounds and alt text. Resolve filenames relative to the manifest. From the repository root, select the white logo for a dark background:

```sh
jq -r '.assets[] | select(.role=="logo" and .color=="white" and .format=="svg") | .file' docs/brand/manifest.json
```
