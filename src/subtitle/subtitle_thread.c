/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static、#include，并给控制语句补上 {}。
 */
#include "subtitle/subtitle_thread.h"

int subtitle_thread(void *arg)
{
    VideoState *is = arg;
    Frame *sp;
    int got_subtitle;
    double pts;

    for (;;) {
        if (!(sp = frame_queue_peek_writable(&is->subtitle_track.frameq))) {
            return 0;
        }

        if ((got_subtitle = decoder_decode_frame(&is->subtitle_track.decoder, NULL, &sp->sub)) < 0) {
            break;
        }

        pts = 0;

        if (got_subtitle && sp->sub.format == 0) {
            if (sp->sub.pts != AV_NOPTS_VALUE) {
                pts = sp->sub.pts / (double)AV_TIME_BASE;
            }
            sp->pts = pts;
            sp->serial = is->subtitle_track.decoder.pkt_serial;
            sp->width = is->subtitle_track.decoder.avctx->width;
            sp->height = is->subtitle_track.decoder.avctx->height;
            sp->uploaded = 0;

            /* now we can update the picture count */
            frame_queue_push(&is->subtitle_track.frameq);
        } else if (got_subtitle) {
            avsubtitle_free(&sp->sub);
        }
    }
    return 0;
}
