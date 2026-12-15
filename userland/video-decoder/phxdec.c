// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
// Copyright (c) 2026 rdna3-macos contributors
//
// phxdec: a VideoToolbox decoder on VCN 4.0 for H.264 8-bit, HEVC Main / Main 10 and AV1 Main 8 / 10-bit, all 4:2:0.
// FFmpeg's libavcodec (our LGPL build, libavcodec_phx) parses the stream and decodes through Vulkan Video on RADV, used
// directly as an ICD the way the Metal plugin uses it. Each picture is copied by the GPU into an IOSurface-backed pixel
// buffer of the session's pool (420v / 420f, x420 / xf20).
//
// Adapted from Vermilion src/video-decoder/phxdec_hevc.c. Ours: H.264, the stream checks, the crop offset, path lookup
// next to this library, the kill switches, GPU waits with a time limit, spec-derived H.264 reordering. Not taken: the
// tracing, the pool experiments and libavutil's per-frame surface import.
//
// Entry points: PhxDecHEVC_CreateInstance (the factory, every codec) and phxdec_register() (called by the Metal plugin
// in each Metal process). The names are the ones the plugin looks up.
// Off switches, read when a session is created: the files phxdec-off (everything), phxdec-off-h264, phxdec-off-hevc and
// phxdec-off-av1 in the nvmtl directory. VideoToolbox then uses Apple's decoder.
// Environment: PHXDEC_ICD (RADV to use), PHXDEC_LOG=1 (log to stderr), PHXDEC_DOWNLOAD=1 (copy with the CPU).
#include "phx_vtdec.h"
#include "phxdec_copy.h"
#include "phxdec_paths.h"
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <libgen.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>

// One line per session event, never per picture: to the unified log, and to stderr with PHXDEC_LOG=1.
static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "phxdec[%{public}s]: %{public}s", getprogname(), b);
    const char *e = getenv("PHXDEC_LOG");
    if (e && e[0] == '1')
        fprintf(stderr, "phxdec: %s\n", b);
}
#define FCC(c) (char)((c) >> 24), (char)((c) >> 16), (char)((c) >> 8), (char)(c)

// ---- codecs and stream checks: anything VCN cannot decode is refused in StartSession, where VideoToolbox still falls
// back to Apple's decoder ----
typedef enum { PHX_H264, PHX_HEVC, PHX_AV1 } PhxCodec;
static const struct {
    const char *name, *off;
    enum AVCodecID id;
    int max_w, max_h;   // what RADV reports for VCN 4.0
} kCodec[] = {
    [PHX_H264] = {"H.264", "phxdec-off-h264", AV_CODEC_ID_H264, 4096, 4096},
    [PHX_HEVC] = {"HEVC", "phxdec-off-hevc", AV_CODEC_ID_HEVC, 8192, 4352},
    [PHX_AV1] = {"AV1", "phxdec-off-av1", AV_CODEC_ID_AV1, 8192, 4352},
};
#define PHX_MIN_DIM 128

static int codec_of(FourCharCode c)
{
    return c == 'avc1' ? PHX_H264 : c == 'hvc1' || c == 'hev1' ? PHX_HEVC : c == 'av01' ? PHX_AV1 : -1;
}

typedef struct { const uint8_t *p; size_t n, bit; int bad; } Bits;   // n in bytes, emulation prevention already removed
static unsigned bits(Bits *b, int k)
{
    unsigned v = 0;
    for (; k > 0; k--, b->bit++) {
        if (b->bit >= b->n * 8) {
            b->bad = 1;
            return 0;
        }
        v = v << 1 | (b->p[b->bit >> 3] >> (7 - (b->bit & 7)) & 1);
    }
    return v;
}
static unsigned ue(Bits *b)
{
    int z = 0;
    while (!b->bad && !bits(b, 1))
        if (++z > 31)
            b->bad = 1;
    return b->bad ? 0 : (1u << z) - 1 + bits(b, z);
}

// avcC: 8-bit 4:2:0 progressive Baseline, Main or High. Returns the bit depth (8), or 0 with *why.
static int check_avcc(const uint8_t *c, size_t n, const char **why)
{
    *why = "bad avcC";
    if (n < 8 || c[0] != 1 || (c[5] & 31) < 1)
        return 0;
    for (size_t o = 6, k = 0; k < (size_t)(c[5] & 31); k++) {
        if (o + 2 > n)
            return 0;
        const size_t l = (size_t)c[o] << 8 | c[o + 1];
        o += 2;
        if (l < 4 || o + l > n)
            return 0;
        uint8_t r[256];
        size_t m = 0;
        for (size_t i = 1; i < l && m < sizeof(r); i++)   // after the NAL header
            if (!(i > 2 && i + 1 < l && c[o + i] == 3 && !c[o + i - 1] && !c[o + i - 2]))
                r[m++] = c[o + i];
        o += l;
        Bits b = {r, m, 0, 0};
        const unsigned profile = bits(&b, 8);
        bits(&b, 16);
        ue(&b);
        if (profile != 66 && profile != 77 && profile != 100) {
            *why = "H.264 profile";
            return 0;
        }
        if (profile == 100) {
            const unsigned chroma = ue(&b), luma8 = ue(&b), chroma8 = ue(&b);
            bits(&b, 1);
            if (!b.bad && (chroma != 1 || luma8 || chroma8)) {
                *why = "not 8-bit 4:2:0";
                return 0;
            }
            if (bits(&b, 1))
                for (int i = 0; i < 8 && !b.bad; i++)
                    if (bits(&b, 1))
                        for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64) && !b.bad; j++) {
                            if (next) {
                                const unsigned u = ue(&b);
                                next = (last + (u & 1 ? (int)((u + 1) / 2) : -(int)(u / 2)) + 256) & 255;
                            }
                            last = next ? next : last;
                        }
        }
        ue(&b);
        const unsigned poc = ue(&b);
        if (poc == 0)
            ue(&b);
        else if (poc == 1) {
            bits(&b, 1);
            ue(&b);   // signed, but only their length matters here
            ue(&b);
            for (unsigned i = ue(&b); i && !b.bad; i--)
                ue(&b);
        }
        ue(&b);
        bits(&b, 1);
        ue(&b);
        ue(&b);
        const unsigned frame_mbs_only = bits(&b, 1);
        if (b.bad)
            return 0;
        if (!frame_mbs_only) {
            *why = "interlaced";
            return 0;
        }
    }
    return 8;
}

static int check_hvcc(const uint8_t *c, size_t n, const char **why)
{
    *why = "bad hvcC";
    if (n < 23 || c[0] != 1)
        return 0;
    *why = "not HEVC Main or Main 10";
    const int profile = c[1] & 31, luma = 8 + (c[17] & 7), chroma = 8 + (c[18] & 7);
    if ((profile != 1 && profile != 2) || (c[16] & 3) != 1 || luma != chroma || (luma != 8 && luma != 10))
        return 0;
    return luma;
}

static int check_av1c(const uint8_t *c, size_t n, const char **why)
{
    *why = "not AV1 Main 4:2:0";   // byte 1: seq_profile; byte 2: high_bitdepth 0x40, twelve_bit 0x20, monochrome 0x10, subsampling 0x0c
    if (n < 4 || (c[0] & 0x7f) != 1 || c[1] >> 5 || (c[2] & 0x30) || (c[2] & 0x0c) != 0x0c)
        return 0;
    return c[2] & 0x40 ? 10 : 8;
}

// ---- engine: libavcodec + the Vulkan hwaccel ----
typedef struct {
    AVCodecContext *avctx;
    AVBufferRef *hwdev;
    AVPacket *pkt;
    AVFrame *hw, *sw;
    PFN_vkWaitSemaphores wait_sems;
    PhxCopier *copier;   // NULL: download and copy with the CPU
} PhxEngine;

static enum AVPixelFormat phx_get_format(AVCodecContext *c, const enum AVPixelFormat *fmts)
{
    (void)c;
    for (const enum AVPixelFormat *f = fmts; *f != AV_PIX_FMT_NONE; f++)
        if (*f == AV_PIX_FMT_VULKAN)
            return *f;
    note("the Vulkan hwaccel was not offered");
    return AV_PIX_FMT_NONE;   // never decode in software here
}

static void engine_close(PhxEngine *e)
{
    if (!e)
        return;
    phx_copier_destroy(e->copier);
    avcodec_free_context(&e->avctx);
    av_buffer_unref(&e->hwdev);
    av_packet_free(&e->pkt);
    av_frame_free(&e->hw);
    av_frame_free(&e->sw);
    free(e);
}

// RADV: PHXDEC_ICD, else the copy next to this library (the one the Metal plugin loads too), else the nvmtl directory's.
static void set_icd_once(void)
{
    const char *icd = getenv("PHXDEC_ICD");
    char path[1200];
    if (!icd || !*icd) {
        Dl_info di;
        char dir[1024] = "";
        if (dladdr((const void *)set_icd_once, &di) && di.dli_fname)
            strlcpy(dir, di.dli_fname, sizeof(dir));
        snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dirname(dir));
        for (int i = 0; access(path, R_OK) && i < PHX_NVMTL_DIRS; i++)
            snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", phx_nvmtl_dirs[i]);
        icd = path;
    }
    setenv("FFPHX_VK_ICD", icd, 0);
}

static PhxEngine *engine_open(PhxCodec codec, const uint8_t *extra, size_t n)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, set_icd_once);
    const AVCodec *dec = avcodec_find_decoder(kCodec[codec].id);
    PhxEngine *e = calloc(1, sizeof(*e));
    if (!dec || !e)
        goto fail;
    int r = av_hwdevice_ctx_create(&e->hwdev, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
    if (r < 0) {
        note("no Vulkan device (%d)", r);
        goto fail;
    }
    const AVVulkanDeviceContext *vk = ((AVHWDeviceContext *)e->hwdev->data)->hwctx;
    int video = 0;
    for (int i = 0; i < vk->nb_qf; i++)
        video |= (vk->qf[i].flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0;
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr");
    if (gdpa)
        e->wait_sems = (PFN_vkWaitSemaphores)gdpa(vk->act_dev, "vkWaitSemaphores");
    if (!video || !e->wait_sems) {
        note("no video decode queue on this device (VCN is not up)");
        goto fail;
    }
    const char *dl = getenv("PHXDEC_DOWNLOAD");
    if (!(dl && dl[0] == '1'))
        e->copier = phx_copier_create(e->hwdev);
    e->avctx = avcodec_alloc_context3(dec);
    e->pkt = av_packet_alloc();
    e->hw = av_frame_alloc();
    e->sw = av_frame_alloc();
    if (!e->avctx || !e->pkt || !e->hw || !e->sw || !(e->avctx->extradata = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE)))
        goto fail;
    memcpy(e->avctx->extradata, extra, n);
    e->avctx->extradata_size = (int)n;
    e->avctx->hw_device_ctx = av_buffer_ref(e->hwdev);
    e->avctx->get_format = phx_get_format;
    e->avctx->thread_count = 1;
    // one picture out per sample, in decode order (patches/ffmpeg 0001 and 0002)
    e->avctx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
    if (codec == PHX_H264)   // a stream that does not state its reorder depth gets the one its level allows, not a guess
        e->avctx->strict_std_compliance = FF_COMPLIANCE_STRICT;
    if ((r = avcodec_open2(e->avctx, dec, NULL)) < 0) {
        note("avcodec_open2: %d", r);
        goto fail;
    }
    return e;
fail:
    engine_close(e);
    return NULL;
}

// Waits until VCN has finished the picture: its image semaphores have reached their values.
static int wait_decoded(const PhxEngine *e, const AVFrame *hw)
{
    AVHWFramesContext *fc = (AVHWFramesContext *)hw->hw_frames_ctx->data;
    AVVulkanFramesContext *vfc = fc->hwctx;
    const AVVulkanDeviceContext *vk = fc->device_ctx->hwctx;
    AVVkFrame *f = (AVVkFrame *)hw->data[0];
    VkSemaphore sems[AV_NUM_DATA_POINTERS];
    uint64_t vals[AV_NUM_DATA_POINTERS];
    uint32_t n = 0;
    vfc->lock_frame(fc, f);
    for (int i = 0; i < AV_NUM_DATA_POINTERS && f->img[i]; i++) {
        sems[n] = f->sem[i];
        vals[n++] = f->sem_value[i];
    }
    vfc->unlock_frame(fc, f);
    const VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, n, sems, vals};
    return e->wait_sems(vk->act_dev, &wi, PHXDEC_GPU_TIMEOUT_NS) == VK_SUCCESS ? 0 : -1;
}

static OSStatus download_to_pixbuf(const AVFrame *hw, CVPixelBufferRef pb)
{
    AVFrame *s = av_frame_alloc();
    if (!s || av_hwframe_transfer_data(s, hw, 0) < 0) {
        av_frame_free(&s);
        return kVTVideoDecoderMalfunctionErr;
    }
    if (CVPixelBufferGetPlaneCount(pb) != 2 || CVPixelBufferLockBaseAddress(pb, 0)) {
        av_frame_free(&s);
        return kVTAllocationFailedErr;
    }
    const size_t bpp = s->format == AV_PIX_FMT_P010 ? 2 : 1, x0 = hw->crop_left, y0 = hw->crop_top;
    for (int p = 0; p < 2; p++) {
        uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(pb, p);
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, p), rows = CVPixelBufferGetHeightOfPlane(pb, p);
        const size_t w = FFMIN(((size_t)s->width - x0) * bpp, stride);   // plane 1 is interleaved CbCr: the same byte width
        const size_t h = FFMIN(((size_t)s->height - y0 + (size_t)p) >> p, rows);
        for (size_t y = 0; y < h; y++)
            memcpy(dst + y * stride, s->data[p] + (y + (y0 >> p)) * (size_t)s->linesize[p] + x0 * bpp, w);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    av_frame_free(&s);
    return noErr;
}

// Decodes one sample; *got = a picture came out, in e->hw (at most one with LOW_DELAY).
static int engine_decode(PhxEngine *e, CMBlockBufferRef bb, int64_t pts, int *got)
{
    const size_t n = bb ? CMBlockBufferGetDataLength(bb) : 0;
    *got = 0;
    av_packet_unref(e->pkt);
    if (!n || n > INT_MAX / 2 || av_new_packet(e->pkt, (int)n) < 0 || CMBlockBufferCopyDataBytes(bb, 0, n, e->pkt->data))
        return AVERROR_INVALIDDATA;
    e->pkt->pts = pts;
    int r = avcodec_send_packet(e->avctx, e->pkt);
    if (r < 0 && r != AVERROR(EAGAIN))
        return r;
    r = avcodec_receive_frame(e->avctx, e->hw);
    if (r < 0)
        return r == AVERROR(EAGAIN) ? 0 : r;
    while (avcodec_receive_frame(e->avctx, e->sw) == 0)   // never more than one with LOW_DELAY; if so, keep the newest
        FFSWAP(AVFrame *, e->hw, e->sw);
    *got = e->hw->hw_frames_ctx != NULL;
    return *got ? 0 : AVERROR_BUG;
}

// ---- the VideoToolbox decoder object ----
// DecodeFrame hands the sample to VCN and returns; the session's worker thread waits for each picture, copies it and
// emits it, in the order of the samples. So VCN works on the next picture while the last one is copied. That matters
// beyond the overlap: when VCN is idle for about 1 ms between pictures the SMU lowers its clock, and a 4K picture takes
// 15 ms instead of 4.5. A client that did not ask for asynchronous decoding gets its picture before DecodeFrame returns.
#define PHX_JOBS 4
typedef struct {
    enum { JOB_PICTURE, JOB_DROPPED, JOB_ERROR, JOB_FLUSH } kind;
    VTVideoDecoderFrame f;
    AVFrame *hw;
    CMTime pts;
    OSStatus status;
    int hold;   // presentation order wanted: the pictures this stream may reorder; -1 = emit at once
} PhxJob;

typedef struct {
    pthread_mutex_t lock;   // the decode side: one DecodeFrame, StartSession, ... at a time
    VTVideoDecoderSession session;
    CMVideoFormatDescriptionRef fd;
    PhxEngine *eng;
    PhxCodec codec;
    int failures;
    uint64_t frames, ns_decode;

    pthread_mutex_t jlock;   // the job queue
    pthread_cond_t jcond;
    PhxJob jobs[PHX_JOBS];
    unsigned head, njobs;   // a job counts until the worker is done with it
    int running, stopping, dead;
    pthread_t worker;

    // Only the worker touches these while it runs. q: with kVTDecodeFrame_EnableTemporalProcessing the client wants
    // pictures in presentation order, and libavcodec hands them over in decode order here. So as many as the stream may
    // reorder wait, and the lowest PTS goes out first.
    uint64_t emitted, errors, ns_wait, ns_copy;
    struct { VTVideoDecoderFrame f; CVPixelBufferRef pb; CMTime pts; } q[17];
    int nq;
} PhxDec;
#define ST(d) ((PhxDec *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)(d)))

static void emit(PhxDec *p, VTVideoDecoderFrame f, OSStatus st, VTDecodeInfoFlags info, CVPixelBufferRef pb)
{
    if (p->session)
        VTDecoderSessionEmitDecodedFrame(p->session, f, st, info, pb);
}

static void emit_lowest(PhxDec *p)
{
    int m = 0;
    for (int i = 1; i < p->nq; i++)
        if (CMTimeCompare(p->q[i].pts, p->q[m].pts) < 0)
            m = i;
    const VTVideoDecoderFrame f = p->q[m].f;
    CVPixelBufferRef pb = p->q[m].pb;
    p->q[m] = p->q[--p->nq];
    emit(p, f, noErr, 0, pb);
    CFRelease(pb);
}

// The decoded picture in a buffer of the session's pool.
static OSStatus picture_out(PhxDec *p, AVFrame *hw, CVPixelBufferRef *out)
{
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (wait_decoded(p->eng, hw)) {
        note("the GPU did not finish picture %llu: session stopped", (unsigned long long)p->emitted);
        return kVTVideoDecoderMalfunctionErr;
    }
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(p->session);
    if (!pool || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, out) || !*out)
        return kVTAllocationFailedErr;
    OSStatus st = noErr;
    const int r = p->eng->copier ? phx_copier_copy(p->eng->copier, hw, *out) : -1;
    if (r < 0) {
        if (p->eng->copier) {
            note("GPU copy failed (%d): CPU copies from now on", r);
            phx_copier_destroy(p->eng->copier);
            p->eng->copier = NULL;
        }
        st = download_to_pixbuf(hw, *out);
    }
    p->ns_wait += t1 - t0;
    p->ns_copy += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t1;
    if (st != noErr) {
        CFRelease(*out);
        *out = NULL;
    }
    return st;
}

static void do_job(PhxDec *p, PhxJob *j, int dead)
{
    CVPixelBufferRef pb = NULL;
    if (j->kind == JOB_FLUSH) {
        while (p->nq)
            emit_lowest(p);
        return;
    }
    if (j->kind == JOB_PICTURE) {
        j->status = dead ? kVTVideoDecoderMalfunctionErr : picture_out(p, j->hw, &pb);
        av_frame_free(&j->hw);
        if (j->status == kVTVideoDecoderMalfunctionErr) {
            pthread_mutex_lock(&p->jlock);
            p->dead = 1;
            pthread_mutex_unlock(&p->jlock);
        }
        if (j->status != noErr)
            j->kind = JOB_ERROR;
    }
    if (j->kind == JOB_DROPPED)
        emit(p, j->f, noErr, kVTDecodeInfo_FrameDropped, NULL);
    else if (j->kind == JOB_ERROR) {
        p->errors++;
        emit(p, j->f, j->status, 0, NULL);
    } else if (j->hold > 0 || (j->hold == 0 && p->nq)) {
        while (p->nq > j->hold)
            emit_lowest(p);
        p->q[p->nq].f = j->f;
        p->q[p->nq].pb = pb;   // the queue owns it now
        p->q[p->nq++].pts = j->pts;
        while (p->nq > j->hold)
            emit_lowest(p);
        p->emitted++;
    } else {
        emit(p, j->f, noErr, 0, pb);
        CFRelease(pb);
        p->emitted++;
    }
}

static void *worker_main(void *arg)
{
    PhxDec *p = arg;
    pthread_setname_np("phxdec");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    pthread_mutex_lock(&p->jlock);
    for (;;) {
        while (!p->njobs && !p->stopping)
            pthread_cond_wait(&p->jcond, &p->jlock);
        if (!p->njobs)
            break;
        PhxJob j = p->jobs[p->head];
        const int dead = p->dead;
        pthread_mutex_unlock(&p->jlock);
        do_job(p, &j, dead);
        pthread_mutex_lock(&p->jlock);
        p->head = (p->head + 1) % PHX_JOBS;
        p->njobs--;
        pthread_cond_broadcast(&p->jcond);
    }
    pthread_mutex_unlock(&p->jlock);
    return NULL;
}

// Queues a job, waiting for room; with wait set, returns once the worker has done it.
static void post(PhxDec *p, const PhxJob *j, int wait)
{
    pthread_mutex_lock(&p->jlock);
    while (p->njobs == PHX_JOBS)
        pthread_cond_wait(&p->jcond, &p->jlock);
    p->jobs[(p->head + p->njobs++) % PHX_JOBS] = *j;
    pthread_cond_broadcast(&p->jcond);
    while (wait && p->njobs)
        pthread_cond_wait(&p->jcond, &p->jlock);
    pthread_mutex_unlock(&p->jlock);
}

// Session end or restart. Queued pictures still go out; held ones are reported dropped, so no client waits for them.
static void teardown(PhxDec *p)
{
    if (p->running) {
        pthread_mutex_lock(&p->jlock);
        p->stopping = 1;
        pthread_cond_broadcast(&p->jcond);
        pthread_mutex_unlock(&p->jlock);
        pthread_join(p->worker, NULL);
        p->running = 0;
    }
    while (p->nq) {
        p->nq--;
        emit(p, p->q[p->nq].f, noErr, kVTDecodeInfo_FrameDropped, NULL);
        CFRelease(p->q[p->nq].pb);
    }
    engine_close(p->eng);
    p->eng = NULL;
    if (p->fd)
        CFRelease(p->fd);
    p->fd = NULL;
}

// Planes start on a page and rows on 256 bytes: the Metal plugin can then use each plane of the surface in place.
static CFDictionaryRef make_attrs(int32_t w, int32_t h, OSType fmt)
{
    const int32_t val[] = {w, h, (int32_t)fmt, 4096, 256};
    const void *k[] = {kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey,
                       kCVPixelBufferPlaneAlignmentKey, kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferIOSurfacePropertiesKey};
    const void *v[6];
    for (int i = 0; i < 5; i++)
        v[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &val[i]);
    v[5] = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 6; i++)
        CFRelease(v[i]);
    return d;
}

static int has_alpha(CMVideoFormatDescriptionRef fd)   // HEVC with alpha: two layers, we would lose one
{
    CFTypeRef a = CMFormatDescriptionGetExtension(fd, CFSTR("ContainsAlphaChannel"));
    int on = 0;
    if (a && CFGetTypeID(a) == CFBooleanGetTypeID())
        on = CFBooleanGetValue(a);
    else if (a && CFGetTypeID(a) == CFNumberGetTypeID())
        CFNumberGetValue(a, kCFNumberIntType, &on);
    return on || CMFormatDescriptionGetExtension(fd, CFSTR("AlphaChannelMode"));
}

static OSStatus StartSession(VTVideoDecoderRef d, VTVideoDecoderSession s, CMVideoFormatDescriptionRef fd)
{
    static const CFStringRef atom_name[] = {CFSTR("avcC"), CFSTR("hvcC"), CFSTR("av1C")};
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const FourCharCode st = CMFormatDescriptionGetMediaSubType(fd);
    const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    const int codec = codec_of(st);
    const char *why = "codec";
    int depth = 0;
    CFDataRef atom = NULL;
    if (codec >= 0) {
        CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        atom = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(atoms, atom_name[codec]) : NULL;
        if (!atom || CFGetTypeID(atom) != CFDataGetTypeID())
            why = "no configuration atom";
        else if (phx_switched_off(kCodec[codec].off))
            why = "switched off";
        else if (dim.width < PHX_MIN_DIM || dim.height < PHX_MIN_DIM || dim.width > kCodec[codec].max_w || dim.height > kCodec[codec].max_h)
            why = "picture size";
        else if (has_alpha(fd))
            why = "alpha layer";
        else {
            const uint8_t *b = CFDataGetBytePtr(atom);
            const size_t n = (size_t)CFDataGetLength(atom);
            depth = codec == PHX_H264 ? check_avcc(b, n, &why) : codec == PHX_HEVC ? check_hvcc(b, n, &why) : check_av1c(b, n, &why);
        }
    }
    if (!depth) {
        note("%c%c%c%c %dx%d left to Apple's decoder: %s", FCC(st), dim.width, dim.height, why);
        return kVTVideoDecoderUnsupportedDataFormatErr;
    }
    PhxDec *p = ST(d);
    pthread_mutex_lock(&p->lock);
    teardown(p);
    p->eng = engine_open((PhxCodec)codec, CFDataGetBytePtr(atom), (size_t)CFDataGetLength(atom));
    OSStatus r = kVTVideoDecoderNotAvailableNowErr;
    if (p->eng) {
        CFTypeRef fr = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_FullRangeVideo);
        const int full = fr && CFGetTypeID(fr) == CFBooleanGetTypeID() && CFBooleanGetValue(fr);
        CFDictionaryRef attrs = make_attrs(dim.width, dim.height, depth == 10 ? (full ? 'xf20' : 'x420') : (full ? '420f' : '420v'));
        r = VTDecoderSessionSetPixelBufferAttributes(s, attrs);
        CFRelease(attrs);
        p->session = s;
        p->fd = (CMVideoFormatDescriptionRef)CFRetain(fd);
        p->codec = (PhxCodec)codec;
        p->failures = p->dead = p->stopping = 0;
        p->head = p->njobs = 0;
        if (pthread_create(&p->worker, NULL, worker_main, p) == 0)
            p->running = 1;
        else
            r = kVTAllocationFailedErr;
        note("%s %dx%d %d-bit on VCN -> %d, %.1f ms, %s", kCodec[codec].name, dim.width, dim.height, depth, (int)r,
             (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6, p->eng->copier ? "GPU copy" : "CPU copy");
    }
    pthread_mutex_unlock(&p->lock);
    return r;
}

// Exactly one emit per sample; errors travel in the emit, and the return value is always 0.
static OSStatus DecodeFrame(VTVideoDecoderRef d, VTVideoDecoderFrame f, CMSampleBufferRef sb, VTDecodeFrameFlags flags,
                            VTDecodeInfoFlags *info)
{
    PhxDec *p = ST(d);
    pthread_mutex_lock(&p->lock);
    PhxJob j = {.kind = JOB_ERROR, .f = f, .pts = CMSampleBufferGetPresentationTimeStamp(sb), .status = kVTVideoDecoderBadDataErr, .hold = -1};
    VTDecodeInfoFlags inf = 0;
    const int async = (flags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    pthread_mutex_lock(&p->jlock);
    const int dead = p->dead;
    pthread_mutex_unlock(&p->jlock);
    if (!p->running) {
        pthread_mutex_unlock(&p->lock);
        emit(p, f, kVTInvalidSessionErr, 0, NULL);
        return noErr;
    }
    if (!dead) {
        int got = 0;
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const int r = engine_decode(p->eng, CMSampleBufferGetDataBuffer(sb), j.pts.value, &got);
        p->ns_decode += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
        if (r < 0) {
            if (p->failures++ == 0)
                note("%s decode error %d at sample %llu", kCodec[p->codec].name, r, (unsigned long long)p->frames);
        } else {
            p->failures = 0;
            j.status = noErr;
            j.kind = JOB_DROPPED;   // also for a sample decoded only as a reference (preroll): not copied, reported dropped
            if (got && !(flags & kVTDecodeFrame_DoNotOutputFrame)) {
                j.hw = av_frame_alloc();
                if (j.hw) {
                    av_frame_move_ref(j.hw, p->eng->hw);
                    j.kind = JOB_PICTURE;
                } else {
                    j.kind = JOB_ERROR;
                    j.status = kVTAllocationFailedErr;
                }
                if (flags & kVTDecodeFrame_EnableTemporalProcessing)
                    j.hold = FFMIN(p->eng->avctx->has_b_frames, 16);
            }
        }
    }
    p->frames++;
    if (j.kind == JOB_DROPPED)
        inf |= kVTDecodeInfo_FrameDropped;
    if (async || j.hold > 0)
        inf |= kVTDecodeInfo_Asynchronous;
    if (info)
        *info = inf;
    post(p, &j, !async);
    if (p->failures > 8) {
        pthread_mutex_lock(&p->jlock);
        p->dead = 1;
        pthread_mutex_unlock(&p->jlock);
    }
    pthread_mutex_unlock(&p->lock);
    return noErr;
}

static OSStatus FinishDelayedFrames(VTVideoDecoderRef d)
{
    PhxDec *p = ST(d);
    pthread_mutex_lock(&p->lock);
    if (p->running)
        post(p, &(PhxJob){.kind = JOB_FLUSH}, 1);
    pthread_mutex_unlock(&p->lock);
    return noErr;
}

// VideoToolbox asks CopyProperty only for what is listed here.
static OSStatus CopySupportedPropertyDictionary(VTVideoDecoderRef d, CFDictionaryRef *out)
{
    (void)d;
    if (!out)
        return noErr;
    const void *ak[] = {kVTPropertyReadWriteStatusKey}, *av[] = {kVTPropertyReadWriteStatus_ReadOnly};
    CFDictionaryRef attr = CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *k[] = {kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder}, *v[] = {attr};
    *out = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(attr);
    return noErr;
}
static OSStatus SetProperties(VTVideoDecoderRef d, CFDictionaryRef props) { (void)d; (void)props; return noErr; }
static OSStatus CopySerializableProperties(VTVideoDecoderRef d, CFAllocatorRef a, CFDictionaryRef *out)
{
    (void)d;
    if (out)
        *out = CFDictionaryCreate(a, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}
static Boolean CanAcceptFormatDescription(VTVideoDecoderRef d, CMFormatDescriptionRef fd)
{
    PhxDec *p = ST(d);
    pthread_mutex_lock(&p->lock);
    const Boolean ok = p->fd && CMFormatDescriptionEqual(p->fd, fd);
    pthread_mutex_unlock(&p->lock);
    return ok;
}

static OSStatus Invalidate(CMBaseObjectRef o)
{
    PhxDec *p = ST(o);
    pthread_mutex_lock(&p->lock);
    teardown(p);
    if (p->frames) {
        const double n = p->frames * 1e6;
        note("%s done: %llu samples, %llu pictures, %llu errors; ms per sample: submit %.2f, wait for VCN %.2f, copy %.2f",
             kCodec[p->codec].name, (unsigned long long)p->frames, (unsigned long long)p->emitted, (unsigned long long)p->errors,
             p->ns_decode / n, p->ns_wait / n, p->ns_copy / n);
    }
    p->frames = 0;
    p->session = NULL;
    pthread_mutex_unlock(&p->lock);
    return noErr;
}
static void Finalize(CMBaseObjectRef o)
{
    PhxDec *p = ST(o);
    teardown(p);
    pthread_cond_destroy(&p->jcond);
    pthread_mutex_destroy(&p->jlock);
    pthread_mutex_destroy(&p->lock);
}
static CFStringRef CopyDebugDescription(CMBaseObjectRef o)
{
    return CFStringCreateWithFormat(NULL, NULL, CFSTR("<phxdec %p VCN 4.0, %llu samples>"), (const void *)o, (unsigned long long)ST(o)->frames);
}
static OSStatus CopyProperty(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef a, void *out)
{
    (void)o; (void)a;
    if (!out || !CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder))
        return kVTPropertyNotSupportedErr;
    *(CFTypeRef *)out = CFRetain(kCFBooleanTrue);
    return noErr;
}

static const CMBaseClass kBase __attribute__((aligned(4))) = {
    1, sizeof(PhxDec), NULL, Invalidate, Finalize, CopyDebugDescription, CopyProperty, NULL, NULL, NULL};
// Version 2: VideoToolbox calls finishDelayedFrames and canAcceptFormatDescription from version 2 on; 3 would make it
// read the tile-session slots.
static const VTVideoDecoderClass kDec __attribute__((aligned(4))) = {
    2, StartSession, DecodeFrame, CopySupportedPropertyDictionary, SetProperties, CopySerializableProperties,
    CanAcceptFormatDescription, FinishDelayedFrames, {NULL, NULL, NULL}};
static const CMBaseVTable kVT = {NULL, &kBase, &kDec};

__attribute__((visibility("default"))) OSStatus PhxDecHEVC_CreateInstance(FourCharCode codec, CFAllocatorRef a, VTVideoDecoderRef *out)
{
    if (!out)
        return kVTParameterErr;
    if (codec_of(codec) < 0 || phx_switched_off("phxdec-off"))
        return kVTCouldNotFindVideoDecoderErr;
    CMBaseObjectRef o = NULL;
    const OSStatus r = CMDerivedObjectCreate(a, &kVT, VTVideoDecoderGetClassID(), &o);
    if (r || !o)
        return r ? r : kVTAllocationFailedErr;
    PhxDec *p = CMBaseObjectGetDerivedStorage(o);
    memset(p, 0, sizeof(*p));
    pthread_mutex_init(&p->lock, NULL);
    pthread_mutex_init(&p->jlock, NULL);
    pthread_cond_init(&p->jcond, NULL);
    *out = (VTVideoDecoderRef)o;
    return noErr;
}

// Registers the decoder in this process. Returns 0 or the first OSStatus.
__attribute__((visibility("default"))) OSStatus phxdec_register(void)
{
    static const FourCharCode codecs[] = {'avc1', 'hvc1', 'hev1', 'av01'};
    if (phx_switched_off("phxdec-off"))
        return noErr;
    const int rating = 1000;
    CFNumberRef nr = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    OSStatus r = noErr;
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
        static const CFStringRef ids[] = {CFSTR("com.phx.videodecoder.h264.vcn4"), CFSTR("com.phx.videodecoder.hevc.vcn4"),
                                          CFSTR("com.phx.videodecoder.av1.vcn4")};
        const int c = codec_of(codecs[i]);
        if (phx_switched_off(kCodec[c].off))
            continue;
        const void *k[] = {CFSTR("CMClassImplementationID"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated")};
        const void *v[] = {ids[c], nr, kCFBooleanTrue};
        CFDictionaryRef info = CFDictionaryCreate(NULL, k, v, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus q = VTRegisterVideoDecoderWithInfo(codecs[i], info, PhxDecHEVC_CreateInstance);
        CFRelease(info);
        r = r ? r : q;
    }
    CFRelease(nr);
    return r;
}
