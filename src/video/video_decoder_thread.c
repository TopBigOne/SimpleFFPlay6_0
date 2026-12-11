/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。video_thread 已拆成解码、滤镜、入队几个 static 函数。
 */
#include "video/video_decoder_thread.h"
#include "common/player_options.h"
#include "filter/av_filters.h"
#include "sync/av_sync.h"
#include "video/video_render.h"

/**
 * @brief 把一帧移进视频帧队列（队列满时阻塞等待）
 * @param[in,out] is         播放状态
 * @param[in,out] src_frame  要入队的帧；成功时引用被移走
 * @param[in]     pts        显示时间（秒）
 * @param[in]     duration   显示时长（秒）
 * @param[in]     pos        帧在文件中的字节位置
 * @param[in]     serial     帧所属的包 serial
 * @return 0 = 成功；-1 = 帧队列已中止
 * @note 低延迟模式下顺便记录解码完成时刻，供延迟估计使用
 */
static int queue_picture(VideoState *is, AVFrame *src_frame, double pts, double duration, int64_t pos, int serial)
{
    Frame *vp;

#if defined(DEBUG_SYNC)
    printf("frame_type=%c pts=%0.3f\n",
           av_get_picture_type_char(src_frame->pict_type), pts);
#endif

    // 低延迟模式：在可能阻塞的 peek_writable 之前记录"解码完成时刻"，更新抖动估计和目标延迟
    if (player_opts.live.low_latency) {
        live_latency_on_frame(&is->live_latency, pts, av_gettime_relative() / 1000000.0);
    }

    if (!(vp = frame_queue_peek_writable(&is->video_track.frameq))) {
        return -1;
    }

    vp->sar = src_frame->sample_aspect_ratio;
    vp->uploaded = 0;

    vp->width = src_frame->width;
    vp->height = src_frame->height;
    vp->format = src_frame->format;

    vp->pts = pts;
    vp->duration = duration;
    vp->pos = pos;
    vp->serial = serial;

    set_default_window_size(vp->width, vp->height, vp->sar);

    av_frame_move_ref(vp->frame, src_frame);
    frame_queue_push(&is->video_track.frameq);
    return 0;
}

/** 冻结等关键帧最多等这么久（微秒）：有的摄像头用逐行刷新（intra refresh）不发关键帧，不能永远冻住 */
#define CORRUPT_FREEZE_MAX_US 10000000

/**
 * @brief 是否开启"损坏后冻结等关键帧"（-freeze_on_corrupt，-1 时跟随 -lowlatency）
 * @return 1 = 开；0 = 关
 */
static int freeze_enabled(void)
{
    return player_opts.live.freeze_on_corrupt > 0 || (player_opts.live.freeze_on_corrupt < 0 && player_opts.live.low_latency);
}

/**
 * @brief 丢包不花屏（借鉴 WebRTC：参考链不完整的帧永远不解码 / 不显示）
 * @param[in,out] is     播放状态；更新 freeze 状态和冻结时长统计
 * @param[in]     frame  解出的视频帧
 * @return 1 = 这帧可以显示；0 = 丢弃
 * @note 一帧被标记损坏（传输层丢包、解码出错、解码器做了错误掩盖）之后，后面的 P 帧都参考了坏数据，
 *       即使它们自己解码"成功"也可能花屏。所以从这一帧起全部丢弃，画面停在最后一个好帧，
 *       直到一个干净的关键帧（IDR 或带恢复点 SEI）到来。包 serial 变化（seek、跳关键帧、重连）后同样先等关键帧。
 */
static int frame_integrity_ok(VideoState *is, AVFrame *frame)
{
    int64_t now = av_gettime_relative();
    int bad = frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT);

    // serial 变化（seek / 跳关键帧 / 重连）：解码器已 flush，正常情况，静默等关键帧；正在进行的损坏冻结继续算同一次
    if (is->video_track.decoder.pkt_serial != is->freeze.last_pkt_serial) {
        is->freeze.last_pkt_serial = is->video_track.decoder.pkt_serial;
        if (!is->freeze.waiting_keyframe) {
            is->freeze.waiting_keyframe   = 1;
            is->freeze.wait_start_us = now;
        }
    }

    if (bad) {
        // 只有正常出画面时出现损坏才算一次"冻结"；起播 / 跳转后本来就在等首个关键帧，那时的坏帧静默丢弃
        if (!is->freeze.waiting_keyframe && !is->freeze.after_corruption) {
            is->freeze.after_corruption   = 1;
            is->freeze.wait_start_us = now;
            is->freeze.freeze_count++;
            av_log(NULL, AV_LOG_WARNING, "live: corrupted video frame (pts %"PRId64", errors 0x%x), holding last good frame until next keyframe\n",
                   frame->pts, frame->decode_error_flags);
        }
        is->freeze.waiting_keyframe = 1;
        is->freeze.dropped_frames++;
        return 0;
    }

    if (!is->freeze.waiting_keyframe) {
        return 1;
    }

    if (frame->key_frame || now - is->freeze.wait_start_us > CORRUPT_FREEZE_MAX_US) {
        if (!frame->key_frame) {
            av_log(NULL, AV_LOG_WARNING, "live: no keyframe within %ds, resuming display anyway\n",
                   CORRUPT_FREEZE_MAX_US / 1000000);
        }
        if (is->freeze.after_corruption) {
            is->metrics.frozen_us += now - is->freeze.wait_start_us;
        }
        if (is->freeze.after_corruption) {
            av_log(NULL, AV_LOG_WARNING, "live: recovered after %.0fms frozen, dropped %d frames\n",
                   (now - is->freeze.wait_start_us) / 1000.0, is->freeze.dropped_frames);
        }
        is->freeze.waiting_keyframe     = 0;
        is->freeze.after_corruption     = 0;
        is->freeze.dropped_frames = 0;
        return 1;
    }
    is->freeze.dropped_frames++;
    return 0;
}

/**
 * @brief 解出一帧视频，丢掉损坏帧和（开了 -framedrop 时）已经来不及显示的帧
 * @param[in,out] is     播放状态
 * @param[out]    frame  解出的帧
 * @return 1 = 拿到一帧；0 = 这次没有可用的帧；-1 = 解码器已中止
 */
static int get_video_frame(VideoState *is, AVFrame *frame)
{
    int got_picture;

    if ((got_picture = decoder_decode_frame(&is->video_track.decoder, frame, NULL)) < 0) {
        return -1;
    }

    if (got_picture) {
        is->hud.frames_decoded++;   // HUD 解码帧率：只做统计，不加锁
    }

    if (got_picture && freeze_enabled() && !frame_integrity_ok(is, frame)) {
        av_frame_unref(frame);
        return 0;
    }

    if (got_picture) {
        double dpts = NAN;

        if (frame->pts != AV_NOPTS_VALUE) {
            dpts = av_q2d(is->video_track.st->time_base) * frame->pts;
        }

        frame->sample_aspect_ratio = av_guess_sample_aspect_ratio(is->input.ic, is->video_track.st, frame);

        if (player_opts.playback.framedrop>0 || (player_opts.playback.framedrop && get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER)) {
            if (frame->pts != AV_NOPTS_VALUE) {
                double diff = dpts - get_master_clock(is);
                if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD &&
                    diff - is->display.frame_last_filter_delay < 0 &&
                    is->video_track.decoder.pkt_serial == is->sync.vidclk.serial &&
                    is->video_track.packetq.nb_packets) {
                    is->display.frame_drops_early++;
                    av_frame_unref(frame);
                    got_picture = 0;
                }
            }
        }
    }

    return got_picture;
}

/**
 * @brief 仅供测试：模拟解码器卡死，用来验证看门狗
 * @param[in] is  播放状态
 * @note 设置环境变量 SIMPLEFFPLAY_TEST_STALL_DECODER_AT=<秒> 后，进程启动这么多秒时视频解码线程停住，
 *       直到它的包队列被 abort（即解码器被关闭重建）才退出——和真实的解码器卡死一样，清空队列救不回来。
 *       只触发一次，重建后的解码线程正常工作。
 */
static void test_maybe_stall_decoder(VideoState *is)
{
    static int64_t stall_at = -1;
    static int stalled;

    if (stall_at < 0) {
        const char *env = getenv("SIMPLEFFPLAY_TEST_STALL_DECODER_AT");
        stall_at = env ? av_gettime_relative() + (int64_t)(atof(env) * 1000000) : 0;
    }
    if (!stall_at || stalled || av_gettime_relative() < stall_at) {
        return;
    }
    stalled = 1;
    av_log(NULL, AV_LOG_WARNING, "test: simulating a stuck video decoder\n");
    while (!is->video_track.packetq.abort_request) {
        av_usleep(10000);
    }
}

/* ---------------- 入队 ---------------- */

/**
 * @brief 按时间基算出帧的 pts 和时长，放进视频帧队列
 * @param[in,out] is          播放状态
 * @param[in,out] frame       要入队的帧；返回后已 unref
 * @param[in]     tb          frame->pts 的时间基
 * @param[in]     frame_rate  帧率，用来估算时长；未知时为 0/0
 * @return 0 = 成功；-1 = 帧队列已中止
 */
static int queue_decoded_video_frame(VideoState *is, AVFrame *frame, AVRational tb, AVRational frame_rate) {
    double duration = (frame_rate.num && frame_rate.den ? av_q2d((AVRational){frame_rate.den, frame_rate.num}) : 0);
    double pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
    int ret = queue_picture(is, frame, pts, duration, frame->pkt_pos, is->video_track.decoder.pkt_serial);

    av_frame_unref(frame);
    return ret;
}

#if CONFIG_AVFILTER
/* ---------------- 视频滤镜 ---------------- */

/** 视频解码线程里的滤镜图，以及建图时输入帧的参数（参数变了就重建） */
typedef struct VideoFilterGraphState {
    AVFilterGraph *graph;             ///< 当前滤镜图
    AVFilterContext *filt_in;         ///< 源滤镜
    AVFilterContext *filt_out;        ///< 输出滤镜
    int last_w;                       ///< 建图时的帧宽
    int last_h;                       ///< 建图时的帧高
    enum AVPixelFormat last_format;   ///< 建图时的像素格式（-2 = 还没建过）
    int last_serial;                  ///< 建图时的包 serial（seek 后重建）
    int last_vfilter_idx;             ///< 建图时用的 -vf 序号（w 键切换后重建）
    AVRational frame_rate;            ///< 滤镜输出的帧率
} VideoFilterGraphState;

/**
 * @brief 判断帧的尺寸、像素格式、serial 或选中的 -vf 是否和建图时不同
 * @param[in] is     播放状态
 * @param[in] vfs    滤镜图状态
 * @param[in] frame  新解出的帧
 * @return 1 = 需要重建滤镜图；0 = 不需要
 */
static int video_filter_input_changed(VideoState *is, const VideoFilterGraphState *vfs, AVFrame *frame) {
    return vfs->last_w != frame->width
        || vfs->last_h != frame->height
        || vfs->last_format != frame->format
        || vfs->last_serial != is->video_track.decoder.pkt_serial
        || vfs->last_vfilter_idx != is->filters.vfilter_idx;
}

/**
 * @brief 按新帧的参数重建视频滤镜图
 * @param[in,out] is     播放状态
 * @param[in,out] vfs    滤镜图状态；成功时更新图、滤镜和建图参数
 * @param[in]     frame  新解出的帧
 * @return 0 = 成功；AVERROR(ENOMEM) = 分配滤镜图失败；其他 <0 = 配置滤镜失败（同时发出退出事件）
 */
static int rebuild_video_filter_graph(VideoState *is, VideoFilterGraphState *vfs, AVFrame *frame) {
    int ret;

    av_log(NULL, AV_LOG_DEBUG,
           "Video frame changed from size:%dx%d format:%s serial:%d to size:%dx%d format:%s serial:%d\n",
           vfs->last_w, vfs->last_h,
           (const char *)av_x_if_null(av_get_pix_fmt_name(vfs->last_format), "none"), vfs->last_serial,
           frame->width, frame->height,
           (const char *)av_x_if_null(av_get_pix_fmt_name(frame->format), "none"), is->video_track.decoder.pkt_serial);
    avfilter_graph_free(&vfs->graph);
    vfs->graph = avfilter_graph_alloc();
    if (!vfs->graph) {
        return AVERROR(ENOMEM);
    }
    vfs->graph->nb_threads = player_opts.filter.filter_nbthreads;
    if ((ret = configure_video_filters(vfs->graph, is, player_opts.filter.vfilters_list ? player_opts.filter.vfilters_list[is->filters.vfilter_idx] : NULL, frame)) < 0) {
        SDL_Event event;
        event.type = FF_QUIT_EVENT;
        event.user.data1 = is;
        SDL_PushEvent(&event);
        return ret;
    }
    vfs->filt_in  = is->filters.in_video_filter;
    vfs->filt_out = is->filters.out_video_filter;
    vfs->last_w = frame->width;
    vfs->last_h = frame->height;
    vfs->last_format = frame->format;
    vfs->last_serial = is->video_track.decoder.pkt_serial;
    vfs->last_vfilter_idx = is->filters.vfilter_idx;
    vfs->frame_rate = av_buffersink_get_frame_rate(vfs->filt_out);
    return 0;
}

/**
 * @brief 把一帧送进视频滤镜，并把滤镜输出的帧全部放进帧队列
 * @param[in,out] is     播放状态；记录滤镜耗时，滤镜到达 EOF 时标记解码结束
 * @param[in,out] vfs    滤镜图状态；输入参数变化时先重建
 * @param[in,out] frame  解出的帧；返回后已 unref
 * @return >=0 = 成功；<0 = 重建滤镜图失败、送帧失败或帧队列已中止
 * @note 包 serial 变了（发生了 seek）就不再取滤镜输出，旧帧留在滤镜里随重建丢掉
 */
static int filter_and_queue_video_frame(VideoState *is, VideoFilterGraphState *vfs, AVFrame *frame) {
    int ret;

    if (video_filter_input_changed(is, vfs, frame)) {
        if ((ret = rebuild_video_filter_graph(is, vfs, frame)) < 0) {
            return ret;
        }
    }

    ret = av_buffersrc_add_frame(vfs->filt_in, frame);
    if (ret < 0) {
        return ret;
    }

    while (ret >= 0) {
        is->display.frame_last_returned_time = av_gettime_relative() / 1000000.0;

        ret = av_buffersink_get_frame_flags(vfs->filt_out, frame, 0);
        if (ret < 0) {
            if (ret == AVERROR_EOF) {
                is->video_track.decoder.finished = is->video_track.decoder.pkt_serial;
            }
            ret = 0;
            break;
        }

        is->display.frame_last_filter_delay = av_gettime_relative() / 1000000.0 - is->display.frame_last_returned_time;
        if (fabs(is->display.frame_last_filter_delay) > AV_NOSYNC_THRESHOLD / 10.0) {
            is->display.frame_last_filter_delay = 0;
        }
        ret = queue_decoded_video_frame(is, frame, av_buffersink_get_time_base(vfs->filt_out), vfs->frame_rate);
        if (is->video_track.packetq.serial != is->video_track.decoder.pkt_serial) {
            break;
        }
    }
    return ret;
}
#endif  /* CONFIG_AVFILTER */

/* ---------------- 线程入口 ---------------- */

int video_thread(void *arg)
{
    VideoState *is = arg;
    AVFrame *frame = av_frame_alloc();
    int ret;
#if CONFIG_AVFILTER
    VideoFilterGraphState vfs = {
        .last_format = -2,
        .last_serial = -1,
        .frame_rate  = av_guess_frame_rate(is->input.ic, is->video_track.st, NULL),
    };
#else
    AVRational tb = is->video_track.st->time_base;
    AVRational frame_rate = av_guess_frame_rate(is->input.ic, is->video_track.st, NULL);
#endif

    if (!frame) {
        return AVERROR(ENOMEM);
    }

    for (;;) {
        ret = get_video_frame(is, frame);
        if (ret < 0) {
            break;
        }
        if (!ret) {
            continue;
        }
        test_maybe_stall_decoder(is);

#if CONFIG_AVFILTER
        ret = filter_and_queue_video_frame(is, &vfs, frame);
#else
        ret = queue_decoded_video_frame(is, frame, tb, frame_rate);
#endif
        if (ret < 0) {
            break;
        }
    }

#if CONFIG_AVFILTER
    avfilter_graph_free(&vfs.graph);
#endif
    av_frame_free(&frame);
    return 0;
}
