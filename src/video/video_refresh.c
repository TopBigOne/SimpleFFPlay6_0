/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static 和 #include。
 */
#include "video/video_refresh.h"
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "ui/sdl_context.h"
#include "video/video_render.h"

static double vp_duration(VideoState *is, Frame *vp, Frame *nextvp) {
    if (vp->serial == nextvp->serial) {
        double duration = nextvp->pts - vp->pts;
        if (isnan(duration) || duration <= 0 || duration > is->input.max_frame_duration)
            return vp->duration;
        else
            return duration;
    } else {
        return 0.0;
    }
}

static void update_video_pts(VideoState *is, double pts, int64_t pos, int serial) {
    /* update current video pts */
    set_clock(&is->sync.vidclk, pts, serial);
    sync_clock_to_slave(&is->sync.extclk, &is->sync.vidclk);
}

/* called to display each frame */
void video_refresh(void *opaque, double *remaining_time)
{
    VideoState *is = opaque;
    double time;

    Frame *sp, *sp2;

    if (!is->control.paused && get_master_sync_type(is) == AV_SYNC_EXTERNAL_CLOCK && is->input.realtime)
        check_external_clock_speed(is);

    if (!player_opts.display.display_disable && is->display.show_mode != SHOW_MODE_VIDEO && is->audio_track.st) {
        time = av_gettime_relative() / 1000000.0;
        if (is->display.force_refresh || is->vis.last_vis_time + player_opts.display.rdftspeed < time) {
            video_display(is);
            is->vis.last_vis_time = time;
        }
        *remaining_time = FFMIN(*remaining_time, is->vis.last_vis_time + player_opts.display.rdftspeed - time);
    }

    if (is->video_track.st) {
retry:
        if (frame_queue_nb_remaining(&is->video_track.frameq) == 0) {
            // nothing to do, no picture to display in the queue
        } else {
            double last_duration, duration, delay;
            Frame *vp, *lastvp;

            /* dequeue the picture */
            lastvp = frame_queue_peek_last(&is->video_track.frameq);
            vp = frame_queue_peek(&is->video_track.frameq);

            if (vp->serial != is->video_track.packetq.serial) {
                frame_queue_next(&is->video_track.frameq);
                goto retry;
            }

            if (lastvp->serial != vp->serial)
                is->display.frame_timer = av_gettime_relative() / 1000000.0;

            if (is->control.paused)
                goto display;

            /*
             * 低延迟模式：按截止时间显示（借鉴 WebRTC frame_decode_timing）
             *   render_time = pts + base + target，没到就等；
             *   到了以后，如果后面那帧也已经到了显示时刻，说明当前帧已经过时，直接丢掉看更新的；
             *   否则显示当前帧。延迟估计还没就绪（render_time 为 NAN）时退回原版逻辑。
             */
            if (player_opts.live.low_latency && !is->control.step) {
                double rt = live_latency_render_time(&is->live_latency, vp->pts);
                if (!isnan(rt)) {
                    time = av_gettime_relative() / 1000000.0;
                    if (time < rt) {
                        *remaining_time = FFMIN(rt - time, *remaining_time);
                        goto display;
                    }
                    if (frame_queue_nb_remaining(&is->video_track.frameq) > 1) {
                        Frame *nextvp = frame_queue_peek_next(&is->video_track.frameq);
                        double next_rt = live_latency_render_time(&is->live_latency, nextvp->pts);
                        if (nextvp->serial == vp->serial && !isnan(next_rt) && time >= next_rt) {
                            is->display.frame_drops_late++;
                            frame_queue_next(&is->video_track.frameq);
                            goto retry;
                        }
                    }
                    is->display.frame_timer = time;
                    goto show;
                }
            }

            /* compute nominal last_duration */
            last_duration = vp_duration(is, lastvp, vp);
            delay = compute_target_delay(last_duration, is);

            time= av_gettime_relative()/1000000.0;
            if (time < is->display.frame_timer + delay) {
                *remaining_time = FFMIN(is->display.frame_timer + delay - time, *remaining_time);
                goto display;
            }

            is->display.frame_timer += delay;
            if (delay > 0 && time - is->display.frame_timer > AV_SYNC_THRESHOLD_MAX)
                is->display.frame_timer = time;

show:
            is->watchdog.last_shown_us = av_gettime_relative();   // 看门狗：画面还在更新
            is->watchdog.pkts_since_shown = 0;
            live_metrics_on_frame_shown(&is->metrics,
                player_opts.live.low_latency ? live_latency_lag(&is->live_latency, vp->pts, is->watchdog.last_shown_us / 1000000.0) : NAN);
            SDL_LockMutex(is->video_track.frameq.mutex);
            if (!isnan(vp->pts))
                update_video_pts(is, vp->pts, vp->pos, vp->serial);
            SDL_UnlockMutex(is->video_track.frameq.mutex);

            if (frame_queue_nb_remaining(&is->video_track.frameq) > 1) {
                Frame *nextvp = frame_queue_peek_next(&is->video_track.frameq);
                duration = vp_duration(is, vp, nextvp);
                if(!is->control.step && (player_opts.playback.framedrop>0 || (player_opts.playback.framedrop && get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER)) && time > is->display.frame_timer + duration){
                    is->display.frame_drops_late++;
                    frame_queue_next(&is->video_track.frameq);
                    goto retry;
                }
            }

            if (is->subtitle_track.st) {
                while (frame_queue_nb_remaining(&is->subtitle_track.frameq) > 0) {
                    sp = frame_queue_peek(&is->subtitle_track.frameq);

                    if (frame_queue_nb_remaining(&is->subtitle_track.frameq) > 1)
                        sp2 = frame_queue_peek_next(&is->subtitle_track.frameq);
                    else
                        sp2 = NULL;

                    if (sp->serial != is->subtitle_track.packetq.serial
                            || (is->sync.vidclk.pts > (sp->pts + ((float) sp->sub.end_display_time / 1000)))
                            || (sp2 && is->sync.vidclk.pts > (sp2->pts + ((float) sp2->sub.start_display_time / 1000))))
                    {
                        if (sp->uploaded) {
                            int i;
                            for (i = 0; i < sp->sub.num_rects; i++) {
                                AVSubtitleRect *sub_rect = sp->sub.rects[i];
                                uint8_t *pixels;
                                int pitch, j;

                                if (!SDL_LockTexture(is->display.subtitle_texture, (SDL_Rect *)sub_rect, (void **)&pixels, &pitch)) {
                                    for (j = 0; j < sub_rect->h; j++, pixels += pitch)
                                        memset(pixels, 0, sub_rect->w << 2);
                                    SDL_UnlockTexture(is->display.subtitle_texture);
                                }
                            }
                        }
                        frame_queue_next(&is->subtitle_track.frameq);
                    } else {
                        break;
                    }
                }
            }

            frame_queue_next(&is->video_track.frameq);
            is->display.force_refresh = 1;

            if (is->control.step && !is->control.paused)
                stream_toggle_pause(is);
        }
display:
        /* display picture */
        if (!player_opts.display.display_disable && is->display.force_refresh && is->display.show_mode == SHOW_MODE_VIDEO && is->video_track.frameq.rindex_shown)
            video_display(is);
    }
    is->display.force_refresh = 0;
    live_metrics_tick(is);
    if (player_opts.playback.show_status) {
        AVBPrint buf;
        static int64_t last_time;
        int64_t cur_time;
        int aqsize, vqsize, sqsize;
        double av_diff;

        cur_time = av_gettime_relative();
        if (!last_time || (cur_time - last_time) >= 30000) {
            aqsize = 0;
            vqsize = 0;
            sqsize = 0;
            if (is->audio_track.st)
                aqsize = is->audio_track.packetq.size;
            if (is->video_track.st)
                vqsize = is->video_track.packetq.size;
            if (is->subtitle_track.st)
                sqsize = is->subtitle_track.packetq.size;
            av_diff = 0;
            if (is->audio_track.st && is->video_track.st)
                av_diff = get_clock(&is->sync.audclk) - get_clock(&is->sync.vidclk);
            else if (is->video_track.st)
                av_diff = get_master_clock(is) - get_clock(&is->sync.vidclk);
            else if (is->audio_track.st)
                av_diff = get_master_clock(is) - get_clock(&is->sync.audclk);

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
            // 低延迟模式：lag = 当前画面比"最顺利情况"晚多少，tgt = 目标延迟，jump = 跳关键帧次数
            if (player_opts.live.low_latency && is->video_track.st && is->sync.vidclk.serial == is->video_track.packetq.serial) {
                double lag = live_latency_lag(&is->live_latency, is->sync.vidclk.pts, cur_time / 1000000.0);
                // au = 断音次数，aw = 等播放时刻次数，ad = 落后被丢的音频帧数
                av_bprintf(&buf, "lag=%4.0fms tgt=%3.0fms jump=%d frz=%d wd=%d au=%d aw=%d ad=%d   \r",
                           isnan(lag) ? 0 : lag * 1000, live_latency_target(&is->live_latency) * 1000, is->live_latency.flushes,
                           is->freeze.freeze_count, is->watchdog.trigger_count, is->audio_out.underruns, is->audio_out.waits, is->audio_out.drops);
            }

            if (player_opts.playback.show_status == 1 && AV_LOG_INFO > av_log_get_level())
                fprintf(stderr, "%s", buf.str);
            else
                av_log(NULL, AV_LOG_INFO, "%s", buf.str);

            fflush(stderr);
            av_bprint_finalize(&buf, NULL);

            last_time = cur_time;
        }
    }
}
