// Android port: AV1 decoding for the Switch 2 nn::codec video decoders (dm/host/hle_movie_av1.h, hle_codec_video.c)
// on Android MediaCodec ("video/av01", backed by hardware AV1 decoders on Snapdragon 8 Gen 3 / Dimensity 9300+ or Android's c2.android.av1.decoder / dav1d).
// Sequence header parsing (AV1 5.5) and av1C construction adapted from seedds/nxnative dm/host/hle_movie_av1.c.
#include "dm.h"
#include "hle_movie_av1.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#define QMAX 16
#define COLOR_YUV420_PLANAR 19

struct mav1 {
    uint8_t seq[512]; size_t nseq;
    int seq_w, seq_h, seq_mc, seq_full;   // parsed from AV1 sequence header OBU
    AMediaCodec *mc; int eos_sent;
    char name[96];
    int fw, fh, fstride, fslice, fcolor, cl, ct, cr, cb;
    int fstandard, ffull;
    long nin, nout;
    struct { uint8_t *nv12; int w, h, matrix, full; int64_t ts; } q[QMAX]; int nq;
    uint8_t *last_pic;   // owned NV12 buffer returned by the most recent mav1_decode / mav1_next
    int unknown_format_logged, dropped_picture_logged, red;
    int64_t last_in; int synth;
    struct { int64_t c, g; } pmap[64]; int npmap;
};

mav1 *mav1_new(void) {
    mav1 *a = calloc(1, sizeof *a);
    if (!a) die("movie: AV1 decoder allocation failed");
    a->last_in = INT64_MIN;
    return a;
}
const char *mav1_backend(const mav1 *a) { return a && a->name[0] ? a->name : "MediaCodec AV1"; }

static void close_codec(mav1 *a) {
    if (a->mc) { AMediaCodec_stop(a->mc); AMediaCodec_delete(a->mc); a->mc = NULL; }
    a->nin = a->nout = 0; a->eos_sent = 0; a->last_in = INT64_MIN; a->npmap = 0; a->synth = 0;
}
static void clear_queue(mav1 *a) {
    for (int i = 0; i < a->nq; i++) free(a->q[i].nv12);
    a->nq = 0;
    free(a->last_pic); a->last_pic = NULL;
}
void mav1_reset(mav1 *a) {
    if (!a) return;
    clear_queue(a);
    close_codec(a);
    a->nseq = 0; a->fw = a->fh = 0;
}
void mav1_free(mav1 *a) {
    if (!a) return;
    mav1_reset(a);
    free(a);
}

// ---- AV1 5.5 sequence header parser & av1C builder ----
typedef struct { const uint8_t *p; size_t n, bit; int bad; } av1_bits;
static uint32_t rb(av1_bits *b, unsigned n) {
    uint32_t v = 0;
    if (b->bit + n > b->n * 8) { b->bad = 1; return 0; }
    while (n--) { v = (v << 1) | ((b->p[b->bit / 8] >> (7 - b->bit % 8)) & 1); b->bit++; }
    return v;
}
static void uvlc(av1_bits *b) {
    unsigned z = 0;
    while (!b->bad && !rb(b, 1)) if (++z >= 32) return;
    if (z < 32) rb(b, z);
}
static size_t leb128(const uint8_t *p, size_t n, uint64_t *v) {
    *v = 0;
    for (size_t i = 0; i < n && i < 8; i++) {
        *v |= (uint64_t)(p[i] & 0x7f) << (i * 7);
        if (!(p[i] & 0x80)) return i + 1;
    }
    return 0;
}
static int parse_seq_hdr(const uint8_t *obu, size_t n, uint8_t c[4], int *w, int *h, int *out_mc, int *out_full) {
    if (n < 2 || ((obu[0] >> 3) & 15) != 1 || !(obu[0] & 2)) return 0;   // sequence header OBU with size field
    size_t at = (obu[0] & 4) ? 2 : 1; uint64_t size = 0;
    size_t l = at < n ? leb128(obu + at, n - at, &size) : 0;
    if (!l || size > n - at - l) return 0;
    av1_bits b = {obu + at + l, (size_t)size, 0, 0};
    unsigned profile = rb(&b, 3); rb(&b, 1); unsigned reduced = rb(&b, 1), level = 0, tier = 0;
    unsigned decoder_model = 0, delay_len = 0;
    if (reduced) level = rb(&b, 5);
    else {
        if (rb(&b, 1)) {
            rb(&b, 32); rb(&b, 32); if (rb(&b, 1)) uvlc(&b);
            if ((decoder_model = rb(&b, 1))) { delay_len = rb(&b, 5) + 1; rb(&b, 32); rb(&b, 5); rb(&b, 5); }
        }
        unsigned display_delay = rb(&b, 1), points = rb(&b, 5) + 1;
        for (unsigned i = 0; i < points && !b.bad; i++) {
            rb(&b, 12); unsigned lv = rb(&b, 5), t = lv > 7 ? rb(&b, 1) : 0;
            if (!i) { level = lv; tier = t; }
            if (decoder_model && rb(&b, 1)) { rb(&b, delay_len); rb(&b, delay_len); rb(&b, 1); }
            if (display_delay && rb(&b, 1)) rb(&b, 4);
        }
    }
    unsigned wb = rb(&b, 4) + 1, hb = rb(&b, 4) + 1;
    *w = (int)rb(&b, wb) + 1; *h = (int)rb(&b, hb) + 1;
    if (!reduced && rb(&b, 1)) { rb(&b, 4); rb(&b, 3); }
    rb(&b, 3);
    if (!reduced) {
        rb(&b, 4);
        unsigned order_hint = rb(&b, 1);
        if (order_hint) rb(&b, 2);
        unsigned tools = rb(&b, 1) ? 2 : rb(&b, 1);
        if (tools && !rb(&b, 1)) rb(&b, 1);
        if (order_hint) rb(&b, 3);
    }
    rb(&b, 3);
    unsigned hbd = rb(&b, 1), twelve = (profile == 2 && hbd) ? rb(&b, 1) : 0, mono = (profile == 1) ? 0 : rb(&b, 1);
    unsigned cp = 2, tc = 2, mc = 2, ssx = 1, ssy = 1, pos = 0, full = 0;
    if (rb(&b, 1)) { cp = rb(&b, 8); tc = rb(&b, 8); mc = rb(&b, 8); }
    if (!mono) {
        if (cp == 1 && tc == 13 && mc == 0) { ssx = ssy = 0; full = 1; }
        else {
            full = rb(&b, 1);
            if (profile == 1) ssx = ssy = 0;
            else if (profile == 2) { if (twelve) { ssx = rb(&b, 1); ssy = ssx ? rb(&b, 1) : 0; } else { ssx = 1; ssy = 0; } }
            if (ssx && ssy) pos = rb(&b, 2);
        }
    }
    if (b.bad) return 0;
    c[0] = 0x81;
    c[1] = (uint8_t)((profile << 5) | (level & 31));
    c[2] = (uint8_t)((tier << 7) | (hbd << 6) | (twelve << 5) | (mono << 4) | (ssx << 3) | (ssy << 2) | pos);
    c[3] = 0;
    if (out_mc) *out_mc = (int)mc;
    if (out_full) *out_full = (int)full;
    return 1;
}
int mav1_av1c(const uint8_t *obu, size_t n, uint8_t c[4], int *w, int *h) {
    return parse_seq_hdr(obu, n, c, w, h, NULL, NULL);
}
static const uint8_t *find_seq(const uint8_t *p, size_t n, size_t *len) {
    for (size_t i = 0; i < n;) {
        if (!(p[i] & 2)) return NULL;
        size_t hdr = (p[i] & 4) ? 2 : 1; uint64_t size = 0;
        size_t l = i + hdr < n ? leb128(p + i + hdr, n - i - hdr, &size) : 0;
        if (!l || size > n - i - hdr - l) return NULL;
        if (((p[i] >> 3) & 15) == 1) { *len = hdr + l + (size_t)size; return p + i; }
        i += hdr + l + (size_t)size;
    }
    return NULL;
}

static int configure_and_start(mav1 *a, int w, int h, const uint8_t *csd, size_t csd_n) {
    a->mc = AMediaCodec_createDecoderByType("video/av01");
    if (!a->mc) { if (!a->red++) LOG("[RED] movie: MediaCodec has no AV1 (video/av01) decoder"); return 0; }
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/av01");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w > 0 ? w : 1920);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h > 0 ? h : 1080);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 4 << 20);
    if (csd && csd_n) AMediaFormat_setBuffer(f, AMEDIAFORMAT_KEY_CSD_0, csd, csd_n);
    media_status_t st = AMediaCodec_configure(a->mc, f, NULL, NULL, 0);
    if (st == AMEDIA_OK) st = AMediaCodec_start(a->mc);
    AMediaFormat_delete(f);
    if (st != AMEDIA_OK) { AMediaCodec_delete(a->mc); a->mc = NULL; return 0; }
    char *cname = NULL; AMediaCodec_getName(a->mc, &cname);
    snprintf(a->name, sizeof a->name, "%s", cname ? cname : "MediaCodec AV1");
    if (cname) AMediaCodec_releaseName(a->mc, cname);
    return 1;
}
static int open_codec(mav1 *a, const uint8_t *seq, size_t seqn) {
    close_codec(a);
    uint8_t rec[4 + sizeof a->seq]; int w = 0, h = 0, mc = 2, full = 0;
    if (seqn > sizeof a->seq || !parse_seq_hdr(seq, seqn, rec, &w, &h, &mc, &full)) {
        if (!a->red++) LOG("[RED] movie: AV1 sequence header could not be parsed (%zu bytes)", seqn);
        return 0;
    }
    memcpy(rec + 4, seq, seqn);
    if (!configure_and_start(a, w, h, rec, 4 + seqn) && !configure_and_start(a, w, h, NULL, 0)) {
        if (!a->red++) LOG("[RED] movie: MediaCodec AV1 decoder refused configuration (%dx%d)", w, h);
        return 0;
    }
    if (a->seq != seq) memcpy(a->seq, seq, seqn);
    a->nseq = seqn; a->seq_w = w; a->seq_h = h; a->seq_mc = mc; a->seq_full = full;
    a->fw = a->fh = 0;
    LOG("[movie] AV1: MediaCodec decoder %s (%dx%d, profile %d level %d)", a->name, w, h, rec[1] >> 5, rec[1] & 31);
    return 1;
}

static void read_format(mav1 *a) {
    AMediaFormat *f = AMediaCodec_getOutputFormat(a->mc); int32_t v;
    a->fw = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v) ? v : a->seq_w;
    a->fh = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v) ? v : a->seq_h;
    a->fstride = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &v) && v >= a->fw ? v : a->fw;
    a->fslice = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &v) && v >= a->fh ? v : a->fh;
    a->fcolor = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v) ? v : 0;
    a->fstandard = AMediaFormat_getInt32(f, "color-standard", &v) ? v : 0;
    a->ffull = AMediaFormat_getInt32(f, "color-range", &v) ? (v == 1) : a->seq_full;
    int32_t l, t, r, b;
    if (AMediaFormat_getRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, &l, &t, &r, &b) && l >= 0 && t >= 0 && r >= l && b >= t && r < a->fw && b < a->fh) {
        a->cl = l; a->ct = t; a->cr = r; a->cb = b;
    } else {
        a->cl = a->ct = 0;
        a->cr = a->fw > 0 ? a->fw - 1 : -1;
        a->cb = a->fh > 0 ? a->fh - 1 : -1;
    }
    LOG("[movie] AV1: output %dx%d stride %d slice %d color %#x crop %d,%d-%d,%d std %d full %d",
        a->fw, a->fh, a->fstride, a->fslice, a->fcolor, a->cl, a->ct, a->cr, a->cb, a->fstandard, a->ffull);
    AMediaFormat_delete(f);
}

static int resolve_matrix(const mav1 *a, int h) {
    // vpx_color_space_t: BT.601 = 1, BT.709 = 2, BT.2020 = 5
    if (a->fstandard == 1) return 2;
    if (a->fstandard == 6) return 5;
    if (a->fstandard == 2 || a->fstandard == 4) return 1;
    if (a->seq_mc == 1) return 2;   // AV1 MC BT.709
    if (a->seq_mc == 9 || a->seq_mc == 10) return 5;   // AV1 MC BT.2020
    if (a->seq_mc == 5 || a->seq_mc == 6) return 1;    // AV1 MC BT.601
    return h >= 720 ? 2 : 1;
}

static void keep_picture(mav1 *a, const uint8_t *src, size_t n, int64_t pts_us) {
    int cw = a->fw, ch = a->fh, stride = a->fstride, slice = a->fslice, cf = a->fcolor;
    if (cf != COLOR_YUV420_PLANAR) {
        if (cf != 21 && cf != 0x7fa30c04 && !a->unknown_format_logged) {
            a->unknown_format_logged = 1;
            LOG("[RED] movie: MediaCodec AV1 output colour format %#x, using NV12 fallback", cf);
        }
        cf = 21;
    }
    int l = a->cl, t = a->ct, r = a->cr, b = a->cb;
    if (cw <= 0 || ch <= 0 || stride < cw || slice < ch || stride > 32768 || slice > 32768 ||
        l < 0 || t < 0 || r < l || b < t || r >= cw || b >= ch || ((l | t) & 1)) {
        if (!a->dropped_picture_logged) {
            a->dropped_picture_logged = 1;
            LOG("[RED] movie: AV1 picture dropped: invalid layout %zu bytes, %dx%d stride %d slice %d crop %d,%d-%d,%d", n, cw, ch, stride, slice, l, t, r, b);
        }
        return;
    }
    int w = r - l + 1, h = b - t + 1, uvw = (w + 1) / 2, uvh = (h + 1) / 2;
    size_t ysize = (size_t)stride * slice, cs = cf == 19 ? (size_t)(stride + 1) / 2 : (size_t)stride;
    size_t cbase = ysize + (size_t)(t / 2) * cs + (size_t)(cf == 19 ? l / 2 : l);
    size_t vbase = cf == 19 ? cbase + cs * (size_t)((slice + 1) / 2) : cbase + 1;
    size_t step = cf == 19 ? 1 : 2;
    if ((size_t)b * stride + (size_t)r >= n || vbase + (size_t)(uvh - 1) * cs + (size_t)(uvw - 1) * step >= n) {
        if (!a->dropped_picture_logged) {
            a->dropped_picture_logged = 1;
            LOG("[RED] movie: AV1 picture dropped: short buffer %zu bytes, %dx%d stride %d slice %d", n, cw, ch, stride, slice);
        }
        return;
    }
    uint8_t *o = malloc((size_t)w * h + (size_t)uvw * 2 * uvh);
    if (!o) die("movie: AV1 picture allocation failed");
    for (int y = 0; y < h; y++) memcpy(o + (size_t)y * w, src + (size_t)(t + y) * stride + l, (size_t)w);
    uint8_t *uv = o + (size_t)w * h;
    for (int y = 0; y < uvh; y++) for (int x = 0; x < uvw; x++) {
        size_t at = (size_t)y * cs + (size_t)x * step;
        *uv++ = src[cbase + at]; *uv++ = src[vbase + at];
    }
    if (a->nq == QMAX) {
        if (!a->red++) LOG("[RED] movie: AV1 picture queue full, dropping oldest picture");
        free(a->q[0].nv12);
        memmove(a->q, a->q + 1, (size_t)--a->nq * sizeof a->q[0]);
    }
    int64_t ts = pts_us * 1000;
    for (int m = 0; m < a->npmap; m++) {
        if (a->pmap[m].c == pts_us) { ts = a->pmap[m].g; a->pmap[m] = a->pmap[--a->npmap]; break; }
    }
    int k = a->nq;
    while (!a->synth && k > 0 && a->q[k - 1].ts > ts) { a->q[k] = a->q[k - 1]; k--; }
    a->q[k].nv12 = o; a->q[k].w = w; a->q[k].h = h; a->q[k].ts = ts;
    a->q[k].matrix = resolve_matrix(a, h);
    a->q[k].full = a->ffull;
    a->nq++;
}

static int drain_mc(mav1 *a, int64_t wait_us) {
    if (!a->mc) return 0;
    for (;;) {
        AMediaCodecBufferInfo bi;
        ssize_t i = AMediaCodec_dequeueOutputBuffer(a->mc, &bi, wait_us);
        if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { read_format(a); continue; }
        if (i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (i < 0) return 0;
        if (!a->fw) read_format(a);
        size_t n = 0; uint8_t *b = AMediaCodec_getOutputBuffer(a->mc, (size_t)i, &n);
        if (b && bi.size > 0 && !(bi.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
            if (bi.offset >= 0 && (size_t)bi.offset <= n && (size_t)bi.size <= n - (size_t)bi.offset)
                keep_picture(a, b + bi.offset, (size_t)bi.size, bi.presentationTimeUs);
            else if (!a->red++) LOG("[RED] movie: AV1 output offset/size exceeds codec buffer");
            a->nout++;
        }
        AMediaCodec_releaseOutputBuffer(a->mc, (size_t)i, false);
        if (bi.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) return 1;
        wait_us = 0;
    }
}

static ssize_t input_slot(mav1 *a) {
    for (int tries = 0; tries < 50; tries++) {
        ssize_t i = AMediaCodec_dequeueInputBuffer(a->mc, 2000);
        if (i >= 0) return i;
        drain_mc(a, 0);
    }
    return -1;
}

static int pop_picture(mav1 *a, mav1_picture *out) {
    if (!a->nq) return 0;
    free(a->last_pic);
    a->last_pic = a->q[0].nv12;
    int w = a->q[0].w, h = a->q[0].h, matrix = a->q[0].matrix, full = a->q[0].full;
    int64_t ts = a->q[0].ts;
    memmove(a->q, a->q + 1, (size_t)--a->nq * sizeof a->q[0]);
    if (out) {
        *out = (mav1_picture){
            .y = a->last_pic,
            .uv = a->last_pic + (size_t)w * h,
            .ystride = (size_t)w,
            .uvstride = (size_t)((w + 1) & ~1),
            .w = w, .h = h, .matrix = matrix, .full_range = full, .ts = ts,
        };
    }
    return 1;
}

static void finish_eos(mav1 *a) {
    if (!a->mc || a->eos_sent) return;
    ssize_t i = input_slot(a);
    if (i >= 0) AMediaCodec_queueInputBuffer(a->mc, (size_t)i, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    a->eos_sent = 1;
    for (int k = 0; i >= 0 && k < 100 && !drain_mc(a, 10000); k++) {}
    close_codec(a);
    a->eos_sent = 1;
}

int mav1_decode(mav1 *a, const uint8_t *data, size_t n, int64_t ts, mav1_picture *out) {
    if (!a || !data || !n) return 0;
    size_t seqn = 0;
    const uint8_t *seq = find_seq(data, n, &seqn);
    int changed = seq && (seqn != a->nseq || memcmp(seq, a->seq, seqn));
    if (seq && (changed || !a->mc || a->eos_sent)) {
        if (!open_codec(a, seq, seqn)) return -1;
    }
    if (!a->mc) return 0;   // waiting for the first sequence header OBU
    ssize_t i = input_slot(a);
    if (i < 0) {
        static long nd; long k = ++nd;
        if (!(k & (k - 1))) LOG("[RED] movie: MediaCodec AV1 has no free input buffer, packet dropped (%ld so far)", k);
        return -1;
    }
    size_t cap = 0; uint8_t *b = AMediaCodec_getInputBuffer(a->mc, (size_t)i, &cap);
    if (!b || cap < n) {
        if (!a->red++) LOG("[RED] movie: AV1 temporal unit of %zu bytes exceeds %zu-byte input buffer", n, cap);
        AMediaCodec_queueInputBuffer(a->mc, (size_t)i, 0, 0, 0, 0);
        return -1;
    }
    memcpy(b, data, n);
    int64_t pts_us = ts / 1000;
    int64_t cpts = pts_us > a->last_in ? pts_us : a->last_in + 1;
    if (cpts != pts_us) a->synth = 1;
    a->last_in = cpts;
    if (a->npmap == 64) a->pmap[0] = a->pmap[--a->npmap];
    a->pmap[a->npmap].c = cpts; a->pmap[a->npmap].g = ts; a->npmap++;
    if (AMediaCodec_queueInputBuffer(a->mc, (size_t)i, 0, n, (uint64_t)cpts, 0) != AMEDIA_OK) {
        if (!a->red++) LOG("[RED] movie: MediaCodec refused an AV1 temporal unit");
        return -1;
    }
    a->nin++;
    drain_mc(a, 0);
    return pop_picture(a, out);
}

int mav1_next(mav1 *a, int drain, mav1_picture *out) {
    if (!a) return 0;
    if (drain >= 2) finish_eos(a);
    else if (drain == 1 && !a->nq && a->mc && a->nin > a->nout) drain_mc(a, 4000);
    else if (!a->nq && a->mc) drain_mc(a, 0);
    return pop_picture(a, out);
}
