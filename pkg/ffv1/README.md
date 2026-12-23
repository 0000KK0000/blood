# ffv1

Encode or decode one lossless video frame in memory. Add `Dep { name: "ffv1" }` to
a workspace package. The container supplies the frame size, configuration record
(Matroska `CodecPrivate`) and complete packets. It owns timestamps and seeking.

```blood
fn read_frame(width: u64, height: u64, config: [u8], packet: [u8]) -> Vec<u8> fails { ffv1.Error } {
    let size = ffv1.Size { width, height }
    let decoder = ffv1.Decoder.new(size, config)?
    decoder.decode(packet)?
}
```

Keep the decoder for the whole stream. In `intra = 1` streams (including encoder
output), every packet is a keyframe; in `intra = 0` streams, independent reads
must start on a keyframe. For reuse, pass an exact-sized mutable slice
to `decoder.decode_into(packet, mut pixels)`. A packet error clears the destination.
An invalid buffer length fails before writing.

The packed layout is planar 8-bit YUV 4:2:0. The first `width * height` bytes are
Y, then Cb and Cr each take a quarter as many bytes. Each plane is row-major with
no padding. Both dimensions must be even values from 16 through 4,096.
`size.byte_len()` validates them and returns the total buffer length.

Write `ffv1.configuration()` once as the track configuration. For each frame,
`ffv1.encode(size, pixels)` returns one packet, including the four slice footers.
It marks the picture progressive with unspecified sample aspect ratio.

## Supported profile

The encoder writes [FFV1 version 3](https://www.rfc-editor.org/rfc/rfc9043.html),
micro-version 4, using the default range coder and initial states, intra frames,
three gradients, and a 2 × 2 grid with one CRC-protected slice per cell.

The decoder accepts compatible later version 3 micro-versions using any of the
three RFC 9043 §4.2.3 entropy coders—Golomb-Rice (`coder_type = 0`, including
zero-context run mode), the default range coder (`coder_type = 1`), and custom
state-transition range coding (`coder_type = 2`, declared transitions in
`0..=255` with all states reachable from `128` in `1..=255`)—
with default initial states, any slice raster up to 256 cells (including
multi-cell slices), both CRC-protected (`ec = 1`, 8-byte footer) and unchecked
(`ec = 0`, 3-byte footer) slice footers, and keyframes from either intra-only
(`intra = 1`) or multi-frame (`intra = 0`, returning `Error.Unsupported` for
non-keyframes) streams. It reads the stream's quantization tables, including
the five-gradient model, and checks configuration parity, slice lengths,
error status and CRC-32 when enabled, exact grid coverage with no overlap (including RFC 9043 §5's quarter-raster
slice cap above 101,376 pixels), and
the end sentinel for range-coded slices (Golomb-Rice slices discard the
range-coded header sentinel bit per RFC 9043 §3.8.1.1.1, reject noncanonical
escapes per §3.8.2.1.2, and check zero-bit padding and exact slice length per
§4.5). Chroma planes share probability states within
each slice. Slice boundaries follow RFC 9043 §4.6–4.7 (with overlapping edge
chroma samples on odd luma splits).

For a compatible reference stream, use FFmpeg's `ffv1` encoder with
`-pix_fmt yuv420p -level:v 3` and any `-coder` (`rice`, `range_def`, or
`range_tab`), `-g:v 1` for intra-only streams, any FFmpeg-supported `-slices:v`
count such as `4`, `6`, `9`, `12`, `16`, or `24` (up to 256 cells), and
`-slicecrc:v 0` or `1`. Other profiles, including custom initial states,
inter-frame prediction, RGB, other chroma subsampling, >8-bit samples, and
alpha, need a different decoder. The package works directly with
the planes and leaves color conversion and display metadata to the caller.
