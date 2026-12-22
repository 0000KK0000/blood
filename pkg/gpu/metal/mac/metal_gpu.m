/* Native Apple Metal compute and buffer-copy host for `pkg/gpu/metal`.
 *
 * Maintains isolated, ARC-refcounted device contexts with generation-tagged 64-bit slot handles
 * (bit 63 always clear, never 0) so stale or forged IDs fail closed without dereferencing raw
 * pointers. Each context serializes mutations with a `pthread_mutex_t`; `wait_fence`, shader
 * compilation, pipeline creation, and `DevicePrivate` staging waits release the lock before
 * blocking. Completed fence prefixes drain into `completed_through` so long-running contexts do
 * not accumulate completed `BloodMetalFence` or `MTLCommandBuffer` objects.
 */
#include "metal_interop.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HANDLE_INDEX_BITS 24u
#define HANDLE_INDEX_MASK ((1ULL << HANDLE_INDEX_BITS) - 1ULL)
#define HANDLE_MAX_SLOTS  (HANDLE_INDEX_MASK) /* slot 0 is encoded as 1 */
#define HANDLE_GEN_MASK   ((1ULL << (63u - HANDLE_INDEX_BITS)) - 1ULL)
#define HANDLE_TOP_BIT    (1ULL << 63)

#define METAL_MEM_DEVICE_PRIVATE 0u
#define METAL_MEM_READBACK       2u
#define METAL_SHADER_MSL         1u
#define METAL_SHADER_METALLIB    3u

#define METAL_MAX_BINDINGS  31u
#define METAL_MAX_SET_BYTES 4096u
#define METAL_COPY_ALIGN    4ULL
#define METAL_UNIFORM_ALIGN 256ULL
#define METAL_TG_MEM_ALIGN  16ULL
#define METAL_DEFAULT_TG_X  256u
#define METAL_ERR_CAP       1024u

#define ENC_OPEN     1u
#define ENC_COMPUTE  2u
#define ENC_FINISHED 3u

#define FENCE_PENDING   0
#define FENCE_COMPLETED 1
#define FENCE_FAILED    2

static inline uint64_t pack_handle(size_t idx, uint64_t gen) {
    uint64_t g = gen & HANDLE_GEN_MASK;
    if (g == 0ULL) g = 1ULL;
    return (g << HANDLE_INDEX_BITS) | (uint64_t)(idx + 1u);
}

static inline bool unpack_handle(uint64_t id, size_t *out_idx, uint64_t *out_gen) {
    if (id == 0ULL || (id & HANDLE_TOP_BIT) != 0ULL) return false;
    uint64_t low = id & HANDLE_INDEX_MASK;
    uint64_t gen = id >> HANDLE_INDEX_BITS;
    if (low == 0ULL || gen == 0ULL) return false;
    *out_idx = (size_t)(low - 1ULL);
    *out_gen = gen;
    return true;
}

static inline uint64_t next_gen_value(uint64_t *counter, uint64_t avoid) {
    uint64_t g = 0ULL;
    do {
        g = (++(*counter)) & HANDLE_GEN_MASK;
        if (g == 0ULL) {
            g = 1ULL;
            *counter = 1ULL;
        }
    } while (g == avoid);
    return g;
}

static inline bool range_fits(uint64_t offset, uint64_t len, uint64_t total) {
    return len <= total && offset <= total - len;
}

static inline void release_bridged(void **slot) {
    if (slot && *slot) {
        id tmp = (__bridge_transfer id)(*slot);
        *slot = NULL;
        (void)tmp;
    }
}

static inline void copy_cstr(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static inline uint64_t copy_str_to_out(const char *src, uint8_t *out, uint64_t cap) {
    if (!src) return 0ULL;
    size_t n = strlen(src);
    if (out && cap > 0ULL && n > 0u) {
        size_t m = ((uint64_t)n < cap) ? n : (size_t)cap;
        memcpy(out, src, m);
    }
    return (uint64_t)n;
}

typedef struct {
    uint64_t gen;
    bool live;
} SlotHead;

typedef struct {
    SlotHead head;
    void *obj; /* retained id<MTLBuffer> */
    uint64_t size;
    uint32_t usage;
    uint8_t memory;
} BufferSlot;

typedef struct {
    SlotHead head;
    void *obj; /* retained id<MTLLibrary>, id<MTLComputePipelineState>, or BloodMetalCtx */
} ObjSlot;

typedef struct {
    uint32_t binding;
    uint64_t buf_id;
    uint64_t offset;
    uint64_t size;
} BindEntry;

typedef struct {
    SlotHead head;
    uint32_t count;
    BindEntry entries[METAL_MAX_BINDINGS];
} BindSlot;

typedef struct {
    SlotHead head;
    uint8_t state;
    void *cmd_buf;     /* retained id<MTLCommandBuffer> */
    void *blit;        /* retained id<MTLBlitCommandEncoder> or NULL */
    void *compute;     /* retained id<MTLComputeCommandEncoder> or NULL */
    void *active_pipe; /* retained id<MTLComputePipelineState> or NULL */
} EncoderSlot;

@interface BloodMetalFence : NSObject {
@public
    _Atomic int32_t state;
    id<MTLCommandBuffer> cmd;
}
@end

@implementation BloodMetalFence
@end

typedef struct {
    uint64_t serial;
    void *obj; /* retained BloodMetalFence */
} FenceEntry;

@interface BloodMetalCtx : NSObject {
@public
    pthread_mutex_t lock;
    bool lock_init;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    uint64_t device_gen;
    uint64_t next_gen;
    uint64_t next_serial;
    uint64_t completed_through;
    bool supports_nonuniform_tg;

    BufferSlot *buffers;
    size_t buffers_cap;
    ObjSlot *shaders;
    size_t shaders_cap;
    ObjSlot *pipelines;
    size_t pipelines_cap;
    BindSlot *bind_builders;
    size_t bind_builders_cap;
    BindSlot *bind_groups;
    size_t bind_groups_cap;
    EncoderSlot *encoders;
    size_t encoders_cap;

    FenceEntry *fences;
    size_t fences_len;
    size_t fences_cap;
    uint64_t *failed_serials;
    size_t failed_len;
    size_t failed_cap;

    char device_name[256];
    char last_err[METAL_ERR_CAP];
}
@end

static void encoder_end_blit(EncoderSlot *e) {
    if (e->blit) {
        [(__bridge id<MTLBlitCommandEncoder>)e->blit endEncoding];
        release_bridged(&e->blit);
    }
}

static void encoder_end_compute(EncoderSlot *e) {
    if (e->compute) {
        [(__bridge id<MTLComputeCommandEncoder>)e->compute endEncoding];
        release_bridged(&e->compute);
    }
    release_bridged(&e->active_pipe);
}

static void encoder_clear(EncoderSlot *e) {
    encoder_end_blit(e);
    encoder_end_compute(e);
    release_bridged(&e->cmd_buf);
    e->head.live = false;
    e->state = 0u;
}

@implementation BloodMetalCtx
- (void)dealloc {
    @autoreleasepool {
        for (size_t i = 0; i < buffers_cap; ++i) release_bridged(&buffers[i].obj);
        free(buffers);
        for (size_t i = 0; i < shaders_cap; ++i) release_bridged(&shaders[i].obj);
        free(shaders);
        for (size_t i = 0; i < pipelines_cap; ++i) release_bridged(&pipelines[i].obj);
        free(pipelines);
        free(bind_builders);
        free(bind_groups);
        for (size_t i = 0; i < encoders_cap; ++i) encoder_clear(&encoders[i]);
        free(encoders);
        for (size_t i = 0; i < fences_len; ++i) release_bridged(&fences[i].obj);
        free(fences);
        free(failed_serials);
        queue = nil;
        device = nil;
    }
    if (lock_init) pthread_mutex_destroy(&lock);
}
@end

static inline void ctx_set_err(BloodMetalCtx *ctx, const char *msg) {
    copy_cstr(msg, ctx->last_err, sizeof(ctx->last_err));
}

static inline void ctx_set_nserr(BloodMetalCtx *ctx, const char *prefix, NSError *err) {
    const char *detail = (err && err.localizedDescription) ? err.localizedDescription.UTF8String : "unknown error";
    snprintf(ctx->last_err, sizeof(ctx->last_err), "%s: %s", prefix, detail);
}

static void ctx_set_err_unlocked(BloodMetalCtx *ctx, const char *msg) {
    pthread_mutex_lock(&ctx->lock);
    ctx_set_err(ctx, msg);
    pthread_mutex_unlock(&ctx->lock);
}

static void ctx_set_nserr_unlocked(BloodMetalCtx *ctx, const char *prefix, NSError *err) {
    pthread_mutex_lock(&ctx->lock);
    ctx_set_nserr(ctx, prefix, err);
    pthread_mutex_unlock(&ctx->lock);
}

static bool grow_array(void **ptr, size_t *cap, size_t elem_size, size_t max_cap) {
    size_t old_cap = *cap;
    if (old_cap >= max_cap) return false;
    size_t new_cap = (old_cap == 0u) ? 32u : old_cap * 2u;
    if (new_cap < old_cap || new_cap > max_cap) new_cap = max_cap;
    if (elem_size != 0u && new_cap > SIZE_MAX / elem_size) return false;
    void *mem = realloc(*ptr, new_cap * elem_size);
    if (!mem) return false;
    memset((uint8_t *)mem + old_cap * elem_size, 0, (new_cap - old_cap) * elem_size);
    *ptr = mem;
    *cap = new_cap;
    return true;
}

static void *slot_find(void *base, size_t cap, size_t stride, uint64_t id) {
    size_t idx = 0u;
    uint64_t gen = 0ULL;
    if (!unpack_handle(id, &idx, &gen) || idx >= cap) return NULL;
    uint8_t *elem = (uint8_t *)base + idx * stride;
    const SlotHead *h = (const SlotHead *)elem;
    return (h->live && h->gen == gen) ? elem : NULL;
}

static void *slot_alloc(void **base, size_t *cap, size_t stride, uint64_t *gen_counter, uint64_t *out_id) {
    size_t idx = *cap;
    for (size_t i = 0; i < *cap; ++i) {
        const SlotHead *h = (const SlotHead *)((uint8_t *)(*base) + i * stride);
        if (!h->live) { idx = i; break; }
    }
    if (idx == *cap && !grow_array(base, cap, stride, (size_t)HANDLE_MAX_SLOTS)) return NULL;
    uint8_t *elem = (uint8_t *)(*base) + idx * stride;
    SlotHead *h = (SlotHead *)elem;
    uint64_t gen = next_gen_value(gen_counter, h->gen);
    memset(elem, 0, stride);
    h->gen = gen;
    h->live = true;
    *out_id = pack_handle(idx, gen);
    return elem;
}

static inline BufferSlot *find_buffer(BloodMetalCtx *ctx, uint64_t id) {
    return (BufferSlot *)slot_find(ctx->buffers, ctx->buffers_cap, sizeof(BufferSlot), id);
}

static inline ObjSlot *find_obj(ObjSlot *slots, size_t cap, uint64_t id) {
    return (ObjSlot *)slot_find(slots, cap, sizeof(ObjSlot), id);
}

static inline BindSlot *find_bind(BindSlot *slots, size_t cap, uint64_t id) {
    return (BindSlot *)slot_find(slots, cap, sizeof(BindSlot), id);
}

static inline EncoderSlot *find_encoder(BloodMetalCtx *ctx, uint64_t id) {
    return (EncoderSlot *)slot_find(ctx->encoders, ctx->encoders_cap, sizeof(EncoderSlot), id);
}

static inline EncoderSlot *find_compute_encoder(BloodMetalCtx *ctx, uint64_t id) {
    EncoderSlot *e = find_encoder(ctx, id);
    return (e && e->state == ENC_COMPUTE && e->compute) ? e : NULL;
}

static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static ObjSlot *g_ctxs = NULL;
static size_t g_ctxs_cap = 0u;
static uint64_t g_ctx_gen = 0ULL;

/* Returns a +1 retained context so callers on non-AppKit threads never leak via autorelease. */
static BloodMetalCtx * __attribute__((ns_returns_retained)) ctx_acquire(uint64_t ctx_id) {
    pthread_mutex_lock(&g_ctx_lock);
    ObjSlot *s = find_obj(g_ctxs, g_ctxs_cap, ctx_id);
    BloodMetalCtx *ctx = (s && s->obj) ? (__bridge BloodMetalCtx *)s->obj : nil;
    pthread_mutex_unlock(&g_ctx_lock);
    return ctx;
}

static BloodMetalCtx * __attribute__((ns_returns_retained)) ctx_lock(uint64_t ctx_id) {
    BloodMetalCtx *ctx = ctx_acquire(ctx_id);
    if (ctx) pthread_mutex_lock(&ctx->lock);
    return ctx;
}

static int32_t insert_obj_slot(ObjSlot **slots, size_t *cap, uint64_t *gen_counter, id obj, uint64_t *out_id) {
    ObjSlot *s = (ObjSlot *)slot_alloc((void **)slots, cap, sizeof(ObjSlot), gen_counter, out_id);
    if (!s) return BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
    s->obj = (__bridge_retained void *)obj;
    return BLOOD_GPU_METAL_OK;
}

static id<MTLBlitCommandEncoder> encoder_ensure_blit(BloodMetalCtx *ctx, EncoderSlot *e) {
    if (e->blit) return (__bridge id<MTLBlitCommandEncoder>)e->blit;
    id<MTLBlitCommandEncoder> b = [(__bridge id<MTLCommandBuffer>)e->cmd_buf blitCommandEncoder];
    if (!b) {
        ctx_set_err(ctx, "blitCommandEncoder returned nil");
        return nil;
    }
    e->blit = (__bridge_retained void *)b;
    return b;
}

static bool bind_entries_alive(BloodMetalCtx *ctx, const BindSlot *slot) {
    for (uint32_t i = 0; i < slot->count; ++i) {
        if (!find_buffer(ctx, slot->entries[i].buf_id)) return false;
    }
    return true;
}

static bool failed_serial_contains(const BloodMetalCtx *ctx, uint64_t serial) {
    for (size_t i = 0; i < ctx->failed_len; ++i) {
        if (ctx->failed_serials[i] == serial) return true;
    }
    return false;
}

static void drain_fences_locked(BloodMetalCtx *ctx) {
    size_t pop = 0u;
    while (pop < ctx->fences_len) {
        FenceEntry *fe = &ctx->fences[pop];
        BloodMetalFence *fs = (__bridge BloodMetalFence *)fe->obj;
        int32_t st = atomic_load_explicit(&fs->state, memory_order_acquire);
        if (st == FENCE_PENDING) break;
        if (st == FENCE_FAILED) {
            if (fs->cmd) {
                ctx_set_nserr(ctx, "MTLCommandBuffer execution failed", fs->cmd.error);
                fs->cmd = nil;
            }
            if (ctx->failed_len == ctx->failed_cap
                && !grow_array((void **)&ctx->failed_serials, &ctx->failed_cap, sizeof(uint64_t), SIZE_MAX / sizeof(uint64_t))) {
                break; /* keep the entry rather than falsely reporting completion */
            }
            ctx->failed_serials[ctx->failed_len++] = fe->serial;
        }
        release_bridged(&fe->obj);
        ctx->completed_through = fe->serial;
        ++pop;
    }
    if (pop > 0u) {
        ctx->fences_len -= pop;
        if (ctx->fences_len > 0u) {
            memmove(ctx->fences, ctx->fences + pop, ctx->fences_len * sizeof(FenceEntry));
        }
    }
}

/* --- Device lifecycle --- */

int32_t blood_gpu_metal_create_device(uint64_t *out_ctx) {
    if (!out_ctx) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_ctx = 0ULL;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return BLOOD_GPU_METAL_ERR_NO_DEVICE;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return BLOOD_GPU_METAL_ERR_NO_DEVICE;

        BloodMetalCtx *ctx = [[BloodMetalCtx alloc] init];
        if (!ctx) return BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
        if (pthread_mutex_init(&ctx->lock, NULL) != 0) return BLOOD_GPU_METAL_ERR_NO_DEVICE;
        ctx->lock_init = true;
        ctx->device = dev;
        ctx->queue = q;
        ctx->device_gen = 1ULL;
        ctx->supports_nonuniform_tg = [dev supportsFamily:MTLGPUFamilyApple4]
            || [dev supportsFamily:MTLGPUFamilyMac2]
            || [dev supportsFamily:MTLGPUFamilyCommon3];
        copy_cstr(dev.name ? dev.name.UTF8String : "Metal", ctx->device_name, sizeof(ctx->device_name));

        pthread_mutex_lock(&g_ctx_lock);
        int32_t rc = insert_obj_slot(&g_ctxs, &g_ctxs_cap, &g_ctx_gen, ctx, out_ctx);
        pthread_mutex_unlock(&g_ctx_lock);
        return rc;
    }
}

void blood_gpu_metal_destroy_device(uint64_t ctx_id) {
    @autoreleasepool {
        void *obj = NULL;
        pthread_mutex_lock(&g_ctx_lock);
        ObjSlot *s = find_obj(g_ctxs, g_ctxs_cap, ctx_id);
        if (s) {
            s->head.live = false;
            obj = s->obj;
            s->obj = NULL;
        }
        pthread_mutex_unlock(&g_ctx_lock);
        release_bridged(&obj);
    }
}

uint64_t blood_gpu_metal_device_gen(uint64_t ctx_id) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return 0ULL;
    uint64_t gen = ctx->device_gen;
    pthread_mutex_unlock(&ctx->lock);
    return gen;
}

static uint64_t copy_ctx_str(uint64_t ctx_id, bool is_err, uint8_t *out, uint64_t cap) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return 0ULL;
    uint64_t n = copy_str_to_out(is_err ? ctx->last_err : ctx->device_name, out, cap);
    pthread_mutex_unlock(&ctx->lock);
    return n;
}

uint64_t blood_gpu_metal_device_name(uint64_t ctx_id, uint8_t *out, uint64_t cap) {
    return copy_ctx_str(ctx_id, false, out, cap);
}

uint64_t blood_gpu_metal_last_error(uint64_t ctx_id, uint8_t *out, uint64_t cap) {
    return copy_ctx_str(ctx_id, true, out, cap);
}

/* --- Buffers --- */

int32_t blood_gpu_metal_create_buffer(
    uint64_t ctx_id,
    uint64_t size,
    uint32_t usage,
    uint32_t memory,
    uint64_t *out_id
) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    if (size == 0ULL || usage == 0u || memory > METAL_MEM_READBACK) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        do {
            if (size > (uint64_t)ctx->device.maxBufferLength) {
                ctx_set_err(ctx, "buffer size exceeds MTLDevice.maxBufferLength");
                rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
                break;
            }
            MTLResourceOptions options = (memory == METAL_MEM_DEVICE_PRIVATE)
                ? MTLResourceStorageModePrivate
                : MTLResourceStorageModeShared;
            id<MTLBuffer> buf = [ctx->device newBufferWithLength:(NSUInteger)size options:options];
            if (!buf) {
                ctx_set_err(ctx, "newBufferWithLength returned nil");
                rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
                break;
            }
            BufferSlot *s = (BufferSlot *)slot_alloc(
                (void **)&ctx->buffers, &ctx->buffers_cap, sizeof(BufferSlot), &ctx->next_gen, out_id
            );
            if (!s) { rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY; break; }
            s->obj = (__bridge_retained void *)buf;
            s->size = size;
            s->usage = usage;
            s->memory = (uint8_t)memory;
        } while (0);
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

void blood_gpu_metal_destroy_buffer(uint64_t ctx_id, uint64_t buf_id) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return;
        BufferSlot *s = find_buffer(ctx, buf_id);
        if (s) {
            release_bridged(&s->obj);
            s->head.live = false;
            s->size = 0ULL;
            s->usage = 0u;
        }
        pthread_mutex_unlock(&ctx->lock);
    }
}

/* Transfers `len` bytes between `host_ptr` and `buf` at `offset` (used by write/read_buffer). */
static int32_t transfer_buffer(
    uint64_t ctx_id,
    uint64_t buf_id,
    uint64_t offset,
    uint8_t *host_ptr,
    uint64_t len,
    bool is_write
) {
    if ((offset % METAL_COPY_ALIGN) != 0ULL || (len % METAL_COPY_ALIGN) != 0ULL) {
        return BLOOD_GPU_METAL_ERR_UNALIGNED;
    }
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        BufferSlot *s = find_buffer(ctx, buf_id);
        if (!s) { pthread_mutex_unlock(&ctx->lock); return BLOOD_GPU_METAL_ERR_INVALID_HANDLE; }
        uint32_t need = is_write ? BLOOD_GPU_BUF_COPY_DST : (BLOOD_GPU_BUF_MAP_READ | BLOOD_GPU_BUF_COPY_SRC);
        if ((s->usage & need) == 0u) { pthread_mutex_unlock(&ctx->lock); return BLOOD_GPU_METAL_ERR_INVALID_USAGE; }
        if (!range_fits(offset, len, s->size)) { pthread_mutex_unlock(&ctx->lock); return BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS; }
        if (len == 0ULL) { pthread_mutex_unlock(&ctx->lock); return BLOOD_GPU_METAL_OK; }
        if (!host_ptr) { pthread_mutex_unlock(&ctx->lock); return BLOOD_GPU_METAL_ERR_INVALID_DESC; }

        id<MTLBuffer> buf = (__bridge id<MTLBuffer>)s->obj;
        if (s->memory == METAL_MEM_DEVICE_PRIVATE) {
            id<MTLBuffer> stage = is_write
                ? [ctx->device newBufferWithBytes:host_ptr length:(NSUInteger)len options:MTLResourceStorageModeShared]
                : [ctx->device newBufferWithLength:(NSUInteger)len options:MTLResourceStorageModeShared];
            if (!stage) {
                ctx_set_err(ctx, is_write ? "staging buffer allocation failed in write_buffer" : "staging buffer allocation failed in read_buffer");
                pthread_mutex_unlock(&ctx->lock);
                return BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
            }
            id<MTLCommandBuffer> cmd = [ctx->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = cmd ? [cmd blitCommandEncoder] : nil;
            if (!blit) {
                ctx_set_err(ctx, is_write ? "failed to create staging blit encoder in write_buffer" : "failed to create staging blit encoder in read_buffer");
                pthread_mutex_unlock(&ctx->lock);
                return BLOOD_GPU_METAL_ERR_ENCODER_FAILED;
            }
            if (is_write) {
                [blit copyFromBuffer:stage sourceOffset:0u toBuffer:buf destinationOffset:(NSUInteger)offset size:(NSUInteger)len];
            } else {
                [blit copyFromBuffer:buf sourceOffset:(NSUInteger)offset toBuffer:stage destinationOffset:0u size:(NSUInteger)len];
            }
            [blit endEncoding];
            [cmd commit];
            pthread_mutex_unlock(&ctx->lock);
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted) {
                ctx_set_nserr_unlocked(ctx, is_write ? "write_buffer staging blit failed" : "read_buffer staging blit failed", cmd.error);
                return BLOOD_GPU_METAL_ERR_SUBMIT_FAILED;
            }
            if (!is_write) memcpy(host_ptr, stage.contents, (size_t)len);
            return BLOOD_GPU_METAL_OK;
        }

        void *contents = buf.contents;
        if (!contents) {
            ctx_set_err(ctx, "buffer.contents was nil for shared buffer");
            pthread_mutex_unlock(&ctx->lock);
            return BLOOD_GPU_METAL_ERR_INVALID_USAGE;
        }
        if (is_write) {
            memcpy((uint8_t *)contents + offset, host_ptr, (size_t)len);
        } else {
            memcpy(host_ptr, (const uint8_t *)contents + offset, (size_t)len);
        }
        pthread_mutex_unlock(&ctx->lock);
        return BLOOD_GPU_METAL_OK;
    }
}

int32_t blood_gpu_metal_write_buffer(
    uint64_t ctx_id, uint64_t buf_id, uint64_t offset, const uint8_t *bytes, uint64_t len
) {
    /* Safe: `is_write == true` only reads from `bytes`. */
    return transfer_buffer(ctx_id, buf_id, offset, (uint8_t *)bytes, len, true);
}

int32_t blood_gpu_metal_read_buffer(
    uint64_t ctx_id, uint64_t buf_id, uint64_t offset, uint8_t *dst, uint64_t len
) {
    return transfer_buffer(ctx_id, buf_id, offset, dst, len, false);
}

/* --- Shaders & pipelines --- */

int32_t blood_gpu_metal_compile_shader(
    uint64_t ctx_id, uint32_t format, const uint8_t *bytes, uint64_t len, uint64_t *out_id
) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    if (!bytes || len == 0ULL) return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_acquire(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        id<MTLDevice> dev = ctx->device;
        id<MTLLibrary> lib = nil;
        NSError *err = nil;

        if (format == METAL_SHADER_MSL) {
            if (memchr(bytes, 0, (size_t)len) != NULL) {
                ctx_set_err_unlocked(ctx, "MSL source contains embedded NUL byte");
                return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
            }
            NSString *src = [[NSString alloc] initWithBytes:bytes length:(NSUInteger)len encoding:NSUTF8StringEncoding];
            if (!src) {
                ctx_set_err_unlocked(ctx, "MSL source is not valid UTF-8");
                return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
            }
            MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
            if (@available(macOS 14.0, *)) {
                options.languageVersion = MTLLanguageVersion3_1;
            }
            if (@available(macOS 15.0, *)) {
                options.mathMode = MTLMathModeSafe;
            } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                options.fastMathEnabled = NO;
#pragma clang diagnostic pop
            }
            lib = [dev newLibraryWithSource:src options:options error:&err];
            if (!lib) {
                ctx_set_nserr_unlocked(ctx, "MSL compile failed", err);
                return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
            }
        } else if (format == METAL_SHADER_METALLIB) {
            dispatch_data_t data = dispatch_data_create(
                bytes, (size_t)len, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT
            );
            if (!data) return BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
            lib = [dev newLibraryWithData:data error:&err];
            if (!lib) {
                ctx_set_nserr_unlocked(ctx, "metallib load failed", err);
                return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
            }
        } else {
            ctx_set_err_unlocked(ctx, "unsupported shader format for Metal backend (expected Msl or Metallib)");
            return BLOOD_GPU_METAL_ERR_INVALID_SHADER;
        }

        pthread_mutex_lock(&ctx->lock);
        int32_t rc = insert_obj_slot(&ctx->shaders, &ctx->shaders_cap, &ctx->next_gen, lib, out_id);
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

static void destroy_obj_table(uint64_t ctx_id, uint64_t id, bool is_pipeline) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return;
        ObjSlot *s = is_pipeline
            ? find_obj(ctx->pipelines, ctx->pipelines_cap, id)
            : find_obj(ctx->shaders, ctx->shaders_cap, id);
        if (s) {
            release_bridged(&s->obj);
            s->head.live = false;
        }
        pthread_mutex_unlock(&ctx->lock);
    }
}

void blood_gpu_metal_destroy_shader(uint64_t ctx_id, uint64_t shader_id) {
    destroy_obj_table(ctx_id, shader_id, false);
}

int32_t blood_gpu_metal_create_compute_pipeline(
    uint64_t ctx_id, uint64_t shader_id, const uint8_t *entry, uint64_t entry_len, uint64_t *out_id
) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    if (!entry || entry_len == 0ULL || memchr(entry, 0, (size_t)entry_len) != NULL) {
        return BLOOD_GPU_METAL_ERR_INVALID_PIPELINE;
    }
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_acquire(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        NSString *name = [[NSString alloc] initWithBytes:entry length:(NSUInteger)entry_len encoding:NSUTF8StringEncoding];
        if (!name) return BLOOD_GPU_METAL_ERR_INVALID_PIPELINE;

        pthread_mutex_lock(&ctx->lock);
        ObjSlot *sh = find_obj(ctx->shaders, ctx->shaders_cap, shader_id);
        id<MTLLibrary> lib = sh ? (__bridge id<MTLLibrary>)sh->obj : nil;
        pthread_mutex_unlock(&ctx->lock);
        if (!lib) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;

        id<MTLFunction> fn = [lib newFunctionWithName:name];
        if (!fn) {
            ctx_set_err_unlocked(ctx, "compute entry function not found in Metal library");
            return BLOOD_GPU_METAL_ERR_INVALID_PIPELINE;
        }
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [ctx->device newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            ctx_set_nserr_unlocked(ctx, "compute pipeline creation failed", err);
            return BLOOD_GPU_METAL_ERR_INVALID_PIPELINE;
        }

        pthread_mutex_lock(&ctx->lock);
        int32_t rc = insert_obj_slot(&ctx->pipelines, &ctx->pipelines_cap, &ctx->next_gen, pso, out_id);
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

void blood_gpu_metal_destroy_compute_pipeline(uint64_t ctx_id, uint64_t pipe_id) {
    destroy_obj_table(ctx_id, pipe_id, true);
}

int32_t blood_gpu_metal_max_threads_per_threadgroup(uint64_t ctx_id, uint64_t pipe_id, uint32_t *out_max) {
    if (!out_max) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_max = 0u;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    ObjSlot *s = find_obj(ctx->pipelines, ctx->pipelines_cap, pipe_id);
    if (s) {
        NSUInteger m = [(__bridge id<MTLComputePipelineState>)s->obj maxTotalThreadsPerThreadgroup];
        *out_max = (m > (NSUInteger)UINT32_MAX) ? UINT32_MAX : (uint32_t)m;
        rc = BLOOD_GPU_METAL_OK;
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

/* --- Bind groups --- */

int32_t blood_gpu_metal_begin_bind_group(uint64_t ctx_id, uint64_t *out_id) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    BindSlot *s = (BindSlot *)slot_alloc(
        (void **)&ctx->bind_builders, &ctx->bind_builders_cap, sizeof(BindSlot), &ctx->next_gen, out_id
    );
    pthread_mutex_unlock(&ctx->lock);
    return s ? BLOOD_GPU_METAL_OK : BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
}

int32_t blood_gpu_metal_bind_buffer(
    uint64_t ctx_id, uint64_t bg_id, uint32_t binding, uint64_t buf_id, uint64_t offset, uint64_t size
) {
    if (size == 0ULL || binding >= METAL_MAX_BINDINGS) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_OK;
    BindSlot *bg = find_bind(ctx->bind_builders, ctx->bind_builders_cap, bg_id);
    BufferSlot *buf = find_buffer(ctx, buf_id);
    if (!bg || !buf) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
    bool is_uni = (buf->usage & BLOOD_GPU_BUF_UNIFORM) != 0u;
    bool is_sto = (buf->usage & BLOOD_GPU_BUF_STORAGE) != 0u;
    if (!is_uni && !is_sto) { rc = BLOOD_GPU_METAL_ERR_INVALID_USAGE; goto unlock; }
    uint64_t align = is_uni ? METAL_UNIFORM_ALIGN : METAL_COPY_ALIGN;
    if ((offset % align) != 0ULL || (size % METAL_COPY_ALIGN) != 0ULL) { rc = BLOOD_GPU_METAL_ERR_UNALIGNED; goto unlock; }
    if (!range_fits(offset, size, buf->size)) { rc = BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS; goto unlock; }
    for (uint32_t i = 0; i < bg->count; ++i) {
        if (bg->entries[i].binding == binding) { rc = BLOOD_GPU_METAL_ERR_INVALID_USAGE; goto unlock; }
    }
    if (bg->count >= METAL_MAX_BINDINGS) { rc = BLOOD_GPU_METAL_ERR_INVALID_DESC; goto unlock; }
    bg->entries[bg->count++] = (BindEntry){ .binding = binding, .buf_id = buf_id, .offset = offset, .size = size };
unlock:
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

int32_t blood_gpu_metal_build_bind_group(uint64_t ctx_id, uint64_t bg_id, uint64_t *out_id) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_OK;
    BindSlot *src = find_bind(ctx->bind_builders, ctx->bind_builders_cap, bg_id);
    if (!src) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
    BindSlot copy = *src;
    src->head.live = false;
    src->count = 0u;
    if (!bind_entries_alive(ctx, &copy)) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
    BindSlot *dst = (BindSlot *)slot_alloc(
        (void **)&ctx->bind_groups, &ctx->bind_groups_cap, sizeof(BindSlot), &ctx->next_gen, out_id
    );
    if (!dst) { rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY; goto unlock; }
    dst->count = copy.count;
    memcpy(dst->entries, copy.entries, copy.count * sizeof(BindEntry));
unlock:
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

static void destroy_bind_table(uint64_t ctx_id, uint64_t id, bool is_group) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return;
    BindSlot *s = is_group
        ? find_bind(ctx->bind_groups, ctx->bind_groups_cap, id)
        : find_bind(ctx->bind_builders, ctx->bind_builders_cap, id);
    if (s) { s->head.live = false; s->count = 0u; }
    pthread_mutex_unlock(&ctx->lock);
}

void blood_gpu_metal_discard_bind_group(uint64_t ctx_id, uint64_t bg_id) {
    destroy_bind_table(ctx_id, bg_id, false);
}

void blood_gpu_metal_destroy_bind_group(uint64_t ctx_id, uint64_t group_id) {
    destroy_bind_table(ctx_id, group_id, true);
}

/* --- Command encoders & blit --- */

int32_t blood_gpu_metal_begin_encoder(uint64_t ctx_id, uint64_t *out_id) {
    if (!out_id) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_id = 0ULL;
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        id<MTLCommandBuffer> cmd = [ctx->queue commandBuffer];
        if (!cmd) {
            ctx_set_err(ctx, "MTLCommandQueue.commandBuffer returned nil");
            rc = BLOOD_GPU_METAL_ERR_ENCODER_FAILED;
            goto unlock;
        }
        EncoderSlot *e = (EncoderSlot *)slot_alloc(
            (void **)&ctx->encoders, &ctx->encoders_cap, sizeof(EncoderSlot), &ctx->next_gen, out_id
        );
        if (!e) { rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY; goto unlock; }
        e->state = ENC_OPEN;
        e->cmd_buf = (__bridge_retained void *)cmd;
    unlock:
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

int32_t blood_gpu_metal_copy_buffer(
    uint64_t ctx_id, uint64_t enc_id, uint64_t src_id, uint64_t src_off, uint64_t dst_id, uint64_t dst_off, uint64_t len
) {
    if (src_id == dst_id) return BLOOD_GPU_METAL_ERR_INVALID_USAGE;
    if ((src_off % METAL_COPY_ALIGN) != 0ULL
        || (dst_off % METAL_COPY_ALIGN) != 0ULL
        || (len % METAL_COPY_ALIGN) != 0ULL) {
        return BLOOD_GPU_METAL_ERR_UNALIGNED;
    }
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        BufferSlot *src = find_buffer(ctx, src_id);
        BufferSlot *dst = find_buffer(ctx, dst_id);
        if (!e || e->state != ENC_OPEN || !src || !dst) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
        if ((src->usage & BLOOD_GPU_BUF_COPY_SRC) == 0u || (dst->usage & BLOOD_GPU_BUF_COPY_DST) == 0u) {
            rc = BLOOD_GPU_METAL_ERR_INVALID_USAGE;
            goto unlock;
        }
        if (!range_fits(src_off, len, src->size) || !range_fits(dst_off, len, dst->size)) {
            rc = BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS;
            goto unlock;
        }
        if (len > 0ULL) {
            id<MTLBlitCommandEncoder> blit = encoder_ensure_blit(ctx, e);
            if (!blit) { rc = BLOOD_GPU_METAL_ERR_ENCODER_FAILED; goto unlock; }
            [blit copyFromBuffer:(__bridge id<MTLBuffer>)src->obj
                    sourceOffset:(NSUInteger)src_off
                        toBuffer:(__bridge id<MTLBuffer>)dst->obj
               destinationOffset:(NSUInteger)dst_off
                            size:(NSUInteger)len];
        }
    unlock:
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

int32_t blood_gpu_metal_fill_buffer(
    uint64_t ctx_id, uint64_t enc_id, uint64_t dst_id, uint64_t offset, uint64_t len, uint32_t value
) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        BufferSlot *dst = find_buffer(ctx, dst_id);
        if (!e || e->state != ENC_OPEN || !dst) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
        if ((dst->usage & BLOOD_GPU_BUF_COPY_DST) == 0u) { rc = BLOOD_GPU_METAL_ERR_INVALID_USAGE; goto unlock; }
        if (!range_fits(offset, len, dst->size)) { rc = BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS; goto unlock; }
        if (len > 0ULL) {
            id<MTLBlitCommandEncoder> blit = encoder_ensure_blit(ctx, e);
            if (!blit) { rc = BLOOD_GPU_METAL_ERR_ENCODER_FAILED; goto unlock; }
            [blit fillBuffer:(__bridge id<MTLBuffer>)dst->obj
                       range:NSMakeRange((NSUInteger)offset, (NSUInteger)len)
                       value:(uint8_t)(value & 0xFFu)];
        }
    unlock:
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

int32_t blood_gpu_metal_finish_encoder(uint64_t ctx_id, uint64_t enc_id) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        if (e) {
            if (e->state == ENC_OPEN) {
                encoder_end_blit(e);
                e->state = ENC_FINISHED;
                rc = BLOOD_GPU_METAL_OK;
            } else {
                encoder_clear(e);
            }
        }
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

void blood_gpu_metal_discard_encoder(uint64_t ctx_id, uint64_t enc_id) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        if (e) encoder_clear(e);
        pthread_mutex_unlock(&ctx->lock);
    }
}

/* --- Compute passes --- */

int32_t blood_gpu_metal_begin_compute(uint64_t ctx_id, uint64_t enc_id) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        if (e) {
            if (e->state != ENC_OPEN) {
                encoder_clear(e);
            } else {
                encoder_end_blit(e);
                id<MTLComputeCommandEncoder> ce = [(__bridge id<MTLCommandBuffer>)e->cmd_buf computeCommandEncoder];
                if (!ce) {
                    ctx_set_err(ctx, "computeCommandEncoder returned nil");
                    encoder_clear(e);
                    rc = BLOOD_GPU_METAL_ERR_ENCODER_FAILED;
                } else {
                    e->compute = (__bridge_retained void *)ce;
                    e->state = ENC_COMPUTE;
                    rc = BLOOD_GPU_METAL_OK;
                }
            }
        }
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

int32_t blood_gpu_metal_set_compute_pipeline(uint64_t ctx_id, uint64_t enc_id, uint64_t pipe_id) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    EncoderSlot *e = find_compute_encoder(ctx, enc_id);
    ObjSlot *p = find_obj(ctx->pipelines, ctx->pipelines_cap, pipe_id);
    if (e && p) {
        id<MTLComputePipelineState> pso = (__bridge id<MTLComputePipelineState>)p->obj;
        [(__bridge id<MTLComputeCommandEncoder>)e->compute setComputePipelineState:pso];
        release_bridged(&e->active_pipe);
        e->active_pipe = (__bridge_retained void *)pso;
        rc = BLOOD_GPU_METAL_OK;
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

int32_t blood_gpu_metal_set_compute_bind_group(
    uint64_t ctx_id, uint64_t enc_id, uint32_t index, uint64_t group_id
) {
    if (index != 0u) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    EncoderSlot *e = find_compute_encoder(ctx, enc_id);
    BindSlot *g = find_bind(ctx->bind_groups, ctx->bind_groups_cap, group_id);
    if (e && g && bind_entries_alive(ctx, g)) {
        id<MTLComputeCommandEncoder> ce = (__bridge id<MTLComputeCommandEncoder>)e->compute;
        for (uint32_t i = 0; i < g->count; ++i) {
            BufferSlot *b = find_buffer(ctx, g->entries[i].buf_id);
            [ce setBuffer:(__bridge id<MTLBuffer>)b->obj
                   offset:(NSUInteger)g->entries[i].offset
                  atIndex:(NSUInteger)g->entries[i].binding];
        }
        rc = BLOOD_GPU_METAL_OK;
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

int32_t blood_gpu_metal_set_bytes(
    uint64_t ctx_id, uint64_t enc_id, uint32_t index, const uint8_t *bytes, uint64_t len
) {
    if (index >= METAL_MAX_BINDINGS || len > METAL_MAX_SET_BYTES) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_OK;
    EncoderSlot *e = find_compute_encoder(ctx, enc_id);
    if (!e) {
        rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    } else if (len > 0ULL) {
        if (!bytes) rc = BLOOD_GPU_METAL_ERR_INVALID_DESC;
        else [(__bridge id<MTLComputeCommandEncoder>)e->compute setBytes:bytes length:(NSUInteger)len atIndex:(NSUInteger)index];
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

int32_t blood_gpu_metal_set_threadgroup_memory_length(
    uint64_t ctx_id, uint64_t enc_id, uint32_t index, uint64_t bytes
) {
    if (index >= METAL_MAX_BINDINGS) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    if ((bytes % METAL_TG_MEM_ALIGN) != 0ULL) return BLOOD_GPU_METAL_ERR_UNALIGNED;
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_OK;
    EncoderSlot *e = find_compute_encoder(ctx, enc_id);
    if (!e) {
        rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    } else if (bytes > (uint64_t)ctx->device.maxThreadgroupMemoryLength) {
        rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
    } else {
        [(__bridge id<MTLComputeCommandEncoder>)e->compute setThreadgroupMemoryLength:(NSUInteger)bytes atIndex:(NSUInteger)index];
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

static bool tg_size_valid(id<MTLDevice> dev, id<MTLComputePipelineState> pso, uint32_t tx, uint32_t ty, uint32_t tz) {
    if (tx == 0u || ty == 0u || tz == 0u) return false;
    MTLSize lim = dev.maxThreadsPerThreadgroup;
    if (tx > lim.width || ty > lim.height || tz > lim.depth) return false;
    uint64_t max_t = (uint64_t)pso.maxTotalThreadsPerThreadgroup;
    uint64_t xy = (uint64_t)tx * (uint64_t)ty;
    return xy <= max_t && xy <= max_t / (uint64_t)tz;
}

typedef enum { DISPATCH_DEFAULT, DISPATCH_GROUPS, DISPATCH_THREADS } DispatchMode;

static int32_t dispatch_compute(
    uint64_t ctx_id,
    uint64_t enc_id,
    DispatchMode mode,
    uint32_t x, uint32_t y, uint32_t z,
    uint32_t tx, uint32_t ty, uint32_t tz
) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
    int32_t rc = BLOOD_GPU_METAL_OK;
    do {
        EncoderSlot *e = find_compute_encoder(ctx, enc_id);
        if (!e) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; break; }
        if (!e->active_pipe) { rc = BLOOD_GPU_METAL_ERR_INVALID_PIPELINE; break; }
        if (mode == DISPATCH_THREADS && !ctx->supports_nonuniform_tg) {
            ctx_set_err(ctx, "device does not support non-uniform dispatchThreads");
            rc = BLOOD_GPU_METAL_ERR_INVALID_DESC;
            break;
        }
        id<MTLComputePipelineState> pso = (__bridge id<MTLComputePipelineState>)e->active_pipe;
        MTLSize tg;
        if (mode == DISPATCH_DEFAULT) {
            NSUInteger max_t = pso.maxTotalThreadsPerThreadgroup;
            NSUInteger max_w = ctx->device.maxThreadsPerThreadgroup.width;
            if (max_w < max_t) max_t = max_w;
            NSUInteger tg_x = (max_t < (NSUInteger)METAL_DEFAULT_TG_X) ? max_t : (NSUInteger)METAL_DEFAULT_TG_X;
            tg = MTLSizeMake(tg_x == 0u ? 1u : tg_x, 1u, 1u);
        } else {
            if (!tg_size_valid(ctx->device, pso, tx, ty, tz)) { rc = BLOOD_GPU_METAL_ERR_INVALID_DESC; break; }
            tg = MTLSizeMake(tx, ty, tz);
        }
        if (x > 0u && y > 0u && z > 0u) {
            id<MTLComputeCommandEncoder> ce = (__bridge id<MTLComputeCommandEncoder>)e->compute;
            MTLSize grid = MTLSizeMake(x, y, z);
            if (mode == DISPATCH_THREADS) [ce dispatchThreads:grid threadsPerThreadgroup:tg];
            else [ce dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        }
    } while (0);
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

int32_t blood_gpu_metal_dispatch_default(uint64_t ctx_id, uint64_t enc_id, uint32_t x, uint32_t y, uint32_t z) {
    return dispatch_compute(ctx_id, enc_id, DISPATCH_DEFAULT, x, y, z, 0u, 0u, 0u);
}

int32_t blood_gpu_metal_dispatch_threadgroups(
    uint64_t ctx_id, uint64_t enc_id, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t tx, uint32_t ty, uint32_t tz
) {
    return dispatch_compute(ctx_id, enc_id, DISPATCH_GROUPS, gx, gy, gz, tx, ty, tz);
}

int32_t blood_gpu_metal_dispatch_threads(
    uint64_t ctx_id, uint64_t enc_id, uint32_t width, uint32_t height, uint32_t depth, uint32_t tx, uint32_t ty, uint32_t tz
) {
    return dispatch_compute(ctx_id, enc_id, DISPATCH_THREADS, width, height, depth, tx, ty, tz);
}

int32_t blood_gpu_metal_end_compute(uint64_t ctx_id, uint64_t enc_id) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        if (e) {
            if (e->state == ENC_COMPUTE) {
                encoder_end_compute(e);
                e->state = ENC_OPEN;
                rc = BLOOD_GPU_METAL_OK;
            } else {
                encoder_clear(e);
            }
        }
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

/* --- Submission & fences --- */

int32_t blood_gpu_metal_submit(
    uint64_t ctx_id, uint64_t cmd_id, uint64_t *out_device_gen, uint64_t *out_serial
) {
    if (!out_device_gen || !out_serial) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    *out_device_gen = 0ULL;
    *out_serial = 0ULL;
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        drain_fences_locked(ctx);

        do {
            EncoderSlot *e = find_encoder(ctx, cmd_id);
            if (!e) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; break; }
            if (e->state != ENC_FINISHED || !e->cmd_buf) { encoder_clear(e); rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; break; }
            if (ctx->next_serial == UINT64_MAX) { encoder_clear(e); rc = BLOOD_GPU_METAL_ERR_SUBMIT_FAILED; break; }
            if (ctx->fences_len == ctx->fences_cap
                && !grow_array((void **)&ctx->fences, &ctx->fences_cap, sizeof(FenceEntry), SIZE_MAX / sizeof(FenceEntry))) {
                encoder_clear(e);
                rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY;
                break;
            }
            BloodMetalFence *fs = [[BloodMetalFence alloc] init];
            if (!fs) { encoder_clear(e); rc = BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY; break; }

            id<MTLCommandBuffer> cmd = (__bridge_transfer id<MTLCommandBuffer>)e->cmd_buf;
            e->cmd_buf = NULL;
            encoder_clear(e);

            atomic_init(&fs->state, FENCE_PENDING);
            fs->cmd = cmd;
            uint64_t serial = ++ctx->next_serial;
            uint64_t dgen = ctx->device_gen;
            ctx->fences[ctx->fences_len++] = (FenceEntry){ .serial = serial, .obj = (__bridge_retained void *)fs };
            *out_device_gen = dgen;
            *out_serial = serial;

            /* The block captures `fs` (not `ctx`), so destroying the device with work in flight is safe. */
            [cmd addCompletedHandler:^(id<MTLCommandBuffer> completed) {
                int32_t st = (completed.status == MTLCommandBufferStatusCompleted) ? FENCE_COMPLETED : FENCE_FAILED;
                atomic_store_explicit(&fs->state, st, memory_order_release);
            }];
            [cmd commit];
        } while (0);
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

uint32_t blood_gpu_metal_poll_fence(uint64_t ctx_id, uint64_t device_gen, uint64_t serial) {
    BloodMetalCtx *ctx = ctx_lock(ctx_id);
    if (!ctx) return 0u;
    uint32_t done = 0u;
    drain_fences_locked(ctx);
    if (serial > 0ULL && serial <= ctx->next_serial && device_gen == ctx->device_gen) {
        if (serial <= ctx->completed_through) {
            done = failed_serial_contains(ctx, serial) ? 0u : 1u;
        } else {
            size_t idx = (size_t)(serial - ctx->completed_through - 1ULL);
            if (idx < ctx->fences_len) {
                BloodMetalFence *fs = (__bridge BloodMetalFence *)ctx->fences[idx].obj;
                int32_t st = atomic_load_explicit(&fs->state, memory_order_acquire);
                if (st != FENCE_PENDING && fs->cmd) {
                    if (st == FENCE_FAILED) ctx_set_nserr(ctx, "MTLCommandBuffer execution failed", fs->cmd.error);
                    fs->cmd = nil;
                }
                done = (st == FENCE_COMPLETED) ? 1u : 0u;
            }
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return done;
}

int32_t blood_gpu_metal_wait_fence(uint64_t ctx_id, uint64_t device_gen, uint64_t serial) {
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        drain_fences_locked(ctx);
        if (serial == 0ULL || serial > ctx->next_serial || device_gen != ctx->device_gen) {
            pthread_mutex_unlock(&ctx->lock);
            return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        }
        if (serial <= ctx->completed_through) {
            bool failed = failed_serial_contains(ctx, serial);
            pthread_mutex_unlock(&ctx->lock);
            return failed ? BLOOD_GPU_METAL_ERR_SUBMIT_FAILED : BLOOD_GPU_METAL_OK;
        }
        size_t idx = (size_t)(serial - ctx->completed_through - 1ULL);
        if (idx >= ctx->fences_len) {
            pthread_mutex_unlock(&ctx->lock);
            return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        }
        BloodMetalFence *fs = (__bridge BloodMetalFence *)ctx->fences[idx].obj;
        id<MTLCommandBuffer> cmd = fs->cmd;
        int32_t st = atomic_load_explicit(&fs->state, memory_order_acquire);
        pthread_mutex_unlock(&ctx->lock);

        NSError *err = nil;
        if (cmd) {
            [cmd waitUntilCompleted];
            st = (cmd.status == MTLCommandBufferStatusCompleted) ? FENCE_COMPLETED : FENCE_FAILED;
            if (st == FENCE_FAILED) err = cmd.error;
            atomic_store_explicit(&fs->state, st, memory_order_release);

            pthread_mutex_lock(&ctx->lock);
            fs->cmd = nil;
            if (st == FENCE_FAILED) ctx_set_nserr(ctx, "MTLCommandBuffer execution failed", err);
            drain_fences_locked(ctx);
            pthread_mutex_unlock(&ctx->lock);
        }
        return (st == FENCE_COMPLETED) ? BLOOD_GPU_METAL_OK : BLOOD_GPU_METAL_ERR_SUBMIT_FAILED;
    }
}

/* --- Sibling C interop --- */

int32_t blood_gpu_metal_interop_encode(
    uint64_t ctx_id,
    uint64_t enc_id,
    const uint64_t *buf_ids,
    const uint32_t *required_usages,
    size_t buf_count,
    blood_gpu_metal_encode_fn cb,
    void *user_data
) {
    if (!cb || buf_count > BLOOD_GPU_METAL_MAX_INTEROP_BUFS || (buf_count > 0u && !buf_ids)) {
        return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    }
    @autoreleasepool {
        BloodMetalCtx *ctx = ctx_lock(ctx_id);
        if (!ctx) return BLOOD_GPU_METAL_ERR_INVALID_HANDLE;
        int32_t rc = BLOOD_GPU_METAL_OK;
        EncoderSlot *e = find_encoder(ctx, enc_id);
        if (!e || e->state != ENC_OPEN || !e->cmd_buf) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
        id<MTLBuffer> __unsafe_unretained bufs[BLOOD_GPU_METAL_MAX_INTEROP_BUFS];
        uint64_t sizes[BLOOD_GPU_METAL_MAX_INTEROP_BUFS];
        for (size_t i = 0; i < buf_count; ++i) {
            BufferSlot *s = find_buffer(ctx, buf_ids[i]);
            if (!s) { rc = BLOOD_GPU_METAL_ERR_INVALID_HANDLE; goto unlock; }
            if (required_usages && (s->usage & required_usages[i]) != required_usages[i]) {
                rc = BLOOD_GPU_METAL_ERR_INVALID_USAGE;
                goto unlock;
            }
            bufs[i] = (__bridge id<MTLBuffer>)s->obj;
            sizes[i] = s->size;
        }
        encoder_end_blit(e);
        char err_buf[METAL_ERR_CAP];
        err_buf[0] = '\0';
        rc = cb(
            ctx->device,
            (__bridge id<MTLCommandBuffer>)e->cmd_buf,
            bufs,
            sizes,
            buf_count,
            user_data,
            err_buf,
            sizeof(err_buf)
        );
        if (rc != BLOOD_GPU_METAL_OK && err_buf[0] != '\0') ctx_set_err(ctx, err_buf);
    unlock:
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}
