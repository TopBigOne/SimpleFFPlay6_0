/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。video_image_display 已拆成字幕上传、绘制几个 static 函数。
 */
#include "video/video_render.h"
#include "common/player_options.h"
#include "ui/hud.h"
#include "ui/sdl_context.h"
#include "video/audio_visualizer.h"
#include "video/sdl_texture_format.h"

int realloc_texture(SDL_Texture **texture, Uint32 new_format, int new_width, int new_height, SDL_BlendMode blendmode, int init_texture)
{
    Uint32 format;
    int access, w, h;
    if (!*texture || SDL_QueryTexture(*texture, &format, &access, &w, &h) < 0 || new_width != w || new_height != h || new_format != format) {
        void *pixels;
        int pitch;
        if (*texture) {
            SDL_DestroyTexture(*texture);
        }
        if (!(*texture = SDL_CreateTexture(renderer, new_format, SDL_TEXTUREACCESS_STREAMING, new_width, new_height))) {
            return -1;
        }
        if (SDL_SetTextureBlendMode(*texture, blendmode) < 0) {
            return -1;
        }
        if (init_texture) {
            if (SDL_LockTexture(*texture, NULL, &pixels, &pitch) < 0) {
                return -1;
            }
            memset(pixels, 0, pitch * new_height);
            SDL_UnlockTexture(*texture);
        }
        av_log(NULL, AV_LOG_VERBOSE, "Created %dx%d texture with %s.\n", new_width, new_height, SDL_GetPixelFormatName(new_format));
    }
    return 0;
}

void calculate_display_rect(SDL_Rect *rect,
                                   int scr_xleft, int scr_ytop, int scr_width, int scr_height,
                                   int pic_width, int pic_height, AVRational pic_sar)
{
    AVRational aspect_ratio = pic_sar;
    int64_t width, height, x, y;

    if (av_cmp_q(aspect_ratio, av_make_q(0, 1)) <= 0) {
        aspect_ratio = av_make_q(1, 1);
    }

    aspect_ratio = av_mul_q(aspect_ratio, av_make_q(pic_width, pic_height));

    /* XXX: we suppose the screen has a 1.0 pixel ratio */
    height = scr_height;
    width = av_rescale(height, aspect_ratio.num, aspect_ratio.den) & ~1;
    if (width > scr_width) {
        width = scr_width;
        height = av_rescale(width, aspect_ratio.den, aspect_ratio.num) & ~1;
    }
    x = (scr_width - width) / 2;
    y = (scr_height - height) / 2;
    rect->x = scr_xleft + x;
    rect->y = scr_ytop  + y;
    rect->w = FFMAX((int)width,  1);
    rect->h = FFMAX((int)height, 1);
}

static void get_sdl_pix_fmt_and_blendmode(int format, Uint32 *sdl_pix_fmt, SDL_BlendMode *sdl_blendmode)
{
    int i;
    *sdl_blendmode = SDL_BLENDMODE_NONE;
    *sdl_pix_fmt = SDL_PIXELFORMAT_UNKNOWN;
    if (format == AV_PIX_FMT_RGB32   ||
        format == AV_PIX_FMT_RGB32_1 ||
        format == AV_PIX_FMT_BGR32   ||
        format == AV_PIX_FMT_BGR32_1) {
        *sdl_blendmode = SDL_BLENDMODE_BLEND;
    }
    for (i = 0; i < FF_ARRAY_ELEMS(sdl_texture_format_map) - 1; i++) {
        if (format == sdl_texture_format_map[i].format) {
            *sdl_pix_fmt = sdl_texture_format_map[i].texture_fmt;
            return;
        }
    }
}

static int upload_texture(SDL_Texture **tex, AVFrame *frame, struct SwsContext **img_convert_ctx) {
    int ret = 0;
    Uint32 sdl_pix_fmt;
    SDL_BlendMode sdl_blendmode;
    get_sdl_pix_fmt_and_blendmode(frame->format, &sdl_pix_fmt, &sdl_blendmode);
    if (realloc_texture(tex, sdl_pix_fmt == SDL_PIXELFORMAT_UNKNOWN ? SDL_PIXELFORMAT_ARGB8888 : sdl_pix_fmt, frame->width, frame->height, sdl_blendmode, 0) < 0) {
        return -1;
    }
    switch (sdl_pix_fmt) {
        case SDL_PIXELFORMAT_UNKNOWN:
            /* This should only happen if we are not using avfilter... */
            *img_convert_ctx = sws_getCachedContext(*img_convert_ctx,
                frame->width, frame->height, frame->format, frame->width, frame->height,
                AV_PIX_FMT_BGRA, player_opts.display.sws_flags, NULL, NULL, NULL);
            if (*img_convert_ctx != NULL) {
                uint8_t *pixels[4];
                int pitch[4];
                if (!SDL_LockTexture(*tex, NULL, (void **)pixels, pitch)) {
                    sws_scale(*img_convert_ctx, (const uint8_t * const *)frame->data, frame->linesize,
                              0, frame->height, pixels, pitch);
                    SDL_UnlockTexture(*tex);
                }
            } else {
                av_log(NULL, AV_LOG_FATAL, "Cannot initialize the conversion context\n");
                ret = -1;
            }
            break;
        case SDL_PIXELFORMAT_IYUV:
            if (frame->linesize[0] > 0 && frame->linesize[1] > 0 && frame->linesize[2] > 0) {
                ret = SDL_UpdateYUVTexture(*tex, NULL, frame->data[0], frame->linesize[0],
                                                       frame->data[1], frame->linesize[1],
                                                       frame->data[2], frame->linesize[2]);
            } else if (frame->linesize[0] < 0 && frame->linesize[1] < 0 && frame->linesize[2] < 0) {
                ret = SDL_UpdateYUVTexture(*tex, NULL, frame->data[0] + frame->linesize[0] * (frame->height                    - 1), -frame->linesize[0],
                                                       frame->data[1] + frame->linesize[1] * (AV_CEIL_RSHIFT(frame->height, 1) - 1), -frame->linesize[1],
                                                       frame->data[2] + frame->linesize[2] * (AV_CEIL_RSHIFT(frame->height, 1) - 1), -frame->linesize[2]);
            } else {
                av_log(NULL, AV_LOG_ERROR, "Mixed negative and positive linesizes are not supported.\n");
                return -1;
            }
            break;
        default:
            if (frame->linesize[0] < 0) {
                ret = SDL_UpdateTexture(*tex, NULL, frame->data[0] + frame->linesize[0] * (frame->height - 1), -frame->linesize[0]);
            } else {
                ret = SDL_UpdateTexture(*tex, NULL, frame->data[0], frame->linesize[0]);
            }
            break;
    }
    return ret;
}

void set_sdl_yuv_conversion_mode(AVFrame *frame)
{
#if SDL_VERSION_ATLEAST(2,0,8)
    SDL_YUV_CONVERSION_MODE mode = SDL_YUV_CONVERSION_AUTOMATIC;
    if (frame && (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUYV422 || frame->format == AV_PIX_FMT_UYVY422)) {
        if (frame->color_range == AVCOL_RANGE_JPEG) {
            mode = SDL_YUV_CONVERSION_JPEG;
        } else if (frame->colorspace == AVCOL_SPC_BT709) {
            mode = SDL_YUV_CONVERSION_BT709;
        } else if (frame->colorspace == AVCOL_SPC_BT470BG || frame->colorspace == AVCOL_SPC_SMPTE170M) {
            mode = SDL_YUV_CONVERSION_BT601;
        }
    }
    SDL_SetYUVConversionMode(mode); /* FIXME: no support for linear transfer */
#endif
}

/* ---------------- 显示一帧：字幕上传、视频上传、绘制 ---------------- */

/**
 * @brief 把字幕的各个矩形（PAL8）转成 BGRA 写进字幕纹理
 * @param[in,out] is  播放状态；按需重建字幕纹理和转换上下文
 * @param[in,out] sp  要上传的字幕帧；没有尺寸时用视频帧的尺寸，矩形裁剪到画面内
 * @param[in]     vp  当前视频帧
 * @return 0 = 成功；-1 = 创建纹理或转换上下文失败
 */
static int upload_subtitle_to_texture(VideoState *is, Frame *sp, Frame *vp) {
    uint8_t* pixels[4];
    int pitch[4];
    int i;

    if (!sp->width || !sp->height) {
        sp->width = vp->width;
        sp->height = vp->height;
    }
    if (realloc_texture(&is->display.subtitle_texture, SDL_PIXELFORMAT_ARGB8888, sp->width, sp->height, SDL_BLENDMODE_BLEND, 1) < 0) {
        return -1;
    }

    for (i = 0; i < sp->sub.num_rects; i++) {
        AVSubtitleRect *sub_rect = sp->sub.rects[i];

        sub_rect->x = av_clip(sub_rect->x, 0, sp->width );
        sub_rect->y = av_clip(sub_rect->y, 0, sp->height);
        sub_rect->w = av_clip(sub_rect->w, 0, sp->width  - sub_rect->x);
        sub_rect->h = av_clip(sub_rect->h, 0, sp->height - sub_rect->y);

        is->display.sub_convert_ctx = sws_getCachedContext(is->display.sub_convert_ctx,
            sub_rect->w, sub_rect->h, AV_PIX_FMT_PAL8,
            sub_rect->w, sub_rect->h, AV_PIX_FMT_BGRA,
            0, NULL, NULL, NULL);
        if (!is->display.sub_convert_ctx) {
            av_log(NULL, AV_LOG_FATAL, "Cannot initialize the conversion context\n");
            return -1;
        }
        if (!SDL_LockTexture(is->display.subtitle_texture, (SDL_Rect *)sub_rect, (void **)pixels, pitch)) {
            sws_scale(is->display.sub_convert_ctx, (const uint8_t * const *)sub_rect->data, sub_rect->linesize,
                      0, sub_rect->h, pixels, pitch);
            SDL_UnlockTexture(is->display.subtitle_texture);
        }
    }
    sp->uploaded = 1;
    return 0;
}

/**
 * @brief 找出和当前视频帧一起显示的字幕，还没上传的先上传到纹理
 * @param[in,out] is      播放状态
 * @param[in]     vp      当前视频帧
 * @param[out]    out_sp  要显示的字幕帧；没有字幕或还没到字幕开始时刻时为 NULL
 * @return 0 = 成功；-1 = 上传字幕失败，这一轮不画
 */
static int select_subtitle_for_frame(VideoState *is, Frame *vp, Frame **out_sp) {
    Frame *sp;

    *out_sp = NULL;
    if (!is->subtitle_track.st || frame_queue_nb_remaining(&is->subtitle_track.frameq) == 0) {
        return 0;
    }
    sp = frame_queue_peek(&is->subtitle_track.frameq);
    // 写成 !(>=) 而不是 <：pts 为 NAN 时也不显示字幕，和原版一致
    if (!(vp->pts >= sp->pts + ((float) sp->sub.start_display_time / 1000))) {
        return 0;
    }
    if (!sp->uploaded && upload_subtitle_to_texture(is, sp, vp) < 0) {
        return -1;
    }
    *out_sp = sp;
    return 0;
}

/**
 * @brief 把字幕纹理按视频画面的缩放比例叠加到画面上
 * @param[in] is    播放状态
 * @param[in] sp    要显示的字幕帧
 * @param[in] rect  视频画面在窗口中的位置和大小
 */
static void render_subtitle_over_video(VideoState *is, Frame *sp, const SDL_Rect *rect) {
#if USE_ONEPASS_SUBTITLE_RENDER
    SDL_RenderCopy(renderer, is->display.subtitle_texture, NULL, rect);
#else
    int i;
    double xratio = (double)rect->w / (double)sp->width;
    double yratio = (double)rect->h / (double)sp->height;
    for (i = 0; i < sp->sub.num_rects; i++) {
        SDL_Rect *sub_rect = (SDL_Rect*)sp->sub.rects[i];
        SDL_Rect target = {.x = rect->x + sub_rect->x * xratio,
                           .y = rect->y + sub_rect->y * yratio,
                           .w = sub_rect->w * xratio,
                           .h = sub_rect->h * yratio};
        SDL_RenderCopy(renderer, is->display.subtitle_texture, sub_rect, &target);
    }
#endif
}

void video_image_display(VideoState *is)
{
    Frame *vp;
    Frame *sp = NULL;
    SDL_Rect rect;

    vp = frame_queue_peek_last(&is->video_track.frameq);
    if (select_subtitle_for_frame(is, vp, &sp) < 0) {
        return;
    }

    calculate_display_rect(&rect, is->display.xleft, is->display.ytop, is->display.width, is->display.height, vp->width, vp->height, vp->sar);
    set_sdl_yuv_conversion_mode(vp->frame);

    if (!vp->uploaded) {
        if (upload_texture(&is->display.video_texture, vp->frame, &is->display.img_convert_ctx) < 0) {
            set_sdl_yuv_conversion_mode(NULL);
            return;
        }
        vp->uploaded = 1;
        vp->flip_v = vp->frame->linesize[0] < 0;
    }

    SDL_RenderCopyEx(renderer, is->display.video_texture, NULL, &rect, 0, NULL, vp->flip_v ? SDL_FLIP_VERTICAL : 0);
    set_sdl_yuv_conversion_mode(NULL);
    if (sp) {
        render_subtitle_over_video(is, sp, &rect);
    }
}

void set_default_window_size(int width, int height, AVRational sar)
{
    SDL_Rect rect;
    int max_width  = player_opts.display.screen_width  ? player_opts.display.screen_width  : INT_MAX;
    int max_height = player_opts.display.screen_height ? player_opts.display.screen_height : INT_MAX;
    if (max_width == INT_MAX && max_height == INT_MAX) {
        SDL_Rect usable_bounds;
        max_height = height;
        // 没指定 -x/-y 时按视频原始尺寸开窗；4K 等大视频会超出屏幕，导致右上角 HUD 看不到，
        // 所以把窗口限制在主显示器可用区域内（保持宽高比）。
        if (SDL_GetDisplayUsableBounds(0, &usable_bounds) == 0) {
            max_width  = FFMIN(width, usable_bounds.w);
            max_height = FFMIN(height, usable_bounds.h);
        }
    }
    calculate_display_rect(&rect, 0, 0, max_width, max_height, width, height, sar);
    player_opts.display.default_width  = rect.w;
    player_opts.display.default_height = rect.h;
}

int video_open(VideoState *is)
{
    int w,h;

    w = player_opts.display.screen_width ? player_opts.display.screen_width : player_opts.display.default_width;
    h = player_opts.display.screen_height ? player_opts.display.screen_height : player_opts.display.default_height;

    if (!player_opts.display.window_title) {
        player_opts.display.window_title = player_opts.input.filename;
    }
    SDL_SetWindowTitle(window, player_opts.display.window_title);

    SDL_SetWindowSize(window, w, h);
    SDL_SetWindowPosition(window, player_opts.display.screen_left, player_opts.display.screen_top);
    if (is_full_screen) {
        SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
    }
    SDL_ShowWindow(window);

    is->display.width  = w;
    is->display.height = h;

    return 0;
}

/**
 * @brief 让渲染坐标继续使用窗口逻辑点：HiDPI 下渲染输出是物理像素，按 物理/逻辑 比例设置缩放
 */
static void apply_logical_render_scale(void)
{
    int window_w, window_h, output_w, output_h;

    SDL_GetWindowSize(window, &window_w, &window_h);
    if (window_w <= 0 || window_h <= 0 || SDL_GetRendererOutputSize(renderer, &output_w, &output_h) != 0) {
        return;
    }
    SDL_RenderSetScale(renderer, (float)output_w / window_w, (float)output_h / window_h);
}

/* display the current picture, if any */
void video_display(VideoState *is)
{
    if (!is->display.width) {
        video_open(is);
    }

    apply_logical_render_scale();
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (is->audio_track.st && is->display.show_mode != SHOW_MODE_VIDEO) {
        video_audio_display(is);
    } else if (is->video_track.st) {
        video_image_display(is);
    }
    hud_render(is);   // HUD 叠在视频和字幕之上
    SDL_RenderPresent(renderer);
}
