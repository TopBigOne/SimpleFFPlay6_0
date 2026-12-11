#pragma once

/**
 * @file
 * @brief 调试 HUD：在视频窗口右上角叠加一块半透明的统计面板（参考 ijkplayer 的 InfoHudViewHolder）
 * @note 面板是"标签 | 数值"两列表格：解码方式、分辨率、解码 / 输出帧率、音视频缓冲、音画同步差、
 *       码率、起播耗时、seek 耗时；-lowlatency 时再加直播延迟、重连、冻结次数
 * @note 文字用 SDL2_ttf 渲染，按候选列表找系统里的中文字体；编译时没有 SDL2_ttf、或运行时找不到字体，
 *       HUD 静默关闭，播放不受影响
 * @note 文字纹理每 HUD_REFRESH_INTERVAL_US 才重建一次，其余帧只把缓存的纹理贴上去
 * @note 线程：计数器由各线程直接写普通整数（只做统计，不加锁，同 live/live_metrics.h）；
 *       面板的采样、渲染只在主线程
 */

#include "common/ffplay_common.h"

/** HUD 统计数据的刷新间隔（微秒），和 ijkplayer 的 500ms 一致 */
#define HUD_REFRESH_INTERVAL_US 500000

/**
 * @brief HUD 用到的计数器，放在 VideoState 里，由各线程累加
 */
typedef struct HudCounters {
    int64_t frames_decoded;         ///< 视频解码线程：解出的视频帧数（含之后被丢弃的）
    int64_t frames_displayed;       ///< 主线程：真正显示的视频帧数
    int64_t open_start_us;          ///< 主线程：stream_open 的时刻（av_gettime_relative 微秒）
    int64_t first_frame_ms;         ///< 主线程：从打开到显示第一帧的耗时（毫秒）；-1 = 还没显示
    int64_t seek_start_us;          ///< 主线程：最近一次发起 seek 的时刻（微秒）
    int     seek_target_serial;     ///< 主线程：seek 完成后视频包队列的 serial；显示到这个 serial 的帧算 seek 完成
    int     seek_pending;           ///< 主线程：1 = 有 seek 还没出画面
    int64_t last_seek_ms;           ///< 主线程：最近一次 seek 从发起到出画面的耗时（毫秒）；-1 = 没 seek 过
} HudCounters;

struct VideoState;

/**
 * @brief 初始化计数器，记下打开时刻（stream_open 里调用）
 * @param[out] counters  要初始化的计数器
 */
void hud_counters_init(HudCounters *counters);

/**
 * @brief 主线程：记录发起了一次 seek，用来统计 seek 耗时
 * @param[in,out] is  播放状态
 * @note 读线程执行 seek 时会 flush 视频包队列，serial + 1；之后显示的第一帧 serial 达到它就算 seek 完成
 */
void hud_on_seek_requested(struct VideoState *is);

/**
 * @brief 主线程：一帧视频被显示，累加输出帧数，结算起播耗时和 seek 耗时
 * @param[in,out] is            播放状态
 * @param[in]     frame_serial  显示的这一帧的 serial
 */
void hud_on_video_frame_displayed(struct VideoState *is, int frame_serial);

/**
 * @brief 主线程：打开 / 关闭 HUD（i 键），并请求重画一次
 * @param[in,out] is  播放状态
 */
void hud_toggle_visible(struct VideoState *is);

/**
 * @brief 主线程：HUD 打开时在右上角画统计面板；在视频和字幕之后、SDL_RenderPresent 之前调用
 * @param[in] is  播放状态
 * @note 第一次需要显示时才加载字体；加载失败只打一次警告，之后不再尝试
 */
void hud_render(struct VideoState *is);

/**
 * @brief 主线程：释放 HUD 的纹理和字体（销毁渲染器之前调用）
 */
void hud_destroy(void);
