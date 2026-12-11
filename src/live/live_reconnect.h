#pragma once

/**
 * @file
 * @brief 直播断线重连（同 ExoPlayer 的重试策略）：读包 / 打开超时检测、按 0/1/2/3/4/5s 退避重试、重连后替换连接并重开流
 *
 * 开启条件：-reconnect 1，或 -lowlatency 且没写 -reconnect 0（见 reconnect_enabled）。
 * 首次连接失败和播放中断线共用 handle_disconnect；看门狗的第 3 级恢复也走它。
 */

#include "player/video_state.h"

/** 直播重连：读包时这么久没有任何数据就当作断线（同 ExoPlayer 的卡死检测 4 秒） */
#define LIVE_READ_TIMEOUT_US  4000000
/** 直播重连：打开连接 + 探测流信息的超时 */
#define LIVE_OPEN_TIMEOUT_US  10000000

/**
 * @brief 是否开启直播断线重连
 * @return 1 = 开启（-reconnect 1，或 -lowlatency 且没写 -reconnect 0）；0 = 关闭
 */
int reconnect_enabled(void);

/**
 * @brief 打开时遇到的错误是否重试也没用（同 ExoPlayer：解析错误、文件不存在、配置错误直接放弃）
 * @param[in] err  avformat_open_input / avformat_find_stream_info 的错误码
 * @return 1 = 不再重试；0 = 可以重试
 * @note 超时、连接被拒、HTTP 4xx/5xx 等网络错误都重试：摄像头重启期间常见
 */
int is_fatal_open_error(int err);

/**
 * @brief 按 ExoPlayer 规则重试连接，直到成功、放弃或退出（首次连接失败和播放中断线共用）
 * @param[in] is               播放状态
 * @param[in,out] pic          首次连接时为 NULL、成功后得到新连接；断线重连时是旧连接、成功后替换为新连接
 * @param[in] reopen_opts      首次打开前保存的格式选项副本，重连时用
 * @param[in] wait_mutex       等待 read.continue_read_cond 用的互斥锁
 * @param[in] initial          1 = 首次连接（还没有解码线程，只需打开）；0 = 播放中断线（要替换旧连接）
 * @param[in] reason           导致失败的错误码，用于日志
 * @param[in,out] retry_count  连续无进展的重连失败次数
 * @return 0 = 已连上；AVERROR_EXIT = 收到退出请求；其他 <0 = 放弃
 * @note 第 n 次连续失败后等 min((n−1) × 1s, 5s)：0、1、2、3、4、5、5… 秒
 * @note retry_count 只在读到包（有进展）时由调用方清零，所以"连上了但一个包都没读到又断"也会继续累加
 */
int handle_disconnect(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts,
                      SDL_mutex *wait_mutex, int initial, int reason, int *retry_count);
