/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。看门狗，从 read_thread.c 拆出。
 */
#include "live/live_watchdog.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "video/video_render.h"
#include "live/live_reconnect.h"

/** 看门狗：数据在到、画面这么久没更新就判定卡死（同 WebRTC kMaxWaitForFrame = 3s） */
#define WATCHDOG_STALL_US    3000000
/** 看门狗：最近这么久没收到视频包，说明是网络问题（交给 4 秒读超时 + 重连处理），看门狗不管 */
#define WATCHDOG_INPUT_US    1000000
/** 看门狗：上次出画面以来至少收到这么多视频包（约 1.6 秒的 25fps 视频），才算"数据一直在到"；
 *  网络卡住后数据刚恢复的那一刻"有包 + 很久没画面"同时成立，只看最近 1 秒有没有包会误判 */
#define WATCHDOG_MIN_PKTS    40
/** 看门狗：上次恢复后画面持续正常这么久，升级计数清零 */
#define WATCHDOG_HEALTHY_US  10000000

int watchdog_check(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts,
                          SDL_mutex *wait_mutex, int *retry_count)
{
    int64_t now = av_gettime_relative();
    int vidx;

    if (!player_opts.live.low_latency || is->video_track.stream_index < 0 || is->control.paused || is->control.step ||
        !is->watchdog.last_shown_us || is->freeze.after_corruption) {
        return 0;
    }
    if (now - is->watchdog.last_video_pkt_us > WATCHDOG_INPUT_US || is->watchdog.pkts_since_shown < WATCHDOG_MIN_PKTS) {
        return 0;
    }
    if (now - is->watchdog.last_shown_us < WATCHDOG_STALL_US) {
        if (is->watchdog.level && now - is->watchdog.level_time_us > WATCHDOG_HEALTHY_US) {
            is->watchdog.level = 0;
        }
        return 0;
    }
    if (is->watchdog.level && now - is->watchdog.level_time_us < WATCHDOG_STALL_US) {
        return 0;     // 上一级动作的效果还没到时间看
    }
    // 帧队列是满的：解码器在正常产出，是显示端（主线程）没在取帧——例如 macOS 窗口被遮挡 / 最小化时
    // 画面提交可能阻塞。这不是解码器的问题，清队列、重建解码器都没用，不动作
    if (frame_queue_nb_remaining(&is->video_track.frameq) >= is->video_track.frameq.max_size) {
        return 0;
    }

    is->watchdog.level = FFMIN(is->watchdog.level + 1, 3);
    is->watchdog.level_time_us = now;
    is->watchdog.trigger_count++;
    av_log(NULL, AV_LOG_WARNING, "live: watchdog: no new picture for %.1fs while data keeps arriving, recovery level %d (%s)\n",
           (now - is->watchdog.last_shown_us) / 1000000.0, is->watchdog.level,
           is->watchdog.level == 1 ? "flush queues" : is->watchdog.level == 2 ? "recreate video decoder" : "reconnect");

    switch (is->watchdog.level) {
    case 1:
        if (is->audio_track.stream_index >= 0) {
            packet_queue_flush(&is->audio_track.packetq);
        }
        if (is->subtitle_track.stream_index >= 0) {
            packet_queue_flush(&is->subtitle_track.packetq);
        }
        packet_queue_flush(&is->video_track.packetq);
        return 0;
    case 2:
        vidx = is->video_track.stream_index;
        stream_component_close(is, vidx);   // abort 包队列并等解码线程退出
        if (stream_component_open(is, vidx) < 0) {
            av_log(NULL, AV_LOG_ERROR, "live: watchdog: failed to reopen the video decoder\n");
        }
        return 0;
    default:
        return handle_disconnect(is, pic, reopen_opts, wait_mutex, 0, AVERROR(ETIMEDOUT), retry_count);
    }
}
