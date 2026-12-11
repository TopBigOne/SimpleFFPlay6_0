/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static 和 #include。
 */
#include "audio/audio_decoder_thread.h"
#include "common/player_options.h"
#include "filter/av_filters.h"

static inline
int cmp_audio_fmts(enum AVSampleFormat fmt1, int64_t channel_count1,
                   enum AVSampleFormat fmt2, int64_t channel_count2)
{
    /* If channel count == 1, planar and non-planar formats are the same */
    if (channel_count1 == 1 && channel_count2 == 1)
        return av_get_packed_sample_fmt(fmt1) != av_get_packed_sample_fmt(fmt2);
    else
        return channel_count1 != channel_count2 || fmt1 != fmt2;
}

int audio_thread(void *arg)
{
    VideoState *is = arg;
    AVFrame *frame = av_frame_alloc();
    Frame *af;
#if CONFIG_AVFILTER
    int last_serial = -1;
    int reconfigure;
#endif
    int got_frame = 0;
    AVRational tb;
    int ret = 0;

    if (!frame)
        return AVERROR(ENOMEM);

    do {
        if ((got_frame = decoder_decode_frame(&is->audio_track.decoder, frame, NULL)) < 0)
            goto the_end;

        if (got_frame) {
                tb = (AVRational){1, frame->sample_rate};

#if CONFIG_AVFILTER
                reconfigure =
                    cmp_audio_fmts(is->filters.audio_src.fmt, is->filters.audio_src.ch_layout.nb_channels,
                                   frame->format, frame->ch_layout.nb_channels)    ||
                    av_channel_layout_compare(&is->filters.audio_src.ch_layout, &frame->ch_layout) ||
                    is->filters.audio_src.freq           != frame->sample_rate ||
                    is->audio_track.decoder.pkt_serial               != last_serial;

                if (reconfigure) {
                    char buf1[1024], buf2[1024];
                    av_channel_layout_describe(&is->filters.audio_src.ch_layout, buf1, sizeof(buf1));
                    av_channel_layout_describe(&frame->ch_layout, buf2, sizeof(buf2));
                    av_log(NULL, AV_LOG_DEBUG,
                           "Audio frame changed from rate:%d ch:%d fmt:%s layout:%s serial:%d to rate:%d ch:%d fmt:%s layout:%s serial:%d\n",
                           is->filters.audio_src.freq, is->filters.audio_src.ch_layout.nb_channels, av_get_sample_fmt_name(is->filters.audio_src.fmt), buf1, last_serial,
                           frame->sample_rate, frame->ch_layout.nb_channels, av_get_sample_fmt_name(frame->format), buf2, is->audio_track.decoder.pkt_serial);

                    is->filters.audio_src.fmt            = frame->format;
                    ret = av_channel_layout_copy(&is->filters.audio_src.ch_layout, &frame->ch_layout);
                    if (ret < 0)
                        goto the_end;
                    is->filters.audio_src.freq           = frame->sample_rate;
                    last_serial                         = is->audio_track.decoder.pkt_serial;

                    if ((ret = configure_audio_filters(is, player_opts.filter.afilters, 1)) < 0)
                        goto the_end;
                }

            if ((ret = av_buffersrc_add_frame(is->filters.in_audio_filter, frame)) < 0)
                goto the_end;

            while ((ret = av_buffersink_get_frame_flags(is->filters.out_audio_filter, frame, 0)) >= 0) {
                tb = av_buffersink_get_time_base(is->filters.out_audio_filter);
#endif
                if (!(af = frame_queue_peek_writable(&is->audio_track.frameq)))
                    goto the_end;

                af->pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
                af->pos = frame->pkt_pos;
                af->serial = is->audio_track.decoder.pkt_serial;
                af->duration = av_q2d((AVRational){frame->nb_samples, frame->sample_rate});

                av_frame_move_ref(af->frame, frame);
                frame_queue_push(&is->audio_track.frameq);

#if CONFIG_AVFILTER
                if (is->audio_track.packetq.serial != is->audio_track.decoder.pkt_serial)
                    break;
            }
            if (ret == AVERROR_EOF)
                is->audio_track.decoder.finished = is->audio_track.decoder.pkt_serial;
#endif
        }
    } while (ret >= 0 || ret == AVERROR(EAGAIN) || ret == AVERROR_EOF);
 the_end:
#if CONFIG_AVFILTER
    avfilter_graph_free(&is->filters.agraph);
#endif
    av_frame_free(&frame);
    return ret;
}
