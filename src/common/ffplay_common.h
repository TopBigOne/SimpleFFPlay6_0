/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。
 */
#pragma once

/**
 * @file
 * @brief 全工程公共头：FFmpeg / SDL 头文件、调优常量、同步方式和显示模式枚举
 * @note 每个模块的 .c 都先包含它。常量全部保持 ffplay.c 原值，方便和原版对照
 */

#include "config.h"
#include "config_components.h"
#include <inttypes.h>
#include <math.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>

#include "libavutil/avstring.h"
#include "libavutil/channel_layout.h"
#include "libavutil/mathematics.h"
#include "libavutil/pixdesc.h"
#include "libavutil/dict.h"
#include "libavutil/fifo.h"
#include "libavutil/samplefmt.h"
#include "libavutil/time.h"
#include "libavutil/bprint.h"
#include "libavformat/avformat.h"
#include "libavdevice/avdevice.h"
#include "libswscale/swscale.h"
#include "libavutil/opt.h"
#include "libavcodec/avfft.h"
#include "libswresample/swresample.h"

#if CONFIG_AVFILTER
# include "libavfilter/avfilter.h"
# include "libavfilter/buffersink.h"
# include "libavfilter/buffersrc.h"
#endif

#include <SDL.h>
#include <SDL_thread.h>

#include "cmdutils.h"
#include "opt_common.h"

/*
 * 本文件的调优常量按"谁在用、干什么"分成 6 组，每组标题注明使用它的函数和
 * docs/sync_startup_catchup/README.md 里对应的章节。
 * 全部用 #define 而不是 enum：一半是小数（enum 只能是整数），
 * 而且 USE_ONEPASS_SUBTITLE_RENDER 要给 #if 用（预处理器看不到 enum）。
 */

/* ---------------- 读包上限（read_thread.c packet_queues_are_full，文档 2.3） ---------------- */

/**
 * 三个包队列（音频 / 视频 / 字幕）合计超过这么多字节，读线程就暂停读包
 * @note 这是读包上限，不是起播门槛；infinite_buffer 打开时不生效
 */
#define MAX_QUEUE_SIZE (15 * 1024 * 1024)
/**
 * 每一路的包队列都满足"包数 > MIN_FRAMES，且时长 > 1 秒（时长未知时不看）"，读线程就暂停读包
 * @note 是"大于"不是"至少"：25 个包还不够，26 个才够
 * @note 这是读包上限，不是起播门槛：解出第一帧就开播（见 stream_has_enough_packets）
 */
#define MIN_FRAMES 25

/* ---------------- 画面向基准对齐（av_sync.c compute_target_delay，文档 1.3） ---------------- */

/** 音画同步阈值的下限（秒）：阈值 = clip(帧时长, MIN, MAX)，差距小于阈值不纠正 */
#define AV_SYNC_THRESHOLD_MIN 0.04
/** 音画同步阈值的上限（秒） */
#define AV_SYNC_THRESHOLD_MAX 0.1
/**
 * 画面超前时，帧时长不超过它（秒）就让当前帧多停一帧（delay × 2）；
 * 超过它说明帧率很低，只多等差值（delay + diff），避免停太久
 */
#define AV_SYNC_FRAMEDUP_THRESHOLD 0.1
/**
 * 音画差距超过这么多秒视为时间戳跳变，不纠正
 * @note 也用于：声音向基准对齐（清零统计）、解码后早丢帧、低延迟估计（整体重置）
 */
#define AV_NOSYNC_THRESHOLD 10.0

/* ---------------- 声音向基准对齐（av_sync.c synchronize_audio，文档 1.6） ---------------- */

/** 每帧采样数最多增减这个百分比（相当于最多 ±10% 变速，每播 1 秒最多修正 100ms） */
#define SAMPLE_CORRECTION_PERCENT_MAX 10
/**
 * 对最近约这么多次的音画差做指数平均（20 次前的权重衰减到 1%）；
 * 攒够这么多次才开始纠正
 */
#define AUDIO_DIFF_AVG_NB   20

/* ---------------- 外部时钟调速（av_sync.c check_external_clock_speed，文档 3.2） ---------------- */
/* 只在以外部时钟为基准（-sync ext）且是实时流时生效：按包队列长短给外部时钟加减速 */

/** 音频或视频任一路的包数 ≤ 这个值，外部时钟减速一档 */
#define EXTERNAL_CLOCK_MIN_FRAMES 2
/**
 * 存在的每一路包数都 > 这个值，外部时钟加速一档
 * @note 减速只要任一路不足，加速要求所有路都充足：宁可慢一点也不要播空
 */
#define EXTERNAL_CLOCK_MAX_FRAMES 10
/** 调速范围的下限（倍速）：最慢 0.9 倍 */
#define EXTERNAL_CLOCK_SPEED_MIN  0.900
/** 调速范围的上限（倍速）：最快 1.01 倍，追平 1 秒延迟约需 100 秒 */
#define EXTERNAL_CLOCK_SPEED_MAX  1.010
/** 每次刷新调整的速度步长 */
#define EXTERNAL_CLOCK_SPEED_STEP 0.001

/* ---------------- 音频输出（audio_output.c / audio_visualizer.c） ---------------- */

/** SDL 音频缓冲的最小采样数 */
#define SDL_AUDIO_MIN_BUFFER_SIZE 512
/**
 * 每秒最多回调这么多次：缓冲采样数 = 大于 采样率 / 30 的最小 2 的幂，且不小于 SDL_AUDIO_MIN_BUFFER_SIZE
 * @note 44.1kHz 时为 2048 个采样，约 46ms；-lowlatency 改用每秒 120 次（见 audio_output.c）
 */
#define SDL_AUDIO_MAX_CALLBACKS_PER_SEC 30
/** 按一次音量键调整的步长（dB） */
#define SDL_VOLUME_STEP (0.75)
/**
 * 给波形 / 频谱显示保存的最近音频采样数
 * @note 要大到能覆盖声卡硬件缓冲；假设一帧解码、重采样后的数据放得进去
 */
#define SAMPLE_ARRAY_SIZE (8 * 65536)

/* ---------------- 显示与事件（event_loop.c / video_render.c） ---------------- */

/** 主线程最长间隔这么多秒检查一次是否要换帧，应小于一帧的时长 */
#define REFRESH_RATE 0.01
/** 鼠标静止这么久（微秒）后隐藏光标 */
#define CURSOR_HIDE_DELAY 1000000
/** 字幕一次性整块渲染（1）还是逐个矩形渲染（0）；给 #if 用，必须是宏 */
#define USE_ONEPASS_SUBTITLE_RENDER 1
/** 自定义 SDL 事件：读线程出错 / 播放结束时投递，主线程收到后退出 */
#define FF_QUIT_EVENT    (SDL_USEREVENT + 2)

/**
 * @brief 音画同步以哪个时钟为基准（主时钟）：基准这一路照常播，另一路向它对齐
 * @note 原版是匿名枚举，这里补上名字；av_sync_type 字段仍是 int，取值为这些枚举值
 */
enum SyncMasterType {
    AV_SYNC_AUDIO_MASTER,   ///< 以音频为基准（默认）：画面向声音对齐
    AV_SYNC_VIDEO_MASTER,   ///< 以视频为基准：声音向画面对齐（-lowlatency 强制使用）
    AV_SYNC_EXTERNAL_CLOCK, ///< 以外部时钟（按系统时间走的计时器）为基准：画面和声音都向它对齐
};

/**
 * @brief 画面区域显示什么：视频 / 音频波形 / 音频频谱
 * @note 原版定义在 VideoState 内部，这里提出来，方便全局选项 show_mode 引用
 */
enum ShowMode {
    SHOW_MODE_NONE = -1,    ///< 还没决定（-showmode 未指定时，按有无视频流自动选）
    SHOW_MODE_VIDEO = 0,    ///< 显示视频画面
    SHOW_MODE_WAVES,        ///< 显示音频波形
    SHOW_MODE_RDFT,         ///< 显示音频频谱
    SHOW_MODE_NB            ///< 模式个数，用于循环切换
};
