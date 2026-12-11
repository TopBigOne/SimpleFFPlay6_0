/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。audio_thread 已拆成滤镜重建、入队几个 static 函数。
 */
#include "audio/audio_decoder_thread.h"
#include "common/player_options.h"
#include "filter/av_filters.h"

/**
 * @brief 比较两组采样格式 + 声道数是否不同
 * @param[in] fmt1            第一组采样格式
 * @param[in] channel_count1  第一组声道数
 * @param[in] fmt2            第二组采样格式
 * @param[in] channel_count2  第二组声道数
 * @return 非 0 = 不同；0 = 相同（单声道时 planar 和 packed 视为相同）
 */
static inline
int cmp_audio_fmts(enum AVSampleFormat fmt1, int64_t channel_count1,
                   enum AVSampleFormat fmt2, int64_t channel_count2)
{
    /* If channel count == 1, planar and non-planar formats are the same */
    if (channel_count1 == 1 && channel_count2 == 1) {
        return av_get_packed_sample_fmt(fmt1) != av_get_packed_sample_fmt(fmt2);
    } else {
        return channel_count1 != channel_count2 || fmt1 != fmt2;
    }
}

/* ---------------- 入队 ---------------- */

/**
 * @brief 把一帧音频移进音频帧队列（队列满时阻塞等待）
 * @param[in,out] is     播放状态
 * @param[in,out] frame  要入队的帧；成功时引用被移走
 * @param[in]     tb     frame->pts 的时间基
 * @return 0 = 成功；-1 = 帧队列已中止
 */
static int queue_audio_frame(VideoState *is, AVFrame *frame, AVRational tb) {
    Frame *af;

    if (!(af = frame_queue_peek_writable(&is->audio_track.frameq))) {
        return -1;
    }

    af->pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
    af->pos = frame->pkt_pos;
    af->serial = is->audio_track.decoder.pkt_serial;
    af->duration = av_q2d((AVRational){frame->nb_samples, frame->sample_rate});

    av_frame_move_ref(af->frame, frame);
    frame_queue_push(&is->audio_track.frameq);
    return 0;
}

#if CONFIG_AVFILTER
/* ---------------- 音频滤镜 ---------------- */

/**
 * @brief 判断帧的采样格式、声道布局、采样率或包 serial 是否和建图时不同
 * @param[in] is           播放状态
 * @param[in] frame        新解出的帧
 * @param[in] last_serial  建图时的包 serial
 * @return 1 = 需要重建音频滤镜图；0 = 不需要
 */
static int audio_filter_input_changed(VideoState *is, AVFrame *frame, int last_serial) {
    return cmp_audio_fmts(is->filters.audio_src.fmt, is->filters.audio_src.ch_layout.nb_channels,
                          frame->format, frame->ch_layout.nb_channels)    ||
           av_channel_layout_compare(&is->filters.audio_src.ch_layout, &frame->ch_layout) ||
           is->filters.audio_src.freq           != frame->sample_rate ||
           is->audio_track.decoder.pkt_serial   != last_serial;
}

/**
 * @brief 记下新帧的音频参数，按它重建音频滤镜图
 * @param[in,out] is           播放状态；更新 filters.audio_src
 * @param[in]     frame        新解出的帧
 * @param[in,out] last_serial  建图时的包 serial；成功复制声道布局后更新
 * @return 0 = 成功；<0 = 复制声道布局或配置滤镜图失败
 */
static int rebuild_audio_filter_graph(VideoState *is, AVFrame *frame, int *last_serial) {
    char buf1[1024], buf2[1024];
    int ret;

    av_channel_layout_describe(&is->filters.audio_src.ch_layout, buf1, sizeof(buf1));
    av_channel_layout_describe(&frame->ch_layout, buf2, sizeof(buf2));
    av_log(NULL, AV_LOG_DEBUG,
           "Audio frame changed from rate:%d ch:%d fmt:%s layout:%s serial:%d to rate:%d ch:%d fmt:%s layout:%s serial:%d\n",
           is->filters.audio_src.freq, is->filters.audio_src.ch_layout.nb_channels, av_get_sample_fmt_name(is->filters.audio_src.fmt), buf1, *last_serial,
           frame->sample_rate, frame->ch_layout.nb_channels, av_get_sample_fmt_name(frame->format), buf2, is->audio_track.decoder.pkt_serial);

    is->filters.audio_src.fmt            = frame->format;
    ret = av_channel_layout_copy(&is->filters.audio_src.ch_layout, &frame->ch_layout);
    if (ret < 0) {
        return ret;
    }
    is->filters.audio_src.freq           = frame->sample_rate;
    *last_serial                         = is->audio_track.decoder.pkt_serial;

    return configure_audio_filters(is, player_opts.filter.afilters, 1);
}
#endif  /* CONFIG_AVFILTER */

/* ---------------- 线程入口 ---------------- */

int audio_thread(void *arg)
{
    VideoState *is = arg;
    AVFrame *frame = av_frame_alloc();
#if CONFIG_AVFILTER
    int last_serial = -1;
#endif
    int got_frame = 0;
    AVRational tb;
    int ret = 0;

    if (!frame) {
        return AVERROR(ENOMEM);
    }

    do {
        if ((got_frame = decoder_decode_frame(&is->audio_track.decoder, frame, NULL)) < 0) {
            goto the_end;
        }
        if (!got_frame) {
            continue;
        }
        tb = (AVRational){1, frame->sample_rate};

#if CONFIG_AVFILTER
        if (audio_filter_input_changed(is, frame, last_serial)) {
            if ((ret = rebuild_audio_filter_graph(is, frame, &last_serial)) < 0) {
                goto the_end;
            }
        }

        if ((ret = av_buffersrc_add_frame(is->filters.in_audio_filter, frame)) < 0) {
            goto the_end;
        }

        // 取出滤镜输出的全部帧；包 serial 变了（发生了 seek）就不再取
        while ((ret = av_buffersink_get_frame_flags(is->filters.out_audio_filter, frame, 0)) >= 0) {
            tb = av_buffersink_get_time_base(is->filters.out_audio_filter);
            if (queue_audio_frame(is, frame, tb) < 0) {
                goto the_end;
            }
            if (is->audio_track.packetq.serial != is->audio_track.decoder.pkt_serial) {
                break;
            }
        }
        if (ret == AVERROR_EOF) {
            is->audio_track.decoder.finished = is->audio_track.decoder.pkt_serial;
        }
#else
        if (queue_audio_frame(is, frame, tb) < 0) {
            goto the_end;
        }
#endif
    } while (ret >= 0 || ret == AVERROR(EAGAIN) || ret == AVERROR_EOF);
 the_end:
#if CONFIG_AVFILTER
    avfilter_graph_free(&is->filters.agraph);
#endif
    av_frame_free(&frame);
    return ret;
}
