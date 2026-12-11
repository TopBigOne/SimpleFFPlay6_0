#pragma once

/**
 * @file
 * @brief 打开输入与选流：读线程开始读包之前的两个阶段
 *
 *   1. 建立连接：open_input_first_time（直播模式下失败会按规则重试）
 *   2. 打开后的准备：init_playback_params_from_input → seek_to_start_time → select_streams_to_play
 *                    → open_selected_streams → configure_infinite_buffer
 */

#include "player/video_state.h"

/**
 * @brief AVFormatContext 的中断回调：用户退出，或直播模式下超过 is->input.io_deadline，就中断阻塞中的网络读写
 * @param[in] ctx  VideoState*
 * @return 1 = 中断；0 = 继续
 */
int decode_interrupt_cb(void *ctx);

/**
 * @brief 是否实时流：rtp / rtsp / sdp 格式，或 rtp: / udp: 地址
 * @param[in] s  已打开的输入
 * @return 1 = 实时流；0 = 不是
 * @note 实时流不及时读，内核 socket 缓冲满了会丢包，所以会自动打开 infinite_buffer
 */
int is_realtime(AVFormatContext *s);

/* ---------------- 阶段 1：首次连接 ---------------- */

/**
 * @brief 首次连接：打开输入、检查选项、探测流信息
 * @param[in] is               播放状态
 * @param[out] pic             成功时得到 AVFormatContext；失败时可能仍是打开的，由 read_thread 收尾统一关闭
 * @param[out] reopen_opts     直播重连模式下保存一份打开前的格式选项，供以后重连使用
 * @param[in] wait_mutex       等待 read.continue_read_cond 用的互斥锁
 * @param[in,out] retry_count  连续无进展的重连失败次数
 * @return 0 = 已连上；AVERROR_EXIT = 等待重连时用户关闭了窗口；其他 <0 = 失败（已打日志）
 * @note 直播重连模式下，失败（摄像头还没上线、网络暂时不通）按 handle_disconnect 的规则重试
 */
int open_input_first_time(VideoState *is, AVFormatContext **pic, AVDictionary **reopen_opts,
                     SDL_mutex *wait_mutex, int *retry_count);

/* ---------------- 阶段 2：打开后的准备 ---------------- */

/**
 * @brief 按输入格式设置播放参数：是否按字节 seek、帧最长时长、窗口标题、是否实时流
 * @param[in] is  播放状态
 * @param[in] ic  已打开的输入
 */
void init_playback_params_from_input(VideoState *is, AVFormatContext *ic);

/**
 * @brief 命令行给了 -ss 就先 seek 到起始位置
 * @param[in] is  播放状态
 * @param[in] ic  已打开的输入
 * @note seek 失败只打警告，从头播
 */
void seek_to_start_time(VideoState *is, AVFormatContext *ic);

/**
 * @brief 选出要播放的音频 / 视频 / 字幕流：先按 -ast / -vst / -sst 匹配，再由 av_find_best_stream 选最佳的
 * @param[in] ic         已打开的输入
 * @param[out] st_index  每种媒体类型选中的流下标，<0 = 不播放
 * @note 所有流先设为 AVDISCARD_ALL，之后 stream_component_open 只对打开的流恢复
 */
void select_streams_to_play(AVFormatContext *ic, int st_index[AVMEDIA_TYPE_NB]);

/**
 * @brief 打开选中的音频、视频、字幕流，并确定显示模式（视频打不开就显示音频频谱）
 * @param[in] is        播放状态
 * @param[in] ic        已打开的输入
 * @param[in] st_index  select_streams_to_play 选出的流下标
 * @return 0 = 至少打开了音频或视频；<0 = 都没打开
 */
int open_selected_streams(VideoState *is, AVFormatContext *ic, const int st_index[AVMEDIA_TYPE_NB]);

/**
 * @brief 决定读线程要不要"有多少读多少"（infinite_buffer）
 * @param[in] is  播放状态
 * @param[in] ic  已打开的输入
 * @note 实时流、低延迟模式都不限制队列大小；低延迟模式用于可 seek 的文件时打警告
 */
void configure_infinite_buffer(VideoState *is, AVFormatContext *ic);
