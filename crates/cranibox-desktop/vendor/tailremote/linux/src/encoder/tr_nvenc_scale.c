#include "tr_encoder_nvenc_internal.h"

static const char k_scale_rgb32_ptx[] =
    ".version 6.0\n"
    ".target sm_50\n"
    ".address_size 64\n"
    ".visible .entry scale_rgb32_bilinear(\n"
    "    .param .u64 p_src,\n"
    "    .param .u32 p_src_pitch,\n"
    "    .param .u32 p_src_w,\n"
    "    .param .u32 p_src_h,\n"
    "    .param .u64 p_dst,\n"
    "    .param .u32 p_dst_pitch,\n"
    "    .param .u32 p_dst_w,\n"
    "    .param .u32 p_dst_h\n"
    ") {\n"
    "    .reg .pred %p<3>;\n"
    "    .reg .u32 %r<32>;\n"
    "    .reg .u64 %rd<12>;\n"
    "    .reg .f32 %f<16>;\n"
    "    mov.u32 %r0, %ctaid.x;\n"
    "    mov.u32 %r1, %ntid.x;\n"
    "    mov.u32 %r2, %tid.x;\n"
    "    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
    "    mov.u32 %r4, %ctaid.y;\n"
    "    mov.u32 %r5, %ntid.y;\n"
    "    mov.u32 %r6, %tid.y;\n"
    "    mad.lo.u32 %r7, %r4, %r5, %r6;\n"
    "    ld.param.u32 %r8, [p_dst_w];\n"
    "    ld.param.u32 %r9, [p_dst_h];\n"
    "    setp.ge.u32 %p0, %r3, %r8;\n"
    "    setp.ge.u32 %p1, %r7, %r9;\n"
    "    or.pred %p2, %p0, %p1;\n"
    "    @%p2 bra DONE;\n"
    "    ld.param.u64 %rd0, [p_src];\n"
    "    ld.param.u32 %r10, [p_src_pitch];\n"
    "    ld.param.u32 %r11, [p_src_w];\n"
    "    ld.param.u32 %r12, [p_src_h];\n"
    "    ld.param.u64 %rd1, [p_dst];\n"
    "    ld.param.u32 %r13, [p_dst_pitch];\n"
    "    cvt.rn.f32.u32 %f0, %r3;\n"
    "    add.f32 %f0, %f0, 0f3f000000;\n"
    "    cvt.rn.f32.u32 %f1, %r11;\n"
    "    cvt.rn.f32.u32 %f2, %r8;\n"
    "    div.rn.f32 %f3, %f1, %f2;\n"
    "    fma.rn.f32 %f0, %f0, %f3, 0fbf000000;\n"
    "    sub.f32 %f4, %f1, 0f3f800000;\n"
    "    max.f32 %f0, %f0, 0f00000000;\n"
    "    min.f32 %f0, %f0, %f4;\n"
    "    cvt.rn.f32.u32 %f5, %r7;\n"
    "    add.f32 %f5, %f5, 0f3f000000;\n"
    "    cvt.rn.f32.u32 %f6, %r12;\n"
    "    cvt.rn.f32.u32 %f7, %r9;\n"
    "    div.rn.f32 %f8, %f6, %f7;\n"
    "    fma.rn.f32 %f5, %f5, %f8, 0fbf000000;\n"
    "    sub.f32 %f9, %f6, 0f3f800000;\n"
    "    max.f32 %f5, %f5, 0f00000000;\n"
    "    min.f32 %f5, %f5, %f9;\n"
    "    cvt.rmi.u32.f32 %r14, %f0;\n"
    "    cvt.rn.f32.u32 %f10, %r14;\n"
    "    sub.f32 %f10, %f0, %f10;\n"
    "    add.u32 %r15, %r14, 1;\n"
    "    sub.u32 %r16, %r11, 1;\n"
    "    min.u32 %r15, %r15, %r16;\n"
    "    cvt.rmi.u32.f32 %r17, %f5;\n"
    "    cvt.rn.f32.u32 %f11, %r17;\n"
    "    sub.f32 %f11, %f5, %f11;\n"
    "    add.u32 %r18, %r17, 1;\n"
    "    sub.u32 %r19, %r12, 1;\n"
    "    min.u32 %r18, %r18, %r19;\n"
    "    mul.wide.u32 %rd2, %r17, %r10;\n"
    "    add.u64 %rd2, %rd0, %rd2;\n"
    "    mul.wide.u32 %rd3, %r18, %r10;\n"
    "    add.u64 %rd3, %rd0, %rd3;\n"
    "    mul.wide.u32 %rd4, %r14, 4;\n"
    "    mul.wide.u32 %rd5, %r15, 4;\n"
    "    add.u64 %rd6, %rd2, %rd4;\n"
    "    ld.global.u32 %r20, [%rd6];\n"
    "    add.u64 %rd7, %rd2, %rd5;\n"
    "    ld.global.u32 %r21, [%rd7];\n"
    "    add.u64 %rd8, %rd3, %rd4;\n"
    "    ld.global.u32 %r22, [%rd8];\n"
    "    add.u64 %rd9, %rd3, %rd5;\n"
    "    ld.global.u32 %r23, [%rd9];\n"
    "    bfe.u32 %r24, %r20, 0, 8;\n"
    "    bfe.u32 %r25, %r21, 0, 8;\n"
    "    bfe.u32 %r26, %r22, 0, 8;\n"
    "    bfe.u32 %r27, %r23, 0, 8;\n"
    "    cvt.rn.f32.u32 %f12, %r24;\n"
    "    cvt.rn.f32.u32 %f13, %r25;\n"
    "    cvt.rn.f32.u32 %f14, %r26;\n"
    "    cvt.rn.f32.u32 %f15, %r27;\n"
    "    sub.f32 %f13, %f13, %f12;\n"
    "    fma.rn.f32 %f12, %f10, %f13, %f12;\n"
    "    sub.f32 %f15, %f15, %f14;\n"
    "    fma.rn.f32 %f14, %f10, %f15, %f14;\n"
    "    sub.f32 %f14, %f14, %f12;\n"
    "    fma.rn.f32 %f12, %f11, %f14, %f12;\n"
    "    cvt.rni.u32.f32 %r28, %f12;\n"
    "    min.u32 %r28, %r28, 255;\n"
    "    bfe.u32 %r24, %r20, 8, 8;\n"
    "    bfe.u32 %r25, %r21, 8, 8;\n"
    "    bfe.u32 %r26, %r22, 8, 8;\n"
    "    bfe.u32 %r27, %r23, 8, 8;\n"
    "    cvt.rn.f32.u32 %f12, %r24;\n"
    "    cvt.rn.f32.u32 %f13, %r25;\n"
    "    cvt.rn.f32.u32 %f14, %r26;\n"
    "    cvt.rn.f32.u32 %f15, %r27;\n"
    "    sub.f32 %f13, %f13, %f12;\n"
    "    fma.rn.f32 %f12, %f10, %f13, %f12;\n"
    "    sub.f32 %f15, %f15, %f14;\n"
    "    fma.rn.f32 %f14, %f10, %f15, %f14;\n"
    "    sub.f32 %f14, %f14, %f12;\n"
    "    fma.rn.f32 %f12, %f11, %f14, %f12;\n"
    "    cvt.rni.u32.f32 %r29, %f12;\n"
    "    min.u32 %r29, %r29, 255;\n"
    "    bfe.u32 %r24, %r20, 16, 8;\n"
    "    bfe.u32 %r25, %r21, 16, 8;\n"
    "    bfe.u32 %r26, %r22, 16, 8;\n"
    "    bfe.u32 %r27, %r23, 16, 8;\n"
    "    cvt.rn.f32.u32 %f12, %r24;\n"
    "    cvt.rn.f32.u32 %f13, %r25;\n"
    "    cvt.rn.f32.u32 %f14, %r26;\n"
    "    cvt.rn.f32.u32 %f15, %r27;\n"
    "    sub.f32 %f13, %f13, %f12;\n"
    "    fma.rn.f32 %f12, %f10, %f13, %f12;\n"
    "    sub.f32 %f15, %f15, %f14;\n"
    "    fma.rn.f32 %f14, %f10, %f15, %f14;\n"
    "    sub.f32 %f14, %f14, %f12;\n"
    "    fma.rn.f32 %f12, %f11, %f14, %f12;\n"
    "    cvt.rni.u32.f32 %r30, %f12;\n"
    "    min.u32 %r30, %r30, 255;\n"
    "    shl.b32 %r29, %r29, 8;\n"
    "    shl.b32 %r30, %r30, 16;\n"
    "    or.b32 %r31, %r28, %r29;\n"
    "    or.b32 %r31, %r31, %r30;\n"
    "    or.b32 %r31, %r31, 0xff000000;\n"
    "    mul.wide.u32 %rd10, %r7, %r13;\n"
    "    add.u64 %rd10, %rd1, %rd10;\n"
    "    mul.wide.u32 %rd11, %r3, 4;\n"
    "    add.u64 %rd10, %rd10, %rd11;\n"
    "    st.global.u32 [%rd10], %r31;\n"
    "DONE:\n"
    "    ret;\n"
    "}\n";

void tr_nvenc_scale_destroy(tr_nvenc_ctx_t *enc) {
    if (!enc) {
        return;
    }
    if (enc->cu_src_buf) {
        enc->libs.cuMemFree(enc->cu_src_buf);
        enc->cu_src_buf = 0;
        enc->cu_src_pitch = 0;
        enc->cu_src_w = 0;
        enc->cu_src_h = 0;
    }
    if (enc->scale_mod && enc->libs.cuModuleUnload) {
        enc->libs.cuModuleUnload(enc->scale_mod);
        enc->scale_mod = NULL;
        enc->scale_fn = NULL;
    }
}

static bool ensure_scale_kernel(tr_nvenc_ctx_t *enc) {
    if (enc->scale_fn) {
        return true;
    }
    if (enc->scale_ptx_failed ||
        !enc->libs.cuModuleLoadData ||
        !enc->libs.cuModuleGetFunction ||
        !enc->libs.cuLaunchKernel) {
        enc->scale_ptx_failed = true;
        return false;
    }
    CUresult rc = enc->libs.cuModuleLoadData(&enc->scale_mod, k_scale_rgb32_ptx);
    if (rc != CUDA_SUCCESS || !enc->scale_mod) {
        fprintf(stderr, "[nvenc] cuModuleLoadData(scale) failed: %d\n", (int)rc);
        enc->scale_ptx_failed = true;
        return false;
    }
    rc = enc->libs.cuModuleGetFunction(&enc->scale_fn, enc->scale_mod, "scale_rgb32_bilinear");
    if (rc != CUDA_SUCCESS || !enc->scale_fn) {
        fprintf(stderr, "[nvenc] cuModuleGetFunction(scale) failed: %d\n", (int)rc);
        if (enc->libs.cuModuleUnload) {
            enc->libs.cuModuleUnload(enc->scale_mod);
        }
        enc->scale_mod = NULL;
        enc->scale_ptx_failed = true;
        return false;
    }
    return true;
}

int tr_nvenc_scale_gpu(tr_nvenc_ctx_t *enc, const tr_frame_t *frame, size_t src_pitch) {
    if (!ensure_scale_kernel(enc)) {
        return -1;
    }
    if (enc->cu_src_w != frame->width || enc->cu_src_h != frame->height || !enc->cu_src_buf) {
        if (enc->cu_src_buf) {
            enc->libs.cuMemFree(enc->cu_src_buf);
            enc->cu_src_buf = 0;
            enc->cu_src_w = 0;
            enc->cu_src_h = 0;
        }
        CUresult alloc_rc = enc->libs.cuMemAllocPitch(&enc->cu_src_buf, &enc->cu_src_pitch,
                                                      (size_t)frame->width * 4U, frame->height, 16U);
        if (alloc_rc != CUDA_SUCCESS || !enc->cu_src_buf) {
            return -1;
        }
        enc->cu_src_w = frame->width;
        enc->cu_src_h = frame->height;
    }

    CUDA_MEMCPY2D cp;
    memset(&cp, 0, sizeof(cp));
    cp.srcMemoryType = CU_MEMORYTYPE_HOST;
    cp.srcHost       = frame->shm_data;
    cp.srcPitch      = src_pitch;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice     = enc->cu_src_buf;
    cp.dstPitch      = enc->cu_src_pitch;
    cp.WidthInBytes  = (size_t)frame->width * 4U;
    cp.Height        = frame->height;

    CUresult rc = enc->libs.cuMemcpy2DAsync
        ? enc->libs.cuMemcpy2DAsync(&cp, NULL)
        : enc->libs.cuMemcpy2D(&cp);
    if (rc != CUDA_SUCCESS) {
        return -1;
    }

    uint64_t src_ptr = (uint64_t)enc->cu_src_buf;
    uint32_t spitch  = (uint32_t)enc->cu_src_pitch;
    uint32_t sw      = frame->width;
    uint32_t sh      = frame->height;
    uint64_t dst_ptr = (uint64_t)enc->cu_buf;
    uint32_t dpitch  = (uint32_t)enc->cu_pitch;
    uint32_t dw      = enc->width;
    uint32_t dh      = enc->height;

    void *params[] = {
        &src_ptr, &spitch, &sw, &sh,
        &dst_ptr, &dpitch, &dw, &dh,
    };

    unsigned int grid_x = (dw + 15U) / 16U;
    unsigned int grid_y = (dh + 15U) / 16U;
    rc = enc->libs.cuLaunchKernel(enc->scale_fn,
                                  grid_x, grid_y, 1U,
                                  16U, 16U, 1U,
                                  0U, NULL, params, NULL);
    if (rc != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuLaunchKernel(scale) failed: %d\n", (int)rc);
        enc->scale_ptx_failed = true;
        return -1;
    }
    return 0;
}
