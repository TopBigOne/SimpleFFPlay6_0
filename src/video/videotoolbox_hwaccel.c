/*
 * VideoToolbox 硬解，从 demux/stream.c 拆出。
 */
#include "video/videotoolbox_hwaccel.h"

#ifdef __APPLE__
#include "libavutil/hwcontext.h"
#include "libavutil/pixdesc.h"

/**
 * @brief get_format 回调：解码器给出的候选格式里有 VIDEOTOOLBOX 就选它，否则退回第一个软件格式
 * @param[in] avctx  解码上下文
 * @param[in] fmts   解码器支持的候选像素格式，以 AV_PIX_FMT_NONE 结尾
 * @return 选中的像素格式；候选里没有软件格式时返回 AV_PIX_FMT_NONE
 * @note 硬解初始化失败（如不支持的 profile）时，libavcodec 会去掉该格式再调一次本回调，从而自动退回软解
 */
static enum AVPixelFormat select_videotoolbox_or_software_format(AVCodecContext *avctx, const enum AVPixelFormat *fmts)
{
    const enum AVPixelFormat *p;

    for (p = fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_VIDEOTOOLBOX) {
            return *p;
        }
    }

    for (p = fmts; *p != AV_PIX_FMT_NONE; p++) {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            av_log(avctx, AV_LOG_WARNING, "VideoToolbox unavailable for this stream, falling back to software decoding\n");
            return *p;
        }
    }
    return AV_PIX_FMT_NONE;
}

/**
 * @brief 解码器是否支持通过硬件设备上下文（HW_DEVICE_CTX）使用 VideoToolbox
 * @param[in] codec  解码器
 * @return 1 = 支持；0 = 不支持
 */
static int codec_supports_videotoolbox(const AVCodec *codec)
{
    int i;

    for (i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) {
            return 0;
        }
        if (cfg->device_type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX &&
            (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
            return 1;
        }
    }
}

void try_enable_videotoolbox_decoding(AVCodecContext *avctx, const AVCodec *codec)
{
    AVBufferRef *device_ref = NULL;
    int ret;

    if (!codec_supports_videotoolbox(codec)) {
        av_log(avctx, AV_LOG_INFO, "Decoder %s has no VideoToolbox support, using software decoding\n", codec->name);
        return;
    }
    if ((ret = av_hwdevice_ctx_create(&device_ref, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, NULL, NULL, 0)) < 0) {
        av_log(avctx, AV_LOG_WARNING, "Failed to create VideoToolbox device: %s, using software decoding\n", av_err2str(ret));
        return;
    }
    avctx->hw_device_ctx = device_ref;
    avctx->get_format = select_videotoolbox_or_software_format;
    av_log(avctx, AV_LOG_INFO, "Using VideoToolbox hardware decoding for %s\n", codec->name);
}

#else

void try_enable_videotoolbox_decoding(AVCodecContext *avctx, const AVCodec *codec)
{
    // 非 Apple 平台没有 VideoToolbox，保持软解
}

#endif
