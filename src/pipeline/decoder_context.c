/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。从 demux/stream.c 拆出：为一个流选解码器并打开 AVCodecContext。
 */
#include "pipeline/decoder_context.h"
#include "common/player_options.h"
#include "video/videotoolbox_hwaccel.h"

/**
 * @brief 取命令行为该类型流强制指定的解码器名
 * @param[in] type  流的媒体类型
 * @return -acodec / -vcodec / -scodec 指定的解码器名；没指定返回 NULL
 */
static const char *get_forced_codec_name(enum AVMediaType type)
{
    switch (type) {
    case AVMEDIA_TYPE_AUDIO:    return player_opts.decode.audio_codec_name;
    case AVMEDIA_TYPE_SUBTITLE: return player_opts.decode.subtitle_codec_name;
    case AVMEDIA_TYPE_VIDEO:    return player_opts.decode.video_codec_name;
    default:                    return NULL;
    }
}

/**
 * @brief 选解码器：命令行强制指定了就按名字找，否则按 codec_id 找默认解码器
 * @param[in] codec_id           流的编码格式
 * @param[in] forced_codec_name  强制指定的解码器名，可为 NULL
 * @return 解码器；找不到返回 NULL（已打警告日志）
 */
static const AVCodec *find_decoder_by_name_or_id(enum AVCodecID codec_id, const char *forced_codec_name)
{
    const AVCodec *codec = forced_codec_name ? avcodec_find_decoder_by_name(forced_codec_name)
                                             : avcodec_find_decoder(codec_id);
    if (!codec) {
        if (forced_codec_name) {
            av_log(NULL, AV_LOG_WARNING, "No codec could be found with name '%s'\n", forced_codec_name);
        } else {
            av_log(NULL, AV_LOG_WARNING, "No decoder could be found for codec %s\n", avcodec_get_name(codec_id));
        }
    }
    return codec;
}

/**
 * @brief 按命令行选项设置解码参数：lowres、-fast、低延迟，以及 macOS 上的 VideoToolbox 硬解
 * @param[in,out] avctx  待打开的解码上下文
 * @param[in] codec      选中的解码器
 * @note lowres 超过解码器上限时取上限；开了 lowres 不走硬解
 */
static void apply_decoder_cmdline_options(AVCodecContext *avctx, const AVCodec *codec)
{
    int stream_lowres = player_opts.decode.lowres;

    avctx->codec_id = codec->id;
    if (stream_lowres > codec->max_lowres) {
        av_log(avctx, AV_LOG_WARNING, "The maximum value for lowres supported by the decoder is %d\n",
                codec->max_lowres);
        stream_lowres = codec->max_lowres;
    }
    avctx->lowres = stream_lowres;

    if (player_opts.decode.fast) {
        avctx->flags2 |= AV_CODEC_FLAG2_FAST;
    }
    // 低延迟模式：解码器不为 B 帧重排攒帧，解出就输出（摄像头需关闭 B 帧）
    if (player_opts.live.low_latency) {
        avctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    }

    // lowres 是软解专属的缩小解码，开了就不走硬解
    if (player_opts.decode.hwaccel && !stream_lowres && avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        try_enable_videotoolbox_decoding(avctx, codec);
    }
}

/**
 * @brief 带上命令行的解码器私有选项调用 avcodec_open2
 * @param[in] ic         输入的 AVFormatContext
 * @param[in,out] avctx  待打开的解码上下文
 * @param[in] codec      选中的解码器
 * @param[in] st         对应的流
 * @return 0 = 成功；AVERROR_OPTION_NOT_FOUND = 有不认识的选项；其他 <0 = avcodec_open2 失败
 */
static int open_decoder_with_codec_opts(AVFormatContext *ic, AVCodecContext *avctx, const AVCodec *codec, AVStream *st)
{
    AVDictionary *opts;
    const AVDictionaryEntry *t;
    int ret;

    opts = filter_codec_opts(codec_opts, avctx->codec_id, ic, st, codec);
    if (!av_dict_get(opts, "threads", NULL, 0)) {
        av_dict_set(&opts, "threads", "auto", 0);
    }
    if (avctx->lowres) {
        av_dict_set_int(&opts, "lowres", avctx->lowres, 0);
    }

    ret = avcodec_open2(avctx, codec, &opts);
    if (ret >= 0 && (t = av_dict_get(opts, "", NULL, AV_DICT_IGNORE_SUFFIX))) {
        av_log(NULL, AV_LOG_ERROR, "Option %s not found.\n", t->key);
        ret = AVERROR_OPTION_NOT_FOUND;
    }
    av_dict_free(&opts);
    return ret;
}

int create_and_open_decoder_context(AVFormatContext *ic, int stream_index, AVCodecContext **out_avctx)
{
    AVStream *st = ic->streams[stream_index];
    AVCodecContext *avctx;
    const AVCodec *codec;
    const char *forced_codec_name;
    int ret;

    avctx = avcodec_alloc_context3(NULL);
    if (!avctx) {
        return AVERROR(ENOMEM);
    }

    if ((ret = avcodec_parameters_to_context(avctx, st->codecpar)) < 0) {
        goto fail;
    }
    avctx->pkt_timebase = st->time_base;

    forced_codec_name = get_forced_codec_name(avctx->codec_type);
    codec = find_decoder_by_name_or_id(avctx->codec_id, forced_codec_name);
    if (!codec) {
        ret = AVERROR(EINVAL);
        goto fail;
    }

    apply_decoder_cmdline_options(avctx, codec);

    if ((ret = open_decoder_with_codec_opts(ic, avctx, codec, st)) < 0) {
        goto fail;
    }

    *out_avctx = avctx;
    return 0;

fail:
    avcodec_free_context(&avctx);
    return ret;
}
