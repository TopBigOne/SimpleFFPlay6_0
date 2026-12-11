#pragma once

/**
 * @file
 * @brief 为一个流创建并打开解码上下文：选解码器（命令行可强制指定）→ 按命令行选项设参数 → avcodec_open2
 */

#include "common/ffplay_common.h"

/**
 * @brief 为一个流创建并打开解码上下文：分配 → 拷贝流参数 → 选解码器 → 设参数 → avcodec_open2
 * @param[in]  ic            输入的 AVFormatContext
 * @param[in]  stream_index  ic->streams 下标
 * @param[out] out_avctx     成功时得到打开好的 AVCodecContext，所有权交给调用方
 * @return 0 = 成功；AVERROR(EINVAL) = 找不到解码器；AVERROR_OPTION_NOT_FOUND = 有不认识的解码器选项；
 *         其他 <0 = 分配或 avcodec_open2 失败。失败时内部已释放 avctx
 * @note 视频流在 -hwaccel（默认开）且没开 lowres 时尝试 VideoToolbox 硬解
 */
int create_and_open_decoder_context(AVFormatContext *ic, int stream_index, AVCodecContext **out_avctx);
