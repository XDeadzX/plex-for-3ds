/**
 * sw_decode.h - Software H.264 decoding with FFmpeg (no MVD needed)
 *
 * Used on the original 3DS / 2DS and in emulators, where the New 3DS
 * hardware decoder (MVD) is missing. Frames come out in display order,
 * already converted to RGB565 for the GPU texture.
 */

#ifndef PLEX3DS_SW_DECODE_H
#define PLEX3DS_SW_DECODE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    void    *codec_ctx;      /* AVCodecContext* */
    void    *frame;          /* AVFrame* */
    double   time_base;      /* stream time base in seconds */
    int      width, height;  /* picture size */
    int      buf_w, buf_h;   /* output buffer size (16-aligned) */
    uint8_t *rgb;            /* RGB565 output, buf_w x buf_h (linear),
                              * or tex_w x buf_h already GPU-tiled (rgb_tiled) */
    int      tex_w;          /* texture width the tiled output is laid out for */
    bool     rgb_tiled;      /* last frame in rgb is in GPU tile order */
    int      tiled_rows;     /* rows of that tiled frame (multiple of 8) */
    int      y2r_state;      /* 0 untested, 1 hardware converter works, -1 off */
    int      skip_level;     /* 0 none, 1 drop B-frames, 2 also skip deblocking */
    bool     skipping;       /* skip_level > 0 */
    uint32_t conv_us_total;  /* time spent converting colour, for the log */
    uint32_t dec_us_total;   /* time spent in the decoder, for the log */
    int      frames, dropped;
    double   last_pts;
} sw_ctx_t;

/** Open the decoder for a demuxed stream (AVCodecParameters*). */
bool sw_init(sw_ctx_t *c, const void *codecpar, double time_base, int width, int height);

/**
 * Feed one packet. For every picture that comes out, convert it to RGB565
 * in c->rgb and call on_frame(pts_seconds). pts is -1 when unknown.
 */
void sw_decode_packet(sw_ctx_t *c, const void *pkt, void (*on_frame)(double pts));

/** How hard to cut corners while video is late (0 none, 1 drop B-frames,
 *  2 also skip the deblocking filter). */
void sw_set_skip_level(sw_ctx_t *c, int level);

void sw_cleanup(sw_ctx_t *c);

#endif
