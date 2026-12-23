import {
  STRIDE, QUAD, QUAD_KIND, RUN, CLIP, BINDING, FACE, ROLE,
  CTRL_OVERLAY, QUAD_OVERLAY, QUAD_CLIP_INDEX, QUAD_FIELD_MARK, QUAD_OVERLAY_BAND_SHIFT, QUAD_OVERLAY_BAND_MASK, RUN_BANDED, RUN_CLIP_INDEX, RUN_OVERLAY, NO_CLIP,
} from './abi.js'

const decoder = new TextDecoder('utf-8', { ignoreBOM: true })

const FACES = {
  [FACE.regular]: '400 {s}px system-ui,sans-serif',
  [FACE.medium]: '500 {s}px system-ui,sans-serif',
  [FACE.semibold]: '600 {s}px system-ui,sans-serif',
  [FACE.bold]: '700 {s}px system-ui,sans-serif',
  [FACE.mono]: '400 {s}px ui-monospace,SFMono-Regular,Menlo,monospace',
  [FACE.light]: '300 {s}px system-ui,sans-serif',
  [FACE.tabularMono]: '400 {s}px ui-monospace,SFMono-Regular,Menlo,monospace',
}

export const load = async path => {
  const r = await fetch(path)
  if (!r.ok) throw Error(`${path}: HTTP ${r.status}`)
  return r
}

// Decodes an IEEE 754 binary16 word, preserving ±Infinity and NaN.
export function decodeHalf(word) {
  const sign = word & 0x8000 ? -1 : 1
  const exponent = (word >> 10) & 0x1f
  const frac = word & 0x03ff
  if (exponent === 0x1f) return frac ? NaN : sign * Infinity
  if (exponent === 0) return sign * frac * 2 ** -24
  return sign * (1024 + frac) * 2 ** (exponent - 25)
}

function linToSrgbByte(c) {
  if (!(c > 0)) return 0
  if (c >= 1) return 255
  const s = c < 0.0031308 ? 12.92 * c : 1.055 * c ** (1 / 2.4) - 0.055
  return Math.min(255, Math.max(0, Math.round(255 * s)))
}

function decodePremulColor(data, off) {
  const rawA = decodeHalf(data.getUint16(off + 6, true))
  if (!(rawA > 0) || !Number.isFinite(rawA)) return 'transparent'
  const a = Math.min(1, rawA)
  return `rgba(${linToSrgbByte(decodeHalf(data.getUint16(off, true)) / rawA)},${linToSrgbByte(decodeHalf(data.getUint16(off + 2, true)) / rawA)},${linToSrgbByte(decodeHalf(data.getUint16(off + 4, true)) / rawA)},${a})`
}

function finiteNonNeg(v) {
  return Number.isFinite(v) && v > 0 ? v : 0
}

function emptyClip() {
  return { rect: [-1, -1, 0, 0], radii: null }
}

function validCount(view, count, stride) {
  if (!ArrayBuffer.isView(view) || typeof count !== 'number' || !Number.isFinite(count) || count <= 0) {
    return 0
  }
  return Math.min(Math.floor(count), Math.floor(view.byteLength / stride))
}

// Matches `inst_clip_ok` in pkg/ui/ui_clips.h: drop indexed clips past the frame's clip table.
function instClipOk(flags, clipCount) {
  return (flags & QUAD_CLIP_INDEX) === 0 || (flags >>> 16) < clipCount
}

const quadBand = flags => (flags & QUAD_OVERLAY_BAND_MASK) >>> QUAD_OVERLAY_BAND_SHIFT
const runBand = r => (r && Number.isInteger(r.band) && r.band >= 0 && r.band <= 255) ? r.band : 0

// StrokeInst (64 bytes): ctrl/endW float32x4, arc/ink float16x4, meta u32x4.
const STROKE = { ctrl: 0, endW: 16, arc: 32, ink: 40, meta: 48 }
const STROKE_LINE = 0, STROKE_BEZIER = 1, STROKE_ARC = 2
const STROKE_CAP_ROUND = 1, STROKE_CAP_DASH = 16

function strokeClipOk(clipIx, clipCount) {
  return clipIx === NO_CLIP || clipIx < clipCount
}

function hasRunBand(info, b) {
  return info.count > 0 && (info.present ? info.present[b] !== 0 : b === 0)
}

function buildBandOffsets(counts, maxBand, baseOffset) {
  const first = new Uint32Array(maxBand + 1)
  let acc = baseOffset
  for (let b = 0; b <= maxBand; b++) {
    first[b] = acc
    acc += counts[b]
  }
  return first
}

// Returns -1 for unfiltered (omitted/null/finite negative integer, e.g. -1), 0..255 for an
// exact band, or -2 for invalid values (NaN, +/-Infinity, non-integers, > 255, non-numbers)
// that match none.
function parseBandFilter(band) {
  if (band == null) return -1
  if (typeof band !== 'number' || !Number.isInteger(band)) return -2
  if (band < 0) return -1
  return band <= 255 ? band : -2
}

function reset2dPaintState(ctx) {
  ctx.globalAlpha = 1
  ctx.globalCompositeOperation = 'source-over'
  ctx.shadowColor = 'rgba(0,0,0,0)'
  ctx.shadowBlur = 0
  ctx.shadowOffsetX = 0
  ctx.shadowOffsetY = 0
  ctx.filter = 'none'
  if (typeof ctx.setLineDash === 'function') ctx.setLineDash([])
}

const FOCUS_OUTSET = 3.5
const FOCUS_BORDER = 1.5
const GEOM_EPS = 0.01
const QUAD_SQUIRCLE = 1
const FOCUS_RING_ALLOWED_FLAGS = QUAD_SQUIRCLE | QUAD_OVERLAY | QUAD_CLIP_INDEX | QUAD_OVERLAY_BAND_MASK

function isHalfZero(data, off) {
  return (data.getUint16(off, true) & 0x7fff) === 0
}

function isHalf4Zero(data, off) {
  return isHalfZero(data, off) && isHalfZero(data, off + 2) && isHalfZero(data, off + 4) && isHalfZero(data, off + 6)
}

function approxEq(a, b) {
  return Math.abs(a - b) <= GEOM_EPS
}

function suppressionTargets(frame) {
  if (!frame || !frame.focus || !frame.controls) return [null, null]
  for (let i = 0; i < frame.controls.length; i++) {
    const c = frame.controls[i]
    if (c.id === frame.focus) {
      const target = { rect: c.rect, overlay: !!(c.overlay || (c.flags & CTRL_OVERLAY)) }
      return [c.role === ROLE.textField ? target : null, frame.pointerFocus ? target : null]
    }
  }
  return [null, null]
}

// Suppress Blood's internal caret/selection/preedit marks for the focused single-line textField
// (tagged `QUAD_FIELD_MARK` by `emit_paint_rect(..., own_clip = true)` in paint_rect.blood, on
// the matching overlay layer) and the focus-ring quad when focus came from a pointer
// (`gpu_encode.blood:449-461`: same overlay bit, clear fill, 1.5 pt border, outset 3.5 pt on all
// four sides, radii >= 3.5 pt, zero shadow, no frost).
export function isSuppressedQuad(data, p, field, pointerFocus = null) {
  const kind = data.getUint32(p + QUAD.kind, true)
  if (kind !== QUAD_KIND.rect) return false
  const flags = data.getUint32(p + QUAD.flags, true)
  const lowFlags = flags & 0xffff
  const quadOverlay = (flags & QUAD_OVERLAY) !== 0
  if (field && (flags & QUAD_FIELD_MARK) !== 0 && quadOverlay === !!field.overlay) {
    return true
  }
  if (pointerFocus && quadOverlay === !!pointerFocus.overlay && (lowFlags & ~FOCUS_RING_ALLOWED_FLAGS) === 0
      && isHalfZero(data, p + QUAD.fill + 6) && isHalf4Zero(data, p + QUAD.shadow)
      && isHalfZero(data, p + QUAD.border + 2) && isHalfZero(data, p + QUAD.border + 4) && isHalfZero(data, p + QUAD.border + 6)) {
    const x = data.getFloat32(p + QUAD.rect, true)
    const y = data.getFloat32(p + QUAD.rect + 4, true)
    const w = data.getFloat32(p + QUAD.rect + 8, true)
    const h = data.getFloat32(p + QUAD.rect + 12, true)
    const [fx, fy, fw, fh] = pointerFocus.rect
    const border = decodeHalf(data.getUint16(p + QUAD.border, true))
    if (Number.isFinite(fx) && Number.isFinite(fy) && Number.isFinite(fw) && Number.isFinite(fh)
        && approxEq(border, FOCUS_BORDER)
        && approxEq(x, fx - FOCUS_OUTSET) && approxEq(y, fy - FOCUS_OUTSET)
        && approxEq(x + w, fx + fw + FOCUS_OUTSET) && approxEq(y + h, fy + fh + FOCUS_OUTSET)) {
      const minR = FOCUS_OUTSET - GEOM_EPS
      if (decodeHalf(data.getUint16(p + QUAD.radii, true)) >= minR
          && decodeHalf(data.getUint16(p + QUAD.radii + 2, true)) >= minR
          && decodeHalf(data.getUint16(p + QUAD.radii + 4, true)) >= minR
          && decodeHalf(data.getUint16(p + QUAD.radii + 6, true)) >= minR) {
        return true
      }
    }
  }
  return false
}

function sanitizeRadii(radii) {
  if (!radii) return null
  const r0 = finiteNonNeg(radii[0])
  const r1 = finiteNonNeg(radii[1])
  const r2 = finiteNonNeg(radii[2])
  const r3 = finiteNonNeg(radii[3])
  return (r0 || r1 || r2 || r3) ? [r0, r1, r2, r3] : null
}

function readClipSlot(clips, clipCount, slot) {
  if (
    !ArrayBuffer.isView(clips) ||
    !Number.isInteger(slot) ||
    slot < 0 ||
    !(slot < clipCount) ||
    (slot + 1) * STRIDE.clip > clips.byteLength
  ) {
    return emptyClip()
  }
  const data = new DataView(clips.buffer, clips.byteOffset + slot * STRIDE.clip, STRIDE.clip)
  const x = data.getFloat32(CLIP.rect, true)
  const y = data.getFloat32(CLIP.rect + 4, true)
  const w = data.getFloat32(CLIP.rect + 8, true)
  const h = data.getFloat32(CLIP.rect + 12, true)
  if (x === 0 && y === 0 && w === 0 && h === 0) return { rect: [0, 0, 0, 0], radii: null }
  const cw = finiteNonNeg(w)
  const ch = finiteNonNeg(h)
  if (!Number.isFinite(x) || !Number.isFinite(y) || cw === 0 || ch === 0) return emptyClip()
  const r0 = finiteNonNeg(data.getFloat32(CLIP.radii, true))
  const r1 = finiteNonNeg(data.getFloat32(CLIP.radii + 4, true))
  const r2 = finiteNonNeg(data.getFloat32(CLIP.radii + 8, true))
  const r3 = finiteNonNeg(data.getFloat32(CLIP.radii + 12, true))
  const radii = (r0 || r1 || r2 || r3) ? [r0, r1, r2, r3] : null
  return { rect: [x, y, cw, ch], radii }
}

function clip(ctx, [x, y, w, h], radii = null) {
  if (x === 0 && y === 0 && w === 0 && h === 0) return
  const cw = finiteNonNeg(w)
  const ch = finiteNonNeg(h)
  const safeRadii = sanitizeRadii(radii)
  ctx.beginPath()
  if (!Number.isFinite(x) || !Number.isFinite(y) || cw === 0 || ch === 0) {
    ctx.rect(-1, -1, 0, 0)
  } else if (safeRadii) {
    ctx.roundRect(x, y, cw, ch, safeRadii)
  } else {
    ctx.rect(x, y, cw, ch)
  }
  ctx.clip()
}

function scanQuads(quads, count, clipCount, field = null, pointerFocus = null) {
  if (!count) {
    return { baseCount: 0, overlayCount: 0, direct: true, baseMaxBand: 0, ovMaxBand: 0, baseCounts: null, ovCounts: null }
  }
  const data = new DataView(quads.buffer, quads.byteOffset, count * STRIDE.quad)
  let baseCount = 0
  let overlayCount = 0
  let seenOverlay = false
  let direct = true
  let baseMaxBand = 0, ovMaxBand = 0
  let baseCounts = null, ovCounts = null
  for (let i = 0; i < count; i++) {
    const off = i * STRIDE.quad
    const flags = data.getUint32(off + QUAD.flags, true)
    if (!instClipOk(flags, clipCount) || ((field || pointerFocus) && isSuppressedQuad(data, off, field, pointerFocus))) {
      direct = false
      continue
    }
    const b = quadBand(flags)
    if (flags & QUAD_OVERLAY) {
      seenOverlay = true
      if (b < ovMaxBand) direct = false
      else if (b > ovMaxBand) ovMaxBand = b
      if (b > 0 && !ovCounts) {
        ovCounts = new Uint32Array(256)
        ovCounts[0] = overlayCount
      }
      if (ovCounts) ovCounts[b]++
      overlayCount++
    } else {
      if (b < baseMaxBand) direct = false
      else if (b > baseMaxBand) baseMaxBand = b
      if (b > 0 && !baseCounts) {
        baseCounts = new Uint32Array(256)
        baseCounts[0] = baseCount
      }
      if (baseCounts) baseCounts[b]++
      baseCount++
      if (seenOverlay) direct = false
    }
  }
  return { baseCount, overlayCount, direct, baseMaxBand, ovMaxBand, baseCounts, ovCounts }
}

function scanStrokes(strokes, count, clipCount) {
  if (!count) {
    return { baseCount: 0, overlayCount: 0, direct: true, baseMaxBand: 0, ovMaxBand: 0, baseCounts: null, ovCounts: null }
  }
  const data = new DataView(strokes.buffer, strokes.byteOffset, count * STRIDE.stroke)
  let baseCount = 0
  let overlayCount = 0
  let seenOverlay = false
  let direct = true
  let baseMaxBand = 0, ovMaxBand = 0
  let baseCounts = null, ovCounts = null
  for (let i = 0; i < count; i++) {
    const off = i * STRIDE.stroke
    const clipIx = data.getUint32(off + STROKE.meta, true)
    if (!strokeClipOk(clipIx, clipCount)) {
      direct = false
      continue
    }
    const caps = data.getUint32(off + STROKE.meta + 8, true)
    const b = quadBand(caps)
    if (caps & QUAD_OVERLAY) {
      seenOverlay = true
      if (b < ovMaxBand) direct = false
      else if (b > ovMaxBand) ovMaxBand = b
      if (b > 0 && !ovCounts) {
        ovCounts = new Uint32Array(256)
        ovCounts[0] = overlayCount
      }
      if (ovCounts) ovCounts[b]++
      overlayCount++
    } else {
      if (b < baseMaxBand) direct = false
      else if (b > baseMaxBand) baseMaxBand = b
      if (b > 0 && !baseCounts) {
        baseCounts = new Uint32Array(256)
        baseCounts[0] = baseCount
      }
      if (baseCounts) baseCounts[b]++
      baseCount++
      if (seenOverlay) direct = false
    }
  }
  return { baseCount, overlayCount, direct, baseMaxBand, ovMaxBand, baseCounts, ovCounts }
}

function scanRuns(runs, wantOverlay) {
  const info = { count: 0, minBand: 256, maxBand: 0, ordered: true, present: null }
  if (!runs || !runs.length) return info
  for (const r of runs) {
    if (!!r.overlay !== wantOverlay || !(r.w > 0 && r.h > 0)) continue
    const b = runBand(r)
    if (b < info.maxBand) info.ordered = false
    else if (b > info.maxBand) info.maxBand = b
    if (b < info.minBand) info.minBand = b
    if (b > 0 && !info.present) {
      info.present = new Uint8Array(256)
      if (info.count > 0) info.present[0] = 1
    }
    if (info.present) info.present[b] = 1
    info.count++
  }
  return info
}

function needsInterleave(quadCount, maxQuadBand, runsInfo) {
  return !!(runsInfo && quadCount > 0 && runsInfo.count > 0 && maxQuadBand > runsInfo.minBand)
}

function crossesLayer(baseRuns, quadCount) {
  return !!(baseRuns && quadCount > 0 && baseRuns.count > 0)
}

function bucketRunsByBand(runs, wantOverlay, info) {
  const buckets = new Array(Math.max(info.maxBand, 0) + 1)
  if (!runs || !runs.length || !info.count) return buckets
  for (const r of runs) {
    if (!!r.overlay !== wantOverlay || !(r.w > 0 && r.h > 0)) continue
    const b = runBand(r)
    if (b > info.maxBand) continue
    ;(buckets[b] ??= []).push(r)
  }
  return buckets
}

export function partitionQuads(quads, count) {
  const { baseCount, overlayCount, direct } = scanQuads(quads, count, 0x10000)
  return { baseCount, overlayCount, ordered: direct }
}

export function hasOverlayQuads(frame) {
  const count = validCount(frame.quads, frame.count, STRIDE.quad)
  if (!count) return false
  const fbClipCount = validCount(frame.clips, frame.clipCount, STRIDE.clip)
  const [field, pointerFocus] = suppressionTargets(frame)
  const data = new DataView(frame.quads.buffer, frame.quads.byteOffset, count * STRIDE.quad)
  for (let i = 0; i < count; i++) {
    const off = i * STRIDE.quad
    const flags = data.getUint32(off + QUAD.flags, true)
    if ((flags & QUAD_OVERLAY) !== 0 && instClipOk(flags, fbClipCount) &&
        !((field || pointerFocus) && isSuppressedQuad(data, off, field, pointerFocus))) {
      return true
    }
  }
  return false
}

// Rounded rectangles, rounded clips, and linear gradients for browsers without WebGPU, sharing
// the quad-rendering body with the pre-bucketed interleaved Canvas 2D pass.
function createQuadPainter(ctx, frame, data, fbClipCount, field, pointerFocus, scale) {
  const half = p => decodeHalf(data.getUint16(p, true))
  // Canvas expects straight sRGB; the GPU records contain premultiplied linear color.
  const color = p => decodePremulColor(data, p)
  return function drawOne(p, flags) {
    if ((field || pointerFocus) && isSuppressedQuad(data, p, field, pointerFocus)) return
    const x = data.getFloat32(p + QUAD.rect, true)
    const y = data.getFloat32(p + QUAD.rect + 4, true)
    const w = data.getFloat32(p + QUAD.rect + 8, true)
    const h = data.getFloat32(p + QUAD.rect + 12, true)
    if (!Number.isFinite(x) || !Number.isFinite(y) || !Number.isFinite(w) || !Number.isFinite(h) || !(w > 0 && h > 0)) return
    const kind = data.getUint32(p + QUAD.kind, true)
    const radii = [
      finiteNonNeg(half(p + QUAD.radii)),
      finiteNonNeg(half(p + QUAD.radii + 2)),
      finiteNonNeg(half(p + QUAD.radii + 4)),
      finiteNonNeg(half(p + QUAD.radii + 6)),
    ]
    const border = finiteNonNeg(half(p + QUAD.border))
    ctx.save()
    try {
      reset2dPaintState(ctx)
      if (flags & QUAD_CLIP_INDEX) {
        const c = readClipSlot(frame.clips, fbClipCount, flags >>> 16)
        clip(ctx, c.rect, c.radii)
      } else {
        clip(ctx, [
          data.getFloat32(p + QUAD.clip, true),
          data.getFloat32(p + QUAD.clip + 4, true),
          data.getFloat32(p + QUAD.clip + 8, true),
          data.getFloat32(p + QUAD.clip + 12, true),
        ])
      }
      let hasShadow = false
      let blur = 0, dy = 0, sa = 0
      let strokeStyle = null
      if (kind === QUAD_KIND.gradient) {
        const vertical = half(p + QUAD.shadow) > 0.5
        const g = vertical
          ? ctx.createLinearGradient(x, y, x, y + h)
          : ctx.createLinearGradient(x, y, x + w, y)
        g.addColorStop(0, color(p + QUAD.fill))
        g.addColorStop(1, color(p + QUAD.secondInk))
        ctx.fillStyle = g
        const rimAlpha = Math.min(1, finiteNonNeg(half(p + QUAD.shadow + 2)))
        if (border > 0 && rimAlpha > 0.001) strokeStyle = `rgba(255,255,255,${rimAlpha})`
      } else {
        ctx.fillStyle = color(p + QUAD.fill)
        if (kind === QUAD_KIND.rect) {
          blur = finiteNonNeg(half(p + QUAD.shadow))
          const rawDy = half(p + QUAD.shadow + 2)
          dy = Number.isFinite(rawDy) ? rawDy : 0
          sa = Math.min(1, finiteNonNeg(half(p + QUAD.shadow + 6)))
          hasShadow = blur > 0.01 && sa > 0.001
        }
        if (border > 0 && kind !== QUAD_KIND.glow && kind !== QUAD_KIND.vibrancy) {
          strokeStyle = color(p + QUAD.secondInk)
        }
      }
      ctx.beginPath()
      ctx.roundRect(x, y, w, h, radii)
      if (hasShadow) {
        ctx.save()
        try {
          ctx.shadowColor = `rgba(0,0,0,${sa})`
          ctx.shadowBlur = blur * scale
          ctx.shadowOffsetX = 0
          ctx.shadowOffsetY = dy * scale
          ctx.fill()
        } finally {
          ctx.restore()
        }
        reset2dPaintState(ctx)
      } else {
        ctx.fill()
      }
      if (strokeStyle) {
        ctx.clip()
        ctx.lineWidth = 2 * border
        ctx.strokeStyle = strokeStyle
        ctx.stroke()
      }
    } finally {
      ctx.restore()
    }
  }
}

// Rounded rectangles, rounded clips, and linear gradients for browsers without WebGPU.
// `layer` selects `'all'` (base then overlay), `'base'`, or `'overlay'`. `band` defaults to `-1`:
// `null`/`undefined` or any finite negative integer draws all bands in stable ascending 8-bit band
// order per layer pass; integer `0..255` filters to that exact band; all other values (including
// `NaN`, `±Infinity`, non-integers, and values `> 255`) match none (still honoring `clear`).
export function drawQuads2d(ctx, frame, width, height, scale, layer = 'all', clear = true, band = -1) {
  ctx.setTransform(scale, 0, 0, scale, 0, 0)
  if (clear) ctx.clearRect(0, 0, width, height)
  const wantBand = parseBandFilter(band)
  if (wantBand === -2) return
  const count = validCount(frame.quads, frame.count, STRIDE.quad)
  if (!count) return
  const fbClipCount = validCount(frame.clips, frame.clipCount, STRIDE.clip)
  const data = new DataView(frame.quads.buffer, frame.quads.byteOffset, count * STRIDE.quad)
  const [field, pointerFocus] = suppressionTargets(frame)
  const drawOne = createQuadPainter(ctx, frame, data, fbClipCount, field, pointerFocus, scale)
  const passes = layer === 'base' ? [false] : layer === 'overlay' ? [true] : [false, true]
  if (wantBand >= 0) {
    for (const wantOverlay of passes) {
      for (let i = 0; i < count; i++) {
        const p = STRIDE.quad * i
        const flags = data.getUint32(p + QUAD.flags, true)
        if (((flags & QUAD_OVERLAY) !== 0) !== wantOverlay) continue
        if (quadBand(flags) !== wantBand || !instClipOk(flags, fbClipCount)) continue
        drawOne(p, flags)
      }
    }
    return
  }
  const part = scanQuads(frame.quads, count, fbClipCount, field, pointerFocus)
  if (!part.baseCount && !part.overlayCount) return
  const order = part.direct ? null : buildQuadBuckets(data, count, fbClipCount, field, pointerFocus, part).order
  for (const wantOverlay of passes) {
    const layerCount = wantOverlay ? part.overlayCount : part.baseCount
    if (!layerCount) continue
    if (order) {
      const start = wantOverlay ? part.baseCount : 0
      for (let i = 0; i < layerCount; i++) {
        const p = order[start + i]
        drawOne(p, data.getUint32(p + QUAD.flags, true))
      }
    } else {
      for (let i = 0; i < count; i++) {
        const p = STRIDE.quad * i
        const flags = data.getUint32(p + QUAD.flags, true)
        if (((flags & QUAD_OVERLAY) !== 0) !== wantOverlay) continue
        if (!instClipOk(flags, fbClipCount) || ((field || pointerFocus) && isSuppressedQuad(data, p, field, pointerFocus))) continue
        drawOne(p, flags)
      }
    }
  }
}

// Canvas 2D quadratic Bezier arc-length helpers matching stroke_fs on the GPU.
function bezierSpeedInt(x, d2, eps) {
  const r = Math.sqrt(x * x + d2)
  let lt = 0
  if (d2 > eps) {
    lt = d2 * Math.sign(x) * Math.log(Math.max((Math.abs(x) + r) / Math.sqrt(d2), 1))
  }
  return 0.5 * (x * r + lt)
}

function bezierArcLen(ax, ay, bx, by, t) {
  const c2 = ax * ax + ay * ay
  const a2 = bx * bx + by * by
  if (a2 <= 1e-4 * c2) return t * Math.hypot(ax + 0.5 * t * bx, ay + 0.5 * t * by)
  const sa = Math.sqrt(a2)
  const u0 = (ax * bx + ay * by) / sa
  const u1 = u0 + sa * t
  const d2 = Math.max(c2 - u0 * u0, 0)
  const eps = 1e-10 * Math.max(c2, a2)
  return Math.max((bezierSpeedInt(u1, d2, eps) - bezierSpeedInt(u0, d2, eps)) / sa, 0)
}

function bezierTForS(ax, ay, bx, by, total, sNorm) {
  if (sNorm <= 0 || sNorm >= 1 || total <= 1e-6) return sNorm
  const goal = sNorm * total
  let lo = 0
  let hi = 1
  let t = sNorm
  for (let i = 0; i < 6; i++) {
    const err = bezierArcLen(ax, ay, bx, by, t) - goal
    if (Math.abs(err) <= 1e-5 * total) return t
    if (err < 0) lo = t
    else hi = t
    const spd = Math.hypot(ax + t * bx, ay + t * by)
    const mid = 0.5 * (lo + hi)
    const cand = spd > 1e-5 ? t - err / spd : mid
    t = cand > lo && cand < hi ? cand : mid
  }
  return t
}

function subdivideQuadBezier(x0, y0, cx, cy, x1, y1, t0, t1) {
  const lerp = (a, b, t) => a + (b - a) * t
  const ax = lerp(x0, cx, t0), ay = lerp(y0, cy, t0)
  const bx = lerp(cx, x1, t0), by = lerp(cy, y1, t0)
  const px = lerp(ax, bx, t0), py = lerp(ay, by, t0)
  const t = t0 >= 1 ? 0 : (t1 - t0) / (1 - t0)
  const c1x = lerp(px, bx, t), c1y = lerp(py, by, t)
  const r2x = lerp(bx, x1, t), r2y = lerp(by, y1, t)
  return [px, py, c1x, c1y, lerp(c1x, r2x, t), lerp(c1y, r2y, t)]
}

function pathBezier2d(ctx, x0, y0, cx, cy, x1, y1, lo, hi) {
  if (lo === 0 && hi === 1) {
    ctx.moveTo(x0, y0)
    ctx.quadraticCurveTo(cx, cy, x1, y1)
    return
  }
  const ax = cx - x0, ay = cy - y0
  const bx = x0 - 2 * cx + x1, by = y0 - 2 * cy + y1
  let curved = false
  let total = 0
  if (bx * bx + by * by > 1e-4 * (ax * ax + ay * ay)) {
    total = bezierArcLen(ax, ay, bx, by, 1)
    curved = total > 1e-6
  }
  const t0 = curved ? bezierTForS(ax, ay, bx, by, total, lo) : lo
  const t1 = curved ? bezierTForS(ax, ay, bx, by, total, hi) : hi
  const [sx0, sy0, scx, scy, sx1, sy1] = subdivideQuadBezier(x0, y0, cx, cy, x1, y1, t0, t1)
  ctx.moveTo(sx0, sy0)
  ctx.quadraticCurveTo(scx, scy, sx1, sy1)
}

// Canvas 2D omits the per-pixel curve-length feather alpha gradient that WebGPU's stroke_fs applies.
function createStrokePainter(ctx, frame, data, fbClipCount) {
  return function drawOne(p) {
    const clipIx = data.getUint32(p + STROKE.meta, true)
    if (!strokeClipOk(clipIx, fbClipCount)) return
    const kind = data.getUint32(p + STROKE.meta + 12, true)
    if (kind !== STROKE_LINE && kind !== STROKE_BEZIER && kind !== STROKE_ARC) return
    const x0 = data.getFloat32(p + STROKE.ctrl, true)
    const y0 = data.getFloat32(p + STROKE.ctrl + 4, true)
    const cx = data.getFloat32(p + STROKE.ctrl + 8, true)
    const cy = data.getFloat32(p + STROKE.ctrl + 12, true)
    const x1 = data.getFloat32(p + STROKE.endW, true)
    const y1 = data.getFloat32(p + STROKE.endW + 4, true)
    const hw = data.getFloat32(p + STROKE.endW + 8, true)
    const lenPt = data.getFloat32(p + STROKE.endW + 12, true)
    if (!Number.isFinite(x0) || !Number.isFinite(y0) || !Number.isFinite(cx) || !Number.isFinite(cy) || !Number.isFinite(hw) || !(hw > 0)) return
    if (kind === STROKE_ARC) {
      if (!Number.isFinite(x1) || x1 < 0 || !Number.isFinite(cy - cx)) return
    } else if (!Number.isFinite(x1) || !Number.isFinite(y1)) return
    const s0 = decodeHalf(data.getUint16(p + STROKE.arc, true))
    const s1 = decodeHalf(data.getUint16(p + STROKE.arc + 2, true))
    const _feather = decodeHalf(data.getUint16(p + STROKE.arc + 4, true))
    const period = decodeHalf(data.getUint16(p + STROKE.arc + 6, true))
    if (!Number.isFinite(s0) || !Number.isFinite(s1) || !(s1 > s0)) return
    const lo = Math.max(0, s0)
    const hi = Math.min(1, s1)
    if (!(hi > lo)) return
    const col = decodePremulColor(data, p + STROKE.ink)
    if (col === 'transparent') return
    const dutyQ8 = data.getUint32(p + STROKE.meta + 4, true)
    const caps = data.getUint32(p + STROKE.meta + 8, true)
    const dashed = (caps & STROKE_CAP_DASH) !== 0 && Number.isFinite(period) && period > 0.01
    let duty = 1
    if (dashed) {
      duty = Math.max(0, Math.min(255, dutyQ8)) / 255
      if (duty <= 0) return
    }
    ctx.save()
    try {
      reset2dPaintState(ctx)
      if (clipIx !== NO_CLIP) {
        const c = readClipSlot(frame.clips, fbClipCount, clipIx)
        clip(ctx, c.rect, c.radii)
      }
      ctx.strokeStyle = col
      ctx.lineWidth = hw * 2
      ctx.lineCap = (caps & STROKE_CAP_ROUND) ? 'round' : 'butt'
      ctx.lineJoin = 'round'
      ctx.lineDashOffset = 0
      if (dashed && duty < 1) {
        ctx.setLineDash?.([period * duty, period * (1 - duty)])
        if (lo > 0 && Number.isFinite(lenPt) && lenPt > 0) ctx.lineDashOffset = (lo * lenPt) % period
      }
      ctx.beginPath()
      if (kind === STROKE_LINE) {
        ctx.moveTo(x0 + (x1 - x0) * lo, y0 + (y1 - y0) * lo)
        ctx.lineTo(x0 + (x1 - x0) * hi, y0 + (y1 - y0) * hi)
      } else if (kind === STROKE_BEZIER) {
        pathBezier2d(ctx, x0, y0, cx, cy, x1, y1, lo, hi)
      } else {
        const sweep = cy - cx
        if (sweep === 0) return
        const start = cx + sweep * lo
        let end = cx + sweep * hi
        if (Math.abs(end - start) >= Math.PI * 2 - 1e-6) end = start + (sweep > 0 ? Math.PI * 2 : -Math.PI * 2)
        ctx.arc(x0, y0, x1, start, end, sweep < 0)
      }
      ctx.stroke()
    } finally {
      ctx.restore()
    }
  }
}

// Strokes for browsers without WebGPU. 'layer' selects 'all' (base then overlay), 'base', or
// 'overlay'; 'band' accepts the same filter values as drawQuads2d.
export function drawStrokes2d(ctx, frame, width, height, scale, layer = 'all', clear = true, band = -1) {
  ctx.setTransform(scale, 0, 0, scale, 0, 0)
  if (clear) ctx.clearRect(0, 0, width, height)
  const wantBand = parseBandFilter(band)
  if (wantBand === -2) return
  const count = validCount(frame.strokes, frame.strokeCount, STRIDE.stroke)
  if (!count) return
  const fbClipCount = validCount(frame.clips, frame.clipCount, STRIDE.clip)
  const data = new DataView(frame.strokes.buffer, frame.strokes.byteOffset, count * STRIDE.stroke)
  const drawOne = createStrokePainter(ctx, frame, data, fbClipCount)
  const passes = layer === 'base' ? [false] : layer === 'overlay' ? [true] : [false, true]
  if (wantBand >= 0) {
    for (const wantOverlay of passes) {
      for (let i = 0; i < count; i++) {
        const p = STRIDE.stroke * i
        const caps = data.getUint32(p + STROKE.meta + 8, true)
        if (((caps & QUAD_OVERLAY) !== 0) !== wantOverlay) continue
        if (!strokeClipOk(data.getUint32(p + STROKE.meta, true), fbClipCount)) continue
        if (quadBand(caps) !== wantBand) continue
        drawOne(p)
      }
    }
    return
  }
  const part = scanStrokes(frame.strokes, count, fbClipCount)
  if (!part.baseCount && !part.overlayCount) return
  const order = part.direct ? null : buildStrokeBuckets(data, count, fbClipCount, part).order
  for (const wantOverlay of passes) {
    const layerCount = wantOverlay ? part.overlayCount : part.baseCount
    if (!layerCount) continue
    if (order) {
      const start = wantOverlay ? part.baseCount : 0
      for (let i = 0; i < layerCount; i++) drawOne(order[start + i])
    } else {
      for (let i = 0; i < count; i++) {
        const p = STRIDE.stroke * i
        const caps = data.getUint32(p + STROKE.meta + 8, true)
        if (((caps & QUAD_OVERLAY) !== 0) !== wantOverlay) continue
        if (!strokeClipOk(data.getUint32(p + STROKE.meta, true), fbClipCount)) continue
        drawOne(p)
      }
    }
  }
}

function buildQuadOffsets(part) {
  const baseFirst = part.baseCounts && part.baseMaxBand > 0
    ? buildBandOffsets(part.baseCounts, part.baseMaxBand, 0)
    : null
  const ovFirst = part.ovCounts && part.ovMaxBand > 0
    ? buildBandOffsets(part.ovCounts, part.ovMaxBand, part.baseCount)
    : null
  return { baseFirst, ovFirst }
}

function scatterQuadsByBand(data, count, clipCount, field, pointerFocus, part, baseFirst, ovFirst, emit) {
  const baseCur = baseFirst ? baseFirst.slice() : null
  const ovCur = ovFirst ? ovFirst.slice() : null
  let baseSlot = 0
  let ovSlot = part.baseCount
  for (let i = 0; i < count; i++) {
    const off = i * STRIDE.quad
    const flags = data.getUint32(off + QUAD.flags, true)
    if (!instClipOk(flags, clipCount) || ((field || pointerFocus) && isSuppressedQuad(data, off, field, pointerFocus))) continue
    const b = quadBand(flags)
    const slot = (flags & QUAD_OVERLAY)
      ? (ovCur ? ovCur[b]++ : ovSlot++)
      : (baseCur ? baseCur[b]++ : baseSlot++)
    emit(slot, off)
  }
}

function buildQuadBuckets(data, count, clipCount, field, pointerFocus, part) {
  const { baseFirst, ovFirst } = buildQuadOffsets(part)
  const order = new Uint32Array(part.baseCount + part.overlayCount)
  scatterQuadsByBand(data, count, clipCount, field, pointerFocus, part, baseFirst, ovFirst, (slot, off) => {
    order[slot] = off
  })
  return { order, baseFirst, ovFirst }
}

function scatterStrokesByBand(data, count, clipCount, part, baseFirst, ovFirst, emit) {
  const baseCur = baseFirst ? baseFirst.slice() : null
  const ovCur = ovFirst ? ovFirst.slice() : null
  let baseSlot = 0
  let ovSlot = part.baseCount
  for (let i = 0; i < count; i++) {
    const off = i * STRIDE.stroke
    const clipIx = data.getUint32(off + STROKE.meta, true)
    if (!strokeClipOk(clipIx, clipCount)) continue
    const caps = data.getUint32(off + STROKE.meta + 8, true)
    const b = quadBand(caps)
    const slot = (caps & QUAD_OVERLAY)
      ? (ovCur ? ovCur[b]++ : ovSlot++)
      : (baseCur ? baseCur[b]++ : baseSlot++)
    emit(slot, off)
  }
}

function buildStrokeBuckets(data, count, clipCount, part) {
  const { baseFirst, ovFirst } = buildQuadOffsets(part)
  const order = new Uint32Array(part.baseCount + part.overlayCount)
  scatterStrokesByBand(data, count, clipCount, part, baseFirst, ovFirst, (slot, off) => {
    order[slot] = off
  })
  return { order, baseFirst, ovFirst }
}

export async function renderer(back, fail, overlay = null) {
  if (typeof navigator !== 'undefined' && navigator.gpu) {
    let device = null
    let destroyed = false
    try {
      const adapter = await navigator.gpu.requestAdapter()
      if (!adapter) throw Error('No WebGPU adapter')
      device = await adapter.requestDevice()
      if (!device) throw Error('No WebGPU device')
      const format = navigator.gpu.getPreferredCanvasFormat()
      const target = format + '-srgb'
      const passApi = await quadPass(device, await (await load(new URL('ui.wgsl', import.meta.url))).text(), target)
      const gpu = back.getContext('webgpu')
      if (!gpu) throw Error('No WebGPU context')
      gpu.configure({ device, format, viewFormats: [target], alphaMode: 'premultiplied' })
      let overlayGpu = null
      if (overlay) {
        overlayGpu = overlay.getContext('webgpu')
        if (!overlayGpu) throw Error('No WebGPU overlay context')
        overlayGpu.configure({ device, format, viewFormats: [target], alphaMode: 'premultiplied' })
      }
      device.lost?.then?.(() => {
        if (!destroyed) fail(Error('Graphics device lost. Reload to reconnect.'))
      })
      let overlayDirty = false
      const draw = (frame, w, h, scale, targets = null) => {
        if (destroyed) return false
        const baseInk = targets?.baseInk ?? null
        const overlayInk = targets?.overlayInk ?? null
        const showShapes = targets?.showShapes !== false
        const showLabels = targets?.showLabels !== false
        const prep = passApi.prepare(frame, w, h, scale)
        const { part, baseFirst, ovFirst, strokePart, strokeBaseFirst, strokeOvFirst } = prep
        const baseShapes = part.baseCount + strokePart.baseCount
        const ovShapes = part.overlayCount + strokePart.overlayCount
        const baseBandMax = Math.max(part.baseMaxBand, strokePart.baseMaxBand)
        const ovBandMax = Math.max(part.ovMaxBand, strokePart.ovMaxBand)
        const makeLayer = wantOverlay => ({
          qBase: wantOverlay ? part.baseCount : 0,
          qFirst: wantOverlay ? ovFirst : baseFirst,
          qCounts: wantOverlay ? part.ovCounts : part.baseCounts,
          qTotal: wantOverlay ? part.overlayCount : part.baseCount,
          qMax: wantOverlay ? part.ovMaxBand : part.baseMaxBand,
          sBase: wantOverlay ? strokePart.baseCount : 0,
          sFirst: wantOverlay ? strokeOvFirst : strokeBaseFirst,
          sCounts: wantOverlay ? strokePart.ovCounts : strokePart.baseCounts,
          sTotal: wantOverlay ? strokePart.overlayCount : strokePart.baseCount,
          sMax: wantOverlay ? strokePart.ovMaxBand : strokePart.baseMaxBand,
        })
        const baseLayer = makeLayer(false)
        const ovLayer = makeLayer(true)
        const bandCount = (counts, total, b) => counts ? counts[b] : (b === 0 ? total : 0)
        // When a shape in a higher band sits above an earlier text run in the same layer, each
        // active band is rendered to the layer's WebGPU canvas and composited onto the 2D labels
        // canvas (drawImage) before that band's text runs, then the WebGPU canvas is cleared so it
        // does not double-show behind #labels. This leaves surface.children and the 2-context limit
        // unchanged; WebGPU<->2D compositing occurs in sRGB matching the 2D text canvas.
        const compositeBands = (canvas, view, inkCtx, layer, runsInfo, runBuckets) => {
          const top = Math.max(layer.qMax, layer.sMax, runsInfo.maxBand)
          let pendingLo = -1
          let pendingHi = -1
          const submitRange = (lo, hi) => {
            passApi.submitLayers(view, [{ ...layer, loBand: lo, hiBand: hi }])
            if ((canvas.width ?? 1) > 0 && (canvas.height ?? 1) > 0) {
              inkCtx.save()
              try {
                inkCtx.setTransform(1, 0, 0, 1, 0, 0)
                reset2dPaintState(inkCtx)
                inkCtx.drawImage(canvas, 0, 0)
              } finally {
                inkCtx.restore()
              }
            }
          }
          const flush = () => {
            if (pendingLo < 0) return
            submitRange(pendingLo, pendingHi)
            pendingLo = -1
            pendingHi = -1
          }
          const include = b => {
            if (pendingLo < 0) pendingLo = b
            pendingHi = b
          }
          for (let b = 0; b <= top; b++) {
            const qn = bandCount(layer.qCounts, layer.qTotal, b)
            const sn = bandCount(layer.sCounts, layer.sTotal, b)
            const hasShapes = qn > 0 || sn > 0
            if (hasRunBand(runsInfo, b)) {
              if (hasShapes) include(b)
              flush()
              paintRunBand(inkCtx, runBuckets?.[b], scale)
            } else if (hasShapes) {
              include(b)
            }
          }
          flush()
        }
        const compositeLayer = (canvas, view, inkCtx, layer, runsInfo, runBuckets) => {
          inkCtx.setTransform(scale, 0, 0, scale, 0, 0)
          inkCtx.clearRect(0, 0, w, h)
          compositeBands(canvas, view, inkCtx, layer, runsInfo, runBuckets)
          passApi.submitPass(view, [])
        }
        const baseRuns = baseInk ? scanRuns(frame.runs, false) : null
        const baseInterleave = needsInterleave(baseShapes, baseBandMax, baseRuns)
        if (overlayGpu) {
          const ovRuns = overlayInk ? scanRuns(frame.runs, true) : null
          const ovInterleave = needsInterleave(ovShapes, ovBandMax, ovRuns)
          const doBase = showShapes && showLabels && baseInterleave
          const doOv = showShapes && showLabels && ovInterleave
          if (!doBase && !doOv) {
            const baseView = gpu.getCurrentTexture().createView({ format: target })
            const hasOv = ovShapes > 0
            const command = device.createCommandEncoder()
            passApi.encodeLayers(command, baseView, [baseLayer])
            if (hasOv || overlayDirty) {
              const ovView = overlayGpu.getCurrentTexture().createView({ format: target })
              passApi.encodeLayers(command, ovView, [ovLayer])
            }
            device.queue.submit([command.finish()])
            overlayDirty = hasOv
            if (baseInk) labels(baseInk, frame.runs, w, h, scale, 'base', true)
            if (overlayInk) labels(overlayInk, frame.runs, w, h, scale, 'overlay', true)
          } else {
            const baseView = gpu.getCurrentTexture().createView({ format: target })
            if (doBase) {
              const baseRunBuckets = bucketRunsByBand(frame.runs, false, baseRuns)
              compositeLayer(back, baseView, baseInk, baseLayer, baseRuns, baseRunBuckets)
            } else {
              passApi.submitLayers(baseView, [baseLayer])
              if (baseInk) labels(baseInk, frame.runs, w, h, scale, 'base', true)
            }
            if (doOv) {
              const ovView = overlayGpu.getCurrentTexture().createView({ format: target })
              const ovRunBuckets = bucketRunsByBand(frame.runs, true, ovRuns)
              compositeLayer(overlay, ovView, overlayInk, ovLayer, ovRuns, ovRunBuckets)
              overlayDirty = false
            } else {
              const hasOv = ovShapes > 0
              if (hasOv || overlayDirty) {
                const ovView = overlayGpu.getCurrentTexture().createView({ format: target })
                passApi.submitLayers(ovView, [ovLayer])
                overlayDirty = hasOv
              }
              if (overlayInk) labels(overlayInk, frame.runs, w, h, scale, 'overlay', true)
            }
          }
          return baseInterleave || ovInterleave
        }
        const baseView = gpu.getCurrentTexture().createView({ format: target })
        const ovRuns = baseInk ? scanRuns(frame.runs, true) : null
        const ovInterleave = needsInterleave(ovShapes, ovBandMax, ovRuns)
        const crossLayer = crossesLayer(baseRuns, ovShapes)
        if (showShapes && showLabels && baseInk && (baseInterleave || ovInterleave || crossLayer)) {
          const baseRunBuckets = bucketRunsByBand(frame.runs, false, baseRuns)
          const ovRunBuckets = bucketRunsByBand(frame.runs, true, ovRuns)
          baseInk.setTransform(scale, 0, 0, scale, 0, 0)
          baseInk.clearRect(0, 0, w, h)
          compositeBands(back, baseView, baseInk, baseLayer, baseRuns, baseRunBuckets)
          compositeBands(back, baseView, baseInk, ovLayer, ovRuns, ovRunBuckets)
          passApi.submitPass(baseView, [])
        } else {
          passApi.submitLayers(baseView, [baseLayer, ovLayer])
          if (baseInk) labels(baseInk, frame.runs, w, h, scale, 'all', true)
        }
        return baseInterleave || ovInterleave || crossLayer
      }
      const destroy = () => {
        if (destroyed) return
        destroyed = true
        try { overlayGpu?.unconfigure?.() } catch {}
        try { gpu.unconfigure?.() } catch {}
        try { passApi.destroy?.() } catch {}
        try { device?.destroy?.() } catch {}
        device = null
      }
      return ['WebGPU', draw, destroy]
    } catch (err) {
      destroyed = true
      try { device?.destroy?.() } catch {}
      console.warn('Using Canvas 2D:', err.message)
    }
  }
  const canvas = back.cloneNode()
  back.replaceWith(canvas)
  const ctx = canvas.getContext('2d')
  let ovCtx = null
  if (overlay) {
    const ovCanvas = overlay.cloneNode()
    overlay.replaceWith(ovCanvas)
    ovCtx = ovCanvas.getContext('2d')
  }
  let overlayDirty = false
  let baseDirty = false
  const draw = (frame, w, h, scale, targets = null) => {
    const baseInk = targets?.baseInk ?? null
    const overlayInk = targets?.overlayInk ?? null
    const showShapes = targets?.showShapes !== false
    const showLabels = targets?.showLabels !== false
    const count = validCount(frame.quads, frame.count, STRIDE.quad)
    const strokeCount = validCount(frame.strokes, frame.strokeCount, STRIDE.stroke)
    const fbClipCount = validCount(frame.clips, frame.clipCount, STRIDE.clip)
    const [field, pointerFocus] = suppressionTargets(frame)
    const part = scanQuads(frame.quads, count, fbClipCount, field, pointerFocus)
    const strokePart = scanStrokes(frame.strokes, strokeCount, fbClipCount)
    const data = count > 0 ? new DataView(frame.quads.buffer, frame.quads.byteOffset, count * STRIDE.quad) : null
    const strokeData = strokeCount > 0 ? new DataView(frame.strokes.buffer, frame.strokes.byteOffset, strokeCount * STRIDE.stroke) : null
    const baseShapeCount = part.baseCount + strokePart.baseCount
    const ovShapeCount = part.overlayCount + strokePart.overlayCount
    const baseBandMax = Math.max(part.baseMaxBand, strokePart.baseMaxBand)
    const ovBandMax = Math.max(part.ovMaxBand, strokePart.ovMaxBand)
    let quadBuckets = null
    const ensureQuadBuckets = () => {
      if (!quadBuckets && data) quadBuckets = buildQuadBuckets(data, count, fbClipCount, field, pointerFocus, part)
      return quadBuckets
    }
    let strokeBuckets = null
    const ensureStrokeBuckets = () => {
      if (!strokeBuckets && strokeData) strokeBuckets = buildStrokeBuckets(strokeData, strokeCount, fbClipCount, strokePart)
      return strokeBuckets
    }
    const bandCount = (counts, total, b) => counts ? counts[b] : (b === 0 ? total : 0)
    const drawShapes2dLayer = (target, layer, clear) => {
      if (strokeCount === 0) {
        drawQuads2d(target, frame, w, h, scale, layer, clear)
        return
      }
      target.setTransform(scale, 0, 0, scale, 0, 0)
      if (clear) target.clearRect(0, 0, w, h)
      const passes = layer === 'base' ? [false] : layer === 'overlay' ? [true] : [false, true]
      for (const wantOverlay of passes) {
        const qCounts = wantOverlay ? part.ovCounts : part.baseCounts
        const qTotal = wantOverlay ? part.overlayCount : part.baseCount
        const qMax = wantOverlay ? part.ovMaxBand : part.baseMaxBand
        const sCounts = wantOverlay ? strokePart.ovCounts : strokePart.baseCounts
        const sTotal = wantOverlay ? strokePart.overlayCount : strokePart.baseCount
        const sMax = wantOverlay ? strokePart.ovMaxBand : strokePart.baseMaxBand
        if (!qTotal && !sTotal) continue
        const top = Math.max(qMax, sMax)
        for (let b = 0; b <= top; b++) {
          if (bandCount(qCounts, qTotal, b) > 0) {
            drawQuads2d(target, frame, w, h, scale, wantOverlay ? 'overlay' : 'base', false, b)
          }
          if (bandCount(sCounts, sTotal, b) > 0) {
            drawStrokes2d(target, frame, w, h, scale, wantOverlay ? 'overlay' : 'base', false, b)
          }
        }
      }
    }
    const composite2dLayer = (inkCtx, qBase, firstArr, qCounts, totalQ, maxQ, sBase, sFirst, sCounts, totalS, maxS, runsInfo, runBuckets) => {
      const top = Math.max(maxQ, maxS, runsInfo.maxBand)
      const drawOne = data ? createQuadPainter(inkCtx, frame, data, fbClipCount, field, pointerFocus, scale) : null
      const drawStroke = strokeData ? createStrokePainter(inkCtx, frame, strokeData, fbClipCount) : null
      const order = quadBuckets?.order
      const strokeOrder = strokeBuckets?.order
      for (let b = 0; b <= top; b++) {
        const qn = qCounts ? qCounts[b] : (b === 0 ? totalQ : 0)
        if (qn > 0 && drawOne && order) {
          const start = firstArr ? firstArr[b] : qBase
          for (let k = 0; k < qn; k++) {
            const p = order[start + k]
            drawOne(p, data.getUint32(p + QUAD.flags, true))
          }
        }
        const sn = sCounts ? sCounts[b] : (b === 0 ? totalS : 0)
        if (sn > 0 && drawStroke && strokeOrder) {
          const start = sFirst ? sFirst[b] : sBase
          for (let k = 0; k < sn; k++) drawStroke(strokeOrder[start + k])
        }
        if (hasRunBand(runsInfo, b)) paintRunBand(inkCtx, runBuckets?.[b], scale)
      }
    }
    if (ovCtx) {
      const baseRuns = baseInk ? scanRuns(frame.runs, false) : null
      const ovRuns = overlayInk ? scanRuns(frame.runs, true) : null
      const baseInterleave = needsInterleave(baseShapeCount, baseBandMax, baseRuns)
      const ovInterleave = needsInterleave(ovShapeCount, ovBandMax, ovRuns)
      if (showShapes && showLabels && baseInterleave) {
        if (baseDirty) {
          ctx.setTransform(scale, 0, 0, scale, 0, 0)
          ctx.clearRect(0, 0, w, h)
          baseDirty = false
        }
        baseInk.setTransform(scale, 0, 0, scale, 0, 0)
        baseInk.clearRect(0, 0, w, h)
        const qb = ensureQuadBuckets()
        const sb = ensureStrokeBuckets()
        const baseRunBuckets = bucketRunsByBand(frame.runs, false, baseRuns)
        composite2dLayer(baseInk, 0, qb?.baseFirst ?? null, part.baseCounts, part.baseCount, part.baseMaxBand, 0, sb?.baseFirst ?? null, strokePart.baseCounts, strokePart.baseCount, strokePart.baseMaxBand, baseRuns, baseRunBuckets)
      } else {
        drawShapes2dLayer(ctx, 'base', true)
        baseDirty = baseShapeCount > 0
        if (baseInk) labels(baseInk, frame.runs, w, h, scale, 'base', true)
      }
      if (showShapes && showLabels && ovInterleave) {
        if (overlayDirty) {
          ovCtx.setTransform(scale, 0, 0, scale, 0, 0)
          ovCtx.clearRect(0, 0, w, h)
          overlayDirty = false
        }
        overlayInk.setTransform(scale, 0, 0, scale, 0, 0)
        overlayInk.clearRect(0, 0, w, h)
        const qb = ensureQuadBuckets()
        const sb = ensureStrokeBuckets()
        const ovRunBuckets = bucketRunsByBand(frame.runs, true, ovRuns)
        composite2dLayer(overlayInk, part.baseCount, qb?.ovFirst ?? null, part.ovCounts, part.overlayCount, part.ovMaxBand, strokePart.baseCount, sb?.ovFirst ?? null, strokePart.ovCounts, strokePart.overlayCount, strokePart.ovMaxBand, ovRuns, ovRunBuckets)
      } else {
        const hasOv = ovShapeCount > 0
        if (hasOv || overlayDirty) {
          drawShapes2dLayer(ovCtx, 'overlay', true)
          overlayDirty = hasOv
        }
        if (overlayInk) labels(overlayInk, frame.runs, w, h, scale, 'overlay', true)
      }
      return baseInterleave || ovInterleave
    }
    const baseRuns = baseInk ? scanRuns(frame.runs, false) : null
    const ovRuns = baseInk ? scanRuns(frame.runs, true) : null
    const baseInterleave = needsInterleave(baseShapeCount, baseBandMax, baseRuns)
    const ovInterleave = needsInterleave(ovShapeCount, ovBandMax, ovRuns)
    const crossLayer = crossesLayer(baseRuns, ovShapeCount)
    if (!baseInk) {
      drawShapes2dLayer(ctx, 'all', true)
      baseDirty = (baseShapeCount + ovShapeCount) > 0
      return false
    }
    if (showShapes && showLabels && (baseInterleave || ovInterleave || crossLayer)) {
      if (baseDirty) {
        ctx.setTransform(scale, 0, 0, scale, 0, 0)
        ctx.clearRect(0, 0, w, h)
        baseDirty = false
      }
      baseInk.setTransform(scale, 0, 0, scale, 0, 0)
      baseInk.clearRect(0, 0, w, h)
      const qb = ensureQuadBuckets()
      const sb = ensureStrokeBuckets()
      const baseRunBuckets = bucketRunsByBand(frame.runs, false, baseRuns)
      const ovRunBuckets = bucketRunsByBand(frame.runs, true, ovRuns)
      composite2dLayer(baseInk, 0, qb?.baseFirst ?? null, part.baseCounts, part.baseCount, part.baseMaxBand, 0, sb?.baseFirst ?? null, strokePart.baseCounts, strokePart.baseCount, strokePart.baseMaxBand, baseRuns, baseRunBuckets)
      composite2dLayer(baseInk, part.baseCount, qb?.ovFirst ?? null, part.ovCounts, part.overlayCount, part.ovMaxBand, strokePart.baseCount, sb?.ovFirst ?? null, strokePart.ovCounts, strokePart.overlayCount, strokePart.ovMaxBand, ovRuns, ovRunBuckets)
    } else {
      drawShapes2dLayer(ctx, 'all', true)
      baseDirty = (baseShapeCount + ovShapeCount) > 0
      labels(baseInk, frame.runs, w, h, scale, 'all', true)
    }
    return baseInterleave || ovInterleave || crossLayer
  }
  return ['Canvas 2D', draw, () => {}]
}

function paintRun(ink, r, scale) {
  const { text, face, size, align, ink: fill, x, y, w, h, bounds, radii } = r
  ink.save()
  try {
    reset2dPaintState(ink)
    clip(ink, bounds, radii)
    ink.font = (FACES[face] ?? FACES[0]).replace('{s}', String(size))
    ink.textAlign = ['left', 'center', 'right'][align] ?? 'left'
    ink.fillStyle = fill
    ink.fillText(text, x + (align & 3) * w / 2, Math.round((y + h / 2) * scale) / scale, w)
  } finally {
    ink.restore()
  }
}

function paintRunBand(ink, list, scale) {
  if (!list || !list.length) return
  ink.setTransform(scale, 0, 0, scale, 0, 0)
  ink.textBaseline = 'middle'
  for (const r of list) paintRun(ink, r, scale)
}

// Paints decoded text runs. `layer` selects `'all'` (base then overlay), `'base'`, or `'overlay'`.
// `band` defaults to `-1`: `null`/`undefined` or any finite negative integer draws all bands in
// stable ascending 8-bit band order per layer pass; integer `0..255` filters to that exact band;
// all other values (including `NaN`, `±Infinity`, non-integers, and values `> 255`) match none
// (still honoring `clear`).
export function labels(ink, runs, width, height, scale, layer = 'all', clear = true, band = -1) {
  ink.setTransform(scale, 0, 0, scale, 0, 0)
  if (clear) ink.clearRect(0, 0, width, height)
  const wantBand = parseBandFilter(band)
  if (wantBand === -2 || !runs || !runs.length) return
  ink.textBaseline = 'middle'
  const passes = layer === 'base' ? [false] : layer === 'overlay' ? [true] : [false, true]
  const paint = r => paintRun(ink, r, scale)
  for (const wantOverlay of passes) {
    if (wantBand >= 0) {
      for (const r of runs) {
        if (!!r.overlay !== wantOverlay || !(r.w > 0 && r.h > 0) || runBand(r) !== wantBand) continue
        paint(r)
      }
      continue
    }
    const info = scanRuns(runs, wantOverlay)
    if (!info.count) continue
    if (info.ordered) {
      for (const r of runs) {
        if (!!r.overlay !== wantOverlay || !(r.w > 0 && r.h > 0)) continue
        paint(r)
      }
    } else {
      const buckets = bucketRunsByBand(runs, wantOverlay, info)
      for (let b = info.minBand; b <= info.maxBand; b++) {
        const list = buckets[b]
        if (!list) continue
        for (const r of list) paint(r)
      }
    }
  }
}

export function readRuns(buffer, r, nr, text, nt, clips = null, clipCount = 0) {
  if (!nr || !r) return []
  const validClips = validCount(clips, clipCount, STRIDE.clip)
  const data = new DataView(buffer)
  const runs = []
  for (let i = 0; i < nr; i++) {
    const p = r + i * STRIDE.run
    const [x, y, w, h] = new Float32Array(buffer, p + RUN.rect, 4)
    const start = data.getUint32(p + RUN.byteOff, true), length = data.getUint32(p + RUN.byteLen, true)
    if (start + length > nt) throw Error('Invalid text range')
    const [red, green, blue, alpha] = new Uint8Array(buffer, p + RUN.rgba, 4)
    const rawAlign = data.getUint8(p + RUN.align)
    const banded = (rawAlign & (RUN_BANDED | RUN_CLIP_INDEX)) === (RUN_BANDED | RUN_CLIP_INDEX)
    let bounds, radii = null
    if (rawAlign & RUN_CLIP_INDEX) {
      const slot = data.getUint32(p + RUN.clip, true)
      if (banded && slot === NO_CLIP) {
        bounds = new Float32Array(4)
      } else {
        const c = readClipSlot(clips, validClips, slot)
        bounds = c.rect
        radii = c.radii
      }
    } else {
      bounds = new Float32Array(buffer, p + RUN.clip, 4).slice()
    }
    const band = banded ? (data.getUint32(p + RUN.clip + 4, true) & 0xff) : 0
    const face = data.getUint8(p + RUN.face)
    runs.push({
      x: x + data.getFloat32(p + RUN.shift, true), y: y + data.getFloat32(p + RUN.shift + 4, true), w, h,
      bounds, radii, band,
      size: data.getUint16(p + RUN.sizeMilli, true) / 16,
      face,
      weight: face === 1 ? 500 : face === 2 ? 600 : face === 3 ? 700 : face === 5 ? 300 : 400,
      align: rawAlign & 3,
      overlay: (rawAlign & RUN_OVERLAY) !== 0,
      ink: `rgba(${red},${green},${blue},${alpha / 255})`,
      text: decoder.decode(new Uint8Array(buffer, text + start, length)),
    })
  }
  return runs
}

// Identical shader, uniforms, instance stride and blend to pkg/ui/linux/wgpu_linux.c.
// Storage and clip buffers double on demand and upload directly from Wasm linear memory
// when quads are base-before-overlay in ascending draw bands and every QUAD_CLIP_INDEX fits
// in the frame's clips (staging interleaved or band-decreasing frames in stable
// (overlay, band) order and dropping out-of-range indexed clips like inst_clip_ok).
async function quadPass(device, code, format) {
  const module = device.createShaderModule({ code })
  const over = { operation: 'add', srcFactor: 'one', dstFactor: 'one-minus-src-alpha' }
  const pipeline = await device.createRenderPipelineAsync({
    layout: 'auto',
    vertex: { module, entryPoint: 'quad_vs' },
    fragment: { module, entryPoint: 'quad_fs', targets: [{ format, blend: { color: over, alpha: over } }] },
  })
  const strokePipeline = await device.createRenderPipelineAsync({
    layout: 'auto',
    vertex: { module, entryPoint: 'stroke_vs' },
    fragment: { module, entryPoint: 'stroke_fs', targets: [{ format, blend: { color: over, alpha: over } }] },
  })
  const allocate = (size, usage) => device.createBuffer({ size, usage: usage | GPUBufferUsage.COPY_DST })
  const uniforms = allocate(STRIDE.uniforms, GPUBufferUsage.UNIFORM)
  const uniformBuf = new ArrayBuffer(STRIDE.uniforms)
  const uniformF32 = new Float32Array(uniformBuf)
  const uniformU32 = new Uint32Array(uniformBuf)
  let quadCap = 128, clipCap = 16, frameIx = 0
  let storage = allocate(quadCap * STRIDE.quad, GPUBufferUsage.STORAGE)
  let clips = allocate(clipCap * STRIDE.clip, GPUBufferUsage.STORAGE)
  let staging = new Uint8Array(0)
  const bind = () => device.createBindGroup({
    layout: pipeline.getBindGroupLayout(0),
    entries: [
      { binding: BINDING.uniforms, resource: { buffer: uniforms } },
      { binding: BINDING.quads, resource: { buffer: storage } },
      { binding: BINDING.clips, resource: { buffer: clips } },
    ],
  })
  let group = bind()
  let strokeCap = 0, strokeStorage = null, strokeStaging = new Uint8Array(0), strokeGroup = null
  const bindStrokes = () => device.createBindGroup({
    layout: strokePipeline.getBindGroupLayout(0),
    entries: [
      { binding: BINDING.uniforms, resource: { buffer: uniforms } },
      { binding: BINDING.clips, resource: { buffer: clips } },
      { binding: BINDING.strokes, resource: { buffer: strokeStorage } },
    ],
  })

  const prepare = (frame, width, height, scale) => {
    const quadCount = validCount(frame.quads, frame.count, STRIDE.quad)
    const strokeCount = validCount(frame.strokes, frame.strokeCount, STRIDE.stroke)
    const fbClipCount = validCount(frame.clips, frame.clipCount, STRIDE.clip)
    const [field, pointerFocus] = suppressionTargets(frame)
    const part = scanQuads(frame.quads, quadCount, fbClipCount, field, pointerFocus)
    const strokePart = scanStrokes(frame.strokes, strokeCount, fbClipCount)
    const validQuads = part.baseCount + part.overlayCount
    const validStrokes = strokePart.baseCount + strokePart.overlayCount

    let rebind = false
    if (validQuads > quadCap) {
      while (quadCap < validQuads) quadCap *= 2
      storage.destroy()
      storage = allocate(quadCap * STRIDE.quad, GPUBufferUsage.STORAGE)
      rebind = true
    }
    let clipsGrew = false
    if (fbClipCount > clipCap) {
      while (clipCap < fbClipCount) clipCap *= 2
      clips.destroy()
      clips = allocate(clipCap * STRIDE.clip, GPUBufferUsage.STORAGE)
      rebind = true
      clipsGrew = true
    }
    if (rebind) group = bind()

    let rebindStrokes = false
    if (validStrokes > 0) {
      if (validStrokes > strokeCap) {
        strokeCap = Math.max(64, strokeCap)
        while (strokeCap < validStrokes) strokeCap *= 2
        strokeStorage?.destroy?.()
        strokeStorage = allocate(strokeCap * STRIDE.stroke, GPUBufferUsage.STORAGE)
        rebindStrokes = true
      }
      if (rebindStrokes || clipsGrew) strokeGroup = bindStrokes()
    } else if (clipsGrew && strokeStorage) {
      strokeGroup = bindStrokes()
    }

    uniformF32[0] = width
    uniformF32[1] = height
    uniformF32[2] = scale
    uniformU32[3] = frameIx++ >>> 0
    device.queue.writeBuffer(uniforms, 0, uniformBuf)

    const { baseFirst, ovFirst } = buildQuadOffsets(part)
    const { baseFirst: strokeBaseFirst, ovFirst: strokeOvFirst } = buildQuadOffsets(strokePart)

    if (validQuads > 0) {
      if (part.direct) {
        device.queue.writeBuffer(storage, 0, frame.quads.buffer, frame.quads.byteOffset, validQuads * STRIDE.quad)
      } else {
        const totalBytes = validQuads * STRIDE.quad
        if (staging.byteLength < totalBytes) {
          let cap = Math.max(128 * STRIDE.quad, staging.byteLength)
          while (cap < totalBytes) cap *= 2
          staging = new Uint8Array(cap)
        }
        const data = new DataView(frame.quads.buffer, frame.quads.byteOffset, quadCount * STRIDE.quad)
        const srcBytes = new Uint8Array(frame.quads.buffer, frame.quads.byteOffset, quadCount * STRIDE.quad)
        scatterQuadsByBand(data, quadCount, fbClipCount, field, pointerFocus, part, baseFirst, ovFirst, (slot, srcOff) => {
          staging.set(srcBytes.subarray(srcOff, srcOff + STRIDE.quad), slot * STRIDE.quad)
        })
        device.queue.writeBuffer(storage, 0, staging.buffer, 0, totalBytes)
      }
    }
    if (validStrokes > 0) {
      if (strokePart.direct) {
        device.queue.writeBuffer(strokeStorage, 0, frame.strokes.buffer, frame.strokes.byteOffset, validStrokes * STRIDE.stroke)
      } else {
        const totalBytes = validStrokes * STRIDE.stroke
        if (strokeStaging.byteLength < totalBytes) {
          let cap = Math.max(64 * STRIDE.stroke, strokeStaging.byteLength)
          while (cap < totalBytes) cap *= 2
          strokeStaging = new Uint8Array(cap)
        }
        const data = new DataView(frame.strokes.buffer, frame.strokes.byteOffset, strokeCount * STRIDE.stroke)
        const srcBytes = new Uint8Array(frame.strokes.buffer, frame.strokes.byteOffset, strokeCount * STRIDE.stroke)
        scatterStrokesByBand(data, strokeCount, fbClipCount, strokePart, strokeBaseFirst, strokeOvFirst, (slot, srcOff) => {
          strokeStaging.set(srcBytes.subarray(srcOff, srcOff + STRIDE.stroke), slot * STRIDE.stroke)
        })
        device.queue.writeBuffer(strokeStorage, 0, strokeStaging.buffer, 0, totalBytes)
      }
    }
    if (fbClipCount > 0) {
      device.queue.writeBuffer(clips, 0, frame.clips.buffer, frame.clips.byteOffset, fbClipCount * STRIDE.clip)
    }
    return { part, baseFirst, ovFirst, strokePart, strokeBaseFirst, strokeOvFirst }
  }

  const bandCount = (counts, total, b) => counts ? counts[b] : (b === 0 ? total : 0)

  const encodeLayers = (command, view, layers) => {
    const pass = command.beginRenderPass({ colorAttachments: [{
      view, loadOp: 'clear', clearValue: [0, 0, 0, 0], storeOp: 'store',
    }] })
    let activePipe = null
    let pendingQ = null
    let pendingS = null
    const flushQ = () => {
      if (!pendingQ) return
      if (activePipe !== 'quad') {
        pass.setPipeline(pipeline)
        pass.setBindGroup(0, group)
        activePipe = 'quad'
      }
      pass.draw(6, pendingQ.count, 0, pendingQ.first)
      pendingQ = null
    }
    const flushS = () => {
      if (!pendingS) return
      if (activePipe !== 'stroke') {
        pass.setPipeline(strokePipeline)
        pass.setBindGroup(0, strokeGroup)
        activePipe = 'stroke'
      }
      pass.draw(6, pendingS.count, 0, pendingS.first)
      pendingS = null
    }
    const queueQ = (first, count) => {
      if (!(count > 0)) return
      if (pendingS) flushS()
      if (pendingQ && pendingQ.first + pendingQ.count === first) pendingQ.count += count
      else {
        if (pendingQ) flushQ()
        pendingQ = { first, count }
      }
    }
    const queueS = (first, count) => {
      if (!(count > 0)) return
      if (pendingQ) flushQ()
      if (pendingS && pendingS.first + pendingS.count === first) pendingS.count += count
      else {
        if (pendingS) flushS()
        pendingS = { first, count }
      }
    }
    for (const layer of layers) {
      if (!layer) continue
      const qMax = layer.qMax ?? 0
      const sMax = layer.sMax ?? 0
      const max = Math.max(qMax, sMax)
      const lo = layer.loBand ?? 0
      const hi = Math.min(layer.hiBand ?? max, max, 255)
      if (lo > hi) continue
      for (let b = lo; b <= hi; b++) {
        const qn = bandCount(layer.qCounts, layer.qTotal, b)
        if (qn > 0) queueQ(layer.qFirst ? layer.qFirst[b] : layer.qBase, qn)
        const sn = bandCount(layer.sCounts, layer.sTotal, b)
        if (sn > 0) queueS(layer.sFirst ? layer.sFirst[b] : layer.sBase, sn)
      }
    }
    flushQ()
    flushS()
    pass.end()
  }

  const submitLayers = (view, layers) => {
    const command = device.createCommandEncoder()
    encodeLayers(command, view, layers)
    device.queue.submit([command.finish()])
  }

  const submitPass = (view, layers = []) => submitLayers(view, layers)

  const destroy = () => {
    try { uniforms.destroy?.() } catch {}
    try { storage.destroy?.() } catch {}
    try { clips.destroy?.() } catch {}
    try { strokeStorage?.destroy?.() } catch {}
  }
  return { prepare, encodeLayers, submitLayers, submitPass, destroy }
}
