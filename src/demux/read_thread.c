/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体基本保持原样；read_thread 按单一职责拆成了若干辅助函数，
 * 打开输入与选流在 demux/input_open.c，直播重连在 live/live_reconnect.c，看门狗在 live/live_watchdog.c。
 */
#include "demux/read_thread.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "video/video_render.h"
#include "demux/input_open.h"
#include "live/live_reconnect.h"
#include "live/live_watchdog.h"

/**
 * @brief 某个流的包队列是否已经攒够
 * @param[in] st         流
 * @param[in] stream_id  流下标，<0 = 没打开
 * @param[in] queue      该流的包队列
 * @return 1 = 够了（或没打开、队列已 abort、是封面图流）；0 = 还要继续读
 * @note "够了"指包数 > MIN_FRAMES 且总时长 > 1 秒
 */
static int stream_has_enough_packets(AVStream *st, int stream_id, PacketQueue *queue) {
    return stream_id < 0 ||
           queue->abort_request ||
           (st->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
           queue->nb_packets > MIN_FRAMES && (!queue->duration || av_q2d(st->time_base) * queue->duration > 1.0);
}

/**
 * @brief 低延迟模式：每个包入队前调用，更新延迟基准，并在积压过多时跳到关键帧
 * @param[in] is   播放状态
 * @param[in] pkt  刚读到的包
 * @note 参考流（有视频用视频，否则用音频）的包更新延迟基准 base（见 live/live_latency.h）
 * @note 视频关键帧到达时，如果它比当前显示的画面超前了 2 × latency_max 以上，说明积压过多
 *       （解码跟不上或卡顿后数据涌入）：清空三个包队列，从这个关键帧重新开始
 * @note packet_queue_flush 会让 serial + 1，解码器、帧队列里的旧数据自动作废（ffplay 原有机制）
 */
static void live_on_packet(VideoState *is, AVPacket *pkt)
{
    int ref_stream = is->video_track.stream_index >= 0 ? is->video_track.stream_index : is->audio_track.stream_index;
    AVStream *st;
    int64_t ts;
    double pts, now, shown_pts;

    if (pkt->stream_index != ref_stream) {
        return;
    }
    st  = is->input.ic->streams[pkt->stream_index];
    ts  = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    pts = ts == AV_NOPTS_VALUE ? NAN : ts * av_q2d(st->time_base);
    now = av_gettime_relative() / 1000000.0;

    live_latency_on_packet(&is->live_latency, pts, now);

    if (pkt->stream_index != is->video_track.stream_index || !(pkt->flags & AV_PKT_FLAG_KEY) || isnan(pts)) {
        return;
    }
    // 画面因损坏冻结、正在等关键帧时，"落后"是冻结造成的而不是解码积压，不触发跳转
    // （否则会把音频队列也一起清掉；关键帧解出来后按截止时间显示，自然回到当前）
    if (is->freeze.after_corruption) {
        return;
    }
    // 当前显示画面的 pts；serial 不一致说明刚 flush 过，还没有新画面显示，不判断
    if (is->sync.vidclk.serial != is->video_track.packetq.serial) {
        return;
    }
    shown_pts = is->sync.vidclk.pts;
    if (isnan(shown_pts) || pts - shown_pts <= 2.0 * player_opts.live.latency_max_ms / 1000.0) {
        return;
    }

    is->live_latency.flushes++;
    av_log(NULL, AV_LOG_WARNING, "live: backlog %.0fms > %dms, jumping to keyframe at %.3f\n",
           (pts - shown_pts) * 1000, 2 * player_opts.live.latency_max_ms, pts);
    if (is->audio_track.stream_index >= 0) {
        packet_queue_flush(&is->audio_track.packetq);
    }
    if (is->subtitle_track.stream_index >= 0) {
        packet_queue_flush(&is->subtitle_track.packetq);
    }
    packet_queue_flush(&is->video_track.packetq);
}

/* ---------------- 读包循环 ---------------- */

/** handle_eof_or_read_error 的处理结果 */
typedef enum ReadErrorAction {
    READ_ERROR_CONTINUE,    ///< 等一会继续读（EOF 后等用户 seek / 循环播放）
    READ_ERROR_STOP,        ///< 正常结束读线程
    READ_ERROR_FAIL,        ///< 出错结束读线程，并通知主线程退出
} ReadErrorAction;

/**
 * @brief 等 10ms，或者被 read.continue_read_cond 提前唤醒（队列有空间了、seek 了等）
 * @param[in] is          播放状态
 * @param[in] wait_mutex  等待 read.continue_read_cond 用的互斥锁
 */
static void wait_continue_read_signal(VideoState *is, SDL_mutex *wait_mutex)
{
    SDL_LockMutex(wait_mutex);
    SDL_CondWaitTimeout(is->read.continue_read_cond, wait_mutex, 10);
    SDL_UnlockMutex(wait_mutex);
}

/**
 * @brief 暂停状态变了就通知 demuxer（网络流会真正暂停 / 恢复接收）
 * @param[in] is  播放状态
 * @param[in] ic  当前输入的 AVFormatContext
 * @return 1 = 本轮不读包（rtsp / mmsh 暂停期间读包会出错，空转等待）；0 = 继续
 */
static int update_demuxer_pause_state(VideoState *is, AVFormatContext *ic)
{
    if (is->control.paused != is->read.last_paused) {
        is->read.last_paused = is->control.paused;
        if (is->control.paused) {
            is->read.pause_return = av_read_pause(ic);
        } else {
            av_read_play(ic);
        }
    }
#if CONFIG_RTSP_DEMUXER || CONFIG_MMSH_PROTOCOL
    if (is->control.paused &&
            (!strcmp(ic->iformat->name, "rtsp") ||
             (ic->pb && !strncmp(player_opts.input.filename, "mmsh:", 5)))) {
        /* wait 10 ms to avoid trying to get another packet */
        /* XXX: horrible */
        SDL_Delay(10);
        return 1;
    }
#endif
    return 0;
}

/**
 * @brief 执行主线程提交的 seek 请求
 * @param[in] is  播放状态
 * @note seek 成功后清空包队列（serial + 1，旧数据作废）并重置外部时钟；暂停中则前进一帧显示新位置
 */
static void perform_seek_request(VideoState *is)
{
    int64_t seek_target = is->control.seek_pos;
    int64_t seek_min    = is->control.seek_rel > 0 ? seek_target - is->control.seek_rel + 2: INT64_MIN;
    int64_t seek_max    = is->control.seek_rel < 0 ? seek_target - is->control.seek_rel - 2: INT64_MAX;
// FIXME the +-2 is due to rounding being not done in the correct direction in generation
//      of the seek_pos/seek_rel variables

    if (avformat_seek_file(is->input.ic, -1, seek_min, seek_target, seek_max, is->control.seek_flags) < 0) {
        av_log(NULL, AV_LOG_ERROR,
               "%s: error while seeking\n", is->input.ic->url);
    } else {
        if (is->audio_track.stream_index >= 0) {
            packet_queue_flush(&is->audio_track.packetq);
        }
        if (is->subtitle_track.stream_index >= 0) {
            packet_queue_flush(&is->subtitle_track.packetq);
        }
        if (is->video_track.stream_index >= 0) {
            packet_queue_flush(&is->video_track.packetq);
        }
        if (is->control.seek_flags & AVSEEK_FLAG_BYTE) {
           set_clock(&is->sync.extclk, NAN, 0);
        } else {
           set_clock(&is->sync.extclk, seek_target / (double)AV_TIME_BASE, 0);
        }
    }
    is->control.seek_req = 0;
    is->read.queue_attachments_req = 1;
    is->input.eof = 0;
    if (is->control.paused) {
        step_to_next_frame(is);
    }
}

/**
 * @brief 按请求把封面图（如 mp3 的专辑封面）送进视频队列，后面跟一个空包让解码器立刻输出
 * @param[in] is   播放状态
 * @param[in] pkt  临时用的包
 * @return 0 = 成功或无需处理；<0 = 失败
 */
static int queue_attached_picture(VideoState *is, AVPacket *pkt)
{
    int ret;

    if (!is->read.queue_attachments_req) {
        return 0;
    }
    if (is->video_track.st && is->video_track.st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
        if ((ret = av_packet_ref(pkt, &is->video_track.st->attached_pic)) < 0) {
            return ret;
        }
        packet_queue_put(&is->video_track.packetq, pkt);
        packet_queue_put_nullpacket(&is->video_track.packetq, pkt, is->video_track.stream_index);
    }
    is->read.queue_attachments_req = 0;
    return 0;
}

/**
 * @brief 包队列是否已经够了，够了就暂停读包
 * @param[in] is  播放状态
 * @return 1 = 总大小超过 MAX_QUEUE_SIZE，或每个流都攒够了包；0 = 继续读（infinite_buffer 时总是 0）
 */
static int packet_queues_are_full(VideoState *is)
{
    if (player_opts.playback.infinite_buffer >= 1) {
        return 0;
    }
    return is->audio_track.packetq.size + is->video_track.packetq.size + is->subtitle_track.packetq.size > MAX_QUEUE_SIZE ||
           (stream_has_enough_packets(is->audio_track.st, is->audio_track.stream_index, &is->audio_track.packetq) &&
            stream_has_enough_packets(is->video_track.st, is->video_track.stream_index, &is->video_track.packetq) &&
            stream_has_enough_packets(is->subtitle_track.st, is->subtitle_track.stream_index, &is->subtitle_track.packetq));
}

/**
 * @brief 所有解码器都已解完、帧队列也播空时：-loop 就 seek 回起点再播，-autoexit 就结束
 * @param[in] is  播放状态
 * @return 0 = 继续；AVERROR_EOF = 播完了要退出
 */
static int loop_or_exit_on_playback_end(VideoState *is)
{
    int audio_done = !is->audio_track.st || (is->audio_track.decoder.finished == is->audio_track.packetq.serial && frame_queue_nb_remaining(&is->audio_track.frameq) == 0);
    int video_done = !is->video_track.st || (is->video_track.decoder.finished == is->video_track.packetq.serial && frame_queue_nb_remaining(&is->video_track.frameq) == 0);

    if (is->control.paused || !audio_done || !video_done) {
        return 0;
    }
    if (player_opts.playback.loop != 1 && (!player_opts.playback.loop || --player_opts.playback.loop)) {
        stream_seek(is, player_opts.playback.start_time != AV_NOPTS_VALUE ? player_opts.playback.start_time : 0, 0, 0);
    } else if (player_opts.playback.autoexit) {
        return AVERROR_EOF;
    }
    return 0;
}

/**
 * @brief 读一个包
 * @param[in] is    播放状态
 * @param[in] ic    当前输入的 AVFormatContext
 * @param[out] pkt  读到的包
 * @return av_read_frame 的返回值
 * @note 直播重连模式下给这次读设截止时间：LIVE_READ_TIMEOUT_US 内没数据，decode_interrupt_cb 会让它返回错误
 */
static int read_packet_with_timeout(VideoState *is, AVFormatContext *ic, AVPacket *pkt)
{
    int ret;

    if (reconnect_enabled()) {
        is->input.io_deadline = av_gettime_relative() + LIVE_READ_TIMEOUT_US;
    }
    ret = av_read_frame(ic, pkt);
    is->input.io_deadline = 0;
    return ret;
}

/**
 * @brief 直播重连模式下读包出错，当作断线重连
 * @param[in] is               播放状态
 * @param[in,out] pic          当前连接；重连成功后替换为新连接
 * @param[in] reopen_opts      首次打开前保存的格式选项副本，重连时用
 * @param[in] wait_mutex       等待 read.continue_read_cond 用的互斥锁
 * @param[in] err              read_packet_with_timeout 的错误码
 * @param[in,out] retry_count  连续无进展的重连失败次数
 * @return 0 = 已重连；AVERROR_EXIT = 用户退出；其他 <0 = 放弃
 * @note 直播没有"播完"：EOF（服务器断开）、IO 错误、读超时都当断线
 */
static int reconnect_after_read_error(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts,
                                      SDL_mutex *wait_mutex, int err, int *retry_count)
{
    if (err == AVERROR_EXIT) {
        err = AVERROR(ETIMEDOUT);   // 被 input.io_deadline 中断 = 4 秒没收到数据
    }
    return handle_disconnect(is, pic, reopen_opts, wait_mutex, 0, err, retry_count);
}

/**
 * @brief 非直播模式下读包出错：到了文件尾就给每个解码器送空包，让它吐出剩余的帧
 * @param[in] is          播放状态
 * @param[in] ic          当前输入的 AVFormatContext
 * @param[in] pkt         临时用的包
 * @param[in] wait_mutex  等待 read.continue_read_cond 用的互斥锁
 * @param[in] err         read_packet_with_timeout 的错误码
 * @return READ_ERROR_CONTINUE = 等一会继续读；READ_ERROR_STOP = 正常结束；READ_ERROR_FAIL = IO 出错且开了 -autoexit
 */
static ReadErrorAction handle_eof_or_read_error(VideoState *is, AVFormatContext *ic, AVPacket *pkt,
                                         SDL_mutex *wait_mutex, int err)
{
    if ((err == AVERROR_EOF || avio_feof(ic->pb)) && !is->input.eof) {
        if (is->video_track.stream_index >= 0) {
            packet_queue_put_nullpacket(&is->video_track.packetq, pkt, is->video_track.stream_index);
        }
        if (is->audio_track.stream_index >= 0) {
            packet_queue_put_nullpacket(&is->audio_track.packetq, pkt, is->audio_track.stream_index);
        }
        if (is->subtitle_track.stream_index >= 0) {
            packet_queue_put_nullpacket(&is->subtitle_track.packetq, pkt, is->subtitle_track.stream_index);
        }
        is->input.eof = 1;
    }
    if (ic->pb && ic->pb->error) {
        return player_opts.playback.autoexit ? READ_ERROR_FAIL : READ_ERROR_STOP;
    }
    wait_continue_read_signal(is, wait_mutex);
    return READ_ERROR_CONTINUE;
}

/**
 * @brief 包是否在 -ss / -t 指定的播放区间内
 * @param[in] ic   当前输入的 AVFormatContext
 * @param[in] pkt  读到的包
 * @return 1 = 在区间内（或没给 -t）；0 = 超出
 */
static int packet_is_in_play_range(AVFormatContext *ic, const AVPacket *pkt)
{
    AVStream *st = ic->streams[pkt->stream_index];
    int64_t stream_start_time = st->start_time;
    int64_t pkt_ts = pkt->pts == AV_NOPTS_VALUE ? pkt->dts : pkt->pts;

    return player_opts.playback.duration == AV_NOPTS_VALUE ||
           (pkt_ts - (stream_start_time != AV_NOPTS_VALUE ? stream_start_time : 0)) *
           av_q2d(st->time_base) -
           (double)(player_opts.playback.start_time != AV_NOPTS_VALUE ? player_opts.playback.start_time : 0) / 1000000
           <= ((double)player_opts.playback.duration / 1000000);
}

/**
 * @brief 把读到的包送进对应流的包队列
 * @param[in] is   播放状态
 * @param[in] ic   当前输入的 AVFormatContext
 * @param[in] pkt  读到的包；入队后所有权转给队列，丢弃时 unref
 * @note 不在播放区间、没打开的流、封面图流的包直接丢弃
 */
static void enqueue_packet_to_stream_queue(VideoState *is, AVFormatContext *ic, AVPacket *pkt)
{
    int in_range = packet_is_in_play_range(ic, pkt);

    if (player_opts.live.low_latency && in_range) {
        live_on_packet(is, pkt);
    }
    if (pkt->stream_index == is->audio_track.stream_index && in_range) {
        packet_queue_put(&is->audio_track.packetq, pkt);
    } else if (pkt->stream_index == is->video_track.stream_index && in_range
               && !(is->video_track.st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        is->watchdog.last_video_pkt_us = av_gettime_relative();
        is->watchdog.pkts_since_shown++;
        packet_queue_put(&is->video_track.packetq, pkt);
    } else if (pkt->stream_index == is->subtitle_track.stream_index && in_range) {
        packet_queue_put(&is->subtitle_track.packetq, pkt);
    } else {
        av_packet_unref(pkt);
    }
}

/**
 * @brief 读包主循环：处理暂停 / seek / 封面图 / 队列满 / 播完，然后读一个包分发到对应队列
 * @param[in] is               播放状态
 * @param[in,out] pic          当前连接；重连成功后替换为新连接
 * @param[in] pkt              读包用的 AVPacket
 * @param[in] reopen_opts      首次打开前保存的格式选项副本，重连时用
 * @param[in] wait_mutex       等待 read.continue_read_cond 用的互斥锁
 * @param[in,out] retry_count  连续无进展的重连失败次数
 * @return 0 = 正常结束（用户退出、读出错且没开 -autoexit）；<0 = 出错或 -autoexit 播完，需要通知主线程退出
 */
static int read_and_dispatch_packets(VideoState *is, AVFormatContext **pic, AVPacket *pkt, AVDictionary *reopen_opts,
                     SDL_mutex *wait_mutex, int *retry_count)
{
    int ret;

    for (;;) {
        if (is->control.abort_request) {
            return 0;
        }

        ret = watchdog_check(is, pic, reopen_opts, wait_mutex, retry_count);
        if (ret == AVERROR_EXIT) {
            return 0;
        }
        if (ret < 0) {
            return ret;
        }

        if (update_demuxer_pause_state(is, *pic)) {
            continue;
        }
        if (is->control.seek_req) {
            perform_seek_request(is);
        }
        if ((ret = queue_attached_picture(is, pkt)) < 0) {
            return ret;
        }

        /* if the queue are full, no need to read more */
        if (packet_queues_are_full(is)) {
            wait_continue_read_signal(is, wait_mutex);
            continue;
        }
        if ((ret = loop_or_exit_on_playback_end(is)) < 0) {
            return ret;
        }

        ret = read_packet_with_timeout(is, *pic, pkt);
        if (ret < 0 && reconnect_enabled() && !is->control.abort_request && ret != AVERROR(EAGAIN)) {
            ret = reconnect_after_read_error(is, pic, reopen_opts, wait_mutex, ret, retry_count);
            if (ret == AVERROR_EXIT) {
                return 0;
            }
            if (ret < 0) {
                return ret;     // 放弃：投递 FF_QUIT_EVENT 退出
            }
            continue;
        }
        if (ret < 0) {
            switch (handle_eof_or_read_error(is, *pic, pkt, wait_mutex, ret)) {
            case READ_ERROR_CONTINUE: continue;
            case READ_ERROR_STOP:     return 0;
            case READ_ERROR_FAIL:     return ret;
            }
        }

        is->input.eof = 0;
        *retry_count = 0;       // 读到包 = 有进展，重连计数清零（同 ExoPlayer）
        is->metrics.bytes_read += pkt->size;
        enqueue_packet_to_stream_queue(is, *pic, pkt);
    }
}

/* this thread gets the stream from the disk or the network */
int read_thread(void *arg)
{
    VideoState *is = arg;
    AVFormatContext *ic = NULL;
    AVPacket *pkt = NULL;
    SDL_mutex *wait_mutex = SDL_CreateMutex();
    AVDictionary *reopen_opts = NULL;  // 直播重连用：第一次打开前的格式选项副本（avformat_open_input 会改写 format_opts）
    int retry_count = 0;               // 直播重连：连续没有读到包的失败次数，读到包就清零
    int st_index[AVMEDIA_TYPE_NB];
    int ret;

    if (!wait_mutex) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateMutex(): %s\n", SDL_GetError());
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    is->input.eof = 0;

    pkt = av_packet_alloc();
    if (!pkt) {
        av_log(NULL, AV_LOG_FATAL, "Could not allocate packet.\n");
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    /* 阶段 1：首次连接输入（直播模式下失败会重试） */
    ret = open_input_first_time(is, &ic, &reopen_opts, wait_mutex, &retry_count);
    if (ret == AVERROR_EXIT) {      // 等待重连期间用户关闭了窗口
        ret = 0;
        goto fail;
    }
    if (ret < 0) {
        goto fail;
    }
    is->input.ic = ic;

    /* 阶段 2：按输入设置播放参数，选出并打开音视频字幕流 */
    init_playback_params_from_input(is, ic);
    seek_to_start_time(is, ic);
    if (player_opts.playback.show_status) {
        av_dump_format(ic, 0, is->input.filename, 0);
    }
    select_streams_to_play(ic, st_index);
    if ((ret = open_selected_streams(is, ic, st_index)) < 0) {
        goto fail;
    }
    configure_infinite_buffer(is, ic);

    /* 阶段 3：循环读包，分发到各流的包队列，直到退出 */
    ret = read_and_dispatch_packets(is, &ic, pkt, reopen_opts, wait_mutex, &retry_count);

 fail:
    if (ic && !is->input.ic) {
        avformat_close_input(&ic);
    }

    av_packet_free(&pkt);
    av_dict_free(&reopen_opts);
    if (ret != 0) {
        SDL_Event event;

        event.type = FF_QUIT_EVENT;
        event.user.data1 = is;
        SDL_PushEvent(&event);
    }
    SDL_DestroyMutex(wait_mutex);
    return 0;
}
