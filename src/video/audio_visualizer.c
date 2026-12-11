/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static 和 #include。
 */
#include "video/audio_visualizer.h"
#include "audio/audio_output.h"
#include "common/player_options.h"
#include "ui/sdl_context.h"
#include "video/video_render.h"

static inline void fill_rectangle(int x, int y, int w, int h)
{
    SDL_Rect rect;
    rect.x = x;
    rect.y = y;
    rect.w = w;
    rect.h = h;
    if (w && h)
        SDL_RenderFillRect(renderer, &rect);
}

static inline int compute_mod(int a, int b)
{
    return a < 0 ? a%b + b : a%b;
}

void video_audio_display(VideoState *s)
{
    int i, i_start, x, y1, y, ys, delay, n, nb_display_channels;
    int ch, channels, h, h2;
    int64_t time_diff;
    int rdft_bits, nb_freq;

    for (rdft_bits = 1; (1 << rdft_bits) < 2 * s->display.height; rdft_bits++)
        ;
    nb_freq = 1 << (rdft_bits - 1);

    /* compute display index : center on currently output samples */
    channels = s->audio_out.tgt.ch_layout.nb_channels;
    nb_display_channels = channels;
    if (!s->control.paused) {
        int data_used= s->display.show_mode == SHOW_MODE_WAVES ? s->display.width : (2*nb_freq);
        n = 2 * channels;
        delay = s->audio_out.write_buf_size;
        delay /= n;

        /* to be more precise, we take into account the time spent since
           the last buffer computation */
        if (audio_callback_time) {
            time_diff = av_gettime_relative() - audio_callback_time;
            delay -= (time_diff * s->audio_out.tgt.freq) / 1000000;
        }

        delay += 2 * data_used;
        if (delay < data_used)
            delay = data_used;

        i_start= x = compute_mod(s->vis.sample_array_index - delay * channels, SAMPLE_ARRAY_SIZE);
        if (s->display.show_mode == SHOW_MODE_WAVES) {
            h = INT_MIN;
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
        }

        s->vis.last_i_start = i_start;
    } else {
        i_start = s->vis.last_i_start;
    }

    if (s->display.show_mode == SHOW_MODE_WAVES) {
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);

        /* total height for one channel */
        h = s->display.height / nb_display_channels;
        /* graph height / 2 */
        h2 = (h * 9) / 20;
        for (ch = 0; ch < nb_display_channels; ch++) {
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
                if (i >= SAMPLE_ARRAY_SIZE)
                    i -= SAMPLE_ARRAY_SIZE;
            }
        }

        SDL_SetRenderDrawColor(renderer, 0, 0, 255, 255);

        for (ch = 1; ch < nb_display_channels; ch++) {
            y = s->display.ytop + ch * h;
            fill_rectangle(s->display.xleft, y, s->display.width, 1);
        }
    } else {
        if (realloc_texture(&s->vis.texture, SDL_PIXELFORMAT_ARGB8888, s->display.width, s->display.height, SDL_BLENDMODE_NONE, 1) < 0)
            return;

        if (s->vis.xpos >= s->display.width)
            s->vis.xpos = 0;
        nb_display_channels= FFMIN(nb_display_channels, 2);
        if (rdft_bits != s->vis.rdft_bits) {
            av_rdft_end(s->vis.rdft);
            av_free(s->vis.rdft_data);
            s->vis.rdft = av_rdft_init(rdft_bits, DFT_R2C);
            s->vis.rdft_bits = rdft_bits;
            s->vis.rdft_data = av_malloc_array(nb_freq, 4 *sizeof(*s->vis.rdft_data));
        }
        if (!s->vis.rdft || !s->vis.rdft_data){
            av_log(NULL, AV_LOG_ERROR, "Failed to allocate buffers for RDFT, switching to waves display\n");
            s->display.show_mode = SHOW_MODE_WAVES;
        } else {
            FFTSample *data[2];
            SDL_Rect rect = {.x = s->vis.xpos, .y = 0, .w = 1, .h = s->display.height};
            uint32_t *pixels;
            int pitch;
            for (ch = 0; ch < nb_display_channels; ch++) {
                data[ch] = s->vis.rdft_data + 2 * nb_freq * ch;
                i = i_start + ch;
                for (x = 0; x < 2 * nb_freq; x++) {
                    double w = (x-nb_freq) * (1.0 / nb_freq);
                    data[ch][x] = s->vis.sample_array[i] * (1.0 - w * w);
                    i += channels;
                    if (i >= SAMPLE_ARRAY_SIZE)
                        i -= SAMPLE_ARRAY_SIZE;
                }
                av_rdft_calc(s->vis.rdft, data[ch]);
            }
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
            SDL_RenderCopy(renderer, s->vis.texture, NULL, NULL);
        }
        if (!s->control.paused)
            s->vis.xpos++;
    }
}

/* copy samples for viewing in editor window */
void update_sample_display(VideoState *is, short *samples, int samples_size)
{
    int size, len;

    size = samples_size / sizeof(short);
    while (size > 0) {
        len = SAMPLE_ARRAY_SIZE - is->vis.sample_array_index;
        if (len > size)
            len = size;
        memcpy(is->vis.sample_array + is->vis.sample_array_index, samples, len * sizeof(short));
        samples += len;
        is->vis.sample_array_index += len;
        if (is->vis.sample_array_index >= SAMPLE_ARRAY_SIZE)
            is->vis.sample_array_index = 0;
        size -= len;
    }
}
