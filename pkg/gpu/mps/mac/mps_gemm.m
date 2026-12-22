/* Generic cached row-major Apple MPS GEMM encoder for `pkg/gpu/mps`.
 *
 * Encodes directly onto an open `gpu.metal` `MTLCommandBuffer` via `blood_gpu_metal_interop_encode`,
 * automatically closing any active internal blit encoder so compute shaders, buffer copies, and
 * MPS GEMMs compose inside a single command buffer with zero intermediate copies.
 */
#include "metal_interop.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MPS_DTYPE_F32  0u
#define MPS_DTYPE_F16  1u
#define MPS_DTYPE_BF16 2u
#define MPS_CACHE_CAP  256u

static pthread_mutex_t g_mps_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, MPSMatrixMultiplication *> *g_mm_cache = nil;
static NSMutableDictionary<NSString *, MPSNDArrayMatrixMultiplication *> *g_nd_cache = nil;

typedef struct {
    uint32_t m, n, k, batch;
    uint32_t trans_a, trans_b;
    float alpha, beta;
    uint32_t dtype, out_dtype;
    uint64_t a_offset, b_offset, c_offset;
    uint32_t lda, ldb, ldc;
    uint64_t a_stride, b_stride, c_stride;
    uint64_t a_id, b_id, c_id;
} GemmArgs;

typedef struct {
    uint64_t rows, cols;
    uint64_t row_bytes, mat_bytes, stride_bytes, total_bytes;
} MatrixSpan;

static inline bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0ULL && b > UINT64_MAX / a) return false;
    *out = a * b;
    return true;
}

static inline bool add_u64_checked(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) return false;
    *out = a + b;
    return true;
}

static inline uint64_t dtype_bytes(uint32_t dt) {
    if (dt == MPS_DTYPE_F32) return 4ULL;
    if (dt == MPS_DTYPE_F16 || dt == MPS_DTYPE_BF16) return 2ULL;
    return 0ULL;
}

static inline bool dtype_pair_supported(uint32_t in_dt, uint32_t out_dt) {
    if (in_dt == MPS_DTYPE_F32) return out_dt == MPS_DTYPE_F32;
    if (in_dt == MPS_DTYPE_F16) return out_dt == MPS_DTYPE_F16 || out_dt == MPS_DTYPE_F32;
    if (in_dt == MPS_DTYPE_BF16) return out_dt == MPS_DTYPE_BF16 || out_dt == MPS_DTYPE_F32;
    return false;
}

static inline bool to_mps_dtype(uint32_t dt, MPSDataType *out) {
    if (dt == MPS_DTYPE_F32) { *out = MPSDataTypeFloat32; return true; }
    if (dt == MPS_DTYPE_F16) { *out = MPSDataTypeFloat16; return true; }
    if (dt == MPS_DTYPE_BF16) {
        if (@available(macOS 14.0, *)) {
            *out = MPSDataTypeBFloat16;
            return true;
        }
    }
    return false;
}

static inline bool ranges_overlap(uint64_t off_a, uint64_t len_a, uint64_t off_b, uint64_t len_b) {
    return (off_a >= off_b) ? (off_a - off_b < len_b) : (off_b - off_a < len_a);
}

static inline uint32_t f32_bits(float v) {
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static int32_t compute_span(
    uint64_t rows, uint64_t cols, uint64_t batch,
    uint32_t ld_in, uint64_t stride_in,
    uint64_t elem_bytes, uint64_t byte_offset, uint64_t buf_size,
    bool require_packed, char *err_buf, size_t err_cap,
    MatrixSpan *out
) {
    if ((byte_offset % elem_bytes) != 0ULL) return BLOOD_GPU_METAL_ERR_UNALIGNED;
    uint64_t ld = (ld_in == 0u) ? cols : (uint64_t)ld_in;
    if (ld < cols || (require_packed && ld != cols)) {
        if (require_packed && ld != cols) {
            snprintf(err_buf, err_cap, "MPS bf16 GEMM requires packed leading dimensions and batch strides");
        }
        return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    }

    uint64_t mat_elems = 0ULL, row_bytes = 0ULL, mat_bytes = 0ULL;
    if (!mul_u64_checked(rows, ld, &mat_elems)
        || !mul_u64_checked(ld, elem_bytes, &row_bytes)
        || !mul_u64_checked(mat_elems, elem_bytes, &mat_bytes)) {
        return BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS;
    }

    uint64_t stride_bytes = mat_bytes;
    uint64_t total_bytes = mat_bytes;
    if (batch > 1ULL) {
        uint64_t stride = (stride_in == 0ULL) ? mat_elems : stride_in;
        if (stride < mat_elems || (require_packed && stride != mat_elems)) {
            if (require_packed && stride != mat_elems) {
                snprintf(err_buf, err_cap, "MPS bf16 GEMM requires packed leading dimensions and batch strides");
            }
            return BLOOD_GPU_METAL_ERR_INVALID_DESC;
        }
        uint64_t batch_span = 0ULL;
        if (!mul_u64_checked(stride, elem_bytes, &stride_bytes)
            || !mul_u64_checked(batch - 1ULL, stride_bytes, &batch_span)
            || !add_u64_checked(batch_span, mat_bytes, &total_bytes)) {
            return BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS;
        }
    }

    if (total_bytes > buf_size || byte_offset > buf_size - total_bytes) {
        return BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS;
    }
    *out = (MatrixSpan){
        .rows = rows, .cols = cols,
        .row_bytes = row_bytes, .mat_bytes = mat_bytes,
        .stride_bytes = stride_bytes, .total_bytes = total_bytes,
    };
    return BLOOD_GPU_METAL_OK;
}

static MPSMatrixDescriptor *make_matrix_desc(const MatrixSpan *s, uint32_t batch, MPSDataType dt) {
    if (batch > 1u) {
        return [MPSMatrixDescriptor matrixDescriptorWithRows:(NSUInteger)s->rows
                                                     columns:(NSUInteger)s->cols
                                                    matrices:(NSUInteger)batch
                                                    rowBytes:(NSUInteger)s->row_bytes
                                                 matrixBytes:(NSUInteger)s->stride_bytes
                                                    dataType:dt];
    }
    return [MPSMatrixDescriptor matrixDescriptorWithRows:(NSUInteger)s->rows
                                                 columns:(NSUInteger)s->cols
                                                rowBytes:(NSUInteger)s->row_bytes
                                                dataType:dt];
}

static void cache_insert(NSMutableDictionary * __strong *cache, NSString *key, id val) {
    if (!*cache) *cache = [[NSMutableDictionary alloc] initWithCapacity:32];
    if ((*cache).count >= MPS_CACHE_CAP && !(*cache)[key]) [*cache removeAllObjects];
    (*cache)[key] = val;
}

static int32_t encode_bf16_gemm(
    id<MTLDevice> device, id<MTLCommandBuffer> cmd_buf,
    id<MTLBuffer> ba, id<MTLBuffer> bb, id<MTLBuffer> bc,
    const GemmArgs *g, const MatrixSpan *sa, const MatrixSpan *sb,
    MPSDataType dt_in, MPSDataType dt_out,
    float alpha, float beta, bool has_c,
    char *err_buf, size_t err_cap
) {
    if (@available(macOS 15.0, *)) {
        NSArray<NSNumber *> *shape_a = (g->batch > 1u) ? @[@(g->batch), @(sa->rows), @(sa->cols)] : @[@(sa->rows), @(sa->cols)];
        NSArray<NSNumber *> *shape_b = (g->batch > 1u) ? @[@(g->batch), @(sb->rows), @(sb->cols)] : @[@(sb->rows), @(sb->cols)];
        NSArray<NSNumber *> *shape_c = (g->batch > 1u) ? @[@(g->batch), @(g->m), @(g->n)] : @[@(g->m), @(g->n)];

        MPSNDArrayDescriptor *da = [MPSNDArrayDescriptor descriptorWithDataType:dt_in shape:shape_a];
        MPSNDArrayDescriptor *db = [MPSNDArrayDescriptor descriptorWithDataType:dt_in shape:shape_b];
        MPSNDArrayDescriptor *dc = [MPSNDArrayDescriptor descriptorWithDataType:dt_out shape:shape_c];
        if (!da || !db || !dc) {
            snprintf(err_buf, err_cap, "failed to create MPSNDArrayDescriptor for GEMM");
            return BLOOD_GPU_METAL_ERR_INVALID_DESC;
        }
        da.preferPackedRows = YES;
        db.preferPackedRows = YES;
        dc.preferPackedRows = YES;
        if (g->trans_a) [da transposeDimension:0 withDimension:1];
        if (g->trans_b) [db transposeDimension:0 withDimension:1];

        MPSNDArray *ma = [[MPSNDArray alloc] initWithBuffer:ba offset:(NSUInteger)g->a_offset descriptor:da];
        MPSNDArray *mb = [[MPSNDArray alloc] initWithBuffer:bb offset:(NSUInteger)g->b_offset descriptor:db];
        MPSNDArray *mc = [[MPSNDArray alloc] initWithBuffer:bc offset:(NSUInteger)g->c_offset descriptor:dc];
        if (!ma || !mb || !mc) {
            snprintf(err_buf, err_cap, "failed to create MPSNDArray view for GEMM");
            return BLOOD_GPU_METAL_ERR_INVALID_DESC;
        }

        /* Apple's MPSNDArrayMatrixMultiplication ignores `mm.alpha` when `sourceCount == 2`.
         * Keep `sourceCount == 2` on `alpha == 1, beta == 0`, and use `sourceCount == 3` whenever
         * `beta != 0 || alpha != 1` (when `beta == 0`, MPS still omits reading `C`, including NaN/Inf). */
        bool use_three_srcs = has_c || (alpha != 1.0f);
        NSString *key = [NSString stringWithFormat:@"%llx_%u_%u_%u_%u_%u_%u_%u_%u_%u_%u_%u",
                         (unsigned long long)device.registryID, g->batch, g->m, g->n, g->k,
                         g->trans_a, g->trans_b, f32_bits(alpha), f32_bits(beta),
                         g->dtype, g->out_dtype, use_three_srcs ? 1u : 0u];

        pthread_mutex_lock(&g_mps_lock);
        MPSNDArrayMatrixMultiplication *mm = g_nd_cache[key];
        if (mm && mm.device != device) mm = nil;
        if (!mm) {
            mm = [[MPSNDArrayMatrixMultiplication alloc] initWithDevice:device sourceCount:(use_three_srcs ? 3u : 2u)];
            if (!mm) {
                pthread_mutex_unlock(&g_mps_lock);
                snprintf(err_buf, err_cap, "MPSNDArrayMatrixMultiplication init returned nil");
                return BLOOD_GPU_METAL_ERR_ENCODER_FAILED;
            }
            mm.alpha = (double)alpha;
            mm.beta = (double)beta;
            cache_insert(&g_nd_cache, key, mm);
        }
        [mm encodeToCommandBuffer:cmd_buf sourceArrays:(use_three_srcs ? @[ma, mb, mc] : @[ma, mb]) destinationArray:mc];
        pthread_mutex_unlock(&g_mps_lock);
        return BLOOD_GPU_METAL_OK;
    }
    snprintf(err_buf, err_cap, "MPS bf16 GEMM requires macOS 15.0 or newer");
    return BLOOD_GPU_METAL_ERR_INVALID_DESC;
}

static int32_t mps_gemm_encode_cb(
    id<MTLDevice> device,
    id<MTLCommandBuffer> cmd_buf,
    id<MTLBuffer> __unsafe_unretained const *bufs,
    const uint64_t *sizes,
    size_t buf_count,
    void *user_data,
    char *err_buf,
    size_t err_cap
) {
    (void)buf_count;
    @autoreleasepool {
        const GemmArgs *g = (const GemmArgs *)user_data;
        bool is_bf16 = (g->dtype == MPS_DTYPE_BF16);
        uint64_t eb_in = dtype_bytes(g->dtype);
        uint64_t eb_out = dtype_bytes(g->out_dtype);

        uint64_t a_rows = g->trans_a ? (uint64_t)g->k : (uint64_t)g->m;
        uint64_t a_cols = g->trans_a ? (uint64_t)g->m : (uint64_t)g->k;
        uint64_t b_rows = g->trans_b ? (uint64_t)g->n : (uint64_t)g->k;
        uint64_t b_cols = g->trans_b ? (uint64_t)g->k : (uint64_t)g->n;

        MatrixSpan sa, sb, sc;
        int32_t rc = compute_span(a_rows, a_cols, g->batch, g->lda, g->a_stride, eb_in, g->a_offset, sizes[0], is_bf16, err_buf, err_cap, &sa);
        if (rc != BLOOD_GPU_METAL_OK) return rc;
        rc = compute_span(b_rows, b_cols, g->batch, g->ldb, g->b_stride, eb_in, g->b_offset, sizes[1], is_bf16, err_buf, err_cap, &sb);
        if (rc != BLOOD_GPU_METAL_OK) return rc;
        rc = compute_span(g->m, g->n, g->batch, g->ldc, g->c_stride, eb_out, g->c_offset, sizes[2], is_bf16, err_buf, err_cap, &sc);
        if (rc != BLOOD_GPU_METAL_OK) return rc;

        if ((g->a_id == g->c_id && ranges_overlap(g->a_offset, sa.total_bytes, g->c_offset, sc.total_bytes))
            || (g->b_id == g->c_id && ranges_overlap(g->b_offset, sb.total_bytes, g->c_offset, sc.total_bytes))) {
            snprintf(err_buf, err_cap, "MPS GEMM output buffer range overlaps an input buffer range");
            return BLOOD_GPU_METAL_ERR_INVALID_USAGE;
        }

        MPSDataType dt_in = MPSDataTypeFloat32, dt_out = MPSDataTypeFloat32;
        if (!to_mps_dtype(g->dtype, &dt_in) || !to_mps_dtype(g->out_dtype, &dt_out)) {
            snprintf(err_buf, err_cap, "unsupported MPS data type on this macOS version");
            return BLOOD_GPU_METAL_ERR_INVALID_DESC;
        }

        id<MTLBuffer> ba = bufs[0], bb = bufs[1], bc = bufs[2];
        float alpha = g->alpha;
        bool has_c = (g->beta != 0.0f);
        float beta = has_c ? g->beta : 0.0f;

        if (is_bf16) {
            return encode_bf16_gemm(device, cmd_buf, ba, bb, bc, g, &sa, &sb, dt_in, dt_out, alpha, beta, has_c, err_buf, err_cap);
        }

        /* Apple's `MPSMatrixMultiplication` ignores `MPSMatrixDescriptor.matrixBytes` and steps by
         * `rows * rowBytes`, silently reading/corrupting padding when a batch stride is non-packed.
         * Use one 2D encode per slice whenever any operand has a custom batch stride. */
        bool strided_batch = g->batch > 1u
            && (sa.stride_bytes != sa.mat_bytes || sb.stride_bytes != sb.mat_bytes || sc.stride_bytes != sc.mat_bytes);
        uint32_t desc_batch = strided_batch ? 1u : g->batch;

        MPSMatrixDescriptor *da = make_matrix_desc(&sa, desc_batch, dt_in);
        MPSMatrixDescriptor *db = make_matrix_desc(&sb, desc_batch, dt_in);
        MPSMatrixDescriptor *dc = make_matrix_desc(&sc, desc_batch, dt_out);
        if (!da || !db || !dc) {
            snprintf(err_buf, err_cap, "failed to create MPSMatrixDescriptor for GEMM");
            return BLOOD_GPU_METAL_ERR_INVALID_DESC;
        }

        NSString *key = [NSString stringWithFormat:@"%llx_%u_%u_%u_%u_%u_%u_%u_%u_%u_%u",
                         (unsigned long long)device.registryID, desc_batch, g->m, g->n, g->k,
                         g->trans_a, g->trans_b, f32_bits(alpha), f32_bits(beta), g->dtype, g->out_dtype];

        pthread_mutex_lock(&g_mps_lock);
        MPSMatrixMultiplication *mm = g_mm_cache[key];
        if (mm && mm.device != device) mm = nil;
        if (!mm) {
            mm = [[MPSMatrixMultiplication alloc] initWithDevice:device
                                                   transposeLeft:(g->trans_a != 0u)
                                                  transposeRight:(g->trans_b != 0u)
                                                      resultRows:(NSUInteger)g->m
                                                   resultColumns:(NSUInteger)g->n
                                                 interiorColumns:(NSUInteger)g->k
                                                           alpha:(double)alpha
                                                            beta:(double)beta];
            if (!mm) {
                pthread_mutex_unlock(&g_mps_lock);
                snprintf(err_buf, err_cap, "MPSMatrixMultiplication init returned nil");
                return BLOOD_GPU_METAL_ERR_ENCODER_FAILED;
            }
            if (desc_batch > 1u) {
                mm.batchStart = 0u;
                mm.batchSize = (NSUInteger)desc_batch;
            }
            cache_insert(&g_mm_cache, key, mm);
        }

        uint32_t slices = strided_batch ? g->batch : 1u;
        for (uint32_t bi = 0u; bi < slices; ++bi) {
            @autoreleasepool {
                MPSMatrix *ma = [[MPSMatrix alloc] initWithBuffer:ba offset:(NSUInteger)(g->a_offset + (uint64_t)bi * sa.stride_bytes) descriptor:da];
                MPSMatrix *mb = [[MPSMatrix alloc] initWithBuffer:bb offset:(NSUInteger)(g->b_offset + (uint64_t)bi * sb.stride_bytes) descriptor:db];
                MPSMatrix *mc = [[MPSMatrix alloc] initWithBuffer:bc offset:(NSUInteger)(g->c_offset + (uint64_t)bi * sc.stride_bytes) descriptor:dc];
                if (!ma || !mb || !mc) {
                    pthread_mutex_unlock(&g_mps_lock);
                    snprintf(err_buf, err_cap, "failed to create MPSMatrix view for GEMM");
                    return BLOOD_GPU_METAL_ERR_INVALID_DESC;
                }
                [mm encodeToCommandBuffer:cmd_buf leftMatrix:ma rightMatrix:mb resultMatrix:mc];
            }
        }
        pthread_mutex_unlock(&g_mps_lock);
        return BLOOD_GPU_METAL_OK;
    }
}

int32_t blood_gpu_mps_gemm(
    uint64_t ctx_id, uint64_t enc_id, uint64_t a_id, uint64_t b_id, uint64_t c_id,
    uint32_t m, uint32_t n, uint32_t k, uint32_t batch,
    uint32_t trans_a, uint32_t trans_b, float alpha, float beta,
    uint32_t dtype, uint32_t out_dtype,
    uint64_t a_offset, uint64_t b_offset, uint64_t c_offset,
    uint32_t lda, uint32_t ldb, uint32_t ldc,
    uint64_t a_stride, uint64_t b_stride, uint64_t c_stride
) {
    if (m == 0u || n == 0u || k == 0u || batch == 0u || trans_a > 1u || trans_b > 1u) {
        return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    }
    if (!dtype_pair_supported(dtype, out_dtype)) return BLOOD_GPU_METAL_ERR_INVALID_DESC;
    GemmArgs args = {
        .m = m, .n = n, .k = k, .batch = batch,
        .trans_a = trans_a, .trans_b = trans_b,
        .alpha = alpha, .beta = beta,
        .dtype = dtype, .out_dtype = out_dtype,
        .a_offset = a_offset, .b_offset = b_offset, .c_offset = c_offset,
        .lda = lda, .ldb = ldb, .ldc = ldc,
        .a_stride = a_stride, .b_stride = b_stride, .c_stride = c_stride,
        .a_id = a_id, .b_id = b_id, .c_id = c_id,
    };
    const uint64_t buf_ids[3] = { a_id, b_id, c_id };
    const uint32_t usages[3] = { BLOOD_GPU_BUF_STORAGE, BLOOD_GPU_BUF_STORAGE, BLOOD_GPU_BUF_STORAGE };
    return blood_gpu_metal_interop_encode(ctx_id, enc_id, buf_ids, usages, 3u, mps_gemm_encode_cb, &args);
}
