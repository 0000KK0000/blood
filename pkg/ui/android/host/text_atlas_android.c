// C23 shelf-packed R8 text-run atlas, collision-free run cache, and `TextRun` quad emitter.
#include "text_atlas_android.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../ui_clips.h"

#ifndef UI_RUN_OVERLAY
#define UI_RUN_OVERLAY 0x80u
#endif

#define BLOOD_ATLAS_FACE_SLOTS        7u
#define BLOOD_ATLAS_HASH_CAP          4096u
#define BLOOD_ATLAS_HASH_MASK         (BLOOD_ATLAS_HASH_CAP - 1u)
#define BLOOD_ATLAS_MAX_LOAD          2867u
#define BLOOD_ATLAS_KEY_ARENA_CAP     (1024u * 1024u)
#define BLOOD_ATLAS_METRICS_CAP       32u
#define BLOOD_ATLAS_MEASURE_CAP       256u
#define BLOOD_ATLAS_MEASURE_MASK      (BLOOD_ATLAS_MEASURE_CAP - 1u)
#define BLOOD_ATLAS_MEASURE_KEY_BYTES 64u
#define BLOOD_ATLAS_MAX_RASTER_FAILS  4u
#define BLOOD_ATLAS_BUCKETS           (2u * (UI_MAX_DRAW_BAND + 1u))

static_assert((BLOOD_ATLAS_HASH_CAP & (BLOOD_ATLAS_HASH_CAP - 1u)) == 0u,
              "hash capacity must be a power of two");
static_assert(BLOOD_ATLAS_MAX_LOAD < BLOOD_ATLAS_HASH_CAP,
              "hash max load must leave at least one empty slot");
static_assert((BLOOD_ATLAS_METRICS_CAP & (BLOOD_ATLAS_METRICS_CAP - 1u)) == 0u,
              "metrics cache capacity must be a power of two");
static_assert((BLOOD_ATLAS_MEASURE_CAP & (BLOOD_ATLAS_MEASURE_CAP - 1u)) == 0u,
              "measure cache capacity must be a power of two");
static_assert(BLOOD_ATLAS_MEASURE_KEY_BYTES <= UINT8_MAX,
              "measure cache key length must fit in uint8_t");
static_assert(BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES <= BLOOD_ATLAS_KEY_ARENA_CAP,
              "single key limit must fit within key arena");
static_assert(BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES <= BLOOD_ANDROID_ATLAS_MAX_RUN_BYTES,
              "single key limit must not exceed run byte limit");
static_assert(BLOOD_ANDROID_ATLAS_MAX_DIM <= UINT16_MAX,
              "atlas dimension must fit in uint16_t entry coordinates");

typedef struct AtlasEntry {
    uint64_t hash;
    uint32_t key_off;
    uint32_t key_len;
    int32_t offset_x;
    int32_t baseline_y;
    float advance_dp;
    uint16_t size_milli;
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint8_t face;
    bool used;
} AtlasEntry;

typedef struct MetricsSlot {
    uint16_t size_milli;
    uint8_t face;
    bool valid;
    bool ok;
    float metrics[4];
} MetricsSlot;

typedef struct MeasureSlot {
    uint64_t hash;
    float width_dp;
    uint16_t size_milli;
    uint8_t face;
    uint8_t key_len;
    bool valid;
    uint8_t key[BLOOD_ATLAS_MEASURE_KEY_BYTES];
} MeasureSlot;

typedef enum LookupStatus {
    LOOKUP_OK = 0,
    LOOKUP_FULL = 1,
    LOOKUP_SKIP = 2,
    LOOKUP_TOO_WIDE = 3,
    LOOKUP_RASTER_FAIL = 4,
} LookupStatus;

typedef enum EmitStatus {
    EMIT_OK = 0,
    EMIT_FULL = 1,
    EMIT_STOP = 2,
} EmitStatus;

typedef struct RunEmitCtx {
    BloodAndroidTextAtlas *a;
    BloodAndroidTextQuad *out;
    uint32_t out_cap;
    uint32_t emitted;
    uint32_t base_n;
    uint32_t ov_n;
    float sc;
    float inv_dim;
    uint32_t max_item;
    bool allow_reset;

    // Per-run state initialized before emitting lines for the current `TextRun`.
    uint8_t face_slot;
    uint8_t align_h;
    uint8_t band;
    bool is_ov;
    bool trim_cap;
    uint16_t size_milli;
    float size_pt;
    float rect[4];
    float shift_x;
    float shift_y;
    float loose;
    float base_ox_px;
    float clip_box[4];
    float clip_radii[4];
    float fade_y;
    float fade_clip_y[2];
    float color[4];
    float asc_dp;
    float desc_dp;
    float lead_dp;
    float line_h_dp;
    uint32_t line_idx;
    float base_px;
    bool base_set;
} RunEmitCtx;

struct BloodAndroidTextAtlas {
    uint32_t dim;
    float scale;
    uint32_t scale_bits;
    BloodAndroidTextSource src;

    uint8_t *pixels;
    uint32_t cursor_x;
    uint32_t shelf_y;
    uint32_t shelf_h;
    uint32_t dirty_top;
    uint32_t dirty_bot;
    uint64_t generation;

    AtlasEntry entries[BLOOD_ATLAS_HASH_CAP];
    uint32_t entry_count;
    uint8_t *key_arena;
    uint32_t key_used;
    uint32_t key_cap;

    MetricsSlot metrics[BLOOD_ATLAS_METRICS_CAP];
    MeasureSlot measure_cache[BLOOD_ATLAS_MEASURE_CAP];

    uint32_t *order;
    uint32_t order_cap;
};

static bool dim_valid(uint32_t dim) {
    return dim >= BLOOD_ANDROID_ATLAS_MIN_DIM
        && dim <= BLOOD_ANDROID_ATLAS_MAX_DIM
        && (dim & (dim - 1u)) == 0u;
}

static bool scale_valid(float scale) {
    return isfinite(scale) && scale > 0.0f;
}

static bool rect4_finite(float x, float y, float w, float h) {
    return isfinite(x) && isfinite(y) && isfinite(w) && isfinite(h);
}

static float srgb_u8_to_lin(uint8_t c) {
    float v = (float)c / 255.0f;
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static uint64_t fnv1a_step(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211uLL;
    }
    return h;
}

static uint64_t hash_run_key(uint8_t face, uint16_t size_milli, uint32_t scale_bits,
                             const uint8_t *text, uint32_t byte_len) {
    uint8_t hdr[11];
    hdr[0] = face;
    memcpy(hdr + 1, &size_milli, sizeof(size_milli));
    memcpy(hdr + 3, &scale_bits, sizeof(scale_bits));
    memcpy(hdr + 7, &byte_len, sizeof(byte_len));
    uint64_t h = fnv1a_step(14695981039346656037uLL, hdr, sizeof(hdr));
    h = fnv1a_step(h, text, (size_t)byte_len);
    return h == 0uLL ? 1uLL : h;
}

// Strict RFC 3629 UTF-8 decoder with Unicode Table 3-7 maximal subpart advancement,
// matching `utf8_to_utf16` in `pkg/ui/android/host/text_android.c`. Requires `i < len`.
static uint32_t utf8_next_scalar(const uint8_t *s, uint32_t i, uint32_t len, uint32_t *out_next) {
    uint8_t b0 = s[i];
    if (b0 < 0x80u) {
        *out_next = i + 1u;
        return (uint32_t)b0;
    }
    uint32_t need = 0u;
    uint8_t lo = 0x80u;
    uint8_t hi = 0xBFu;
    uint32_t cp = 0u;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        need = 2u;
        cp = b0 & 0x1Fu;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        need = 3u;
        cp = b0 & 0x0Fu;
        if (b0 == 0xE0u) lo = 0xA0u;
        if (b0 == 0xEDu) hi = 0x9Fu;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        need = 4u;
        cp = b0 & 0x07u;
        if (b0 == 0xF0u) lo = 0x90u;
        if (b0 == 0xF4u) hi = 0x8Fu;
    } else {
        *out_next = i + 1u;
        return 0xFFFDu;
    }
    uint32_t k = 1u;
    for (; k < need && i + k < len; ++k) {
        uint8_t bk = s[i + k];
        uint8_t clo = (k == 1u) ? lo : 0x80u;
        uint8_t chi = (k == 1u) ? hi : 0xBFu;
        if (bk < clo || bk > chi) break;
        cp = (cp << 6u) | (bk & 0x3Fu);
    }
    *out_next = i + k;
    return (k == need) ? cp : 0xFFFDu;
}

static bool is_regional_indicator(uint32_t cp) {
    return cp >= 0x1F1E6u && cp <= 0x1F1FFu;
}

// Non-breaking trailing scalars kept attached to the preceding base: combining marks,
// variation selectors, emoji modifiers, enclosing marks (keycap), ZWJ/ZWNJ, and emoji tags.
static bool is_cluster_extend(uint32_t cp) {
    if (cp < 0x0300u) return false;
    return (cp <= 0x036Fu)
        || (cp >= 0x0591u && cp <= 0x05C7u && cp != 0x05BEu && cp != 0x05C0u
            && cp != 0x05C3u && cp != 0x05C6u)
        || (cp >= 0x0610u && cp <= 0x061Au)
        || (cp >= 0x064Bu && cp <= 0x065Fu)
        || cp == 0x0670u
        || (cp >= 0x0900u && cp <= 0x0903u)
        || (cp >= 0x093Au && cp <= 0x094Fu)
        || (cp >= 0x0951u && cp <= 0x0957u)
        || (cp >= 0x0962u && cp <= 0x0963u)
        || cp == 0x0E31u
        || (cp >= 0x0E34u && cp <= 0x0E3Au)
        || (cp >= 0x0E47u && cp <= 0x0E4Eu)
        || (cp >= 0x1AB0u && cp <= 0x1AFFu)
        || (cp >= 0x1DC0u && cp <= 0x1DFFu)
        || cp == 0x200Cu || cp == 0x200Du
        || (cp >= 0x20D0u && cp <= 0x20FFu)
        || (cp >= 0xFE00u && cp <= 0xFE0Fu)
        || (cp >= 0xFE20u && cp <= 0xFE2Fu)
        || (cp >= 0x1F3FBu && cp <= 0x1F3FFu)
        || (cp >= 0xE0020u && cp <= 0xE007Fu)
        || (cp >= 0xE0100u && cp <= 0xE01EFu);
}

// Advance past one UTF-8 extended grapheme/emoji cluster in `s[i..len)`. Always returns
// `> i` when `i < len`, and never crosses `len`.
static uint32_t utf8_next_cluster(const uint8_t *s, uint32_t i, uint32_t len) {
    if (i >= len) return len;
    uint32_t cur = i;
    uint32_t cp = utf8_next_scalar(s, cur, len, &cur);
    if (cp == 0x0Du && cur < len && s[cur] == 0x0Au) return cur + 1u;
    if (cp == 0x0Au || cp == 0x0Du) return cur;
    bool ri_odd = is_regional_indicator(cp);
    bool saw_zwj = (cp == 0x200Du);
    while (cur < len) {
        uint32_t nxt = cur;
        uint32_t ncp = utf8_next_scalar(s, cur, len, &nxt);
        if (ncp == 0x0Au || ncp == 0x0Du) break;
        if (saw_zwj) {
            cur = nxt;
            saw_zwj = (ncp == 0x200Du);
            ri_odd = false;
            continue;
        }
        if (is_cluster_extend(ncp)) {
            cur = nxt;
            saw_zwj = (ncp == 0x200Du);
            continue;
        }
        if (ri_odd && is_regional_indicator(ncp)) {
            cur = nxt;
            ri_odd = false;
            continue;
        }
        break;
    }
    return cur;
}

static uint32_t advance_clusters(const uint8_t *s, uint32_t pos, uint32_t limit,
                                 uint32_t count, uint32_t *out_steps) {
    uint32_t cur = pos;
    uint32_t steps = 0u;
    while (steps < count && cur < limit) {
        uint32_t nxt = utf8_next_cluster(s, cur, limit);
        if (nxt <= cur) break;
        cur = nxt;
        steps++;
    }
    if (out_steps != NULL) *out_steps = steps;
    return cur;
}

// Clamp `[pos, line_len)` to at most `BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES`, ending on a
// cluster boundary (or a UTF-8 scalar boundary if a single cluster exceeds 64 KiB).
static uint32_t clamp_chunk_end(const uint8_t *s, uint32_t pos, uint32_t line_len) {
    if (line_len - pos <= BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES) return line_len;
    uint32_t cap = pos + BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES;
    if (s[cap - 1u] < 0x80u && s[cap] < 0x80u && !(s[cap - 1u] == 0x0Du && s[cap] == 0x0Au)) {
        return cap;
    }
    uint32_t back = 0u;
    while (cap > pos + 1u && back < 3u && (s[cap] & 0xC0u) == 0x80u) {
        cap--;
        back++;
    }
    uint32_t cur = pos;
    for (;;) {
        uint32_t nxt = utf8_next_cluster(s, cur, line_len);
        if (nxt > cap) return (cur > pos) ? cur : cap;
        if (nxt >= cap) return nxt;
        cur = nxt;
    }
}

// Return a cluster boundary in `[first_end, cand_end)` close to `hint`. Requires
// `start < first_end < cand_end`.
static uint32_t cluster_boundary_lt(const uint8_t *s, uint32_t start, uint32_t first_end,
                                    uint32_t cand_end, uint32_t hint) {
    uint32_t cur = start;
    for (;;) {
        uint32_t nxt = utf8_next_cluster(s, cur, cand_end);
        if (nxt >= cand_end) return (cur >= first_end) ? cur : first_end;
        if (cur >= first_end && nxt > hint) return cur;
        cur = nxt;
    }
}

static bool shelf_alloc(BloodAndroidTextAtlas *a, uint32_t w, uint32_t h,
                        uint32_t *out_x, uint32_t *out_y) {
    uint32_t limit = a->dim - 1u; // Reserve 1 px zero-alpha outer border on all 4 sides.
    uint32_t max_item = a->dim - 2u;
    if (w == 0u || h == 0u || w > max_item || h > max_item) return false;

    uint32_t cur_x = a->cursor_x;
    uint32_t row_y = a->shelf_y;
    uint32_t row_h = a->shelf_h;
    if (w > limit - cur_x) {
        uint32_t step = row_h + (row_h > 0u ? 1u : 0u);
        if (step > limit - row_y) return false;
        row_y += step;
        cur_x = 1u;
        row_h = 0u;
    }
    if (h > limit - row_y) return false;

    // Commit only after both dimensions fit so a failed probe never wastes the current shelf.
    a->cursor_x = (w < limit - cur_x) ? (cur_x + w + 1u) : limit;
    a->shelf_y = row_y;
    a->shelf_h = (h > row_h) ? h : row_h;
    if (row_y < a->dirty_top) a->dirty_top = row_y;
    if (row_y + h > a->dirty_bot) a->dirty_bot = row_y + h;
    *out_x = cur_x;
    *out_y = row_y;
    return true;
}

static AtlasEntry *atlas_find_entry(BloodAndroidTextAtlas *a, uint8_t face, uint16_t size_milli,
                                    const uint8_t *text, uint32_t byte_len,
                                    uint64_t *out_hash, AtlasEntry **out_empty) {
    uint64_t h = hash_run_key(face, size_milli, a->scale_bits, text, byte_len);
    uint32_t idx = (uint32_t)h & BLOOD_ATLAS_HASH_MASK;
    if (out_hash != NULL) *out_hash = h;
    if (out_empty != NULL) *out_empty = NULL;

    for (uint32_t probe = 0u; probe < BLOOD_ATLAS_HASH_CAP; ++probe) {
        AtlasEntry *e = &a->entries[(idx + probe) & BLOOD_ATLAS_HASH_MASK];
        if (!e->used) {
            if (out_empty != NULL) *out_empty = e;
            return NULL;
        }
        if (e->hash == h
            && e->face == face
            && e->size_milli == size_milli
            && e->key_len == byte_len
            && memcmp(a->key_arena + e->key_off, text, (size_t)byte_len) == 0) {
            return e;
        }
    }
    return NULL;
}

static LookupStatus atlas_get_or_insert(BloodAndroidTextAtlas *a, uint8_t face, uint16_t size_milli,
                                        const uint8_t *text, uint32_t byte_len,
                                        const AtlasEntry **out_entry, uint32_t *out_bmp_w) {
    if (out_bmp_w != NULL) *out_bmp_w = 0u;
    if (byte_len == 0u || byte_len > BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES) return LOOKUP_SKIP;

    uint64_t h = 0uLL;
    AtlasEntry *empty = NULL;
    AtlasEntry *hit = atlas_find_entry(a, face, size_milli, text, byte_len, &h, &empty);
    if (hit != NULL) {
        *out_entry = hit;
        return LOOKUP_OK;
    }

    BloodAndroidTextBitmap bmp;
    memset(&bmp, 0, sizeof(bmp));
    float size_pt = (float)size_milli / 16.0f;
    if (!a->src.rasterize(a->src.ctx, text, (uint64_t)byte_len, size_pt,
                          (uint32_t)face, a->scale, &bmp)) {
        return LOOKUP_RASTER_FAIL;
    }

    uint32_t max_item = a->dim - 2u;
    if (bmp.width == 0u || bmp.height == 0u || bmp.alpha == NULL
        || !isfinite(bmp.advance_dp) || bmp.advance_dp < 0.0f
        || bmp.height > max_item) {
        a->src.free_bitmap(&bmp);
        return LOOKUP_SKIP;
    }
    if (bmp.width > max_item) {
        if (out_bmp_w != NULL) *out_bmp_w = bmp.width;
        a->src.free_bitmap(&bmp);
        return LOOKUP_TOO_WIDE;
    }

    if (empty == NULL
        || a->entry_count >= BLOOD_ATLAS_MAX_LOAD
        || byte_len > a->key_cap - a->key_used) {
        a->src.free_bitmap(&bmp);
        return LOOKUP_FULL;
    }

    uint32_t ax = 0u;
    uint32_t ay = 0u;
    if (!shelf_alloc(a, bmp.width, bmp.height, &ax, &ay)) {
        a->src.free_bitmap(&bmp);
        return LOOKUP_FULL;
    }

    for (uint32_t row = 0u; row < bmp.height; ++row) {
        memcpy(a->pixels + (size_t)(ay + row) * (size_t)a->dim + (size_t)ax,
               bmp.alpha + (size_t)row * (size_t)bmp.width,
               (size_t)bmp.width);
    }

    uint32_t key_off = a->key_used;
    memcpy(a->key_arena + key_off, text, (size_t)byte_len);
    a->key_used = key_off + byte_len;

    *empty = (AtlasEntry){
        .hash = h, .key_off = key_off, .key_len = byte_len,
        .offset_x = bmp.offset_x, .baseline_y = bmp.baseline_y, .advance_dp = bmp.advance_dp,
        .size_milli = size_milli,
        .x = (uint16_t)ax, .y = (uint16_t)ay, .w = (uint16_t)bmp.width, .h = (uint16_t)bmp.height,
        .face = face, .used = true,
    };
    a->entry_count++;

    a->src.free_bitmap(&bmp);
    *out_entry = empty;
    return LOOKUP_OK;
}

static bool atlas_measure(BloodAndroidTextAtlas *a, uint8_t face, uint16_t size_milli,
                          const uint8_t *text, uint32_t byte_len, float *out_dp) {
    if (byte_len == 0u) {
        *out_dp = 0.0f;
        return true;
    }
    if (byte_len > BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES) return false;

    uint64_t h = 0uLL;
    if (byte_len <= BLOOD_ATLAS_MEASURE_KEY_BYTES) {
        h = hash_run_key(face, size_milli, a->scale_bits, text, byte_len);
        const MeasureSlot *ms = &a->measure_cache[(uint32_t)h & BLOOD_ATLAS_MEASURE_MASK];
        if (ms->valid && ms->hash == h && ms->face == face
            && ms->size_milli == size_milli && ms->key_len == byte_len
            && memcmp(ms->key, text, (size_t)byte_len) == 0) {
            *out_dp = ms->width_dp;
            return true;
        }
    }

    const AtlasEntry *hit = atlas_find_entry(a, face, size_milli, text, byte_len, &h, NULL);
    if (hit != NULL) {
        *out_dp = hit->advance_dp;
        return true;
    }

    float size_pt = (float)size_milli / 16.0f;
    float w_dp = 0.0f;
    if (a->src.measure != NULL) {
        w_dp = a->src.measure(a->src.ctx, text, (uint64_t)byte_len, size_pt, (uint32_t)face);
        if (!isfinite(w_dp) || w_dp < 0.0f) return false;
    } else {
        BloodAndroidTextBitmap bmp;
        memset(&bmp, 0, sizeof(bmp));
        if (!a->src.rasterize(a->src.ctx, text, (uint64_t)byte_len, size_pt,
                              (uint32_t)face, a->scale, &bmp)) {
            return false;
        }
        w_dp = bmp.advance_dp;
        a->src.free_bitmap(&bmp);
        if (!isfinite(w_dp) || w_dp < 0.0f) return false;
    }

    if (byte_len <= BLOOD_ATLAS_MEASURE_KEY_BYTES) {
        MeasureSlot *dst = &a->measure_cache[(uint32_t)h & BLOOD_ATLAS_MEASURE_MASK];
        dst->hash = h;
        dst->width_dp = w_dp;
        dst->size_milli = size_milli;
        dst->face = face;
        dst->key_len = (uint8_t)byte_len;
        dst->valid = true;
        memcpy(dst->key, text, (size_t)byte_len);
    }
    *out_dp = w_dp;
    return true;
}

static bool atlas_font_metrics(BloodAndroidTextAtlas *a, uint8_t face, uint16_t size_milli,
                               float out[4]) {
    if (a->src.font_metrics == NULL) return false;
    uint32_t slot = (((uint32_t)face * 31u) ^ (uint32_t)size_milli) & (BLOOD_ATLAS_METRICS_CAP - 1u);
    MetricsSlot *ms = &a->metrics[slot];
    if (ms->valid && ms->face == face && ms->size_milli == size_milli) {
        if (!ms->ok) return false;
        memcpy(out, ms->metrics, sizeof(ms->metrics));
        return true;
    }

    float m[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float size_pt = (float)size_milli / 16.0f;
    bool ok = a->src.font_metrics(a->src.ctx, size_pt, (uint32_t)face, m)
        && isfinite(m[0]) && m[0] > 0.0f
        && isfinite(m[1]) && m[1] >= 0.0f
        && isfinite(m[2]) && m[2] >= 0.0f
        && isfinite(m[3]) && m[3] >= 0.0f;

    ms->size_milli = size_milli;
    ms->face = face;
    ms->valid = true;
    ms->ok = ok;
    if (ok) {
        memcpy(ms->metrics, m, sizeof(m));
        memcpy(out, m, sizeof(m));
    } else {
        memset(ms->metrics, 0, sizeof(ms->metrics));
    }
    return ok;
}

// Find the largest cluster boundary in `[start, cap_end]` whose measured advance fits
// within `lim_dp` (always advancing by at least one cluster when `start < cap_end`).
static uint32_t find_fit_cluster_end(BloodAndroidTextAtlas *a, uint8_t face, uint16_t size_milli,
                                     const uint8_t *s, uint32_t start, uint32_t cap_end,
                                     float lim_dp, float *out_w) {
    uint32_t first_end = utf8_next_cluster(s, start, cap_end);
    float first_w = 0.0f;
    bool first_ok = atlas_measure(a, face, size_milli, s + start, first_end - start, &first_w);
    if (!first_ok || first_w > lim_dp || first_end >= cap_end) {
        if (out_w != NULL) *out_w = first_ok ? first_w : 0.0f;
        return first_end;
    }

    uint32_t lo_end = first_end;
    float lo_w = first_w;
    uint32_t hi_end = lo_end;
    uint32_t hi_steps = 0u;
    uint32_t step = 1u;
    bool found_hi = false;

    while (lo_end < cap_end) {
        uint32_t steps = 0u;
        uint32_t probe_end = advance_clusters(s, lo_end, cap_end, step, &steps);
        if (steps == 0u || probe_end <= lo_end) break;
        float probe_w = 0.0f;
        bool probe_ok = atlas_measure(a, face, size_milli, s + start, probe_end - start, &probe_w);
        if (probe_ok && probe_w <= lim_dp) {
            lo_end = probe_end;
            lo_w = probe_w;
            step = (step > UINT32_MAX / 2u) ? UINT32_MAX : (step * 2u);
        } else {
            hi_end = probe_end;
            hi_steps = steps;
            found_hi = true;
            break;
        }
    }

    uint32_t best_end = lo_end;
    float best_w = lo_w;
    if (found_hi && hi_steps > 1u) {
        uint32_t lo_c = 0u;
        uint32_t hi_c = hi_steps;
        while (lo_c + 1u < hi_c) {
            uint32_t mid_c = lo_c + (hi_c - lo_c) / 2u;
            uint32_t mid_end = advance_clusters(s, lo_end, hi_end, mid_c, NULL);
            float mid_w = 0.0f;
            bool mid_ok = atlas_measure(a, face, size_milli, s + start, mid_end - start, &mid_w);
            if (mid_ok && mid_w <= lim_dp) {
                lo_c = mid_c;
                best_end = mid_end;
                best_w = mid_w;
            } else {
                hi_c = mid_c;
            }
        }
    }
    if (out_w != NULL) *out_w = best_w;
    return best_end;
}

static float snap_ox_px(float rest_dp, float sc, float shift_x, float loose) {
    float rest_px = rest_dp * sc;
    float snapped = floorf(rest_px);
    return snapped + shift_x * sc + loose * (rest_px - snapped);
}

static float snap_base_px(float rest_px, float sc, float shift_y, float loose) {
    float snapped = roundf(rest_px);
    return snapped + shift_y * sc + loose * (rest_px - snapped);
}

// Emit one horizontal line `line[0..line_len)`, splitting it into contiguous chunks on
// UTF-8 cluster boundaries whenever it exceeds `dim - 2` px or `MAX_KEY_BYTES`.
static EmitStatus emit_line_chunks(RunEmitCtx *ctx, const uint8_t *line, uint32_t line_len) {
    if (line_len == 0u) return EMIT_OK;
    if (ctx->emitted >= ctx->out_cap) return EMIT_STOP;

    float sc = ctx->sc;
    float rw = ctx->rect[2];
    float rh = ctx->rect[3];
    uint32_t max_item = ctx->max_item;
    float max_chunk_dp = (float)max_item / sc;
    double em_px = (double)ctx->size_pt * (double)sc;

    uint32_t line_quad_start = ctx->emitted;
    bool aligned_inline = false;
    float pen_dp = 0.0f;
    uint32_t pos = 0u;
    uint32_t single_raster_fails = 0u;

    while (pos < line_len && ctx->emitted < ctx->out_cap) {
        uint32_t max_end = clamp_chunk_end(line, pos, line_len);
        uint32_t first_end = utf8_next_cluster(line, pos, max_end);
        if (first_end <= pos) break;

        uint32_t cand_end = max_end;
        bool is_cached = atlas_find_entry(
            ctx->a, ctx->face_slot, ctx->size_milli, line + pos, cand_end - pos, NULL, NULL) != NULL;
        if (!is_cached && ctx->a->src.measure != NULL
            && (double)(cand_end - pos) * em_px * 1.5 > (double)max_item) {
            float est_w = 0.0f;
            bool est_ok = atlas_measure(
                ctx->a, ctx->face_slot, ctx->size_milli, line + pos, cand_end - pos, &est_w);
            if (est_ok && est_w > max_chunk_dp) {
                cand_end = find_fit_cluster_end(
                    ctx->a, ctx->face_slot, ctx->size_milli, line, pos, cand_end, max_chunk_dp, NULL);
            }
        }

        uint32_t shrink_tries = 0u;
        for (;;) {
            const AtlasEntry *entry = NULL;
            uint32_t bmp_w = 0u;
            LookupStatus st = atlas_get_or_insert(
                ctx->a, ctx->face_slot, ctx->size_milli, line + pos, cand_end - pos,
                &entry, &bmp_w);

            if (st == LOOKUP_OK) {
                if (!ctx->base_set) {
                    float asc_dp = (float)entry->baseline_y / sc;
                    float desc_dp = (float)((int64_t)entry->h - (int64_t)entry->baseline_y) / sc;
                    float rest_b = ctx->rect[1] * sc + (rh * sc + (asc_dp - desc_dp) * sc) * 0.5f;
                    ctx->base_px = snap_base_px(rest_b, sc, ctx->shift_y, ctx->loose);
                    ctx->base_set = true;
                }

                bool single_direct = (pos == 0u && cand_end == line_len
                    && ctx->emitted == line_quad_start);
                float qx;
                if (single_direct && (ctx->align_h == 1u || ctx->align_h == 2u)
                    && entry->advance_dp < rw) {
                    float dx_dp = (ctx->align_h == 1u)
                        ? (rw - entry->advance_dp) * 0.5f : (rw - entry->advance_dp);
                    float a_ox = snap_ox_px(ctx->rect[0] + dx_dp, sc, ctx->shift_x, ctx->loose);
                    qx = (a_ox + (float)entry->offset_x) / sc;
                    aligned_inline = true;
                } else if (pen_dp == 0.0f) {
                    qx = (ctx->base_ox_px + (float)entry->offset_x) / sc;
                } else {
                    float pen_px = pen_dp * sc;
                    float snap_pen = roundf(pen_px);
                    float adj_pen = snap_pen + ctx->loose * (pen_px - snap_pen);
                    qx = (ctx->base_ox_px + adj_pen + (float)entry->offset_x) / sc;
                }
                float qy = (ctx->base_px - (float)entry->baseline_y) / sc;
                float qw = (float)entry->w / sc;
                float qh = (float)entry->h / sc;

                if (rect4_finite(qx, qy, qw, qh)) {
                    ctx->out[ctx->emitted++] = (BloodAndroidTextQuad){
                        .rect = { qx, qy, qw, qh },
                        .uv = {
                            (float)entry->x * ctx->inv_dim,
                            (float)entry->y * ctx->inv_dim,
                            (float)((uint32_t)entry->x + (uint32_t)entry->w) * ctx->inv_dim,
                            (float)((uint32_t)entry->y + (uint32_t)entry->h) * ctx->inv_dim,
                        },
                        .color = { ctx->color[0], ctx->color[1], ctx->color[2], ctx->color[3] },
                        .clip = { ctx->clip_box[0], ctx->clip_box[1], ctx->clip_box[2], ctx->clip_box[3] },
                        .clip_radii = { ctx->clip_radii[0], ctx->clip_radii[1], ctx->clip_radii[2], ctx->clip_radii[3] },
                        .fade_y = ctx->fade_y,
                        .fade_clip_y = { ctx->fade_clip_y[0], ctx->fade_clip_y[1] },
                        .overlay = ctx->is_ov ? 1u : 0u,
                        .band = ctx->band,
                        .pad = { 0u, 0u },
                    };
                    if (ctx->is_ov) ctx->ov_n++;
                    else ctx->base_n++;
                }

                pen_dp += entry->advance_dp;
                pos = cand_end;
                break;
            }

            if (st == LOOKUP_FULL) {
                if (ctx->allow_reset) return EMIT_FULL;
                float skip_w = 0.0f;
                if (ctx->a->src.measure != NULL
                    && atlas_measure(ctx->a, ctx->face_slot, ctx->size_milli,
                                     line + pos, cand_end - pos, &skip_w)) {
                    pen_dp += skip_w;
                }
                pos = cand_end;
                break;
            }

            if (st == LOOKUP_SKIP) {
                pos = cand_end;
                break;
            }

            // `LOOKUP_TOO_WIDE` or `LOOKUP_RASTER_FAIL`: bisect strictly smaller on a
            // cluster boundary until the chunk fits or a single cluster remains.
            if (cand_end <= first_end) {
                if (st == LOOKUP_RASTER_FAIL) {
                    single_raster_fails++;
                    if (single_raster_fails >= BLOOD_ATLAS_MAX_RASTER_FAILS) return EMIT_OK;
                }
                float skip_w = 0.0f;
                if (ctx->a->src.measure != NULL
                    && atlas_measure(ctx->a, ctx->face_slot, ctx->size_milli,
                                     line + pos, first_end - pos, &skip_w)) {
                    pen_dp += skip_w;
                }
                pos = first_end;
                break;
            }

            uint32_t cur_len = cand_end - pos;
            uint32_t target_len = cur_len / 2u;
            if (st == LOOKUP_TOO_WIDE && bmp_w > max_item && shrink_tries == 0u) {
                uint32_t prop = (uint32_t)(((uint64_t)cur_len * (uint64_t)max_item) / (uint64_t)bmp_w);
                if (prop > 0u && prop < cur_len) target_len = prop;
            }
            if (target_len == 0u) target_len = 1u;
            cand_end = cluster_boundary_lt(line, pos, first_end, cand_end, pos + target_len);
            shrink_tries++;
        }
    }

    if (!aligned_inline && pos == line_len
        && (ctx->align_h == 1u || ctx->align_h == 2u)
        && ctx->emitted > line_quad_start
        && isfinite(pen_dp) && pen_dp < rw) {
        float dx_dp = (ctx->align_h == 1u) ? (rw - pen_dp) * 0.5f : (rw - pen_dp);
        float a_ox = snap_ox_px(ctx->rect[0] + dx_dp, sc, ctx->shift_x, ctx->loose);
        float delta_dp = (a_ox - ctx->base_ox_px) / sc;
        if (isfinite(delta_dp) && delta_dp != 0.0f) {
            for (uint32_t q = line_quad_start; q < ctx->emitted; ++q) {
                float nx = ctx->out[q].rect[0] + delta_dp;
                if (isfinite(nx)) ctx->out[q].rect[0] = nx;
            }
        }
    }

    return (ctx->emitted >= ctx->out_cap && pos < line_len) ? EMIT_STOP : EMIT_OK;
}

typedef struct WrapState {
    RunEmitCtx *ctx;
    const uint8_t *p;
    float lim;
    float space_w;
    uint32_t line_start;
    uint32_t line_end;
    uint32_t spaces;
    float cur_w;
} WrapState;

static EmitStatus emit_wrapped_line(RunEmitCtx *ctx, const uint8_t *p, uint32_t s0, uint32_t s1) {
    if (ctx->emitted >= ctx->out_cap) return EMIT_STOP;
    double next_bot_px = (double)(ctx->line_idx + 1u) * (double)ctx->line_h_dp * (double)ctx->sc;
    if (next_bot_px > (double)ctx->rect[3] * (double)ctx->sc + 0.5) return EMIT_STOP;

    float shifted_top = ctx->rect[1] + (float)ctx->line_idx * ctx->line_h_dp + ctx->shift_y;
    float shifted_bot = shifted_top + ctx->line_h_dp;
    if (!isfinite(shifted_top) || !isfinite(shifted_bot)) return EMIT_STOP;
    if (shifted_top - ctx->line_h_dp > ctx->clip_box[1] + ctx->clip_box[3]) return EMIT_STOP;

    uint32_t idx = ctx->line_idx;
    ctx->line_idx++;

    if (s1 <= s0) return EMIT_OK;
    if (shifted_bot + ctx->line_h_dp < ctx->clip_box[1]) return EMIT_OK;

    bool any_non_space = false;
    for (uint32_t j = s0; j < s1; ++j) {
        if (p[j] != ' ') {
            any_non_space = true;
            break;
        }
    }
    if (!any_non_space) return EMIT_OK;

    double rest_base_dp = (double)ctx->rect[1] + (double)idx * (double)ctx->line_h_dp
        + (double)ctx->lead_dp * 0.5 + (double)ctx->asc_dp;
    float rest_base_px = (float)(rest_base_dp * (double)ctx->sc);
    ctx->base_px = snap_base_px(rest_base_px, ctx->sc, ctx->shift_y, ctx->loose);
    if (!isfinite(ctx->base_px)) return EMIT_OK;
    ctx->base_set = true;

    return emit_line_chunks(ctx, p + s0, s1 - s0);
}

// Mirrors `host_break_spaces` in `pkg/ui/host/text.blood`, preserving exact line-break
// byte offsets so rendered line counts match layout's `HostText.wrap`.
static EmitStatus wrap_break_spaces(WrapState *ws, float tail_w) {
    if (ws->spaces == 0u) return EMIT_OK;
    float gap = ws->space_w * (float)ws->spaces;
    if (!(ws->cur_w + gap + tail_w > ws->lim)) {
        ws->line_end += ws->spaces;
        ws->cur_w += gap;
        ws->spaces = 0u;
        return EMIT_OK;
    }
    if (!(ws->lim > 0.0f)) {
        if (ws->cur_w > 0.0f) {
            EmitStatus es = emit_wrapped_line(ws->ctx, ws->p, ws->line_start, ws->line_end);
            if (es != EMIT_OK) return es;
        }
        uint32_t after = ws->line_end + ws->spaces;
        ws->line_start = after;
        ws->line_end = after;
        ws->spaces = 0u;
        ws->cur_w = 0.0f;
        return EMIT_OK;
    }

    uint32_t rem = ws->spaces;
    uint32_t sp_pos = ws->line_end;
    while (rem > 0u) {
        uint32_t fit_sp = rem;
        if (ws->space_w > 0.0f) {
            float room = ws->lim > ws->cur_w ? (ws->lim - ws->cur_w) : 0.0f;
            if (room < ws->space_w * (float)rem) {
                float ratio = room / ws->space_w;
                if (!isfinite(ratio) || ratio <= 0.0f) fit_sp = 0u;
                else if (ratio >= (float)rem) fit_sp = rem;
                else fit_sp = (uint32_t)ratio;
            }
        }
        uint32_t emit_end = (fit_sp > 0u) ? (sp_pos + (fit_sp - 1u)) : sp_pos;
        uint32_t consume = (fit_sp > 0u) ? fit_sp : 1u;
        EmitStatus es = emit_wrapped_line(ws->ctx, ws->p, ws->line_start, emit_end);
        if (es != EMIT_OK) return es;
        sp_pos += consume;
        rem -= consume;
        ws->line_start = sp_pos;
        ws->line_end = sp_pos;
        ws->cur_w = 0.0f;
        if (rem == 0u || !(ws->space_w * (float)rem + tail_w > ws->lim)) break;
    }
    ws->spaces = 0u;
    ws->line_end = sp_pos + rem;
    ws->cur_w = ws->space_w * (float)rem;
    return EMIT_OK;
}

// Mirrors `host_place_word` in `pkg/ui/host/text.blood`.
static EmitStatus wrap_place_word(WrapState *ws, uint32_t w0, uint32_t w1) {
    if (w1 <= w0) return EMIT_OK;
    RunEmitCtx *ctx = ws->ctx;
    uint32_t wlen = w1 - w0;
    float ww = 0.0f;
    bool word_ok = (wlen <= BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES)
        && atlas_measure(ctx->a, ctx->face_slot, ctx->size_milli, ws->p + w0, wlen, &ww);
    float tail_w = word_ok ? ww : INFINITY;

    EmitStatus es = wrap_break_spaces(ws, tail_w);
    if (es != EMIT_OK) return es;

    if (ws->cur_w > 0.0f) {
        ws->line_end = w1;
        ws->cur_w += ww;
        return EMIT_OK;
    }
    if (!(ws->lim > 0.0f) || (word_ok && ww <= ws->lim)) {
        ws->line_end = w1;
        ws->cur_w = word_ok ? ww : 0.0f;
        return EMIT_OK;
    }

    if (ws->line_end > ws->line_start) {
        es = emit_wrapped_line(ctx, ws->p, ws->line_start, ws->line_end);
        if (es != EMIT_OK) return es;
    }

    uint32_t seg0 = w0;
    while (seg0 < w1) {
        uint32_t cap_end = clamp_chunk_end(ws->p, seg0, w1);
        float seg_w = 0.0f;
        uint32_t best = find_fit_cluster_end(
            ctx->a, ctx->face_slot, ctx->size_milli, ws->p, seg0, cap_end, ws->lim, &seg_w);
        if (best <= seg0) break;
        if (best < w1) {
            es = emit_wrapped_line(ctx, ws->p, seg0, best);
            if (es != EMIT_OK) return es;
            seg0 = best;
            ws->line_start = seg0;
            ws->line_end = seg0;
            ws->cur_w = 0.0f;
        } else {
            ws->line_start = seg0;
            ws->line_end = w1;
            ws->cur_w = seg_w;
            break;
        }
    }
    return EMIT_OK;
}

static EmitStatus emit_wrapped_run(RunEmitCtx *ctx, const uint8_t *s, uint32_t len) {
    bool have_space_w = false;
    float space_w = 0.0f;
    float lim = ctx->rect[2];

    uint32_t p0 = 0u;
    while (p0 <= len) {
        uint32_t p1 = p0;
        while (p1 < len && s[p1] != '\n') p1++;
        const uint8_t *p = s + p0;
        uint32_t plen = p1 - p0;

        EmitStatus es = EMIT_OK;
        if (plen == 0u) {
            es = emit_wrapped_line(ctx, p, 0u, 0u);
        } else {
            bool fast_fit = false;
            if (plen <= BLOOD_ANDROID_ATLAS_MAX_KEY_BYTES) {
                const AtlasEntry *hit = atlas_find_entry(
                    ctx->a, ctx->face_slot, ctx->size_milli, p, plen, NULL, NULL);
                if (hit != NULL && hit->advance_dp <= lim) {
                    fast_fit = true;
                } else if (ctx->a->src.measure != NULL) {
                    float pw = 0.0f;
                    if (atlas_measure(ctx->a, ctx->face_slot, ctx->size_milli, p, plen, &pw)
                        && pw <= lim) {
                        fast_fit = true;
                    }
                }
            }

            if (fast_fit) {
                es = emit_wrapped_line(ctx, p, 0u, plen);
            } else {
                if (!have_space_w) {
                    for (uint32_t j = 0u; j < plen; ++j) {
                        if (p[j] == ' ') {
                            const uint8_t sp = ' ';
                            (void)atlas_measure(
                                ctx->a, ctx->face_slot, ctx->size_milli, &sp, 1u, &space_w);
                            have_space_w = true;
                            break;
                        }
                    }
                }
                WrapState ws = {
                    .ctx = ctx,
                    .p = p,
                    .lim = lim,
                    .space_w = space_w,
                    .line_start = 0u,
                    .line_end = 0u,
                    .spaces = 0u,
                    .cur_w = 0.0f,
                };
                uint32_t w0 = 0u;
                for (uint32_t j = 0u; j < plen && es == EMIT_OK; ++j) {
                    if (p[j] == ' ') {
                        es = wrap_place_word(&ws, w0, j);
                        ws.spaces++;
                        w0 = j + 1u;
                    }
                }
                if (es == EMIT_OK) es = wrap_place_word(&ws, w0, plen);
                if (es == EMIT_OK) es = wrap_break_spaces(&ws, 0.0f);
                if (es == EMIT_OK) es = emit_wrapped_line(ctx, p, ws.line_start, ws.line_end);
            }
        }

        if (es != EMIT_OK) return es;
        if (p1 >= len) break;
        p0 = p1 + 1u;
    }
    return EMIT_OK;
}

static bool ensure_order_cap(BloodAndroidTextAtlas *a, uint32_t need) {
    if (need <= a->order_cap) return true;
    uint32_t cap = a->order_cap == 0u ? 256u : a->order_cap;
    while (cap < need) {
        cap = (cap >= BLOOD_ANDROID_ATLAS_MAX_RUNS / 2u) ? BLOOD_ANDROID_ATLAS_MAX_RUNS : (cap * 2u);
    }
    uint32_t *buf = (uint32_t *)realloc(a->order, (size_t)cap * sizeof(uint32_t));
    if (buf == NULL) return false;
    a->order = buf;
    a->order_cap = cap;
    return true;
}

static void sort_runs_by_layer_band(const TextRun *runs, uint32_t scan_n, uint32_t *order) {
    uint32_t counts[BLOOD_ATLAS_BUCKETS];
    memset(counts, 0, sizeof(counts));
    for (uint32_t i = 0u; i < scan_n; ++i) {
        uint32_t ov = (runs[i].align & UI_RUN_OVERLAY) != 0u ? 1u : 0u;
        counts[(ov << 8u) | ui_run_band(&runs[i])]++;
    }
    uint32_t acc = 0u;
    for (uint32_t b = 0u; b < BLOOD_ATLAS_BUCKETS; ++b) {
        uint32_t c = counts[b];
        counts[b] = acc;
        acc += c;
    }
    for (uint32_t i = 0u; i < scan_n; ++i) {
        uint32_t ov = (runs[i].align & UI_RUN_OVERLAY) != 0u ? 1u : 0u;
        order[counts[(ov << 8u) | ui_run_band(&runs[i])]++] = i;
    }
}

static bool resolve_run_clip(const TextRun *tr, const ClipRect *clips, uint32_t fb_cn,
                             float rx, float ry, float rw, float rh,
                             float out_clip[4], float out_radii[4],
                             float *out_fade_y, float out_fade_y_bounds[2]) {
    *out_fade_y = 0.0f;
    out_fade_y_bounds[0] = 0.0f;
    out_fade_y_bounds[1] = 0.0f;

    bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
    bool banded = (tr->align & (UI_RUN_BANDED | UI_RUN_CLIP_INDEX))
        == (UI_RUN_BANDED | UI_RUN_CLIP_INDEX);

    ClipRect resolved;
    resolved.rect = (blood_f32x4){ rx, ry, rw, rh };
    resolved.radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    ClipRect parent = resolved;
    bool has_parent = false;
    float parent_y = 0.0f;
    float parent_h = 0.0f;

    if (clip_indexed) {
        uint32_t ref_ix = 0u;
        memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
        if (!(banded && ref_ix == UI_NO_CLIP)) {
            if (clips == NULL || ref_ix >= fb_cn) return false;
            float rrect[4];
            memcpy(rrect, &clips[ref_ix].rect, sizeof(rrect));
            if (!rect4_finite(rrect[0], rrect[1], rrect[2], rrect[3])) return false;
            parent = clips[ref_ix];
            if (rrect[0] != 0.0f || rrect[1] != 0.0f || rrect[2] != 0.0f || rrect[3] != 0.0f) {
                has_parent = rrect[2] > 0.0f && rrect[3] > 0.0f;
                parent_y = rrect[1];
                parent_h = rrect[3];
            }
            resolved = ui_clip_intersect_aabb(parent, rx, ry, rw, rh);
        }
    } else {
        float ic[4];
        memcpy(ic, &tr->clip, sizeof(ic));
        if (ic[0] != 0.0f || ic[1] != 0.0f || ic[2] != 0.0f || ic[3] != 0.0f) {
            if (!rect4_finite(ic[0], ic[1], ic[2], ic[3])) return false;
            parent.rect = (blood_f32x4){ ic[0], ic[1], ic[2], ic[3] };
            parent.radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
            has_parent = ic[2] > 0.0f && ic[3] > 0.0f;
            parent_y = ic[1];
            parent_h = ic[3];
            resolved = ui_clip_intersect_aabb(parent, rx, ry, rw, rh);
        }
    }

    memcpy(out_clip, &resolved.rect, sizeof(float) * 4u);
    memcpy(out_radii, &resolved.radii, sizeof(float) * 4u);
    if (!rect4_finite(out_clip[0], out_clip[1], out_clip[2], out_clip[3])
        || !(out_clip[2] > 0.0f) || !(out_clip[3] > 0.0f)) {
        return false;
    }

    // Preserve original parent vertical clip bounds for feathering (matches `text_linux.c`).
    if (isfinite(tr->fade_y) && tr->fade_y > 0.0f && has_parent) {
        *out_fade_y = fminf(tr->fade_y, 255.0f);
        out_fade_y_bounds[0] = parent_y;
        out_fade_y_bounds[1] = parent_h;
        ClipRect faded = clip_indexed
            ? ui_clip_intersect_aabb(parent, out_clip[0], parent_y, out_clip[2], parent_h)
            : (ClipRect){
                .rect = { out_clip[0], parent_y, out_clip[2], parent_h },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        memcpy(out_clip, &faded.rect, sizeof(float) * 4u);
        memcpy(out_radii, &faded.radii, sizeof(float) * 4u);
    }
    return true;
}

BloodAndroidTextAtlas *blood_android_text_atlas_create(uint32_t dim, float scale,
                                                       const BloodAndroidTextSource *src) {
    if (dim == 0u) dim = BLOOD_ANDROID_ATLAS_DEFAULT_DIM;
    if (!dim_valid(dim) || !scale_valid(scale)
        || src == NULL || src->rasterize == NULL || src->free_bitmap == NULL) {
        return NULL;
    }

    BloodAndroidTextAtlas *a = (BloodAndroidTextAtlas *)calloc(1u, sizeof(*a));
    if (a == NULL) return NULL;

    a->pixels = (uint8_t *)calloc((size_t)dim * (size_t)dim, 1u);
    a->key_arena = (uint8_t *)malloc(BLOOD_ATLAS_KEY_ARENA_CAP);
    if (a->pixels == NULL || a->key_arena == NULL) {
        blood_android_text_atlas_destroy(a);
        return NULL;
    }

    a->dim = dim;
    a->scale = scale;
    memcpy(&a->scale_bits, &scale, sizeof(a->scale_bits));
    a->src = *src;
    a->cursor_x = 1u;
    a->shelf_y = 1u;
    a->key_cap = BLOOD_ATLAS_KEY_ARENA_CAP;
    a->dirty_top = 0u;
    a->dirty_bot = dim;
    a->generation = 1uLL;
    return a;
}

void blood_android_text_atlas_destroy(BloodAndroidTextAtlas *a) {
    if (a == NULL) return;
    free(a->pixels);
    free(a->key_arena);
    free(a->order);
    free(a);
}

void blood_android_text_atlas_clear(BloodAndroidTextAtlas *a) {
    if (a == NULL) return;
    memset(a->pixels, 0, (size_t)a->dim * (size_t)a->dim);
    a->cursor_x = 1u;
    a->shelf_y = 1u;
    a->shelf_h = 0u;
    a->dirty_top = 0u;
    a->dirty_bot = a->dim;
    memset(a->entries, 0, sizeof(a->entries));
    a->entry_count = 0u;
    a->key_used = 0u;
    memset(a->metrics, 0, sizeof(a->metrics));
    memset(a->measure_cache, 0, sizeof(a->measure_cache));
    if (a->generation < UINT64_MAX) a->generation++;
}

bool blood_android_text_atlas_set_scale(BloodAndroidTextAtlas *a, float scale) {
    if (a == NULL || !scale_valid(scale) || a->scale == scale) return false;
    a->scale = scale;
    memcpy(&a->scale_bits, &scale, sizeof(a->scale_bits));
    blood_android_text_atlas_clear(a);
    return true;
}

bool blood_android_text_atlas_shape(
    BloodAndroidTextAtlas *a,
    const TextRun *runs,
    uint32_t run_count,
    const uint8_t *text_bytes,
    uint64_t text_len,
    const ClipRect *clips,
    uint32_t clip_count,
    BloodAndroidTextQuad *out,
    uint32_t out_cap,
    uint32_t *out_base_count,
    uint32_t *out_overlay_count
) {
    if (out_base_count != NULL) *out_base_count = 0u;
    if (out_overlay_count != NULL) *out_overlay_count = 0u;
    if (a == NULL || out_base_count == NULL || out_overlay_count == NULL) return false;
    if (run_count > BLOOD_ANDROID_ATLAS_MAX_RUNS) return false;
    if (run_count == 0u || out_cap == 0u) return true;
    if (runs == NULL || (text_len > 0u && text_bytes == NULL) || out == NULL
        || (clip_count > 0u && clips == NULL)) {
        return false;
    }

    uint32_t scan_n = run_count;
    if (!ensure_order_cap(a, scan_n)) return false;
    sort_runs_by_layer_band(runs, scan_n, a->order);

    uint32_t fb_cn = (clips == NULL) ? 0u : (clip_count > UI_CLIP_CAP ? UI_CLIP_CAP : clip_count);

    RunEmitCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.a = a;
    ctx.out = out;
    ctx.out_cap = out_cap;
    ctx.sc = a->scale;
    ctx.inv_dim = 1.0f / (float)a->dim;
    ctx.max_item = a->dim - 2u;
    ctx.allow_reset = (a->entry_count > 0u);

restart:
    for (uint32_t k = 0u; k < scan_n; ++k) {
        if (ctx.emitted >= ctx.out_cap) break;
        const TextRun *tr = &runs[a->order[k]];

        uint16_t size_milli = tr->size_milli;
        uint32_t byte_off = tr->byte_off;
        uint32_t byte_len = tr->byte_len;
        if (size_milli == 0u || byte_len == 0u || byte_len > BLOOD_ANDROID_ATLAS_MAX_RUN_BYTES) {
            continue;
        }
        if ((uint64_t)byte_off > text_len || (uint64_t)byte_len > text_len - (uint64_t)byte_off) {
            continue;
        }
        if (tr->rgba[3] == 0u) continue;

        float rect[4];
        float shift[2];
        memcpy(rect, &tr->rect, sizeof(rect));
        memcpy(shift, &tr->shift, sizeof(shift));
        if (!rect4_finite(rect[0], rect[1], rect[2], rect[3])) continue;
        if (!(rect[2] > 1.0f && rect[3] > 1.0f)) continue;

        float shift_x = isfinite(shift[0]) ? shift[0] : 0.0f;
        float shift_y = isfinite(shift[1]) ? shift[1] : 0.0f;
        float rx = rect[0] + shift_x;
        float ry = rect[1] + shift_y;
        float rw = rect[2];
        float rh = rect[3];
        if (!isfinite(rx) || !isfinite(ry)) continue;

        if (!resolve_run_clip(tr, clips, fb_cn, rx, ry, rw, rh,
                              ctx.clip_box, ctx.clip_radii, &ctx.fade_y, ctx.fade_clip_y)) {
            continue;
        }

        uint8_t face_slot = tr->face < BLOOD_ATLAS_FACE_SLOTS ? tr->face : 0u;
        float size_pt = (float)size_milli / 16.0f;
        bool trim_cap = (tr->align & UI_RUN_TRIM_CAP) != 0u;
        bool wrapped = !trim_cap && rh > size_pt * 2.2f;

        ctx.face_slot = face_slot;
        ctx.align_h = tr->align & 3u;
        ctx.band = (uint8_t)ui_run_band(tr);
        ctx.is_ov = (tr->align & UI_RUN_OVERLAY) != 0u;
        ctx.trim_cap = trim_cap;
        ctx.size_milli = size_milli;
        ctx.size_pt = size_pt;
        memcpy(ctx.rect, rect, sizeof(rect));
        ctx.shift_x = shift_x;
        ctx.shift_y = shift_y;
        ctx.loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;
        ctx.base_ox_px = snap_ox_px(rect[0], ctx.sc, shift_x, ctx.loose);
        float alpha_f = (float)tr->rgba[3] / 255.0f;
        ctx.color[0] = srgb_u8_to_lin(tr->rgba[0]) * alpha_f;
        ctx.color[1] = srgb_u8_to_lin(tr->rgba[1]) * alpha_f;
        ctx.color[2] = srgb_u8_to_lin(tr->rgba[2]) * alpha_f;
        ctx.color[3] = alpha_f;
        ctx.line_idx = 0u;
        ctx.base_px = 0.0f;
        ctx.base_set = false;

        float fm[4];
        bool have_fm = atlas_font_metrics(a, face_slot, size_milli, fm);
        EmitStatus es = EMIT_OK;

        if (wrapped) {
            if (have_fm) {
                ctx.asc_dp = fm[0];
                ctx.desc_dp = fm[1];
                ctx.lead_dp = fm[2];
            } else {
                // Matches `FontMetrics.fallback(size_pt / 13.0)` in `pkg/ui/text/metrics.blood`.
                float s13 = size_pt / 13.0f;
                ctx.asc_dp = 12.0f * s13;
                ctx.desc_dp = 4.0f * s13;
                ctx.lead_dp = 0.0f;
            }
            ctx.line_h_dp = ctx.asc_dp + ctx.desc_dp + ctx.lead_dp;
            if (!(ctx.line_h_dp > 0.0f) || !isfinite(ctx.line_h_dp)) {
                ctx.line_h_dp = size_pt * (16.0f / 13.0f);
                if (!(ctx.line_h_dp > 0.0f) || !isfinite(ctx.line_h_dp)) continue;
            }
            es = emit_wrapped_run(&ctx, text_bytes + byte_off, byte_len);
        } else {
            if (have_fm) {
                float asc_dp = fm[0];
                float desc_dp = fm[1];
                float cap_dp = fm[3];
                float rest_b = (trim_cap && cap_dp > 0.0f)
                    ? (rect[1] * ctx.sc + (rh * ctx.sc + cap_dp * ctx.sc) * 0.5f)
                    : (rect[1] * ctx.sc + (rh * ctx.sc + (asc_dp - desc_dp) * ctx.sc) * 0.5f);
                ctx.base_px = snap_base_px(rest_b, ctx.sc, shift_y, ctx.loose);
                ctx.base_set = true;
            }
            es = emit_line_chunks(&ctx, text_bytes + byte_off, byte_len);
        }

        if (es == EMIT_FULL && ctx.allow_reset) {
            blood_android_text_atlas_clear(a);
            ctx.allow_reset = false;
            ctx.emitted = 0u;
            ctx.base_n = 0u;
            ctx.ov_n = 0u;
            goto restart;
        }
    }

    *out_base_count = ctx.base_n;
    *out_overlay_count = ctx.ov_n;
    return true;
}

bool blood_android_text_atlas_take_dirty(BloodAndroidTextAtlas *a,
                                         uint32_t *out_y0, uint32_t *out_y1) {
    if (out_y0 != NULL) *out_y0 = 0u;
    if (out_y1 != NULL) *out_y1 = 0u;
    if (a == NULL || a->dirty_bot <= a->dirty_top) return false;
    uint32_t top = a->dirty_top;
    uint32_t bot = a->dirty_bot > a->dim ? a->dim : a->dirty_bot;
    a->dirty_top = a->dim;
    a->dirty_bot = 0u;
    if (out_y0 != NULL) *out_y0 = top;
    if (out_y1 != NULL) *out_y1 = bot;
    return true;
}

const uint8_t *blood_android_text_atlas_pixels(const BloodAndroidTextAtlas *a, uint32_t *out_dim) {
    if (out_dim != NULL) *out_dim = (a != NULL) ? a->dim : 0u;
    return (a != NULL) ? a->pixels : NULL;
}

uint64_t blood_android_text_atlas_generation(const BloodAndroidTextAtlas *a) {
    return (a != NULL) ? a->generation : 0uLL;
}
