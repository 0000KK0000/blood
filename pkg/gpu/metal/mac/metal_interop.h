/* Shared status codes and narrow C interop for `pkg/gpu/metal` and sibling Metal-backed
 * packages (such as `pkg/gpu/mps`).
 *
 * Raw Metal pointers never cross Blood FFI: callers pass opaque generation-tagged `uint64_t`
 * context, encoder, and buffer IDs obtained from `gpu.metal.Metal`.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes matching `gpu.Error` (mapped in `pkg/gpu/metal/metal.blood`). */
#define BLOOD_GPU_METAL_OK                   0
#define BLOOD_GPU_METAL_ERR_NO_DEVICE        (-1)
#define BLOOD_GPU_METAL_ERR_DEVICE_LOST      (-2)
#define BLOOD_GPU_METAL_ERR_OUT_OF_MEMORY    (-3)
#define BLOOD_GPU_METAL_ERR_INVALID_DESC     (-4)
#define BLOOD_GPU_METAL_ERR_INVALID_USAGE    (-5)
#define BLOOD_GPU_METAL_ERR_OUT_OF_BOUNDS    (-6)
#define BLOOD_GPU_METAL_ERR_UNALIGNED        (-7)
#define BLOOD_GPU_METAL_ERR_INVALID_SHADER   (-8)
#define BLOOD_GPU_METAL_ERR_INVALID_PIPELINE (-9)
#define BLOOD_GPU_METAL_ERR_INVALID_HANDLE   (-10)
#define BLOOD_GPU_METAL_ERR_ENCODER_FAILED   (-11)
#define BLOOD_GPU_METAL_ERR_SUBMIT_FAILED    (-12)

/* Buffer usage bits matching `pkg/gpu/handles.blood`. */
#define BLOOD_GPU_BUF_MAP_READ  0x0001u
#define BLOOD_GPU_BUF_COPY_SRC  0x0004u
#define BLOOD_GPU_BUF_COPY_DST  0x0008u
#define BLOOD_GPU_BUF_UNIFORM   0x0040u
#define BLOOD_GPU_BUF_STORAGE   0x0080u

#define BLOOD_GPU_METAL_MAX_INTEROP_BUFS 8u

#ifdef __OBJC__
#import <Metal/Metal.h>

/* Callback run inside an `@autoreleasepool` while holding the device context lock. `cmd_buf` has
 * no active compute or blit encoder on entry, and `cb` must end any encoder it creates before
 * returning. A non-zero return with a non-empty NUL-terminated `err_buf` updates `last_error`.
 */
typedef int32_t (*blood_gpu_metal_encode_fn)(
    id<MTLDevice> device,
    id<MTLCommandBuffer> cmd_buf,
    id<MTLBuffer> __unsafe_unretained const *bufs,
    const uint64_t *sizes,
    size_t buf_count,
    void *user_data,
    char *err_buf,
    size_t err_cap
);

/* Validates `ctx_id`, confirms `enc_id` is open (not in a compute pass or finished), resolves
 * `buf_count` (<= `BLOOD_GPU_METAL_MAX_INTEROP_BUFS`) live buffers in `ctx_id` (each carrying its
 * non-zero `required_usages[i]` bits), ends any active internal blit encoder on `enc_id`, and
 * invokes `cb` while holding the context mutex.
 */
int32_t blood_gpu_metal_interop_encode(
    uint64_t ctx_id,
    uint64_t enc_id,
    const uint64_t *buf_ids,
    const uint32_t *required_usages,
    size_t buf_count,
    blood_gpu_metal_encode_fn cb,
    void *user_data
);
#endif

#ifdef __cplusplus
}
#endif
