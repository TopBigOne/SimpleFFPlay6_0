/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。原版 video_audio_display 已拆成选起点、画波形、画频谱几个 static 函数。
 */
#include "video/audio_visualizer.h"
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "ui/sdl_context.h"
#include "video/video_render.h"

/**
 * @brief 用当前绘制颜色填充一个矩形；宽或高为 0 时不画
 * @param[in] x  左上角 x
 * @param[in] y  左上角 y
 * @param[in] w  宽
 * @param[in] h  高
 */
static inline void fill_rectangle(int x, int y, int w, int h)
{
    SDL_Rect rect;
    rect.x = x;
    rect.y = y;
    rect.w = w;
    rect.h = h;
    if (w && h) {
        SDL_RenderFillRect(renderer, &rect);
    }
}

/**
 * @brief 取模，结果总在 [0, b)（C 的 % 对负数会得到负数）
 * @param[in] a  被除数
 * @param[in] b  除数，> 0
 * @return a mod b
 */
static inline int compute_mod(int a, int b)
{
    return a < 0 ? a%b + b : a%b;
}

/* ---------------- 选择要显示的采样 ---------------- */

/**
 * @brief 波形模式：在起点附近找一个过零上升沿作为起点，让波形画面稳定不左右抖
 * @param[in] s         播放状态
 * @param[in] x         初始起点（sample_array 下标）
 * @param[in] channels  声道数
 * @return 调整后的起点；没找到合适位置时返回 x
 */
static int find_waveform_trigger_index(VideoState *s, int x, int channels) {
    int i, h = INT_MIN;
    int i_start = x;

    for (i = 0; i < 1000; i += channels) {
        int idx = (SAMPLE_ARRAY_SIZE + x - i) % SAMPLE_ARRAY_SIZE;
        int a = s->vis.sample_array[idx];
        int b = s->vis.sample_array[(idx + 4 * channels) % SAMPLE_ARRAY_SIZE];
        int c = s->vis.sample_array[(idx + 5 * channels) % SAMPLE_ARRAY_SIZE];
        int d = s->vis.sample_array[(idx + 9 * channels) % SAMPLE_ARRAY_SIZE];
        int score = a - d;
        if (h < score && (b ^ c) < 0) {
            h = score;
            i_start = idx;
        }
    }
    return i_start;
}

/**
 * @brief 算出这一帧从 sample_array 的哪个位置开始画，让画面对准声卡正在播放的采样
 * @param[in,out] s         播放状态；非暂停时把结果存进 vis.last_i_start
 * @param[in]     channels  声道数
 * @param[in]     nb_freq   频谱模式下的频点数
 * @return 起点下标；暂停时沿用上一次的起点
 */
static int compute_display_start_index(VideoState *s, int channels, int nb_freq) {
    int i_start, delay, data_used;
    int64_t time_diff;

    if (s->control.paused) {
        return s->vis.last_i_start;
    }

    data_used = s->display.show_mode == SHOW_MODE_WAVES ? s->display.width : (2*nb_freq);
    delay = s->audio_out.write_buf_size;
    delay /= 2 * channels;

    /* to be more precise, we take into account the time spent since
       the last buffer computation */
    if (audio_callback_time) {
        time_diff = av_gettime_relative() - audio_callback_time;
        delay -= (time_diff * s->audio_out.tgt.freq) / 1000000;
    }

    delay += 2 * data_used;
    if (delay < data_used) {
        delay = data_used;
    }

    i_start = compute_mod(s->vis.sample_array_index - delay * channels, SAMPLE_ARRAY_SIZE);
    if (s->display.show_mode == SHOW_MODE_WAVES) {
        i_start = find_waveform_trigger_index(s, i_start, channels);
    }

    s->vis.last_i_start = i_start;
    return i_start;
}

/* ---------------- 波形 ---------------- */

/**
 * @brief 画波形：每个声道占一条横带，白色波形，蓝色分隔线
 * @param[in] s         播放状态
 * @param[in] i_start   起点（sample_array 下标）
 * @param[in] channels  声道数
 */
static void draw_waveform(VideoState *s, int i_start, int channels) {
    int i, x, y, y1, ys, ch, h, h2;

    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);

    /* total height for one channel */
    h = s->display.height / channels;
    /* graph height / 2 */
    h2 = (h * 9) / 20;
    for (ch = 0; ch < channels; ch++) {
        i = i_start + ch;
        y1 = s->display.ytop + ch * h + (h / 2); /* position of center line */
        for (x = 0; x < s->display.width; x++) {
            y = (s->vis.sample_array[i] * h2) >> 15;
            if (y < 0) {
                y = -y;
                ys = y1 - y;
            } else {
                ys = y1;
            }
            fill_rectangle(s->display.xleft + x, ys, 1, y);
            i += channels;
            if (i >= SAMPLE_ARRAY_SIZE) {
                i -= SAMPLE_ARRAY_SIZE;
            }
        }
    }

    SDL_SetRenderDrawColor(renderer, 0, 0, 255, 255);

    for (ch = 1; ch < channels; ch++) {
        y = s->display.ytop + ch * h;
        fill_rectangle(s->display.xleft, y, s->display.width, 1);
    }
}

/* ---------------- 频谱 ---------------- */

/**
 * @brief 按需（重新）创建 RDFT 上下文和输入缓冲
 * @param[in,out] s          播放状态
 * @param[in]     rdft_bits  RDFT 长度的 log2
 * @param[in]     nb_freq    频点数
 * @return 1 = 可用；0 = 分配失败
 * @note 窗口高度变化导致 rdft_bits 变化时才重建
 */
static int ensure_rdft_context(VideoState *s, int rdft_bits, int nb_freq) {
    if (rdft_bits != s->vis.rdft_bits) {
        av_rdft_end(s->vis.rdft);
        av_free(s->vis.rdft_data);
        s->vis.rdft = av_rdft_init(rdft_bits, DFT_R2C);
        s->vis.rdft_bits = rdft_bits;
        s->vis.rdft_data = av_malloc_array(nb_freq, 4 *sizeof(*s->vis.rdft_data));
    }
    return s->vis.rdft && s->vis.rdft_data;
}

/**
 * @brief 对一个声道的 2*nb_freq 个采样加窗后做 RDFT
 * @param[in]  s         播放状态
 * @param[out] data      RDFT 输入 / 输出缓冲（2*nb_freq 个）
 * @param[in]  i_start   起点（sample_array 下标）
 * @param[in]  ch        声道序号
 * @param[in]  channels  声道数
 * @param[in]  nb_freq   频点数
 */
static void compute_channel_spectrum(VideoState *s, FFTSample *data, int i_start, int ch, int channels, int nb_freq) {
    int i = i_start + ch;
    int x;

    for (x = 0; x < 2 * nb_freq; x++) {
        double w = (x-nb_freq) * (1.0 / nb_freq);
        data[x] = s->vis.sample_array[i] * (1.0 - w * w);
        i += channels;
        if (i >= SAMPLE_ARRAY_SIZE) {
            i -= SAMPLE_ARRAY_SIZE;
        }
    }
    av_rdft_calc(s->vis.rdft, data);
}

/**
 * @brief 把频谱画成纹理里的一列（第 vis.xpos 列），低频在下
 * @param[in,out] s                    播放状态
 * @param[in]     data                 各声道 RDFT 结果
 * @param[in]     nb_display_channels  参与显示的声道数（1 或 2）
 * @param[in]     nb_freq              频点数
 * @note 亮度 = 幅度开方；单声道时红绿相同，双声道时红 = 左、绿 = 右
 */
static void paint_spectrum_column(VideoState *s, FFTSample *data[2], int nb_display_channels, int nb_freq) {
    SDL_Rect rect = {.x = s->vis.xpos, .y = 0, .w = 1, .h = s->display.height};
    uint32_t *pixels;
    int pitch, y;

    /* Least efficient way to do this, we should of course
     * directly access it but it is more than fast enough. */
    if (!SDL_LockTexture(s->vis.texture, &rect, (void **)&pixels, &pitch)) {
        pitch >>= 2;
        pixels += pitch * s->display.height;
        for (y = 0; y < s->display.height; y++) {
            double w = 1 / sqrt(nb_freq);
            int a = sqrt(w * sqrt(data[0][2 * y + 0] * data[0][2 * y + 0] + data[0][2 * y + 1] * data[0][2 * y + 1]));
            int b = (nb_display_channels == 2 ) ? sqrt(w * hypot(data[1][2 * y + 0], data[1][2 * y + 1]))
                                                : a;
            a = FFMIN(a, 255);
            b = FFMIN(b, 255);
            pixels -= pitch;
            *pixels = (a << 16) + (b << 8) + ((a+b) >> 1);
        }
        SDL_UnlockTexture(s->vis.texture);
    }
}

/**
 * @brief 画频谱：每次刷新在纹理上画一列，从左往右滚动
 * @param[in,out] s          播放状态；RDFT 分配失败时把显示模式改成波形
 * @param[in]     i_start    起点（sample_array 下标）
 * @param[in]     channels   声道数
 * @param[in]     rdft_bits  RDFT 长度的 log2
 * @param[in]     nb_freq    频点数
 */
static void draw_spectrum(VideoState *s, int i_start, int channels, int rdft_bits, int nb_freq) {
    int ch;
    int nb_display_channels = FFMIN(channels, 2);

    if (realloc_texture(&s->vis.texture, SDL_PIXELFORMAT_ARGB8888, s->display.width, s->display.height, SDL_BLENDMODE_NONE, 1) < 0) {
        return;
    }

    if (s->vis.xpos >= s->display.width) {
        s->vis.xpos = 0;
    }
    if (!ensure_rdft_context(s, rdft_bits, nb_freq)) {
        av_log(NULL, AV_LOG_ERROR, "Failed to allocate buffers for RDFT, switching to waves display\n");
        s->display.show_mode = SHOW_MODE_WAVES;
    } else {
        FFTSample *data[2];
        for (ch = 0; ch < nb_display_channels; ch++) {
            data[ch] = s->vis.rdft_data + 2 * nb_freq * ch;
            compute_channel_spectrum(s, data[ch], i_start, ch, channels, nb_freq);
        }
        paint_spectrum_column(s, data, nb_display_channels, nb_freq);
        SDL_RenderCopy(renderer, s->vis.texture, NULL, NULL);
    }
    if (!s->control.paused) {
        s->vis.xpos++;
    }
}

/* ---------------- 对外入口 ---------------- */

void video_audio_display(VideoState *s)
{
    int i_start, channels, rdft_bits, nb_freq;

    for (rdft_bits = 1; (1 << rdft_bits) < 2 * s->display.height; rdft_bits++) {
        ;
    }
    nb_freq = 1 << (rdft_bits - 1);

    /* compute display index : center on currently output samples */
    channels = s->audio_out.tgt.ch_layout.nb_channels;
    i_start = compute_display_start_index(s, channels, nb_freq);

    if (s->display.show_mode == SHOW_MODE_WAVES) {
        draw_waveform(s, i_start, channels);
    } else {
        draw_spectrum(s, i_start, channels, rdft_bits, nb_freq);
    }
}

/* copy samples for viewing in editor window */
void update_sample_display(VideoState *is, short *samples, int samples_size)
{
    int size, len;

    size = samples_size / sizeof(short);
    while (size > 0) {
        len = SAMPLE_ARRAY_SIZE - is->vis.sample_array_index;
        if (len > size) {
            len = size;
        }
        memcpy(is->vis.sample_array + is->vis.sample_array_index, samples, len * sizeof(short));
        samples += len;
        is->vis.sample_array_index += len;
        if (is->vis.sample_array_index >= SAMPLE_ARRAY_SIZE) {
            is->vis.sample_array_index = 0;
        }
        size -= len;
    }
}
