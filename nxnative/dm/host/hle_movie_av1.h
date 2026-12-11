// AV1 decoding for the nn::codec decoders of the Switch 2 SDK (hle_codec_video.c), implemented on Android MediaCodec (dm/android/movie_av1.c)
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct mav1 mav1;
// What one decode gave: an NV12 picture of w x h in the decoder's memory, valid until the next call;
// matrix matches vpx_color_space_t (BT.601 = 1, BT.709 = 2, BT.2020 = 5), ts = temporal unit timestamp.
typedef struct { const uint8_t *y, *uv; size_t ystride, uvstride; int w, h, matrix, full_range; int64_t ts; } mav1_picture;

mav1 *mav1_new(void);
void mav1_free(mav1 *a);
void mav1_reset(mav1 *a);   // a new stream starts at the next packet with a sequence header
// One temporal unit (OBUs with their sizes) and its timestamp.
// Returns 1 and fills *out if a picture is ready; 0 if none yet; -1 on error.
int mav1_decode(mav1 *a, const uint8_t *data, size_t n, int64_t ts, mav1_picture *out);
// More pictures after mav1_decode, one per call until it returns 0.
// drain == 0: queued pictures only (non-blocking).
// drain == 1: brief pipeline poll when idle (does not close codec).
// drain == 2: end-of-stream flush (sends EOS and drains every remaining picture).
int mav1_next(mav1 *a, int drain, mav1_picture *out);
const char *mav1_backend(const mav1 *a);
// Parse an AV1 sequence header OBU (with header and size) into the 4-byte av1C prefix and frame dimensions; 0 on parse failure.
int mav1_av1c(const uint8_t *obu, size_t n, uint8_t c[4], int *w, int *h);
