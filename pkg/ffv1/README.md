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

Keep the decoder for the whole stream. Each packet is a keyframe, so the first
read can be anywhere in the track. For reuse, pass an exact-sized mutable slice
to `decoder.decode_into(packet, mut pixels)`. A packet error clears the destination.
An invalid buffer length fails before writing.

The packed layout is planar 8-bit YUV 4:2:0. The first `width * height` bytes are
Y, then Cb and Cr each take a quarter as many bytes. Each plane is row-major with
no padding. Both dimensions must be multiples of four from 16 through 4,096.
`size.byte_len()` validates them and returns the total buffer length.

Write `ffv1.configuration()` once as the track configuration. For each frame,
`ffv1.encode(size, pixels)` returns one packet, including the four slice footers.
It marks the picture progressive with unspecified sample aspect ratio.

## Supported profile

The encoder writes [FFV1 version 3](https://www.rfc-editor.org/rfc/rfc9043.html),
micro-version 4. The decoder accepts compatible later micro-versions. Both use the
default range coder and initial states, intra frames and a 2 × 2 grid with one
CRC-protected slice per cell. The decoder reads the stream's quantization tables,
including the five-gradient model, and checks configuration parity, slice lengths,
status, parity, full coverage and the range coder's end sentinel. Chroma planes
share probability states within each slice. The encoder uses three gradients.

For a compatible reference stream, use FFmpeg's `ffv1` encoder with
`-pix_fmt yuv420p -level:v 3 -g:v 1 -coder:v range_def -slices:v 4 -slicecrc:v 1`.
Other profiles, including custom state transitions, inter frames, other slice
grids, RGB and alpha, need a different decoder. The package works directly with
the planes and leaves color conversion and display metadata to the caller.
