/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。原版 video_refresh 已按职责拆成下面几个 static 函数。
 */
#include "video/video_refresh.h"
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "ui/sdl_context.h"
#include "video/video_render.h"

/** 状态行最多每隔这么久打印一次（微秒） */
#define STATUS_LINE_INTERVAL_US 30000

/** 队首视频帧这一轮该怎么处理 */
typedef enum VideoFrameAction {
    VIDEO_FRAME_WAIT,         ///< 还没到显示时刻，保留在队首等下一轮
    VIDEO_FRAME_SHOW,         ///< 显示这一帧
    VIDEO_FRAME_DROP,         ///< 已经过时，丢掉看下一帧
    VIDEO_FRAME_UNDECIDED,    ///< 低延迟模式的延迟估计还没就绪，改用音画同步的规则判断
} VideoFrameAction;

/* ---------------- 帧时长与时钟 ---------------- */

/**
 * @brief 计算 vp 应该显示多长时间
 * @param[in] is      播放状态
 * @param[in] vp      当前帧
 * @param[in] nextvp  下一帧
 * @return 两帧 pts 之差（秒）；差值无效或过大时用 vp->duration；两帧不属于同一 serial 时返回 0
 */
static double vp_duration(VideoState *is, Frame *vp, Frame *nextvp) {
    if (vp->serial == nextvp->serial) {
        double duration = nextvp->pts - vp->pts;
        if (isnan(duration) || duration <= 0 || duration > is->input.max_frame_duration) {
            return vp->duration;
        } else {
            return duration;
        }
    } else {
        return 0.0;
    }
}

/**
 * @brief 用刚显示的帧更新视频时钟，并让外部时钟跟上
 * @param[in,out] is      播放状态
 * @param[in]     pts     帧的显示时间（秒）
 * @param[in]     pos     帧在文件中的字节位置（未使用，保留原版签名）
 * @param[in]     serial  帧所属的 serial
 */
static void update_video_pts(VideoState *is, double pts, int64_t pos, int serial) {
    /* update current video pts */
    set_clock(&is->sync.vidclk, pts, serial);
    sync_clock_to_slave(&is->sync.extclk, &is->sync.vidclk);
}

/* ---------------- 音频可视化 ---------------- */

/**
 * @brief 显示模式是波形 / 频谱时，按 -rdftspeed 的间隔重画
 * @param[in,out] is              播放状态
 * @param[in,out] remaining_time  距下次需要刷新的时间（秒），只会被改小
 */
static void refresh_audio_visualization(VideoState *is, double *remaining_time) {
    double time;

    if (player_opts.display.display_disable || is->display.show_mode == SHOW_MODE_VIDEO || !is->audio_track.st) {
        return;
    }
    time = av_gettime_relative() / 1000000.0;
    if (is->display.force_refresh || is->vis.last_vis_time + player_opts.display.rdftspeed < time) {
        video_display(is);
        is->vis.last_vis_time = time;
    }
    *remaining_time = FFMIN(*remaining_time, is->vis.last_vis_time + player_opts.display.rdftspeed - time);
}

/* ---------------- 决定队首视频帧怎么处理 ---------------- */

/**
 * @brief 低延迟模式：按截止时间决定显示、等待还是丢弃（借鉴 WebRTC frame_decode_timing）
 * @param[in,out] is              播放状态；返回 SHOW 时把 frame_timer 设为当前时间
 * @param[in]     vp              队首帧
 * @param[out]    now_sec         当前时间（秒）；返回 UNDECIDED 时不写
 * @param[in,out] remaining_time  返回 WAIT 时改成距截止时间的秒数（只会被改小）
 * @return VIDEO_FRAME_WAIT = 还没到 render_time；
 *         VIDEO_FRAME_DROP = 下一帧也已经到了显示时刻，当前帧过时；
 *         VIDEO_FRAME_SHOW = 显示当前帧；
 *         VIDEO_FRAME_UNDECIDED = 延迟估计还没就绪（render_time 为 NAN）
 * @note render_time = pts + base + target，见 live/live_latency.h
 */
static VideoFrameAction decide_frame_action_by_render_deadline(VideoState *is, Frame *vp,
                                                               double *now_sec, double *remaining_time) {
    double render_time = live_latency_render_time(&is->live_latency, vp->pts);
    double time;

    if (isnan(render_time)) {
        return VIDEO_FRAME_UNDECIDED;
    }
    time = av_gettime_relative() / 1000000.0;
    *now_sec = time;
    if (time < render_time) {
        *remaining_time = FFMIN(render_time - time, *remaining_time);
        return VIDEO_FRAME_WAIT;
    }
    if (frame_queue_nb_remaining(&is->video_track.frameq) > 1) {
        Frame *nextvp = frame_queue_peek_next(&is->video_track.frameq);
        double next_render_time = live_latency_render_time(&is->live_latency, nextvp->pts);
        if (nextvp->serial == vp->serial && !isnan(next_render_time) && time >= next_render_time) {
            return VIDEO_FRAME_DROP;
        }
    }
    is->display.frame_timer = time;
    return VIDEO_FRAME_SHOW;
}

/**
 * @brief 原版 ffplay 的规则：按主时钟算出上一帧该显示多久，决定显示还是等待
 * @param[in,out] is              播放状态；返回 SHOW 时把 frame_timer 推进一帧
 * @param[in]     lastvp          上一次显示的帧
 * @param[in]     vp              队首帧
 * @param[out]    now_sec         当前时间（秒）
 * @param[in,out] remaining_time  返回 WAIT 时改成距显示时刻的秒数（只会被改小）
 * @return VIDEO_FRAME_WAIT = 还没到 frame_timer + delay；VIDEO_FRAME_SHOW = 该显示了
 * @note frame_timer 落后当前时间超过 AV_SYNC_THRESHOLD_MAX 时直接对齐到当前时间
 */
static VideoFrameAction decide_frame_action_by_av_sync(VideoState *is, Frame *lastvp, Frame *vp,
                                                       double *now_sec, double *remaining_time) {
    /* compute nominal last_duration */
    double last_duration = vp_duration(is, lastvp, vp);
    double delay = compute_target_delay(last_duration, is);
    double time = av_gettime_relative() / 1000000.0;

    *now_sec = time;
    if (time < is->display.frame_timer + delay) {
        *remaining_time = FFMIN(is->display.frame_timer + delay - time, *remaining_time);
        return VIDEO_FRAME_WAIT;
    }

    is->display.frame_timer += delay;
    if (delay > 0 && time - is->display.frame_timer > AV_SYNC_THRESHOLD_MAX) {
        is->display.frame_timer = time;
    }
    return VIDEO_FRAME_SHOW;
}

/**
 * @brief 判断即将显示的帧是否已经迟到、可以丢掉
 * @param[in] is       播放状态
 * @param[in] vp       即将显示的帧
 * @param[in] now_sec  当前时间（秒）
 * @return 1 = 迟到且 -framedrop 允许丢（逐帧播放时从不丢）；0 = 正常显示
 * @note 迟到指当前时间已经超过了 vp 的显示结束时刻（frame_timer + vp 的时长）
 */
static int shown_frame_is_late_and_droppable(VideoState *is, Frame *vp, double now_sec) {
    Frame *nextvp;
    double duration;
    int framedrop_enabled;

    if (frame_queue_nb_remaining(&is->video_track.frameq) <= 1) {
        return 0;
    }
    nextvp = frame_queue_peek_next(&is->video_track.frameq);
    duration = vp_duration(is, vp, nextvp);
    framedrop_enabled = player_opts.playback.framedrop > 0 ||
                        (player_opts.playback.framedrop && get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER);
    return !is->control.step && framedrop_enabled && now_sec > is->display.frame_timer + duration;
}

/* ---------------- 显示一帧前后的处理 ---------------- */

/**
 * @brief 记录一帧被选中显示：喂看门狗、记运行指标、更新视频时钟
 * @param[in,out] is  播放状态
 * @param[in]     vp  选中显示的帧
 */
static void record_frame_selected_for_display(VideoState *is, Frame *vp) {
    is->watchdog.last_shown_us = av_gettime_relative();   // 看门狗：画面还在更新
    is->watchdog.pkts_since_shown = 0;
    live_metrics_on_frame_shown(&is->metrics,
        player_opts.live.low_latency ? live_latency_lag(&is->live_latency, vp->pts, is->watchdog.last_shown_us / 1000000.0) : NAN);
    SDL_LockMutex(is->video_track.frameq.mutex);
    if (!isnan(vp->pts)) {
        update_video_pts(is, vp->pts, vp->pos, vp->serial);
    }
    SDL_UnlockMutex(is->video_track.frameq.mutex);
}

/**
 * @brief 把字幕纹理里已经过期的字幕区域清成透明
 * @param[in,out] is  播放状态
 * @param[in]     sp  过期的字幕帧
 */
static void clear_uploaded_subtitle(VideoState *is, Frame *sp) {
    int i;

    if (!sp->uploaded) {
        return;
    }
    for (i = 0; i < sp->sub.num_rects; i++) {
        AVSubtitleRect *sub_rect = sp->sub.rects[i];
        uint8_t *pixels;
        int pitch, j;

        if (!SDL_LockTexture(is->display.subtitle_texture, (SDL_Rect *)sub_rect, (void **)&pixels, &pitch)) {
            for (j = 0; j < sub_rect->h; j++, pixels += pitch) {
                memset(pixels, 0, sub_rect->w << 2);
            }
            SDL_UnlockTexture(is->display.subtitle_texture);
        }
    }
}

/**
 * @brief 按视频时钟出队已经过期的字幕
 * @param[in,out] is  播放状态
 * @note 过期指：serial 已变（seek 过），或视频时钟已超过它的结束时刻，或已到下一条字幕的开始时刻
 */
static void drop_expired_subtitles(VideoState *is) {
    Frame *sp, *sp2;

    if (!is->subtitle_track.st) {
        return;
    }
    while (frame_queue_nb_remaining(&is->subtitle_track.frameq) > 0) {
        sp = frame_queue_peek(&is->subtitle_track.frameq);

        if (frame_queue_nb_remaining(&is->subtitle_track.frameq) > 1) {
            sp2 = frame_queue_peek_next(&is->subtitle_track.frameq);
        } else {
            sp2 = NULL;
        }

        if (sp->serial != is->subtitle_track.packetq.serial
                || (is->sync.vidclk.pts > (sp->pts + ((float) sp->sub.end_display_time / 1000)))
                || (sp2 && is->sync.vidclk.pts > (sp2->pts + ((float) sp2->sub.start_display_time / 1000)))) {
            clear_uploaded_subtitle(is, sp);
            frame_queue_next(&is->subtitle_track.frameq);
        } else {
            break;
        }
    }
}

/**
 * @brief 从视频帧队列里选出这一轮该显示的帧：丢掉过时的帧，到时刻的帧出队
 * @param[in,out] is              播放状态
 * @param[in,out] remaining_time  距下次需要刷新的时间（秒），只会被改小
 * @note 选中一帧后把 force_refresh 置 1，由调用方真正画到屏幕上；
 *       逐帧播放（s 键）显示一帧后重新暂停
 */
static void advance_video_frame_queue(VideoState *is, double *remaining_time) {
    for (;;) {
        Frame *vp, *lastvp;
        VideoFrameAction action = VIDEO_FRAME_UNDECIDED;
        double now_sec = 0;

        if (frame_queue_nb_remaining(&is->video_track.frameq) == 0) {
            return;   // 队列里没有可显示的帧
        }

        /* dequeue the picture */
        lastvp = frame_queue_peek_last(&is->video_track.frameq);
        vp = frame_queue_peek(&is->video_track.frameq);

        if (vp->serial != is->video_track.packetq.serial) {
            frame_queue_next(&is->video_track.frameq);   // seek 之前的旧帧
            continue;
        }

        if (lastvp->serial != vp->serial) {
            is->display.frame_timer = av_gettime_relative() / 1000000.0;
        }

        if (is->control.paused) {
            return;
        }

        if (player_opts.live.low_latency && !is->control.step) {
            action = decide_frame_action_by_render_deadline(is, vp, &now_sec, remaining_time);
        }
        if (action == VIDEO_FRAME_UNDECIDED) {
            action = decide_frame_action_by_av_sync(is, lastvp, vp, &now_sec, remaining_time);
        }
        if (action == VIDEO_FRAME_WAIT) {
            return;
        }
        if (action == VIDEO_FRAME_DROP) {
            is->display.frame_drops_late++;
            frame_queue_next(&is->video_track.frameq);
            continue;
        }

        record_frame_selected_for_display(is, vp);

        if (shown_frame_is_late_and_droppable(is, vp, now_sec)) {
            is->display.frame_drops_late++;
            frame_queue_next(&is->video_track.frameq);
            continue;
        }

        drop_expired_subtitles(is);

        hud_on_video_frame_displayed(is, vp->serial);
        frame_queue_next(&is->video_track.frameq);
        is->display.force_refresh = 1;

        if (is->control.step && !is->control.paused) {
            stream_toggle_pause(is);
        }
        return;
    }
}

/* ---------------- 状态行 ---------------- */

/**
 * @brief 计算状态行里显示的音画差值
 * @param[in] is  播放状态
 * @return 有音视频时为 audclk - vidclk；只有一路时为主时钟减该路时钟；都没有时为 0
 */
static double compute_status_av_diff(VideoState *is) {
    if (is->audio_track.st && is->video_track.st) {
        return get_clock(&is->sync.audclk) - get_clock(&is->sync.vidclk);
    } else if (is->video_track.st) {
        return get_master_clock(is) - get_clock(&is->sync.vidclk);
    } else if (is->audio_track.st) {
        return get_master_clock(is) - get_clock(&is->sync.audclk);
    }
    return 0;
}

/**
 * @brief 低延迟模式下在状态行后追加延迟、跳帧、冻结、断音等统计
 * @param[in]     is          播放状态
 * @param[in,out] buf         状态行
 * @param[in]     cur_time_us 当前时间（微秒）
 * @note lag = 当前画面比"最顺利情况"晚多少，tgt = 目标延迟，jump = 跳关键帧次数，
 *       au = 断音次数，aw = 等播放时刻次数，ad = 落后被丢的音频帧数
 */
static void append_live_latency_status(VideoState *is, AVBPrint *buf, int64_t cur_time_us) {
    double lag;

    if (!player_opts.live.low_latency || !is->video_track.st || is->sync.vidclk.serial != is->video_track.packetq.serial) {
        return;
    }
    lag = live_latency_lag(&is->live_latency, is->sync.vidclk.pts, cur_time_us / 1000000.0);
    av_bprintf(buf, "lag=%4.0fms tgt=%3.0fms jump=%d frz=%d wd=%d au=%d aw=%d ad=%d   \r",
               isnan(lag) ? 0 : lag * 1000, live_latency_target(&is->live_latency) * 1000, is->live_latency.flushes,
               is->freeze.freeze_count, is->watchdog.trigger_count, is->audio_out.underruns, is->audio_out.waits, is->audio_out.drops);
}

/**
 * @brief 在控制台打印一行播放状态（主时钟、音画差、丢帧数、队列大小等）
 * @param[in] is  播放状态
 * @note 最多每 STATUS_LINE_INTERVAL_US 打印一次；-stats 显式打开且日志级别低于 INFO 时直接写 stderr
 */
static void print_status_line(VideoState *is) {
    AVBPrint buf;
    static int64_t last_time;
    int64_t cur_time;
    int aqsize, vqsize, sqsize;
    double av_diff;

    cur_time = av_gettime_relative();
    if (last_time && (cur_time - last_time) < STATUS_LINE_INTERVAL_US) {
        return;
    }
    aqsize = is->audio_track.st ? is->audio_track.packetq.size : 0;
    vqsize = is->video_track.st ? is->video_track.packetq.size : 0;
    sqsize = is->subtitle_track.st ? is->subtitle_track.packetq.size : 0;
    av_diff = compute_status_av_diff(is);

    av_bprint_init(&buf, 0, AV_BPRINT_SIZE_AUTOMATIC);
    av_bprintf(&buf,
              "%7.2f %s:%7.3f fd=%4d aq=%5dKB vq=%5dKB sq=%5dB f=%"PRId64"/%"PRId64"   \r",
              get_master_clock(is),
              (is->audio_track.st && is->video_track.st) ? "A-V" : (is->video_track.st ? "M-V" : (is->audio_track.st ? "M-A" : "   ")),
              av_diff,
              is->display.frame_drops_early + is->display.frame_drops_late,
              aqsize / 1024,
              vqsize / 1024,
              sqsize,
              // 直播重连时读线程会关闭并重建解码器，avctx 可能短暂为 NULL
              is->video_track.st && is->video_track.decoder.avctx ? is->video_track.decoder.avctx->pts_correction_num_faulty_dts : 0,
              is->video_track.st && is->video_track.decoder.avctx ? is->video_track.decoder.avctx->pts_correction_num_faulty_pts : 0);
    append_live_latency_status(is, &buf, cur_time);

    if (player_opts.playback.show_status == 1 && AV_LOG_INFO > av_log_get_level()) {
        fprintf(stderr, "%s", buf.str);
    } else {
        av_log(NULL, AV_LOG_INFO, "%s", buf.str);
    }

    fflush(stderr);
    av_bprint_finalize(&buf, NULL);

    last_time = cur_time;
}

/* ---------------- 对外入口 ---------------- */

void video_refresh(void *opaque, double *remaining_time)
{
    VideoState *is = opaque;

    if (!is->control.paused && get_master_sync_type(is) == AV_SYNC_EXTERNAL_CLOCK && is->input.realtime) {
        check_external_clock_speed(is);
    }

    refresh_audio_visualization(is, remaining_time);

    if (is->video_track.st) {
        advance_video_frame_queue(is, remaining_time);
        /* display picture */
        if (!player_opts.display.display_disable && is->display.force_refresh && is->display.show_mode == SHOW_MODE_VIDEO && is->video_track.frameq.rindex_shown) {
            video_display(is);
        }
    }
    is->display.force_refresh = 0;
    live_metrics_tick(is);
    if (player_opts.playback.show_status) {
        print_status_line(is);
    }
}
