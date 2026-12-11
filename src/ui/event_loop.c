/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。原版 event_loop 已按事件类型拆成下面几个 static 函数。
 */
#include "ui/event_loop.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "ui/hud.h"
#include "ui/sdl_context.h"
#include "video/video_refresh.h"

static int64_t cursor_last_shown;   ///< 上一次因鼠标动作显示光标的时间（微秒）
static int cursor_hidden = 0;       ///< 光标当前是否已隐藏

void do_exit(VideoState *is)
{
    if (is) {
        stream_close(is);
    }
    hud_destroy();
    if (renderer) {
        SDL_DestroyRenderer(renderer);
    }
    if (window) {
        SDL_DestroyWindow(window);
    }
    uninit_opts();
#if CONFIG_AVFILTER
    av_freep(&player_opts.filter.vfilters_list);
#endif
    avformat_network_deinit();
    if (player_opts.playback.show_status) {
        printf("\n");
    }
    SDL_Quit();
    av_log(NULL, AV_LOG_QUIET, "%s", "");
    exit(0);
}

void sigterm_handler(int sig)
{
    exit(123);
}

/**
 * @brief 等下一个 SDL 事件；等待期间按需刷新画面，鼠标静止一段时间后隐藏光标
 * @param[in,out] is     播放状态
 * @param[out]    event  取到的事件
 */
static void refresh_loop_wait_event(VideoState *is, SDL_Event *event) {
    double remaining_time = 0.0;
    SDL_PumpEvents();
    while (!SDL_PeepEvents(event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT)) {
        if (!cursor_hidden && av_gettime_relative() - cursor_last_shown > CURSOR_HIDE_DELAY) {
            SDL_ShowCursor(0);
            cursor_hidden = 1;
        }
        if (remaining_time > 0.0) {
            av_usleep((int64_t)(remaining_time * 1000000.0));
        }
        remaining_time = REFRESH_RATE;
        if (is->display.show_mode != SHOW_MODE_NONE && (!is->control.paused || is->display.force_refresh)) {
            video_refresh(is, &remaining_time);
        }
        SDL_PumpEvents();
    }
}

/* ---------------- 键盘命令 ---------------- */

/**
 * @brief 从当前位置往前 / 往后 seek 一段
 * @param[in,out] is    播放状态
 * @param[in]     incr  seek 的秒数，负数向后
 * @note 按字节 seek（-bytes）时，用码率把秒数换算成字节数（没有码率按 180000 字节/秒估算）
 */
static void seek_by_seconds(VideoState *is, double incr) {
    double pos;

    if (player_opts.playback.seek_by_bytes) {
        pos = -1;
        if (pos < 0 && is->video_track.stream_index >= 0) {
            pos = frame_queue_last_pos(&is->video_track.frameq);
        }
        if (pos < 0 && is->audio_track.stream_index >= 0) {
            pos = frame_queue_last_pos(&is->audio_track.frameq);
        }
        if (pos < 0) {
            pos = avio_tell(is->input.ic->pb);
        }
        if (is->input.ic->bit_rate) {
            incr *= is->input.ic->bit_rate / 8.0;
        } else {
            incr *= 180000.0;
        }
        pos += incr;
        stream_seek(is, pos, incr, 1);
    } else {
        pos = get_master_clock(is);
        if (isnan(pos)) {
            pos = (double)is->control.seek_pos / AV_TIME_BASE;
        }
        pos += incr;
        if (is->input.ic->start_time != AV_NOPTS_VALUE && pos < is->input.ic->start_time / (double)AV_TIME_BASE) {
            pos = is->input.ic->start_time / (double)AV_TIME_BASE;
        }
        stream_seek(is, (int64_t)(pos * AV_TIME_BASE), (int64_t)(incr * AV_TIME_BASE), 0);
    }
}

/**
 * @brief PageUp / PageDown：有多个章节时跳章节，否则 seek 10 分钟
 * @param[in,out] is         播放状态
 * @param[in]     direction  1 = 往后，-1 = 往前
 */
static void seek_chapter_or_ten_minutes(VideoState *is, int direction) {
    if (is->input.ic->nb_chapters <= 1) {
        seek_by_seconds(is, direction * 600.0);
        return;
    }
    seek_chapter(is, direction);
}

/**
 * @brief w 键：在多个 -vf 视频滤镜之间循环，循环完一轮后切换显示模式（视频 / 波形 / 频谱）
 * @param[in,out] is  播放状态
 */
static void cycle_video_filter_or_show_mode(VideoState *is) {
#if CONFIG_AVFILTER
    if (is->display.show_mode == SHOW_MODE_VIDEO && is->filters.vfilter_idx < player_opts.filter.nb_vfilters - 1) {
        if (++is->filters.vfilter_idx >= player_opts.filter.nb_vfilters) {
            is->filters.vfilter_idx = 0;
        }
    } else {
        is->filters.vfilter_idx = 0;
        toggle_audio_display(is);
    }
#else
    toggle_audio_display(is);
#endif
}

/**
 * @brief 执行一个按键对应的播放命令（全屏、暂停、音量、切换流、seek 等）
 * @param[in,out] is   播放状态
 * @param[in]     key  按下的键
 * @note 退出键（Esc / q）由调用方先处理
 */
static void execute_key_command(VideoState *is, SDL_Keycode key) {
    double seek_interval_sec = player_opts.playback.seek_interval ? player_opts.playback.seek_interval : 10.0;

    switch (key) {
    case SDLK_f:
        toggle_full_screen(is);
        is->display.force_refresh = 1;
        break;
    case SDLK_p:
    case SDLK_SPACE:
        toggle_pause(is);
        break;
    case SDLK_m:
        toggle_mute(is);
        break;
    case SDLK_KP_MULTIPLY:
    case SDLK_0:
        update_volume(is, 1, SDL_VOLUME_STEP);
        break;
    case SDLK_KP_DIVIDE:
    case SDLK_9:
        update_volume(is, -1, SDL_VOLUME_STEP);
        break;
    case SDLK_s: // S: Step to next frame
        step_to_next_frame(is);
        break;
    case SDLK_a:
        stream_cycle_channel(is, AVMEDIA_TYPE_AUDIO);
        break;
    case SDLK_v:
        stream_cycle_channel(is, AVMEDIA_TYPE_VIDEO);
        break;
    case SDLK_c:
        stream_cycle_channel(is, AVMEDIA_TYPE_VIDEO);
        stream_cycle_channel(is, AVMEDIA_TYPE_AUDIO);
        stream_cycle_channel(is, AVMEDIA_TYPE_SUBTITLE);
        break;
    case SDLK_t:
        stream_cycle_channel(is, AVMEDIA_TYPE_SUBTITLE);
        break;
    case SDLK_w:
        cycle_video_filter_or_show_mode(is);
        break;
    case SDLK_i:
        hud_toggle_visible(is);
        break;
    case SDLK_PAGEUP:
        seek_chapter_or_ten_minutes(is, 1);
        break;
    case SDLK_PAGEDOWN:
        seek_chapter_or_ten_minutes(is, -1);
        break;
    case SDLK_LEFT:
        seek_by_seconds(is, -seek_interval_sec);
        break;
    case SDLK_RIGHT:
        seek_by_seconds(is, seek_interval_sec);
        break;
    case SDLK_UP:
        seek_by_seconds(is, 60.0);
        break;
    case SDLK_DOWN:
        seek_by_seconds(is, -60.0);
        break;
    default:
        break;
    }
}

/* ---------------- 鼠标 ---------------- */

/**
 * @brief 左键双击（两次点击间隔不超过 0.5 秒）切换全屏
 * @param[in,out] is  播放状态
 */
static void toggle_full_screen_on_double_click(VideoState *is) {
    static int64_t last_mouse_left_click = 0;

    if (av_gettime_relative() - last_mouse_left_click <= 500000) {
        toggle_full_screen(is);
        is->display.force_refresh = 1;
        last_mouse_left_click = 0;
    } else {
        last_mouse_left_click = av_gettime_relative();
    }
}

/**
 * @brief 鼠标有动作时重新显示光标，并记下时间（静止 CURSOR_HIDE_DELAY 后再隐藏）
 */
static void show_cursor_on_mouse_activity(void) {
    if (cursor_hidden) {
        SDL_ShowCursor(1);
        cursor_hidden = 0;
    }
    cursor_last_shown = av_gettime_relative();
}

/**
 * @brief 右键点击 / 拖动：按鼠标 x 坐标占窗口宽度的比例 seek 到对应位置
 * @param[in,out] is  播放状态
 * @param[in]     x   鼠标 x 坐标（像素）
 * @note 按字节 seek 或时长未知时按文件大小的比例 seek，否则按总时长的比例 seek 并打印目标时间
 */
static void seek_to_mouse_x(VideoState *is, double x) {
    if (player_opts.playback.seek_by_bytes || is->input.ic->duration <= 0) {
        uint64_t size =  avio_size(is->input.ic->pb);
        stream_seek(is, size*x/is->display.width, 0, 1);
    } else {
        int64_t ts;
        int ns, hh, mm, ss;
        int tns, thh, tmm, tss;
        double frac;
        tns  = is->input.ic->duration / 1000000LL;
        thh  = tns / 3600;
        tmm  = (tns % 3600) / 60;
        tss  = (tns % 60);
        frac = x / is->display.width;
        ns   = frac * tns;
        hh   = ns / 3600;
        mm   = (ns % 3600) / 60;
        ss   = (ns % 60);
        av_log(NULL, AV_LOG_INFO,
               "Seek to %2.0f%% (%2d:%02d:%02d) of total duration (%2d:%02d:%02d)       \n", frac*100,
                hh, mm, ss, thh, tmm, tss);
        ts = frac * is->input.ic->duration;
        if (is->input.ic->start_time != AV_NOPTS_VALUE) {
            ts += is->input.ic->start_time;
        }
        stream_seek(is, ts, 0, 0);
    }
}

/* ---------------- 窗口 ---------------- */

/**
 * @brief 窗口尺寸变化时记下新尺寸、丢掉旧的可视化纹理；尺寸变化或窗口重新露出时请求重画
 * @param[in,out] is            播放状态
 * @param[in]     window_event  SDL 窗口事件
 */
static void update_display_on_window_event(VideoState *is, const SDL_WindowEvent *window_event) {
    switch (window_event->event) {
    case SDL_WINDOWEVENT_SIZE_CHANGED:
        player_opts.display.screen_width  = is->display.width  = window_event->data1;
        player_opts.display.screen_height = is->display.height = window_event->data2;
        if (is->vis.texture) {
            SDL_DestroyTexture(is->vis.texture);
            is->vis.texture = NULL;
        }
        is->display.force_refresh = 1;
        break;
    case SDL_WINDOWEVENT_EXPOSED:
        is->display.force_refresh = 1;
        break;
    default:
        break;
    }
}

/* ---------------- 对外入口 ---------------- */

void event_loop(VideoState *cur_stream)
{
    SDL_Event event;

    for (;;) {
        refresh_loop_wait_event(cur_stream, &event);
        switch (event.type) {
        case SDL_KEYDOWN:
            if (player_opts.playback.exit_on_keydown || event.key.keysym.sym == SDLK_ESCAPE || event.key.keysym.sym == SDLK_q) {
                do_exit(cur_stream);
                break;
            }
            // 还没有窗口时忽略按键：read_thread 可能还在初始化
            if (cur_stream->display.width) {
                execute_key_command(cur_stream, event.key.keysym.sym);
            }
            break;
        case SDL_MOUSEBUTTONDOWN:
            if (player_opts.playback.exit_on_mousedown) {
                do_exit(cur_stream);
                break;
            }
            if (event.button.button == SDL_BUTTON_LEFT) {
                toggle_full_screen_on_double_click(cur_stream);
            }
            show_cursor_on_mouse_activity();
            if (event.button.button == SDL_BUTTON_RIGHT) {
                seek_to_mouse_x(cur_stream, event.button.x);
            }
            break;
        case SDL_MOUSEMOTION:
            show_cursor_on_mouse_activity();
            if (event.motion.state & SDL_BUTTON_RMASK) {
                seek_to_mouse_x(cur_stream, event.motion.x);
            }
            break;
        case SDL_WINDOWEVENT:
            update_display_on_window_event(cur_stream, &event.window);
            break;
        case SDL_QUIT:
        case FF_QUIT_EVENT:
            do_exit(cur_stream);
            break;
        default:
            break;
        }
    }
}
