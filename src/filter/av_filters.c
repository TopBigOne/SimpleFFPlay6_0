/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。configure_video_filters / configure_audio_filters 已按步骤拆成 static 函数。
 */
#include "filter/av_filters.h"
#include "common/player_options.h"
#include "ui/sdl_context.h"
#include "video/sdl_texture_format.h"

#if CONFIG_AVFILTER
/* ---------------- 通用 ---------------- */

/**
 * @brief 把用户的滤镜描述接到源和输出之间，配置整个滤镜图
 * @param[in,out] graph        滤镜图
 * @param[in]     filtergraph  用户的滤镜描述（-vf / -af），NULL = 源直接连输出
 * @param[in]     source_ctx   源滤镜
 * @param[in]     sink_ctx     输出滤镜（或它前面已插入的第一个滤镜）
 * @return >=0 = 成功；<0 = 解析、连接或配置失败
 */
static int configure_filtergraph(AVFilterGraph *graph, const char *filtergraph,
                                 AVFilterContext *source_ctx, AVFilterContext *sink_ctx)
{
    int ret, i;
    int nb_filters = graph->nb_filters;
    AVFilterInOut *outputs = NULL, *inputs = NULL;

    if (filtergraph) {
        outputs = avfilter_inout_alloc();
        inputs  = avfilter_inout_alloc();
        if (!outputs || !inputs) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }

        outputs->name       = av_strdup("in");
        outputs->filter_ctx = source_ctx;
        outputs->pad_idx    = 0;
        outputs->next       = NULL;

        inputs->name        = av_strdup("out");
        inputs->filter_ctx  = sink_ctx;
        inputs->pad_idx     = 0;
        inputs->next        = NULL;

        if ((ret = avfilter_graph_parse_ptr(graph, filtergraph, &inputs, &outputs, NULL)) < 0) {
            goto fail;
        }
    } else {
        if ((ret = avfilter_link(source_ctx, 0, sink_ctx, 0)) < 0) {
            goto fail;
        }
    }

    /* Reorder the filters to ensure that inputs of the custom filters are merged first */
    for (i = 0; i < graph->nb_filters - nb_filters; i++) {
        FFSWAP(AVFilterContext*, graph->filters[i], graph->filters[i + nb_filters]);
    }

    ret = avfilter_graph_config(graph, NULL);
fail:
    avfilter_inout_free(&outputs);
    avfilter_inout_free(&inputs);
    return ret;
}

/* ---------------- 视频滤镜图 ---------------- */

/**
 * @brief 列出 SDL 渲染器能直接显示的像素格式，作为 buffersink 的输出格式候选
 * @param[out] pix_fmts  像素格式列表，以 AV_PIX_FMT_NONE 结尾；容量至少 FF_ARRAY_ELEMS(sdl_texture_format_map)
 */
static void collect_renderer_pixel_formats(enum AVPixelFormat *pix_fmts) {
    int nb_pix_fmts = 0;
    int i, j;

    for (i = 0; i < renderer_info.num_texture_formats; i++) {
        for (j = 0; j < FF_ARRAY_ELEMS(sdl_texture_format_map) - 1; j++) {
            if (renderer_info.texture_formats[i] == sdl_texture_format_map[j].texture_fmt) {
                pix_fmts[nb_pix_fmts++] = sdl_texture_format_map[j].format;
                break;
            }
        }
    }
    pix_fmts[nb_pix_fmts] = AV_PIX_FMT_NONE;
}

/**
 * @brief 把命令行的 sws 选项（-sws_flags 等）拼成 "k=v:k=v" 交给滤镜图里自动插入的 scale 滤镜
 * @param[in,out] graph  视频滤镜图；设置 scale_sws_opts
 */
static void set_graph_scale_sws_opts(AVFilterGraph *graph) {
    char sws_flags_str[512] = "";
    const AVDictionaryEntry *e = NULL;

    while ((e = av_dict_iterate(sws_dict, e))) {
        if (!strcmp(e->key, "sws_flags")) {
            av_strlcatf(sws_flags_str, sizeof(sws_flags_str), "%s=%s:", "flags", e->value);
        } else {
            av_strlcatf(sws_flags_str, sizeof(sws_flags_str), "%s=%s:", e->key, e->value);
        }
    }
    if (strlen(sws_flags_str)) {
        sws_flags_str[strlen(sws_flags_str)-1] = '\0';
    }

    graph->scale_sws_opts = av_strdup(sws_flags_str);
}

/**
 * @brief 按第一帧的尺寸、像素格式和流的时间基创建 buffer 源滤镜
 * @param[in,out] graph     视频滤镜图
 * @param[in]     is        播放状态
 * @param[in]     frame     解出的视频帧
 * @param[out]    filt_src  创建的源滤镜
 * @return 0 = 成功；<0 = avfilter_graph_create_filter 的错误码
 */
static int create_video_buffer_source(AVFilterGraph *graph, VideoState *is, AVFrame *frame, AVFilterContext **filt_src) {
    char buffersrc_args[256];
    AVCodecParameters *codecpar = is->video_track.st->codecpar;
    AVRational fr = av_guess_frame_rate(is->input.ic, is->video_track.st, NULL);

    snprintf(buffersrc_args, sizeof(buffersrc_args),
             "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d",
             frame->width, frame->height, frame->format,
             is->video_track.st->time_base.num, is->video_track.st->time_base.den,
             codecpar->sample_aspect_ratio.num, FFMAX(codecpar->sample_aspect_ratio.den, 1));
    if (fr.num && fr.den) {
        av_strlcatf(buffersrc_args, sizeof(buffersrc_args), ":frame_rate=%d/%d", fr.num, fr.den);
    }

    return avfilter_graph_create_filter(filt_src, avfilter_get_by_name("buffer"),
                                        "ffplay_buffer", buffersrc_args, NULL, graph);
}

/**
 * @brief 创建 buffersink 并限定只输出渲染器支持的像素格式
 * @param[in,out] graph     视频滤镜图
 * @param[in]     pix_fmts  允许的像素格式，以 AV_PIX_FMT_NONE 结尾
 * @param[out]    filt_out  创建的输出滤镜
 * @return 0 = 成功；<0 = 创建滤镜或设置 pix_fmts 的错误码
 */
static int create_video_buffer_sink(AVFilterGraph *graph, const enum AVPixelFormat *pix_fmts, AVFilterContext **filt_out) {
    int ret = avfilter_graph_create_filter(filt_out, avfilter_get_by_name("buffersink"),
                                           "ffplay_buffersink", NULL, NULL, graph);
    if (ret < 0) {
        return ret;
    }
    return av_opt_set_int_list(*filt_out, "pix_fmts", pix_fmts,  AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
}

/**
 * @brief 创建一个滤镜并接到 last_filter 前面
 * @param[in,out] graph        滤镜图
 * @param[in]     name         滤镜名；实例名为 "ffplay_" + name
 * @param[in]     arg          滤镜参数，可为 NULL
 * @param[in,out] last_filter  当前链路的第一个滤镜；成功时换成新滤镜
 * @return 0 = 成功；<0 = 创建或连接失败
 * @note 每次都插在最前面，所以滤镜的处理顺序和插入顺序相反
 */
static int insert_filter_before(AVFilterGraph *graph, const char *name, const char *arg, AVFilterContext **last_filter) {
    AVFilterContext *filt_ctx;
    char instance_name[64];
    int ret;

    snprintf(instance_name, sizeof(instance_name), "ffplay_%s", name);
    ret = avfilter_graph_create_filter(&filt_ctx, avfilter_get_by_name(name), instance_name, arg, NULL, graph);
    if (ret < 0) {
        return ret;
    }
    ret = avfilter_link(filt_ctx, 0, *last_filter, 0);
    if (ret < 0) {
        return ret;
    }
    *last_filter = filt_ctx;
    return 0;
}

/**
 * @brief 取视频的旋转角度：优先用帧上的 displaymatrix，没有再用流上的
 * @param[in] is     播放状态
 * @param[in] frame  解出的视频帧
 * @return 顺时针旋转角度（度），没有旋转信息时为 0
 */
static double get_display_rotation_degrees(VideoState *is, AVFrame *frame) {
    int32_t *displaymatrix = NULL;
    AVFrameSideData *sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);

    if (sd) {
        displaymatrix = (int32_t *)sd->data;
    }
    if (!displaymatrix) {
        displaymatrix = (int32_t *)av_stream_get_side_data(is->video_track.st, AV_PKT_DATA_DISPLAYMATRIX, NULL);
    }
    return get_rotation(displaymatrix);
}

/**
 * @brief 按旋转角度插入 transpose / hflip+vflip / rotate 滤镜，把画面转正
 * @param[in,out] graph        视频滤镜图
 * @param[in]     theta        顺时针旋转角度（度）
 * @param[in,out] last_filter  当前链路的第一个滤镜
 * @return 0 = 成功或无需旋转；<0 = 插入滤镜失败
 */
static int insert_rotation_filters(AVFilterGraph *graph, double theta, AVFilterContext **last_filter) {
    int ret = 0;

    if (fabs(theta - 90) < 1.0) {
        ret = insert_filter_before(graph, "transpose", "clock", last_filter);
    } else if (fabs(theta - 180) < 1.0) {
        ret = insert_filter_before(graph, "hflip", NULL, last_filter);
        if (ret >= 0) {
            ret = insert_filter_before(graph, "vflip", NULL, last_filter);
        }
    } else if (fabs(theta - 270) < 1.0) {
        ret = insert_filter_before(graph, "transpose", "cclock", last_filter);
    } else if (fabs(theta) > 1.0) {
        char rotate_buf[64];
        snprintf(rotate_buf, sizeof(rotate_buf), "%f*PI/180", theta);
        ret = insert_filter_before(graph, "rotate", rotate_buf, last_filter);
    }
    return ret;
}

int configure_video_filters(AVFilterGraph *graph, VideoState *is, const char *vfilters, AVFrame *frame)
{
    enum AVPixelFormat pix_fmts[FF_ARRAY_ELEMS(sdl_texture_format_map)];
    AVFilterContext *filt_src = NULL, *filt_out = NULL, *last_filter = NULL;
    int ret;

    collect_renderer_pixel_formats(pix_fmts);
    set_graph_scale_sws_opts(graph);

    if ((ret = create_video_buffer_source(graph, is, frame, &filt_src)) < 0) {
        return ret;
    }
    if ((ret = create_video_buffer_sink(graph, pix_fmts, &filt_out)) < 0) {
        return ret;
    }

    last_filter = filt_out;
    if (player_opts.filter.autorotate) {
        ret = insert_rotation_filters(graph, get_display_rotation_degrees(is, frame), &last_filter);
        if (ret < 0) {
            return ret;
        }
    }

    if ((ret = configure_filtergraph(graph, vfilters, filt_src, last_filter)) < 0) {
        return ret;
    }

    is->filters.in_video_filter  = filt_src;
    is->filters.out_video_filter = filt_out;
    return ret;
}

/* ---------------- 音频滤镜图 ---------------- */

/**
 * @brief 把命令行的 swr 选项拼成 "k=v:k=v" 交给滤镜图里自动插入的 aresample 滤镜
 * @param[in,out] agraph  音频滤镜图
 */
static void set_graph_aresample_swr_opts(AVFilterGraph *agraph) {
    char aresample_swr_opts[512] = "";
    const AVDictionaryEntry *e = NULL;

    while ((e = av_dict_iterate(swr_opts, e))) {
        av_strlcatf(aresample_swr_opts, sizeof(aresample_swr_opts), "%s=%s:", e->key, e->value);
    }
    if (strlen(aresample_swr_opts)) {
        aresample_swr_opts[strlen(aresample_swr_opts)-1] = '\0';
    }
    av_opt_set(agraph, "aresample_swr_opts", aresample_swr_opts, 0);
}

/**
 * @brief 按解码器输出的音频参数（filters.audio_src）创建 abuffer 源滤镜
 * @param[in]  is         播放状态
 * @param[out] filt_asrc  创建的源滤镜
 * @return 0 = 成功；<0 = avfilter_graph_create_filter 的错误码
 */
static int create_audio_buffer_source(VideoState *is, AVFilterContext **filt_asrc) {
    AVBPrint bp;
    char asrc_args[256];

    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_AUTOMATIC);
    av_channel_layout_describe_bprint(&is->filters.audio_src.ch_layout, &bp);
    snprintf(asrc_args, sizeof(asrc_args),
             "sample_rate=%d:sample_fmt=%s:time_base=%d/%d:channel_layout=%s",
             is->filters.audio_src.freq, av_get_sample_fmt_name(is->filters.audio_src.fmt),
             1, is->filters.audio_src.freq, bp.str);
    av_bprint_finalize(&bp, NULL);

    return avfilter_graph_create_filter(filt_asrc, avfilter_get_by_name("abuffer"), "ffplay_abuffer",
                                        asrc_args, NULL, is->filters.agraph);
}

/**
 * @brief 创建 abuffersink：只输出 S16；force_output_format 时再限定为声卡的声道布局和采样率
 * @param[in]  is                   播放状态
 * @param[in]  force_output_format  1 = 输出必须和声卡参数（audio_out.tgt）一致
 * @param[out] filt_asink           创建的输出滤镜
 * @return 0 = 成功；<0 = 创建滤镜或设置选项的错误码
 */
static int create_audio_buffer_sink(VideoState *is, int force_output_format, AVFilterContext **filt_asink) {
    static const enum AVSampleFormat sample_fmts[] = { AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_NONE };
    int sample_rates[2] = { 0, -1 };
    AVBPrint bp;
    int ret;

    ret = avfilter_graph_create_filter(filt_asink, avfilter_get_by_name("abuffersink"), "ffplay_abuffersink",
                                       NULL, NULL, is->filters.agraph);
    if (ret < 0) {
        return ret;
    }
    if ((ret = av_opt_set_int_list(*filt_asink, "sample_fmts", sample_fmts,  AV_SAMPLE_FMT_NONE, AV_OPT_SEARCH_CHILDREN)) < 0) {
        return ret;
    }
    if ((ret = av_opt_set_int(*filt_asink, "all_channel_counts", 1, AV_OPT_SEARCH_CHILDREN)) < 0) {
        return ret;
    }
    if (!force_output_format) {
        return 0;
    }

    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_AUTOMATIC);
    av_channel_layout_describe_bprint(&is->audio_out.tgt.ch_layout, &bp);
    sample_rates[0] = is->audio_out.tgt.freq;
    if ((ret = av_opt_set_int(*filt_asink, "all_channel_counts", 0, AV_OPT_SEARCH_CHILDREN)) >= 0 &&
        (ret = av_opt_set(*filt_asink, "ch_layouts", bp.str, AV_OPT_SEARCH_CHILDREN)) >= 0) {
        ret = av_opt_set_int_list(*filt_asink, "sample_rates", sample_rates,  -1, AV_OPT_SEARCH_CHILDREN);
    }
    av_bprint_finalize(&bp, NULL);
    return ret;
}

int configure_audio_filters(VideoState *is, const char *afilters, int force_output_format)
{
    AVFilterContext *filt_asrc = NULL, *filt_asink = NULL;
    int ret;

    avfilter_graph_free(&is->filters.agraph);
    if (!(is->filters.agraph = avfilter_graph_alloc())) {
        return AVERROR(ENOMEM);
    }
    is->filters.agraph->nb_threads = player_opts.filter.filter_nbthreads;

    set_graph_aresample_swr_opts(is->filters.agraph);

    if ((ret = create_audio_buffer_source(is, &filt_asrc)) >= 0 &&
        (ret = create_audio_buffer_sink(is, force_output_format, &filt_asink)) >= 0 &&
        (ret = configure_filtergraph(is->filters.agraph, afilters, filt_asrc, filt_asink)) >= 0) {
        is->filters.in_audio_filter  = filt_asrc;
        is->filters.out_audio_filter = filt_asink;
    }

    if (ret < 0) {
        avfilter_graph_free(&is->filters.agraph);
    }
    return ret;
}
#endif  /* CONFIG_AVFILTER */
