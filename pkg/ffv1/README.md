# ffv1

Encode or decode one lossless video frame in memory. Add `Dep { name: "ffv1" }`
to a workspace package. The container supplies the frame size, configuration
record (Matroska `CodecPrivate`), and complete packets. It owns timestamps and
seeking.

```blood
fn read_frame(width: u64, height: u64, config: [u8], packet: [u8]) -> Vec<u8> fails { ffv1.Error } {
    let size = ffv1.Size { width, height }
    let decoder = ffv1.Decoder.new(size, config)?
    decoder.decode(packet)?
}
```

Keep the decoder for the whole stream. In `intra = 1` streams (including encoder
output), every packet is a keyframe; in `intra = 0` streams, independent reads
must start on a keyframe. Inspect `decoder.format()` and `decoder.frame_bytes()`
for the pixel layout and byte length declared by the configuration record. For
reuse, pass an exact-sized mutable slice to
`decoder.decode_into(packet, mut pixels)`. A packet error clears the
destination; an invalid buffer length fails before writing.

## Pixel layouts

All supported `PixelFormat` layouts are packed, planar 8-bit, row-major, with no
padding (widths and heights in `16..=4,096`):

- `Gray8`: `Y` (`w * h`).
- `Ya8p`: `Y`, then `A` (`2 * w * h`; planar, distinct from interleaved `ya8`).
- `Yuv420p` / `Yuva420p`: `Y`, `Cb`, `Cr` (and `A`); chroma planes are half as
  wide and half as high (even `width` and `height`).
- `Yuv422p` / `Yuva422p`: `Y`, `Cb`, `Cr` (and `A`); chroma planes are half as
  wide and full height (even `width`).
- `Yuv444p` / `Yuva444p`: `Y`, `Cb`, `Cr` (and `A`) at full resolution.

`size.frame_bytes(format)` validates dimensions and returns the exact buffer
length (`size.byte_len()` is the `Yuv420p` shorthand).

## Encoding

For default 2 × 2 CRC-protected `Yuv420p` streams, write `ffv1.configuration()`
once as the track configuration and call `ffv1.encode(size, pixels)` per frame.
For other formats, custom slice grids, optional CRC, or buffer reuse across
frames, construct `ffv1.Encoder.new(size, options)` with `EncoderOptions`, write
`encoder.configuration()`, and call `encoder.encode(pixels)` or
`encoder.encode_into(pixels, mut packet)` (reusing quantization tables,
range-coder state buffers, and `packet` capacity). Use a finer grid (such as
4 × 4) for incompressible 4K alpha frames so each slice stays within the 24-bit
`slice_size` limit (16 MiB − 1). Packets mark the picture progressive with
unspecified sample aspect ratio.

## Supported profile

The encoder writes [FFV1 version 3](https://www.rfc-editor.org/rfc/rfc9043.html),
micro-version 4, using the default range coder and initial states, intra frames,
three gradients, and one slice per grid cell (`1 <= cols * rows <= 256`, at
least 4 slices above 101,376 pixels per RFC 9043 §5).

The decoder accepts compatible later version 3 micro-versions using any of the
three RFC 9043 §4.2.3 entropy coders—Golomb-Rice (`coder_type = 0`, including
zero-context run mode), the default range coder (`coder_type = 1`), and custom
state-transition range coding (`coder_type = 2`, declared transitions in
`0..=255` with all states reachable from `128` in `1..=255`)—with default
initial states, any slice raster up to 256 cells (including multi-cell slices),
both CRC-protected (`ec = 1`, 8-byte footer) and unchecked (`ec = 0`, 3-byte
footer) slice footers, and keyframes from either intra-only (`intra = 1`) or
multi-frame (`intra = 0`, returning `Error.Unsupported` for non-keyframes)
streams. It reads the stream's quantization tables, including the five-gradient
model, and checks configuration parity, slice lengths, error status and CRC-32
when enabled, exact grid coverage with no overlap (including RFC 9043 §5's
quarter-raster slice cap above 101,376 pixels), and the end sentinel for
range-coded slices (Golomb-Rice slices discard the range-coded header sentinel
bit per RFC 9043 §3.8.1.1.1, reject noncanonical escapes per §3.8.2.1.2, and
check zero-bit padding and exact slice length per §4.5). Chroma planes share
probability states within each slice. Per RFC 9043 §§3.6 and 4.6.5, version 3
slice headers always carry `2 + extra_plane` quantization table indices (even
when `chroma_planes = 0`), and the extra/alpha plane (including `Ya8p`) selects
index 2. When `chroma_planes = 0`, declared subsampling shifts in `0..=4` are
ignored; shifts above `4` or unsupported chroma subsampling ratios (such as
4:4:0, 4:1:1, or 4:1:0) return `Error.Unsupported`. Slice boundaries follow
RFC 9043 §§4.7–4.8 (with overlapping edge chroma samples on odd luma splits).

Other profiles, including custom initial states, inter-frame prediction, RGB,
and >8-bit samples, need a different decoder. The package works directly with
the planes and leaves color conversion and display metadata to the caller.
