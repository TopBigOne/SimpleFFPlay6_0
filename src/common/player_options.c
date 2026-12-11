/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。
 */
#include "common/player_options.h"

/*
 * 只写默认值不为 0 / NULL 的成员；没写的成员按 C 规则自动为 0 / NULL。
 * 各成员的含义见 player_options.h
 */
PlayerOptions player_opts = {
    .input = {
        .find_stream_info = 1,                       // 打开后默认探测流信息
    },
    .display = {
        .default_width  = 640,                       // 没有视频或还没拿到视频尺寸时的窗口大小
        .default_height = 480,
        .screen_left    = SDL_WINDOWPOS_CENTERED,    // 窗口默认屏幕居中
        .screen_top     = SDL_WINDOWPOS_CENTERED,
        .show_mode      = SHOW_MODE_NONE,            // 有视频显示视频，否则显示频谱
        .rdftspeed      = 0.02,
        .sws_flags      = SWS_BICUBIC,               // 双三次插值
    },
    .playback = {
        .start_time      = AV_NOPTS_VALUE,           // 从头播
        .duration        = AV_NOPTS_VALUE,           // 播到结尾
        .loop            = 1,                        // 播一遍
        .seek_by_bytes   = -1,                       // 按容器格式自动决定
        .seek_interval   = 10,
        .startup_volume  = 100,
        .av_sync_type    = AV_SYNC_AUDIO_MASTER,     // 默认以音频为主时钟
        .framedrop       = -1,                       // 主时钟不是视频时才丢帧
        .infinite_buffer = -1,                       // 实时流自动不限缓存
        .show_status     = -1,
    },
    .decode = {
        .hwaccel             = 1,                    // 默认优先硬解
        .decoder_reorder_pts = -1,                   // 用 best_effort_timestamp
    },
    .filter = {
        .autorotate = 1,                             // 默认按 displaymatrix 自动旋转
    },
    .live = {
        .latency_min_ms    = 30,
        .latency_max_ms    = 300,
        .live_reconnect    = -1,                     // 跟随 -lowlatency
        .reconnect_max     = 6,
        .freeze_on_corrupt = -1,                     // 跟随 -lowlatency
        .audio_smooth      = -1,                     // 跟随 -lowlatency
        .metrics_interval  = 5,
    },
};
