/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。audio_decode_frame、sdl_audio_callback、audio_open 已按步骤拆成 static 函数。
 */
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "sync/av_sync.h"
#include "ui/sdl_context.h"
#include "video/audio_visualizer.h"

int64_t audio_callback_time;   // 最近一次 SDL 音频回调开始的时间（微秒）

/** 低延迟模式下，音频帧结束时刻比主时钟（视频）早这么多秒就算落后 */
#define LIVE_AUDIO_DROP_THRESHOLD 0.08
/** 音频稳定滞后时最多接受落后视频这么多秒，超过才丢帧 */
#define LIVE_AUDIO_MAX_LAG        0.5

/**
 * @brief 低延迟模式：音频帧已经落后于视频主时钟，直接丢掉，让声音追上画面
 * @param[in,out] is  播放状态；稳定滞后时更新 audio_out.lag_accept
 * @param[in]     af  要判断的音频帧
 * @return 1 = 落后超过 LIVE_AUDIO_MAX_LAG，应丢掉；0 = 照常播放
 * @note 原版用 synchronize_audio 最多 ±10% 增减采样慢慢追，卡顿后积压的几百毫秒要追很久
 */
static int audio_frame_too_late(VideoState *is, Frame *af)
{
    double master, end, behind;

    if (!player_opts.live.low_latency || isnan(af->pts) || get_master_sync_type(is) == AV_SYNC_AUDIO_MASTER) {
        return 0;
    }
    master = get_master_clock(is);
    if (isnan(master)) {
        return 0;
    }
    end    = af->pts + (double)af->frame->nb_samples / af->frame->sample_rate;
    behind = master - end;

    if (behind < LIVE_AUDIO_DROP_THRESHOLD) {
        // 音频基本跟上了视频：慢慢收回之前接受的滞后（每帧 1ms），源改善后音画重新对齐
        is->audio_out.lag_accept = FFMAX(0, is->audio_out.lag_accept - 0.001);
        return 0;
    }
    if (behind < LIVE_AUDIO_DROP_THRESHOLD + is->audio_out.lag_accept) {
        return 0;
    }
    if (behind < LIVE_AUDIO_MAX_LAG) {
        /*
         * 音频稳定地比同时刻的视频晚到（如 MPEG-TS 把多个 AAC 帧攒成一个 PES 一起发，实测晚约 200ms）：
         * 每批都丢掉晚到的部分会让声音一段一段的。改为接受这个滞后、连续播放，
         * 同步目标随之放宽（见 synchronize_audio）。安防场景画面实时优先，宁可音画有偏差也不要断音。
         */
        is->audio_out.lag_accept = behind - LIVE_AUDIO_DROP_THRESHOLD + 0.02;
        if (!is->audio_out.lag_warned) {
            is->audio_out.lag_warned = 1;
            av_log(NULL, AV_LOG_WARNING, "live: audio arrives ~%.0fms later than video (bundled audio packets?); "
                   "playing audio that much behind the picture instead of dropping it\n", behind * 1000);
        }
        return 0;
    }
    return 1;   // 落后超过 0.5 秒：是积压（卡顿后涌入）而不是稳定滞后，丢掉追上
}

/**
 * @brief 低延迟模式：音频帧还没到显示时刻（pts + base + target，与视频同一个截止时间），先不播
 * @param[in] is  播放状态
 * @param[in] af  要判断的音频帧
 * @return 1 = 还没到播放时刻，帧留在队列里；0 = 可以播
 * @note 视频要等到截止时间才显示，音频如果解出就播会比画面超前约 target。
 *       借鉴 WebRTC"谁快就给谁加延迟"：音频也按同一截止时间播放，没到就输出一段静音、帧留在队列里。
 *       这次写进 SDL 缓冲的数据要过约 2 个硬件缓冲才真正响，所以截止时间减去这段延迟再比较。
 */
static int audio_frame_too_early(VideoState *is, Frame *af)
{
    double rt, now, hw_delay;

    // 只在"开始出声"时对齐截止时间（起播、从断音恢复、跳转后）；正在连续播放时绝不插静音，
    // 否则目标延迟 / 基准的小幅波动会让音频被反复判成"早了"，变成一段一段的（实测每秒约 10 次断音）。
    // 连续播放中的音画偏差交给 synchronize_audio 的 ±10% 采样补偿慢慢修正（同 NetEq：靠变速而不是插静音）。
    if (!player_opts.live.low_latency || !is->video_track.st || isnan(af->pts) || is->audio_out.running) {
        return 0;
    }
    rt = live_latency_render_time(&is->live_latency, af->pts);
    if (isnan(rt)) {
        return 0;
    }
    now      = audio_callback_time / 1000000.0;
    hw_delay = 2.0 * is->audio_out.hw_buf_size / is->audio_out.tgt.bytes_per_sec;
    return rt > now + hw_delay;
}

/* ---------------- 解码一帧：取帧、重采样、更新时钟 ---------------- */

/**
 * @brief 从音频帧队列取出下一帧要播放的帧，跳过旧 serial 和落后太多的帧
 * @param[in,out] is  播放状态
 * @return 要播放的帧（已出队，内容在下次出队前有效）；
 *         NULL = 队列已中止，或低延迟模式下还没到播放时刻（帧留在队列里，调用方输出静音）
 * @note 跳过帧或时间戳不连续时通知 audio_smooth 做交叉淡化
 */
static Frame *take_next_playable_audio_frame(VideoState *is) {
    Frame *af;

    for (;;) {
#if defined(_WIN32)
        while (frame_queue_nb_remaining(&is->audio_track.frameq) == 0) {
            if ((av_gettime_relative() - audio_callback_time) > 1000000LL * is->audio_out.hw_buf_size / is->audio_out.tgt.bytes_per_sec / 2) {
                return NULL;
            }
            av_usleep (1000);
        }
#endif
        if (!(af = frame_queue_peek_readable(&is->audio_track.frameq))) {
            return NULL;
        }
        if (af->serial == is->audio_track.packetq.serial) {
            // 和上一段接不上（跳关键帧 / 重连后 serial 变了，或时间戳跳了 20ms 以上）：当作重新开始出声
            if (player_opts.live.low_latency && is->audio_out.running &&
                (af->serial != is->audio_out.clock_serial ||
                 (!isnan(af->pts) && !isnan(is->audio_out.clock) && fabs(af->pts - is->audio_out.clock) > 0.02))) {
                is->audio_out.running = 0;
            }
            // 还没到播放时刻：不取走这帧，返回 NULL 让回调输出一小段静音
            if (audio_frame_too_early(is, af)) {
                is->audio_out.waits++;
                return NULL;
            }
        }
        frame_queue_next(&is->audio_track.frameq);
        if (af->serial == is->audio_track.packetq.serial && !audio_frame_too_late(is, af)) {
            break;
        }
        // 跳过了帧（旧 serial 或落后太多）：下一段和上一段接不上
        if (af->serial == is->audio_track.packetq.serial) {
            is->audio_out.drops++;
        }
        audio_smooth_mark_discont(&is->audio_out.smooth);
    }
    // 时间戳和上一帧的结束时刻差 20ms 以上（丢包、重连、跳关键帧）：同样接不上
    if (!isnan(af->pts) && !isnan(is->audio_out.clock) && fabs(af->pts - is->audio_out.clock) > 0.02) {
        audio_smooth_mark_discont(&is->audio_out.smooth);
    }
    return af;
}

/**
 * @brief 帧的格式 / 声道布局 / 采样率和当前重采样器的输入不一致，或需要变速却没有重采样器时，重建重采样器
 * @param[in,out] is                 播放状态；成功时更新 audio_out.src
 * @param[in]     af                 要播放的帧
 * @param[in]     wanted_nb_samples  音画同步后希望输出的采样数
 * @return 0 = 成功或无需重建；-1 = 创建重采样器或复制声道布局失败
 */
static int rebuild_resampler_if_needed(VideoState *is, Frame *af, int wanted_nb_samples) {
    if (af->frame->format        == is->audio_out.src.fmt            &&
        !av_channel_layout_compare(&af->frame->ch_layout, &is->audio_out.src.ch_layout) &&
        af->frame->sample_rate   == is->audio_out.src.freq           &&
        (wanted_nb_samples       == af->frame->nb_samples || is->audio_out.swr_ctx)) {
        return 0;
    }
    swr_free(&is->audio_out.swr_ctx);
    swr_alloc_set_opts2(&is->audio_out.swr_ctx,
                        &is->audio_out.tgt.ch_layout, is->audio_out.tgt.fmt, is->audio_out.tgt.freq,
                        &af->frame->ch_layout, af->frame->format, af->frame->sample_rate,
                        0, NULL);
    if (!is->audio_out.swr_ctx || swr_init(is->audio_out.swr_ctx) < 0) {
        av_log(NULL, AV_LOG_ERROR,
               "Cannot create sample rate converter for conversion of %d Hz %s %d channels to %d Hz %s %d channels!\n",
                af->frame->sample_rate, av_get_sample_fmt_name(af->frame->format), af->frame->ch_layout.nb_channels,
                is->audio_out.tgt.freq, av_get_sample_fmt_name(is->audio_out.tgt.fmt), is->audio_out.tgt.ch_layout.nb_channels);
        swr_free(&is->audio_out.swr_ctx);
        return -1;
    }
    if (av_channel_layout_copy(&is->audio_out.src.ch_layout, &af->frame->ch_layout) < 0) {
        return -1;
    }
    is->audio_out.src.freq = af->frame->sample_rate;
    is->audio_out.src.fmt = af->frame->format;
    return 0;
}

/**
 * @brief 用重采样器把帧转成声卡格式，同时按 wanted_nb_samples 做变速补偿，结果放进 audio_out.buf1
 * @param[in,out] is                 播放状态；成功时 audio_out.buf 指向 buf1
 * @param[in]     af                 要播放的帧
 * @param[in]     wanted_nb_samples  音画同步后希望输出的采样数
 * @return 转换后的字节数；-1 = 计算缓冲大小 / 设置补偿 / 转换失败；AVERROR(ENOMEM) = 分配输出缓冲失败
 * @note 输出填满了缓冲（可能被截断）时重新初始化重采样器
 */
static int resample_audio_frame(VideoState *is, Frame *af, int wanted_nb_samples) {
    const uint8_t **in = (const uint8_t **)af->frame->extended_data;
    uint8_t **out = &is->audio_out.buf1;
    int out_count = (int64_t)wanted_nb_samples * is->audio_out.tgt.freq / af->frame->sample_rate + 256;
    int out_size  = av_samples_get_buffer_size(NULL, is->audio_out.tgt.ch_layout.nb_channels, out_count, is->audio_out.tgt.fmt, 0);
    int len2;

    if (out_size < 0) {
        av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size() failed\n");
        return -1;
    }
    if (wanted_nb_samples != af->frame->nb_samples) {
        if (swr_set_compensation(is->audio_out.swr_ctx, (wanted_nb_samples - af->frame->nb_samples) * is->audio_out.tgt.freq / af->frame->sample_rate,
                                    wanted_nb_samples * is->audio_out.tgt.freq / af->frame->sample_rate) < 0) {
            av_log(NULL, AV_LOG_ERROR, "swr_set_compensation() failed\n");
            return -1;
        }
    }
    av_fast_malloc(&is->audio_out.buf1, &is->audio_out.buf1_size, out_size);
    if (!is->audio_out.buf1) {
        return AVERROR(ENOMEM);
    }
    len2 = swr_convert(is->audio_out.swr_ctx, out, out_count, in, af->frame->nb_samples);
    if (len2 < 0) {
        av_log(NULL, AV_LOG_ERROR, "swr_convert() failed\n");
        return -1;
    }
    if (len2 == out_count) {
        av_log(NULL, AV_LOG_WARNING, "audio buffer is probably too small\n");
        if (swr_init(is->audio_out.swr_ctx) < 0) {
            swr_free(&is->audio_out.swr_ctx);
        }
    }
    is->audio_out.buf = is->audio_out.buf1;
    return len2 * is->audio_out.tgt.ch_layout.nb_channels * av_get_bytes_per_sample(is->audio_out.tgt.fmt);
}

/**
 * @brief 把音频时钟更新为这一帧的结束时刻
 * @param[in,out] is  播放状态
 * @param[in]     af  刚解出的帧
 */
static void update_audio_clock_from_frame(VideoState *is, Frame *af) {
    av_unused double audio_clock0 = is->audio_out.clock;

    /* update the audio clock with the pts */
    if (!isnan(af->pts)) {
        is->audio_out.clock = af->pts + (double) af->frame->nb_samples / af->frame->sample_rate;
    } else {
        is->audio_out.clock = NAN;
    }
    is->audio_out.clock_serial = af->serial;
#ifdef DEBUG
    {
        static double last_clock;
        printf("audio: delay=%0.3f clock=%0.3f clock0=%0.3f\n",
               is->audio_out.clock - last_clock,
               is->audio_out.clock, audio_clock0);
        last_clock = is->audio_out.clock;
    }
#endif
}

int audio_decode_frame(VideoState *is)
{
    int resampled_data_size;
    int wanted_nb_samples;
    Frame *af;

    if (is->control.paused) {
        return -1;
    }

    af = take_next_playable_audio_frame(is);
    if (!af) {
        return -1;
    }

    wanted_nb_samples = synchronize_audio(is, af->frame->nb_samples);

    if (rebuild_resampler_if_needed(is, af, wanted_nb_samples) < 0) {
        return -1;
    }

    if (is->audio_out.swr_ctx) {
        resampled_data_size = resample_audio_frame(is, af, wanted_nb_samples);
        if (resampled_data_size < 0) {
            return resampled_data_size;
        }
    } else {
        is->audio_out.buf = af->frame->data[0];
        resampled_data_size = av_samples_get_buffer_size(NULL, af->frame->ch_layout.nb_channels,
                                                         af->frame->nb_samples,
                                                         af->frame->format, 1);
    }

    update_audio_clock_from_frame(is, af);
    return resampled_data_size;
}

/**
 * @brief 是否开启断音 / 跳变处的淡入淡出（-audio_smooth，-1 时跟随 -lowlatency）
 * @return 1 = 开；0 = 关
 */
static int smooth_enabled(void)
{
    return player_opts.live.audio_smooth > 0 || (player_opts.live.audio_smooth < 0 && player_opts.live.low_latency);
}

/**
 * @brief 仅供测试：环境变量 SIMPLEFFPLAY_TEST_AUDIO_DUMP=<文件> 时，把实际交给声卡的 PCM（S16 交错）原样追加写入，
 *        测试脚本用它检测"咔哒"跳变。文件头 12 字节："SFPA" + int32 采样率 + int32 声道数（本机字节序）
 */
static void test_dump_audio(const Uint8 *data, int len, int freq, int channels)
{
    static FILE *f;
    static int inited;

    if (!inited) {
        const char *path = getenv("SIMPLEFFPLAY_TEST_AUDIO_DUMP");
        inited = 1;
        f = path ? fopen(path, "wb") : NULL;
        if (f) {
            int32_t hdr[2] = { freq, channels };
            fwrite("SFPA", 1, 4, f);
            fwrite(hdr, sizeof(hdr), 1, f);
        }
    }
    if (f) {
        fwrite(data, 1, len, f);
        fflush(f);
    }
}

/* ---------------- SDL 音频回调 ---------------- */

/**
 * @brief 解码失败或没有数据时，用一段渐弱（开了 audio_smooth 时）或静音填充播放缓冲
 * @param[in,out] is        播放状态
 * @param[in]     channels  声卡声道数
 */
static void fill_buffer_with_fade_out_or_silence(VideoState *is, int channels) {
    const uint8_t *fade = NULL;
    int fade_size = 0;

    // 有声 → 没数据：先播 5ms 渐弱，避免波形突然掉到 0 产生咔哒声
    if (smooth_enabled()) {
        fade_size = audio_smooth_on_silence(&is->audio_out.smooth, &fade, channels, is->audio_out.tgt.freq);
    }
    if (fade_size > 0) {
        is->audio_out.buf = (uint8_t *)fade;
        is->audio_out.buf_size = fade_size;
    } else {
        /* if error, just output silence */
        is->audio_out.buf = NULL;
        is->audio_out.buf_size = SDL_AUDIO_MIN_BUFFER_SIZE / is->audio_out.tgt.frame_size * is->audio_out.tgt.frame_size;
    }
}

/**
 * @brief 播放缓冲用完时解码下一帧填进去；没有数据时改填渐弱或静音
 * @param[in,out] is        播放状态；更新 audio_out.buf / buf_size / buf_index、running 和断音计数
 * @param[in]     channels  声卡声道数
 */
static void refill_audio_buffer(VideoState *is, int channels) {
    int waits = is->audio_out.waits;
    int audio_size = audio_decode_frame(is);

    if (audio_size < 0) {
        // 不是因为"等播放时刻"而没数据，且之前在出声：记一次断音
        if (is->audio_out.waits == waits && is->audio_out.running) {
            is->audio_out.underruns++;
        }
        is->audio_out.running = 0;
        fill_buffer_with_fade_out_or_silence(is, channels);
    } else {
        is->audio_out.running = 1;
        // 从静音恢复 / 丢过帧 / 时间戳跳变：开头 5ms 和上一段做交叉淡化
        if (smooth_enabled()) {
            is->audio_out.buf = (uint8_t *)audio_smooth_on_audio(&is->audio_out.smooth, is->audio_out.buf, audio_size,
                                                              channels, is->audio_out.tgt.freq);
        }
        if (is->display.show_mode != SHOW_MODE_VIDEO) {
            update_sample_display(is, (int16_t *)is->audio_out.buf, audio_size);
        }
        is->audio_out.buf_size = audio_size;
    }
    is->audio_out.buf_index = 0;
}

/**
 * @brief 把播放缓冲当前位置的 len 字节按音量 / 静音设置写进 SDL 的输出
 * @param[in] is      播放状态
 * @param[out] stream SDL 输出缓冲
 * @param[in] len     字节数
 * @note 满音量且未静音时直接拷贝；否则先清零再按音量混入；buf 为 NULL 时输出静音
 */
static void mix_audio_buffer_into_stream(VideoState *is, Uint8 *stream, int len) {
    if (!is->audio_out.muted && is->audio_out.buf && is->audio_out.volume == SDL_MIX_MAXVOLUME) {
        memcpy(stream, (uint8_t *)is->audio_out.buf + is->audio_out.buf_index, len);
    } else {
        memset(stream, 0, len);
        if (!is->audio_out.muted && is->audio_out.buf) {
            SDL_MixAudioFormat(stream, (uint8_t *)is->audio_out.buf + is->audio_out.buf_index, AUDIO_S16SYS, len, is->audio_out.volume);
        }
    }
}

void sdl_audio_callback(void *opaque, Uint8 *stream, int len)
{
    VideoState *is = opaque;
    int len1;
    Uint8 *stream_start = stream;
    int len_total = len;
    int channels = is->audio_out.tgt.ch_layout.nb_channels;

    audio_callback_time = av_gettime_relative();

    while (len > 0) {
        if (is->audio_out.buf_index >= is->audio_out.buf_size) {
            refill_audio_buffer(is, channels);
        }
        len1 = is->audio_out.buf_size - is->audio_out.buf_index;
        if (len1 > len) {
            len1 = len;
        }
        mix_audio_buffer_into_stream(is, stream, len1);
        len -= len1;
        stream += len1;
        is->audio_out.buf_index += len1;
    }
    is->audio_out.write_buf_size = is->audio_out.buf_size - is->audio_out.buf_index;
    test_dump_audio(stream_start, len_total, is->audio_out.tgt.freq, channels);
    /* Let's assume the audio driver that is used by SDL has two periods. */
    if (!isnan(is->audio_out.clock)) {
        set_clock_at(&is->sync.audclk, is->audio_out.clock - (double)(2 * is->audio_out.hw_buf_size + is->audio_out.write_buf_size) / is->audio_out.tgt.bytes_per_sec, is->audio_out.clock_serial, audio_callback_time / 1000000.0);
        sync_clock_to_slave(&is->sync.extclk, &is->sync.audclk);
    }
}

/* ---------------- 打开声卡 ---------------- */

/**
 * @brief 确定要请求的声道布局：环境变量 SDL_AUDIO_CHANNELS 优先，非 native 顺序的布局换成同声道数的默认布局
 * @param[in,out] wanted_channel_layout  希望的声道布局
 * @return 希望的声道数
 */
static int normalize_wanted_channel_layout(AVChannelLayout *wanted_channel_layout) {
    const char *env;
    int wanted_nb_channels = wanted_channel_layout->nb_channels;

    env = SDL_getenv("SDL_AUDIO_CHANNELS");
    if (env) {
        wanted_nb_channels = atoi(env);
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, wanted_nb_channels);
    }
    if (wanted_channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, wanted_nb_channels);
    }
    return wanted_channel_layout->nb_channels;
}

/**
 * @brief 打开 SDL 音频设备；失败时先逐级减少声道数，再逐级降低采样率重试
 * @param[in,out] wanted_spec            请求的参数；重试时会被修改
 * @param[out]    spec                   设备实际的参数
 * @param[in,out] wanted_channel_layout  随重试的声道数更新
 * @return 0 = 成功（设备 id 写入 audio_dev）；-1 = 所有组合都失败
 */
static int open_audio_device_with_fallback(SDL_AudioSpec *wanted_spec, SDL_AudioSpec *spec,
                                           AVChannelLayout *wanted_channel_layout) {
    static const int next_nb_channels[] = {0, 0, 1, 6, 2, 6, 4, 6};
    static const int next_sample_rates[] = {0, 44100, 48000, 96000, 192000};
    int next_sample_rate_idx = FF_ARRAY_ELEMS(next_sample_rates) - 1;
    int wanted_nb_channels = wanted_spec->channels;

    while (next_sample_rate_idx && next_sample_rates[next_sample_rate_idx] >= wanted_spec->freq) {
        next_sample_rate_idx--;
    }
    while (!(audio_dev = SDL_OpenAudioDevice(NULL, 0, wanted_spec, spec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_CHANNELS_CHANGE))) {
        av_log(NULL, AV_LOG_WARNING, "SDL_OpenAudio (%d channels, %d Hz): %s\n",
               wanted_spec->channels, wanted_spec->freq, SDL_GetError());
        wanted_spec->channels = next_nb_channels[FFMIN(7, wanted_spec->channels)];
        if (!wanted_spec->channels) {
            wanted_spec->freq = next_sample_rates[next_sample_rate_idx--];
            wanted_spec->channels = wanted_nb_channels;
            if (!wanted_spec->freq) {
                av_log(NULL, AV_LOG_ERROR,
                       "No more combinations to try, audio open failed\n");
                return -1;
            }
        }
        av_channel_layout_default(wanted_channel_layout, wanted_spec->channels);
    }
    return 0;
}

/**
 * @brief 按设备实际打开的参数填写声卡输出参数
 * @param[in]  spec                   设备实际的参数
 * @param[in]  channel_layout         实际的声道布局
 * @param[out] audio_hw_params        声卡输出参数
 * @return 0 = 成功；-1 = 复制声道布局或计算缓冲大小失败
 */
static int fill_audio_hw_params(const SDL_AudioSpec *spec, const AVChannelLayout *channel_layout,
                                struct AudioParams *audio_hw_params) {
    audio_hw_params->fmt = AV_SAMPLE_FMT_S16;
    audio_hw_params->freq = spec->freq;
    if (av_channel_layout_copy(&audio_hw_params->ch_layout, channel_layout) < 0) {
        return -1;
    }
    audio_hw_params->frame_size = av_samples_get_buffer_size(NULL, audio_hw_params->ch_layout.nb_channels, 1, audio_hw_params->fmt, 1);
    audio_hw_params->bytes_per_sec = av_samples_get_buffer_size(NULL, audio_hw_params->ch_layout.nb_channels, audio_hw_params->freq, audio_hw_params->fmt, 1);
    if (audio_hw_params->bytes_per_sec <= 0 || audio_hw_params->frame_size <= 0) {
        av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size failed\n");
        return -1;
    }
    return 0;
}

int audio_open(void *opaque, AVChannelLayout *wanted_channel_layout, int wanted_sample_rate, struct AudioParams *audio_hw_params)
{
    SDL_AudioSpec wanted_spec, spec;

    wanted_spec.channels = normalize_wanted_channel_layout(wanted_channel_layout);
    wanted_spec.freq = wanted_sample_rate;
    if (wanted_spec.freq <= 0 || wanted_spec.channels <= 0) {
        av_log(NULL, AV_LOG_ERROR, "Invalid sample rate or channel count!\n");
        return -1;
    }
    wanted_spec.format = AUDIO_S16SYS;
    wanted_spec.silence = 0;
    // 低延迟模式：每秒回调 120 次，44.1k/48k 下缓冲 512 采样 ≈ 11ms（原版约 2048 采样 ≈ 46ms）
    wanted_spec.samples = FFMAX(SDL_AUDIO_MIN_BUFFER_SIZE, 2 << av_log2(wanted_spec.freq / (player_opts.live.low_latency ? 120 : SDL_AUDIO_MAX_CALLBACKS_PER_SEC)));
    wanted_spec.callback = sdl_audio_callback;
    wanted_spec.userdata = opaque;
    if (open_audio_device_with_fallback(&wanted_spec, &spec, wanted_channel_layout) < 0) {
        return -1;
    }
    if (spec.format != AUDIO_S16SYS) {
        av_log(NULL, AV_LOG_ERROR,
               "SDL advised audio format %d is not supported!\n", spec.format);
        return -1;
    }
    if (spec.channels != wanted_spec.channels) {
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, spec.channels);
        if (wanted_channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
            av_log(NULL, AV_LOG_ERROR,
                   "SDL advised channel count %d is not supported!\n", spec.channels);
            return -1;
        }
    }

    if (fill_audio_hw_params(&spec, wanted_channel_layout, audio_hw_params) < 0) {
        return -1;
    }
    return spec.size;
}
