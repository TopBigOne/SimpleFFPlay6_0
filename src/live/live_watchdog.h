#pragma once

/**
 * @file
 * @brief 看门狗（低延迟模式）：网络正常但画面不动时逐级恢复——清队列 → 重建视频解码器 → 重连
 */

#include "player/video_state.h"

/**
 * @brief 看门狗：网络正常但画面不动（解码器卡死、硬解异常、线程死锁）时逐级恢复，读线程每轮循环调用一次
 * @param[in] is               播放状态
 * @param[in,out] pic          当前连接；重连成功后替换为新连接
 * @param[in] reopen_opts      首次打开前保存的格式选项副本，重连时用
 * @param[in] wait_mutex       等待 read.continue_read_cond 用的互斥锁
 * @param[in,out] retry_count  连续无进展的重连失败次数
 * @return 0 = 继续；AVERROR_EXIT = 退出；其他 <0 = 重连放弃
 * @note 判定：低延迟模式、有视频、没暂停、已经出过画面、不在"损坏冻结等关键帧"中（那个有自己的 10 秒上限），
 *       最近 1 秒内还有视频包进来，但已经 3 秒没有显示新画面
 * @note 恢复动作逐级升级，每级之间至少再等 3 秒看效果：
 *       1. 清空三个包队列（serial + 1，解码器 flush，从下一个关键帧重来）
 *       2. 关闭并重建视频解码器（解码线程卡住时只有这一级能救回来）
 *       3. 断开整条连接重连（复用 handle_disconnect）
 * @note 画面恢复正常 10 秒后，级别清零
 */
int watchdog_check(VideoState *is, AVFormatContext **pic, AVDictionary *reopen_opts,
                   SDL_mutex *wait_mutex, int *retry_count);
