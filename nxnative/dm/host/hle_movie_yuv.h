// libvpx decoders and their pictures in the layouts games read (hle_movie.c), shared with the Switch 2 decoder API (hle_codec_video.c)
#pragma once
#include <stdint.h>
#include "vpx/vpx_image.h"
#include "vpx/vpx_decoder.h"

// I420 -> NV12 at dst: Y plane (stride w, h rows), then interleaved UV plane (stride w, h / 2 rows); smaller pictures padded black, larger cropped
void md_nv12(const vpx_image_t *im, uint8_t *dst, int w, int h);
// I420 -> RGBA (stride 4 * w) by colour space and range; smaller pictures padded black, larger cropped
void md_rgba(const vpx_image_t *im, uint8_t *dst, int w, int h);
// A libvpx decoder (4 threads on >= 8 cores else 2; VP9 row-MT enabled)
vpx_codec_err_t md_vpx_open(vpx_codec_ctx_t *ctx, int vp9, unsigned w, unsigned h);
