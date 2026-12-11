#pragma once

/**
 * @file
 * @brief VideoToolbox 硬解（macOS）：给视频解码上下文挂上硬件设备，硬解不可用时自动退回软解
 * @note 非 Apple 平台上 try_enable_videotoolbox_decoding 是空函数，调用方不需要写平台判断
 * @note 硬解出来的帧在 GPU 上，由 pipeline/decoder.c 下载成内存帧再交给滤镜和渲染
 */

#include "common/ffplay_common.h"

/**
 * @brief 尝试为视频解码上下文开启 VideoToolbox 硬解，在 avcodec_open2 之前调用
 * @param[in,out] avctx  待打开的视频解码上下文；成功时设置 hw_device_ctx 和 get_format
 * @param[in]     codec  选中的解码器
 * @note 解码器不支持 VideoToolbox、创建硬件设备失败时只打日志，avctx 不变，继续走软解
 */
void try_enable_videotoolbox_decoding(AVCodecContext *avctx, const AVCodec *codec);
