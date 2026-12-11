/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体基本保持原样；stream_component_open、stream_cycle_channel 按单一职责拆成了若干 static 辅助函数，
 * 打开解码上下文在 pipeline/decoder_context.c，VideoToolbox 硬解在 video/videotoolbox_hwaccel.c。
 */
#include "demux/stream.h"
#include "audio/audio_decoder_thread.h"
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "demux/read_thread.h"
#include "filter/av_filters.h"
#include "subtitle/subtitle_thread.h"
#include "ui/sdl_context.h"
#include "pipeline/decoder_context.h"
#include "video/video_decoder_thread.h"

void stream_component_close(VideoState *is, int stream_index)
{
    AVFormatContext *ic = is->input.ic;
    AVCodecParameters *codecpar;

    if (stream_index < 0 || stream_index >= ic->nb_streams) {
        return;
    }
    codecpar = ic->streams[stream_index]->codecpar;

    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        decoder_abort(&is->audio_track.decoder, &is->audio_track.frameq);
        SDL_CloseAudioDevice(audio_dev);
        audio_smooth_reset(&is->audio_out.smooth);   // 设备关了，下一段音频从静音开始淡入
        is->audio_out.running = 0;
        decoder_destroy(&is->audio_track.decoder);
        swr_free(&is->audio_out.swr_ctx);
        av_freep(&is->audio_out.buf1);
        is->audio_out.buf1_size = 0;
        is->audio_out.buf = NULL;

        if (is->vis.rdft) {
            av_rdft_end(is->vis.rdft);
            av_freep(&is->vis.rdft_data);
            is->vis.rdft = NULL;
            is->vis.rdft_bits = 0;
        }
        break;
    case AVMEDIA_TYPE_VIDEO:
        decoder_abort(&is->video_track.decoder, &is->video_track.frameq);
        decoder_destroy(&is->video_track.decoder);
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        decoder_abort(&is->subtitle_track.decoder, &is->subtitle_track.frameq);
        decoder_destroy(&is->subtitle_track.decoder);
        break;
    default:
        break;
    }

    ic->streams[stream_index]->discard = AVDISCARD_ALL;
    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        is->audio_track.st = NULL;
        is->audio_track.stream_index = -1;
        break;
    case AVMEDIA_TYPE_VIDEO:
        is->video_track.st = NULL;
        is->video_track.stream_index = -1;
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        is->subtitle_track.st = NULL;
        is->subtitle_track.stream_index = -1;
        break;
    default:
        break;
    }
}

void stream_close(VideoState *is)
{
    /* XXX: use a special url_shutdown call to abort parse cleanly */
    is->control.abort_request = 1;
    SDL_WaitThread(is->read.tid, NULL);

    /* close each stream */
    if (is->audio_track.stream_index >= 0) {
        stream_component_close(is, is->audio_track.stream_index);
    }
    if (is->video_track.stream_index >= 0) {
        stream_component_close(is, is->video_track.stream_index);
    }
    if (is->subtitle_track.stream_index >= 0) {
        stream_component_close(is, is->subtitle_track.stream_index);
    }

    avformat_close_input(&is->input.ic);

    packet_queue_destroy(&is->video_track.packetq);
    packet_queue_destroy(&is->audio_track.packetq);
    packet_queue_destroy(&is->subtitle_track.packetq);

    /* free all pictures */
    frame_queue_destory(&is->video_track.frameq);
    frame_queue_destory(&is->audio_track.frameq);
    frame_queue_destory(&is->subtitle_track.frameq);
    SDL_DestroyCond(is->read.continue_read_cond);
    live_metrics_close(is);          // 写汇总；要在 live_latency_uninit 之前（会读目标延迟）
    live_latency_uninit(&is->live_latency);
    audio_smooth_free(&is->audio_out.smooth);
    sws_freeContext(is->display.img_convert_ctx);
    sws_freeContext(is->display.sub_convert_ctx);
    av_free(is->input.filename);
    if (is->vis.texture) {
        SDL_DestroyTexture(is->vis.texture);
    }
    if (is->display.video_texture) {
        SDL_DestroyTexture(is->display.video_texture);
    }
    if (is->display.subtitle_texture) {
        SDL_DestroyTexture(is->display.subtitle_texture);
    }
    av_free(is);
}

/* ---------------- stream_component_open 的辅助函数 ---------------- */

/*
 * 打开一个流分两步：
 *   1. create_and_open_decoder_context（pipeline/decoder_context.c）：选解码器并打开 AVCodecContext
 *   2. open_{audio,video,subtitle}_component：按流类型准备输出，创建 Decoder 并启动解码线程
 *
 * avctx 所有权约定：decoder_init 成功之前归调用方，失败要自己释放；
 * decoder_init 成功之后归 Decoder，由 stream_component_close → decoder_destroy 释放。
 */

/**
 * @brief 记下该类型"最近一次打开的"流下标
 * @param[in] is            播放状态
 * @param[in] type          流的媒体类型
 * @param[in] stream_index  ic->streams 下标
 * @note last_*_stream 供 stream_cycle_channel 切流时作为起点
 */
static void record_last_opened_stream(VideoState *is, enum AVMediaType type, int stream_index)
{
    switch (type) {
    case AVMEDIA_TYPE_AUDIO:    is->audio_track.last_stream_index    = stream_index; break;
    case AVMEDIA_TYPE_SUBTITLE: is->subtitle_track.last_stream_index = stream_index; break;
    case AVMEDIA_TYPE_VIDEO:    is->video_track.last_stream_index    = stream_index; break;
    default:                    break;
    }
}

/**
 * @brief 确定送给声卡的音频格式：开了 avfilter 取滤镜输出端的格式，否则直接用解码器的格式
 * @param[in] is            播放状态
 * @param[in] avctx         已打开的音频解码上下文
 * @param[out] sample_rate  采样率
 * @param[out] ch_layout    声道布局，调用方负责 av_channel_layout_uninit
 * @return 0 = 成功；<0 = 失败
 */
static int get_audio_output_format(VideoState *is, AVCodecContext *avctx,
                                   int *sample_rate, AVChannelLayout *ch_layout)
{
    int ret;
#if CONFIG_AVFILTER
    AVFilterContext *sink;

    is->filters.audio_src.freq = avctx->sample_rate;
    if ((ret = av_channel_layout_copy(&is->filters.audio_src.ch_layout, &avctx->ch_layout)) < 0) {
        return ret;
    }
    is->filters.audio_src.fmt  = avctx->sample_fmt;
    if ((ret = configure_audio_filters(is, player_opts.filter.afilters, 0)) < 0) {
        return ret;
    }
    sink = is->filters.out_audio_filter;
    *sample_rate = av_buffersink_get_sample_rate(sink);
    return av_buffersink_get_ch_layout(sink, ch_layout);
#else
    *sample_rate = avctx->sample_rate;
    ret = av_channel_layout_copy(ch_layout, &avctx->ch_layout);
    return ret;
#endif
}

/**
 * @brief 声卡打开后，初始化音频缓冲状态和音频同步的平滑参数
 * @param[in] is  播放状态
 * @note audio_diff_* 用于音频不是主时钟时，按采样数增减来追主时钟（synchronize_audio）
 */
static void init_audio_playback_state(VideoState *is)
{
    is->audio_out.src = is->audio_out.tgt;
    is->audio_out.buf_size  = 0;
    is->audio_out.buf_index = 0;

    /* init averaging filter */
    is->audio_out.diff_avg_coef  = exp(log(0.01) / AUDIO_DIFF_AVG_NB);
    is->audio_out.diff_avg_count = 0;
    /* since we do not have a precise anough audio FIFO fullness,
       we correct audio sync only if larger than this threshold */
    is->audio_out.diff_threshold = (double)(is->audio_out.hw_buf_size) / is->audio_out.tgt.bytes_per_sec;
}

/**
 * @brief 打开音频流：确定输出格式 → 打开声卡 → 创建解码器并启动音频解码线程 → 开始播放
 * @param[in] is            播放状态
 * @param[in] avctx         已打开的解码上下文，所有权交给本函数
 * @param[in] stream_index  ic->streams 下标
 * @return 0 = 成功；<0 = 失败
 * @note decoder_init 成功之前失败会释放 avctx；之后 avctx 归 audio_track.decoder，由 stream_component_close 释放
 */
static int open_audio_component(VideoState *is, AVCodecContext *avctx, int stream_index)
{
    AVChannelLayout ch_layout = { 0 };
    int sample_rate;
    int ret;

    if ((ret = get_audio_output_format(is, avctx, &sample_rate, &ch_layout)) < 0) {
        goto fail;
    }

    /* prepare audio output */
    if ((ret = audio_open(is, &ch_layout, sample_rate, &is->audio_out.tgt)) < 0) {
        goto fail;
    }
    is->audio_out.hw_buf_size = ret;
    init_audio_playback_state(is);

    is->audio_track.stream_index = stream_index;
    is->audio_track.st = is->input.ic->streams[stream_index];

    if ((ret = decoder_init(&is->audio_track.decoder, avctx, &is->audio_track.packetq, is->read.continue_read_cond)) < 0) {
        goto fail;
    }
    // 不能按时间 seek 的格式：从流的 start_time 开始算 pts
    if ((is->input.ic->iformat->flags & (AVFMT_NOBINSEARCH | AVFMT_NOGENSEARCH | AVFMT_NO_BYTE_SEEK)) && !is->input.ic->iformat->read_seek) {
        is->audio_track.decoder.start_pts = is->audio_track.st->start_time;
        is->audio_track.decoder.start_pts_tb = is->audio_track.st->time_base;
    }
    // 从这里起 avctx 归 audio_track.decoder 所有，失败也不再释放
    if ((ret = decoder_start(&is->audio_track.decoder, audio_thread, "audio_decoder", is)) < 0) {
        goto out;
    }
    SDL_PauseAudioDevice(audio_dev, 0);
    goto out;

fail:
    avcodec_free_context(&avctx);
out:
    av_channel_layout_uninit(&ch_layout);
    return ret;
}

/**
 * @brief 打开视频流：创建解码器并启动视频解码线程，并请求读线程送一次封面图
 * @param[in] is            播放状态
 * @param[in] avctx         已打开的解码上下文，所有权交给本函数
 * @param[in] stream_index  ic->streams 下标
 * @return 0 = 成功；<0 = 失败
 * @note decoder_init 失败会释放 avctx；之后 avctx 归 video_track.decoder
 */
static int open_video_component(VideoState *is, AVCodecContext *avctx, int stream_index)
{
    int ret;

    is->video_track.stream_index = stream_index;
    is->video_track.st = is->input.ic->streams[stream_index];

    if ((ret = decoder_init(&is->video_track.decoder, avctx, &is->video_track.packetq, is->read.continue_read_cond)) < 0) {
        avcodec_free_context(&avctx);
        return ret;
    }
    if ((ret = decoder_start(&is->video_track.decoder, video_thread, "video_decoder", is)) < 0) {
        return ret;
    }
    is->read.queue_attachments_req = 1;
    return 0;
}

/**
 * @brief 打开字幕流：创建解码器并启动字幕解码线程
 * @param[in] is            播放状态
 * @param[in] avctx         已打开的解码上下文，所有权交给本函数
 * @param[in] stream_index  ic->streams 下标
 * @return 0 = 成功；<0 = 失败
 * @note decoder_init 失败会释放 avctx；之后 avctx 归 subtitle_track.decoder
 */
static int open_subtitle_component(VideoState *is, AVCodecContext *avctx, int stream_index)
{
    int ret;

    is->subtitle_track.stream_index = stream_index;
    is->subtitle_track.st = is->input.ic->streams[stream_index];

    if ((ret = decoder_init(&is->subtitle_track.decoder, avctx, &is->subtitle_track.packetq, is->read.continue_read_cond)) < 0) {
        avcodec_free_context(&avctx);
        return ret;
    }
    return decoder_start(&is->subtitle_track.decoder, subtitle_thread, "subtitle_decoder", is);
}

/* open a given stream. Return 0 if OK */
int stream_component_open(VideoState *is, int stream_index)
{
    AVCodecContext *avctx = NULL;
    int ret;

    if (stream_index < 0 || stream_index >= is->input.ic->nb_streams) {
        return -1;
    }

    record_last_opened_stream(is, is->input.ic->streams[stream_index]->codecpar->codec_type, stream_index);
    if ((ret = create_and_open_decoder_context(is->input.ic, stream_index, &avctx)) < 0) {
        return ret;
    }

    is->input.eof = 0;
    is->input.ic->streams[stream_index]->discard = AVDISCARD_DEFAULT;

    switch (avctx->codec_type) {
    case AVMEDIA_TYPE_AUDIO:    return open_audio_component(is, avctx, stream_index);
    case AVMEDIA_TYPE_VIDEO:    return open_video_component(is, avctx, stream_index);
    case AVMEDIA_TYPE_SUBTITLE: return open_subtitle_component(is, avctx, stream_index);
    default:
        // 其他类型（如 data）不建 Decoder，avctx 没人接管，直接释放（原版 ffplay 这里会泄漏）
        avcodec_free_context(&avctx);
        return 0;
    }
}

VideoState *stream_open(const char *filename,
                               const AVInputFormat *iformat)
{
    VideoState *is;

    is = av_mallocz(sizeof(VideoState));
    if (!is) {
        return NULL;
    }
    is->video_track.last_stream_index = is->video_track.stream_index = -1;
    is->audio_track.last_stream_index = is->audio_track.stream_index = -1;
    is->subtitle_track.last_stream_index = is->subtitle_track.stream_index = -1;
    is->input.filename = av_strdup(filename);
    if (!is->input.filename) {
        goto fail;
    }
    is->input.iformat = iformat;
    is->display.ytop    = 0;
    is->display.xleft   = 0;

    /* start video display */
    if (frame_queue_init(&is->video_track.frameq, &is->video_track.packetq, VIDEO_PICTURE_QUEUE_SIZE, 1) < 0) {
        goto fail;
    }
    if (frame_queue_init(&is->subtitle_track.frameq, &is->subtitle_track.packetq, SUBPICTURE_QUEUE_SIZE, 0) < 0) {
        goto fail;
    }
    if (frame_queue_init(&is->audio_track.frameq, &is->audio_track.packetq, SAMPLE_QUEUE_SIZE, 1) < 0) {
        goto fail;
    }

    if (packet_queue_init(&is->video_track.packetq) < 0 ||
        packet_queue_init(&is->audio_track.packetq) < 0 ||
        packet_queue_init(&is->subtitle_track.packetq) < 0) {
        goto fail;
    }

    if (!(is->read.continue_read_cond = SDL_CreateCond())) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateCond(): %s\n", SDL_GetError());
        goto fail;
    }

    if (live_latency_init(&is->live_latency, player_opts.live.latency_min_ms, player_opts.live.latency_max_ms) < 0) {
        goto fail;
    }
    if (live_metrics_open(&is->metrics, player_opts.live.metrics_file, player_opts.live.metrics_interval) < 0) {
        goto fail;
    }

    hud_counters_init(&is->hud);
    init_clock(&is->sync.vidclk, &is->video_track.packetq.serial);
    init_clock(&is->sync.audclk, &is->audio_track.packetq.serial);
    init_clock(&is->sync.extclk, &is->sync.extclk.serial);
    is->audio_out.clock_serial = -1;
    if (player_opts.playback.startup_volume < 0) {
        av_log(NULL, AV_LOG_WARNING, "-volume=%d < 0, setting to 0\n", player_opts.playback.startup_volume);
    }
    if (player_opts.playback.startup_volume > 100) {
        av_log(NULL, AV_LOG_WARNING, "-volume=%d > 100, setting to 100\n", player_opts.playback.startup_volume);
    }
    player_opts.playback.startup_volume = av_clip(player_opts.playback.startup_volume, 0, 100);
    player_opts.playback.startup_volume = av_clip(SDL_MIX_MAXVOLUME * player_opts.playback.startup_volume / 100, 0, SDL_MIX_MAXVOLUME);
    is->audio_out.volume = player_opts.playback.startup_volume;
    is->audio_out.muted = 0;
    is->sync.av_sync_type = player_opts.playback.av_sync_type;
    // 低延迟模式以视频为主时钟：安防场景"看到此刻"优先，音频落后就丢帧跟上视频
    if (player_opts.live.low_latency) {
        is->sync.av_sync_type = AV_SYNC_VIDEO_MASTER;
    }
    is->read.tid     = SDL_CreateThread(read_thread, "read_thread", is);
    if (!is->read.tid) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateThread(): %s\n", SDL_GetError());
fail:
        stream_close(is);
        return NULL;
    }
    return is;
}

/* ---------------- stream_cycle_channel 的辅助函数 ---------------- */

/**
 * @brief 流的参数是否完整到可以打开：音频要有采样率和声道数，视频、字幕不检查
 * @param[in] st          候选流
 * @param[in] codec_type  要切换的媒体类型
 * @return 1 = 可以打开；0 = 不行
 */
static int stream_params_are_usable(const AVStream *st, int codec_type)
{
    switch (codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        return st->codecpar->sample_rate != 0 &&
               st->codecpar->ch_layout.nb_channels != 0;
    case AVMEDIA_TYPE_VIDEO:
    case AVMEDIA_TYPE_SUBTITLE:
        return 1;
    default:
        return 0;
    }
}

/**
 * @brief 从该类型"最近一次打开的"流往后，循环找下一个同类型、参数完整的流
 * @param[in,out] is          播放状态；字幕找到末尾时会把 subtitle_track.last_stream_index 置 -1
 * @param[in]     codec_type  AVMEDIA_TYPE_AUDIO / VIDEO / SUBTITLE
 * @param[out]    next_index  找到时为 ic->streams 下标；字幕转了一圈时为 -1（表示关闭字幕）
 * @return 1 = 找到要切换的目标；0 = 没有别的可切换（不切换）
 * @note 切音频、字幕时只在当前视频所属的节目（AVProgram）里找，切视频时在全部流里找
 * @note 字幕的顺序是 流1 → 流2 → … → 关闭 → 流1，所以到末尾时返回 -1 而不是绕回开头
 */
static int find_next_stream_of_type(VideoState *is, int codec_type, int *next_index)
{
    AVFormatContext *ic = is->input.ic;
    int start_index, stream_index;
    AVStream *st;
    AVProgram *p = NULL;
    int nb_streams = is->input.ic->nb_streams;

    if (codec_type == AVMEDIA_TYPE_VIDEO) {
        start_index = is->video_track.last_stream_index;
    } else if (codec_type == AVMEDIA_TYPE_AUDIO) {
        start_index = is->audio_track.last_stream_index;
    } else {
        start_index = is->subtitle_track.last_stream_index;
    }
    stream_index = start_index;

    // 有视频时，音频、字幕只在视频所在的节目里找；下标改成节目内的序号
    if (codec_type != AVMEDIA_TYPE_VIDEO && is->video_track.stream_index != -1) {
        p = av_find_program_from_stream(ic, NULL, is->video_track.stream_index);
        if (p) {
            nb_streams = p->nb_stream_indexes;
            for (start_index = 0; start_index < nb_streams; start_index++) {
                if (p->stream_index[start_index] == stream_index) {
                    break;
                }
            }
            if (start_index == nb_streams) {
                start_index = -1;
            }
            stream_index = start_index;
        }
    }

    for (;;) {
        if (++stream_index >= nb_streams) {
            if (codec_type == AVMEDIA_TYPE_SUBTITLE) {
                is->subtitle_track.last_stream_index = -1;
                *next_index = -1;
                return 1;
            }
            if (start_index == -1) {
                return 0;
            }
            stream_index = 0;
        }
        if (stream_index == start_index) {
            return 0;
        }
        st = is->input.ic->streams[p ? p->stream_index[stream_index] : stream_index];
        if (st->codecpar->codec_type == codec_type && stream_params_are_usable(st, codec_type)) {
            *next_index = p ? p->stream_index[stream_index] : stream_index;
            return 1;
        }
    }
}

void stream_cycle_channel(VideoState *is, int codec_type)
{
    int old_index, new_index;

    if (codec_type == AVMEDIA_TYPE_VIDEO) {
        old_index = is->video_track.stream_index;
    } else if (codec_type == AVMEDIA_TYPE_AUDIO) {
        old_index = is->audio_track.stream_index;
    } else {
        old_index = is->subtitle_track.stream_index;
    }

    if (!find_next_stream_of_type(is, codec_type, &new_index)) {
        return;
    }

    av_log(NULL, AV_LOG_INFO, "Switch %s stream from #%d to #%d\n",
           av_get_media_type_string(codec_type),
           old_index,
           new_index);

    stream_component_close(is, old_index);
    stream_component_open(is, new_index);
}
