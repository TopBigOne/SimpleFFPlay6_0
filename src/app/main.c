/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。main 已拆成参数检查、SDL 初始化、创建窗口几个 static 函数。
 */
#include "app/ffplay_options.h"
#include "common/player_options.h"
#include "demux/stream.h"
#include "ui/event_loop.h"
#include "ui/sdl_context.h"

const char program_name[] = "ffplay";
const int program_birth_year = 2003;

/* ---------------- 启动步骤 ---------------- */

/**
 * @brief 命令行没有给输入文件时打印用法并 exit(1)
 */
static void exit_if_no_input_file(void) {
    if (player_opts.input.filename) {
        return;
    }
    show_usage();
    av_log(NULL, AV_LOG_FATAL, "An input file must be specified\n");
    av_log(NULL, AV_LOG_FATAL,
           "Use -h to get full help or, even better, run 'man %s'\n", program_name);
    exit(1);
}

/**
 * @brief 按 -an / -nodisp 初始化 SDL 的视频、音频、定时器子系统，失败时 exit(1)
 * @note -nodisp 同时关闭视频流（没有窗口就不解码视频）
 */
static void init_sdl_subsystems(void) {
    int flags;

    if (player_opts.display.display_disable) {
        player_opts.streams.video_disable = 1;
    }
    flags = SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER;
    if (player_opts.streams.audio_disable) {
        flags &= ~SDL_INIT_AUDIO;
    } else {
        /* Try to work around an occasional ALSA buffer underflow issue when the
         * period size is NPOT due to ALSA resampling by forcing the buffer size. */
        if (!SDL_getenv("SDL_AUDIO_ALSA_SET_BUFFER_SIZE")) {
            SDL_setenv("SDL_AUDIO_ALSA_SET_BUFFER_SIZE","1", 1);
        }
    }
    if (player_opts.display.display_disable) {
        flags &= ~SDL_INIT_VIDEO;
    }
    if (SDL_Init (flags)) {
        av_log(NULL, AV_LOG_FATAL, "Could not initialize SDL - %s\n", SDL_GetError());
        av_log(NULL, AV_LOG_FATAL, "(Did you set the DISPLAY variable?)\n");
        exit(1);
    }

    SDL_EventState(SDL_SYSWMEVENT, SDL_IGNORE);
    SDL_EventState(SDL_USEREVENT, SDL_IGNORE);
}

/**
 * @brief 按 -alwaysontop / -noborder 算出 SDL 窗口标志
 * @return SDL_WindowFlags 的组合；窗口先隐藏，拿到视频尺寸后再显示
 */
static int get_window_flags_from_options(void) {
    // ALLOW_HIGHDPI：Retina 屏上按物理像素出图，HUD 文字才清晰；布局仍按逻辑点算（见 video_display 的 SDL_RenderSetScale）
    int flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI;

    if (player_opts.display.alwaysontop) {
#if SDL_VERSION_ATLEAST(2,0,5)
        flags |= SDL_WINDOW_ALWAYS_ON_TOP;
#else
        av_log(NULL, AV_LOG_WARNING, "Your SDL version doesn't support SDL_WINDOW_ALWAYS_ON_TOP. Feature will be inactive.\n");
#endif
    }
    if (player_opts.display.borderless) {
        flags |= SDL_WINDOW_BORDERLESS;
    } else {
        flags |= SDL_WINDOW_RESIZABLE;
    }
    return flags;
}

/**
 * @brief 创建窗口和渲染器（优先硬件加速 + 垂直同步，失败退回软件渲染），失败时 do_exit
 * @note 结果写进 ui/sdl_context.h 的 window、renderer、renderer_info
 */
static void create_window_and_renderer(void) {
#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
    window = SDL_CreateWindow(program_name, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, player_opts.display.default_width, player_opts.display.default_height, get_window_flags_from_options());
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    if (window) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!renderer) {
            av_log(NULL, AV_LOG_WARNING, "Failed to initialize a hardware accelerated renderer: %s\n", SDL_GetError());
            renderer = SDL_CreateRenderer(window, -1, 0);
        }
        if (renderer) {
            if (!SDL_GetRendererInfo(renderer, &renderer_info)) {
                av_log(NULL, AV_LOG_VERBOSE, "Initialized %s renderer.\n", renderer_info.name);
            }
        }
    }
    if (!window || !renderer || !renderer_info.num_texture_formats) {
        av_log(NULL, AV_LOG_FATAL, "Failed to create window or renderer: %s", SDL_GetError());
        do_exit(NULL);
    }
}

/* ---------------- 入口 ---------------- */

int main(int argc, char **argv)
{
    VideoState *is;

    init_dynload();

    av_log_set_flags(AV_LOG_SKIP_REPEATED);
    parse_loglevel(argc, argv, options);

    /* register all codecs, demux and protocols */
#if CONFIG_AVDEVICE
    avdevice_register_all();
#endif
    avformat_network_init();

    signal(SIGINT , sigterm_handler); /* Interrupt (ANSI).    */
    signal(SIGTERM, sigterm_handler); /* Termination (ANSI).  */

    show_banner(argc, argv, options);

    parse_options(NULL, argc, argv, options, opt_input_file);
    exit_if_no_input_file();

    init_sdl_subsystems();
    if (!player_opts.display.display_disable) {
        create_window_and_renderer();
    }

    // 核心操作
    is = stream_open(player_opts.input.filename, player_opts.input.forced_format);
    if (!is) {
        av_log(NULL, AV_LOG_FATAL, "Failed to initialize VideoState!\n");
        do_exit(NULL);
    }

    event_loop(is);   // 永不返回，退出走 do_exit

    return 0;
}
