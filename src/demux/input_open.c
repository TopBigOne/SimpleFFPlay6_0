/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。打开输入与选流，从 read_thread.c 拆出。
 */
#include "demux/input_open.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "video/video_render.h"
#include "live/live_reconnect.h"

int decode_interrupt_cb(void *ctx)
{
    VideoState *is = ctx;
    // 除了退出请求，直播重连模式下超过 input.io_deadline 也中断阻塞中的网络读写，避免死连接永远卡住
    return is->control.abort_request ||
           (is->input.io_deadline && av_gettime_relative() > is->input.io_deadline);
}

int is_realtime(AVFormatContext *s)
{
    if(   !strcmp(s->iformat->name, "rtp")
       || !strcmp(s->iformat->name, "rtsp")
       || !strcmp(s->iformat->name, "sdp")
    ) {
        return 1;
    }

    if(s->pb && (   !strncmp(s->url, "rtp:", 4)
                 || !strncmp(s->url, "udp:", 4)
                )
    ) {
        return 1;
    }
    return 0;
}

/* ---------------- 阶段 1：首次连接 ---------------- */

/**
 * @brief 补充打开输入用的格式选项：mpegts 扫描全部 PMT；低延迟模式下缩短探测
 * @return 1 = scan_all_pmts 是这里自动加的（打开后要从"未使用选项"里去掉）；0 = 用户自己给的
 * @note 用户自己给了的选项不覆盖
 */
static int add_default_format_opts(void)
{
    int scan_all_pmts_set = 0;

    if (!av_dict_get(format_opts, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE)) {
        av_dict_set(&format_opts, "scan_all_pmts", "1", AV_DICT_DONT_OVERWRITE);
        scan_all_pmts_set = 1;
    }
    // 低延迟模式：探测阶段少缓存包、最多分析 1 秒（默认 5 秒），加快起播和重连
    if (player_opts.live.low_latency) {
        av_dict_set(&format_opts, "fflags", "nobuffer", AV_DICT_DONT_OVERWRITE);
        av_dict_set(&format_opts, "analyzeduration", "1000000", AV_DICT_DONT_OVERWRITE);
    }
    return scan_all_pmts_set;
}

/**
 * @brief 检查 format_opts 里有没有 demuxer 不认识的选项
 * @param[in] scan_all_pmts_set  add_default_format_opts 的返回值
 * @return 0 = 没有；AVERROR_OPTION_NOT_FOUND = 有（已打日志）
 * @note avformat_open_input 会从字典里删掉认识的选项，剩下的就是写错了的
 */
static int check_unrecognized_format_opts(int scan_all_pmts_set)
{
    const AVDictionaryEntry *t;

    if (scan_all_pmts_set) {
        av_dict_set(&format_opts, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE);
    }
    if ((t = av_dict_get(format_opts, "", NULL, AV_DICT_IGNORE_SUFFIX))) {
        av_log(NULL, AV_LOG_ERROR, "Option %s not found.\n", t->key);
        return AVERROR_OPTION_NOT_FOUND;
    }
    return 0;
}

/**
 * @brief 探测流信息（-find_stream_info 关闭时跳过）
 * @param[in] is       播放状态
 * @param[in,out] pic  已打开的输入；失败时关闭并置 NULL
 * @return 0 = 成功；<0 = 失败
 * @note 失败当作连接失败处理，直播模式下会重试
 */
static int probe_stream_info(VideoState *is, AVFormatContext **pic)
{
    AVDictionary **opts;
    int i, orig_nb_streams, err;

    if (!player_opts.input.find_stream_info) {
        return 0;
    }

    opts = setup_find_stream_info_opts(*pic, codec_opts);
    orig_nb_streams = (*pic)->nb_streams;
    err = avformat_find_stream_info(*pic, opts);
    for (i = 0; i < orig_nb_streams; i++) {
        av_dict_free(&opts[i]);
    }
    av_freep(&opts);

    if (err < 0) {
        av_log(NULL, AV_LOG_WARNING, "%s: could not find codec parameters\n", is->input.filename);
        avformat_close_input(pic);
    }
    return err;
}

int open_input_first_time(VideoState *is, AVFormatContext **pic, AVDictionary **reopen_opts,
                            SDL_mutex *wait_mutex, int *retry_count)
{
    int scan_all_pmts_set;
    int err;

    *pic = avformat_alloc_context();
    if (!*pic) {
        av_log(NULL, AV_LOG_FATAL, "Could not allocate context.\n");
        return AVERROR(ENOMEM);
    }
    (*pic)->interrupt_callback.callback = decode_interrupt_cb;
    (*pic)->interrupt_callback.opaque = is;

    scan_all_pmts_set = add_default_format_opts();
    if (reconnect_enabled()) {
        av_dict_copy(reopen_opts, format_opts, 0);  // avformat_open_input 会改写 format_opts，先留副本
        is->input.io_deadline = av_gettime_relative() + LIVE_OPEN_TIMEOUT_US;  // 首次连接也加超时，防止卡死
    }
    err = avformat_open_input(pic, is->input.filename, is->input.iformat, &format_opts);  // 失败时会释放 *pic 并置 NULL
    if (err >= 0) {
        if ((err = check_unrecognized_format_opts(scan_all_pmts_set)) < 0) {
            is->input.io_deadline = 0;
            return err;     // 选项写错了，重试也没用
        }
        if (player_opts.input.genpts) {
            (*pic)->flags |= AVFMT_FLAG_GENPTS;
        }
        av_format_inject_global_side_data(*pic);
        err = probe_stream_info(is, pic);
    }
    is->input.io_deadline = 0;

    if (err < 0 && reconnect_enabled() && !is->control.abort_request && !is_fatal_open_error(err)) {
        if (err == AVERROR_EXIT) {
            err = AVERROR(ETIMEDOUT);   // 被 input.io_deadline 中断 = 连接超时
        }
        err = handle_disconnect(is, pic, *reopen_opts, wait_mutex, 1, err, retry_count);
        if (err == AVERROR_EXIT) {
            return AVERROR_EXIT;
        }
    }
    if (err < 0) {
        print_error(is->input.filename, err);
        return -1;
    }
    return 0;
}

/* ---------------- 阶段 2：打开后的准备 ---------------- */

void init_playback_params_from_input(VideoState *is, AVFormatContext *ic)
{
    const AVDictionaryEntry *t;

    if (ic->pb) {
        ic->pb->eof_reached = 0; // FIXME hack, ffplay maybe should not use avio_feof() to test for the end
    }

    if (player_opts.playback.seek_by_bytes < 0) {
        player_opts.playback.seek_by_bytes = !(ic->iformat->flags & AVFMT_NO_BYTE_SEEK) &&
                        !!(ic->iformat->flags & AVFMT_TS_DISCONT) &&
                        strcmp("ogg", ic->iformat->name);
    }

    is->input.max_frame_duration = (ic->iformat->flags & AVFMT_TS_DISCONT) ? 10.0 : 3600.0;

    if (!player_opts.display.window_title && (t = av_dict_get(ic->metadata, "title", NULL, 0))) {
        player_opts.display.window_title = av_asprintf("%s - %s", t->value, player_opts.input.filename);
    }

    is->input.realtime = is_realtime(ic);
}

void seek_to_start_time(VideoState *is, AVFormatContext *ic)
{
    int64_t timestamp;

    if (player_opts.playback.start_time == AV_NOPTS_VALUE) {
        return;
    }

    timestamp = player_opts.playback.start_time;
    /* add the stream start time */
    if (ic->start_time != AV_NOPTS_VALUE) {
        timestamp += ic->start_time;
    }
    if (avformat_seek_file(ic, -1, INT64_MIN, timestamp, INT64_MAX, 0) < 0) {
        av_log(NULL, AV_LOG_WARNING, "%s: could not seek to position %0.3f\n",
                is->input.filename, (double)timestamp / AV_TIME_BASE);
    }
}

void select_streams_to_play(AVFormatContext *ic, int st_index[AVMEDIA_TYPE_NB])
{
    int i;

    memset(st_index, -1, sizeof(int) * AVMEDIA_TYPE_NB);

    for (i = 0; i < ic->nb_streams; i++) {
        AVStream *st = ic->streams[i];
        enum AVMediaType type = st->codecpar->codec_type;
        st->discard = AVDISCARD_ALL;
        if (type >= 0 && player_opts.streams.wanted_stream_spec[type] && st_index[type] == -1) {
            if (avformat_match_stream_specifier(ic, st, player_opts.streams.wanted_stream_spec[type]) > 0) {
                st_index[type] = i;
            }
        }
    }
    for (i = 0; i < AVMEDIA_TYPE_NB; i++) {
        if (player_opts.streams.wanted_stream_spec[i] && st_index[i] == -1) {
            av_log(NULL, AV_LOG_ERROR, "Stream specifier %s does not match any %s stream\n", player_opts.streams.wanted_stream_spec[i], av_get_media_type_string(i));
            st_index[i] = INT_MAX;
        }
    }

    if (!player_opts.streams.video_disable) {
        st_index[AVMEDIA_TYPE_VIDEO] =
            av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO,
                                st_index[AVMEDIA_TYPE_VIDEO], -1, NULL, 0);
    }
    if (!player_opts.streams.audio_disable) {
        st_index[AVMEDIA_TYPE_AUDIO] =
            av_find_best_stream(ic, AVMEDIA_TYPE_AUDIO,
                                st_index[AVMEDIA_TYPE_AUDIO],
                                st_index[AVMEDIA_TYPE_VIDEO],
                                NULL, 0);
    }
    if (!player_opts.streams.video_disable && !player_opts.streams.subtitle_disable) {
        st_index[AVMEDIA_TYPE_SUBTITLE] =
            av_find_best_stream(ic, AVMEDIA_TYPE_SUBTITLE,
                                st_index[AVMEDIA_TYPE_SUBTITLE],
                                (st_index[AVMEDIA_TYPE_AUDIO] >= 0 ?
                                 st_index[AVMEDIA_TYPE_AUDIO] :
                                 st_index[AVMEDIA_TYPE_VIDEO]),
                                NULL, 0);
    }
}

/**
 * @brief 按视频流的宽高和像素宽高比设置默认窗口大小
 * @param[in] ic           已打开的输入
 * @param[in] video_index  视频流下标，<0 时什么都不做
 */
static void set_window_size_from_video(AVFormatContext *ic, int video_index)
{
    AVStream *st;
    AVRational sar;

    if (video_index < 0) {
        return;
    }
    st  = ic->streams[video_index];
    sar = av_guess_sample_aspect_ratio(ic, st, NULL);
    if (st->codecpar->width) {
        set_default_window_size(st->codecpar->width, st->codecpar->height, sar);
    }
}

int open_selected_streams(VideoState *is, AVFormatContext *ic, const int st_index[AVMEDIA_TYPE_NB])
{
    int video_open_ret = -1;

    is->display.show_mode = player_opts.display.show_mode;
    set_window_size_from_video(ic, st_index[AVMEDIA_TYPE_VIDEO]);

    if (st_index[AVMEDIA_TYPE_AUDIO] >= 0) {
        stream_component_open(is, st_index[AVMEDIA_TYPE_AUDIO]);
    }
    if (st_index[AVMEDIA_TYPE_VIDEO] >= 0) {
        video_open_ret = stream_component_open(is, st_index[AVMEDIA_TYPE_VIDEO]);
    }
    if (is->display.show_mode == SHOW_MODE_NONE) {
        is->display.show_mode = video_open_ret >= 0 ? SHOW_MODE_VIDEO : SHOW_MODE_RDFT;
    }
    if (st_index[AVMEDIA_TYPE_SUBTITLE] >= 0) {
        stream_component_open(is, st_index[AVMEDIA_TYPE_SUBTITLE]);
    }

    if (is->video_track.stream_index < 0 && is->audio_track.stream_index < 0) {
        av_log(NULL, AV_LOG_FATAL, "Failed to open file '%s' or configure filtergraph\n",
               is->input.filename);
        return -1;
    }
    return 0;
}

void configure_infinite_buffer(VideoState *is, AVFormatContext *ic)
{
    if (player_opts.playback.infinite_buffer < 0 && is->input.realtime) {
        player_opts.playback.infinite_buffer = 1;
    }
    // 低延迟模式：读线程有多少读多少，不让数据堆在 socket 里；延迟由显示端按截止时间丢帧来控制
    if (player_opts.live.low_latency) {
        player_opts.playback.infinite_buffer = 1;
        // 延迟估计依赖"包按实时节奏到达"，本地文件 / 点播会被一口气读完，估计会失真
        if (ic->pb && (ic->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
            av_log(NULL, AV_LOG_WARNING, "-lowlatency is meant for live streams; '%s' looks seekable (file/VOD), playback timing may be wrong\n",
                   is->input.filename);
        }
    }
}
