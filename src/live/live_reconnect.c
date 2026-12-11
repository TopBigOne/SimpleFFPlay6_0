/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。直播断线重连，从 read_thread.c 拆出。
 */
#include "live/live_reconnect.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "video/video_render.h"
#include "demux/input_open.h"

/** 直播重连：第 n 次失败后等待 min((n−1) × 1s, 5s) 再重试（同 ExoPlayer DefaultLoadErrorHandlingPolicy） */
#define LIVE_RETRY_STEP_MS    1000
#define LIVE_RETRY_MAX_MS     5000

int reconnect_enabled(void)
{
    return player_opts.live.live_reconnect > 0 || (player_opts.live.live_reconnect < 0 && player_opts.live.low_latency);
}

int is_fatal_open_error(int err)
{
    return err == AVERROR_INVALIDDATA ||
           err == AVERROR(ENOENT) ||
           err == AVERROR_PROTOCOL_NOT_FOUND ||
           err == AVERROR_DEMUXER_NOT_FOUND ||
           err == AVERROR_OPTION_NOT_FOUND;
}

/**
 * @brief 等待 ms 毫秒，期间响应退出请求
 * @param[in] is          播放状态
 * @param[in] wait_mutex  等待 read.continue_read_cond 用的互斥锁
 * @param[in] ms          等待时长，毫秒
 * @return 1 = 收到退出请求；0 = 正常等完
 */
static int wait_or_abort(VideoState *is, SDL_mutex *wait_mutex, int ms)
{
    int64_t end = av_gettime_relative() + (int64_t)ms * 1000;

    while (!is->control.abort_request && av_gettime_relative() < end) {
        SDL_LockMutex(wait_mutex);
        SDL_CondWaitTimeout(is->read.continue_read_cond, wait_mutex, 10);
        SDL_UnlockMutex(wait_mutex);
    }
    return is->control.abort_request;
}

/**
 * @brief 建立一个新连接：打开输入 + 探测流信息（断线重连用）
 * @param[in] is             播放状态
 * @param[out] out           成功时得到新的 AVFormatContext
 * @param[in] opts_template  首次打开前保存的格式选项（如 rtsp_transport）
 * @return 0 = 成功；AVERROR_OPTION_NOT_FOUND = 有不认识的选项；其他 <0 = 打开或探测失败
 * @note 用 opts_template 的副本打开（avformat_open_input 会改写传入的字典），整个过程受 LIVE_OPEN_TIMEOUT_US 限制
 */
static int open_input(VideoState *is, AVFormatContext **out, AVDictionary *opts_template)
{
    AVFormatContext *nic;
    AVDictionary *opts = NULL;
    const AVDictionaryEntry *t;
    int i, err;

    nic = avformat_alloc_context();
    if (!nic) {
        return AVERROR(ENOMEM);
    }
    nic->interrupt_callback.callback = decode_interrupt_cb;
    nic->interrupt_callback.opaque = is;

    av_dict_copy(&opts, opts_template, 0);
    is->input.io_deadline = av_gettime_relative() + LIVE_OPEN_TIMEOUT_US;
    err = avformat_open_input(&nic, is->input.filename, is->input.iformat, &opts);  // 失败时会释放 nic 并置 NULL
    if (err >= 0) {
        // 没被消费的选项：scan_all_pmts 是 read_thread 自动加的，非 mpegts 不认识，忽略；其他就是写错了
        av_dict_set(&opts, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE);
        if ((t = av_dict_get(opts, "", NULL, AV_DICT_IGNORE_SUFFIX))) {
            av_log(NULL, AV_LOG_ERROR, "Option %s not found.\n", t->key);
            err = AVERROR_OPTION_NOT_FOUND;
        }
    }
    av_dict_free(&opts);
    if (err >= 0) {
        if (player_opts.input.genpts) {
            nic->flags |= AVFMT_FLAG_GENPTS;
        }
        av_format_inject_global_side_data(nic);
    }
    if (err >= 0 && player_opts.input.find_stream_info) {
        AVDictionary **sopts = setup_find_stream_info_opts(nic, codec_opts);
        int orig_nb_streams = nic->nb_streams;

        err = avformat_find_stream_info(nic, sopts);
        for (i = 0; i < orig_nb_streams; i++) {
            av_dict_free(&sopts[i]);
        }
        av_freep(&sopts);
    }
    is->input.io_deadline = 0;
    if (err < 0) {
        avformat_close_input(&nic);
        return err;
    }
    *out = nic;
    return 0;
}

/**
 * @brief 重新建立连接，并替换掉旧的连接和解码线程
 * @param[in] is           播放状态
 * @param[in,out] pic      读线程的当前连接，成功后指向新连接
 * @param[in] reopen_opts  首次打开前保存的格式选项副本，重连时用
 * @return 0 = 成功；AVERROR_STREAM_NOT_FOUND = 新连接里音视频流都打不开；其他 <0 = 打开失败
 * @note 顺序：先打开新连接、探测流信息；成功后才关闭旧的解码线程（它们引用旧 ic 的 AVStream），
 *       换上新 ic，再按原来打开了哪几种流重新打开。失败时旧的一切保持不变，画面停在最后一帧。
 * @note 重新打开的解码器、包队列 serial 都是新的，旧数据由 serial 机制自动作废
 */
static int reopen_input(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts)
{
    AVFormatContext *nic = NULL;
    int had_audio = is->audio_track.stream_index >= 0;
    int had_video = is->video_track.stream_index >= 0;
    int had_sub   = is->subtitle_track.stream_index >= 0;
    int vi = -1, ai = -1, si = -1;
    int i, err;

    if ((err = open_input(is, &nic, reopen_opts)) < 0) {
        return err;
    }

    // 新连接就绪：关掉旧的解码线程，再换 ic
    if (had_audio) {
        stream_component_close(is, is->audio_track.stream_index);
    }
    if (had_video) {
        stream_component_close(is, is->video_track.stream_index);
    }
    if (had_sub) {
        stream_component_close(is, is->subtitle_track.stream_index);
    }

    is->input.ic = nic;
    avformat_close_input(pic);
    *pic = nic;
    is->input.realtime = is_realtime(nic);
    is->input.max_frame_duration = (nic->iformat->flags & AVFMT_TS_DISCONT) ? 10.0 : 3600.0;
    is->input.eof = 0;
    live_latency_reset(&is->live_latency);  // 新连接的 pts 可能从头开始，延迟基准必须重建

    // 按原来打开了哪几种流，在新连接里选同类型的最佳流（不再套用 -ast/-vst/-sst）
    for (i = 0; i < nic->nb_streams; i++) {
        nic->streams[i]->discard = AVDISCARD_ALL;
    }
    if (had_video) {
        vi = av_find_best_stream(nic, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    }
    if (had_audio) {
        ai = av_find_best_stream(nic, AVMEDIA_TYPE_AUDIO, -1, vi, NULL, 0);
    }
    if (had_sub) {
        si = av_find_best_stream(nic, AVMEDIA_TYPE_SUBTITLE, -1, ai >= 0 ? ai : vi, NULL, 0);
    }
    if (ai >= 0) {
        stream_component_open(is, ai);
    }
    if (vi >= 0) {
        stream_component_open(is, vi);
    }
    if (si >= 0) {
        stream_component_open(is, si);
    }

    if (is->video_track.stream_index < 0 && is->audio_track.stream_index < 0) {
        return AVERROR_STREAM_NOT_FOUND;
    }
    return 0;
}

int handle_disconnect(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts,
                             SDL_mutex *wait_mutex, int initial, int reason, int *retry_count)
{
    int err = reason;
    AVFormatContext *old = *pic;
    const char *first_msg = initial ? "cannot connect" : "connection lost";
    int64_t lost_at = av_gettime_relative();
    int first = 1;

    /*
     * 旧连接已经断了、不会再读：先释放它占用的网络资源（avio），结构体留到新连接就绪时再整体关闭，
     * 主线程在这期间访问 is->input.ic 仍然安全。udp:// 这类要在本地绑定端口的输入，
     * 不先释放旧 socket 的话新连接会报 "Address already in use"。
     * AVFMT_NOFILE 的格式（如 rtsp）socket 归 demuxer 自己管，客户端端口是临时的，不会冲突。
     */
    if (old && old->pb && !(old->iformat->flags & AVFMT_NOFILE) && !(old->flags & AVFMT_FLAG_CUSTOM_IO)) {
        avio_closep(&old->pb);
    }

    for (;;) {
        int delay_ms;
        char max_str[16] = "unlimited";

        (*retry_count)++;
        if (player_opts.live.reconnect_max > 0 && *retry_count > player_opts.live.reconnect_max) {
            av_log(NULL, AV_LOG_ERROR, "live: giving up after %d consecutive failures without progress (last error: %s)\n",
                   player_opts.live.reconnect_max, av_err2str(err));
            return err;
        }
        delay_ms = FFMIN((*retry_count - 1) * LIVE_RETRY_STEP_MS, LIVE_RETRY_MAX_MS);
        if (player_opts.live.reconnect_max > 0) {
            snprintf(max_str, sizeof(max_str), "%d", player_opts.live.reconnect_max);
        }
        av_log(NULL, AV_LOG_WARNING, "live: %s (%s), reconnecting in %.0fs (attempt %d/%s)\n",
               first ? first_msg : "reconnect failed",
               av_err2str(err), delay_ms / 1000.0, *retry_count, max_str);
        first = 0;
        if (wait_or_abort(is, wait_mutex, delay_ms)) {
            return AVERROR_EXIT;
        }

        err = initial ? open_input(is, pic, reopen_opts) : reopen_input(is, pic, reopen_opts);
        if (is->control.abort_request) {
            return AVERROR_EXIT;
        }
        if (err == AVERROR_EXIT) {
            err = AVERROR(ETIMEDOUT);   // 被 input.io_deadline 中断 = 打开超时
        }
        if (err >= 0) {
            av_log(NULL, AV_LOG_WARNING, "live: %s\n", initial ? "connected" : "reconnected");
            // 断线期间本来就没画面：重置看门狗计时，给新连接出画面的时间，否则数据一到就会被误判成卡死
            if (is->watchdog.last_shown_us) {
                is->watchdog.last_shown_us = av_gettime_relative();
            }
            is->watchdog.pkts_since_shown = 0;
            is->watchdog.level = 0;
            if (!initial) {
                is->metrics.reconnects++;
                is->metrics.disconnected_us += av_gettime_relative() - lost_at;
            }
            return 0;
        }
        if (is_fatal_open_error(err)) {
            av_log(NULL, AV_LOG_ERROR, "live: reconnect failed with non-retryable error: %s\n", av_err2str(err));
            return err;
        }
    }
}
