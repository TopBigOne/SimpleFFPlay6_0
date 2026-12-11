/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static、#include，并给控制语句补上 {}。
 */
#include "app/ffplay_options.h"
#include "common/player_options.h"
#include "ui/sdl_context.h"

#if CONFIG_AVFILTER
static int opt_add_vfilter(void *optctx, const char *opt, const char *arg)
{
    GROW_ARRAY(player_opts.filter.vfilters_list, player_opts.filter.nb_vfilters);
    player_opts.filter.vfilters_list[player_opts.filter.nb_vfilters - 1] = arg;
    return 0;
}
#endif

static int opt_width(void *optctx, const char *opt, const char *arg)
{
    player_opts.display.screen_width = parse_number_or_die(opt, arg, OPT_INT64, 1, INT_MAX);
    return 0;
}

static int opt_height(void *optctx, const char *opt, const char *arg)
{
    player_opts.display.screen_height = parse_number_or_die(opt, arg, OPT_INT64, 1, INT_MAX);
    return 0;
}

static int opt_format(void *optctx, const char *opt, const char *arg)
{
    player_opts.input.forced_format = av_find_input_format(arg);
    if (!player_opts.input.forced_format) {
        av_log(NULL, AV_LOG_FATAL, "Unknown input format: %s\n", arg);
        return AVERROR(EINVAL);
    }
    return 0;
}

static int opt_sync(void *optctx, const char *opt, const char *arg)
{
    if (!strcmp(arg, "audio")) {
        player_opts.playback.av_sync_type = AV_SYNC_AUDIO_MASTER;
    } else if (!strcmp(arg, "video")) {
        player_opts.playback.av_sync_type = AV_SYNC_VIDEO_MASTER;
    } else if (!strcmp(arg, "ext")) {
        player_opts.playback.av_sync_type = AV_SYNC_EXTERNAL_CLOCK;
    } else {
        av_log(NULL, AV_LOG_ERROR, "Unknown value for %s: %s\n", opt, arg);
        exit(1);
    }
    return 0;
}

static int opt_seek(void *optctx, const char *opt, const char *arg)
{
    player_opts.playback.start_time = parse_time_or_die(opt, arg, 1);
    return 0;
}

static int opt_duration(void *optctx, const char *opt, const char *arg)
{
    player_opts.playback.duration = parse_time_or_die(opt, arg, 1);
    return 0;
}

static int opt_show_mode(void *optctx, const char *opt, const char *arg)
{
    player_opts.display.show_mode = !strcmp(arg, "video") ? SHOW_MODE_VIDEO :
                !strcmp(arg, "waves") ? SHOW_MODE_WAVES :
                !strcmp(arg, "rdft" ) ? SHOW_MODE_RDFT  :
                parse_number_or_die(opt, arg, OPT_INT, 0, SHOW_MODE_NB-1);
    return 0;
}

void opt_input_file(void *optctx, const char *filename)
{
    if (player_opts.input.filename) {
        av_log(NULL, AV_LOG_FATAL,
               "Argument '%s' provided as input filename, but '%s' was already specified.\n",
                filename, player_opts.input.filename);
        exit(1);
    }
    if (!strcmp(filename, "-")) {
        filename = "fd:";
    }
    player_opts.input.filename = filename;
}

static int opt_codec(void *optctx, const char *opt, const char *arg)
{
   const char *spec = strchr(opt, ':');
   if (!spec) {
       av_log(NULL, AV_LOG_ERROR,
              "No media specifier was specified in '%s' in option '%s'\n",
               arg, opt);
       return AVERROR(EINVAL);
   }
   spec++;
   switch (spec[0]) {
   case 'a' :    player_opts.decode.audio_codec_name = arg; break;
   case 's' : player_opts.decode.subtitle_codec_name = arg; break;
   case 'v' :    player_opts.decode.video_codec_name = arg; break;
   default:
       av_log(NULL, AV_LOG_ERROR,
              "Invalid media specifier '%s' in option '%s'\n", spec, opt);
       return AVERROR(EINVAL);
   }
   return 0;
}

static int dummy;

const OptionDef options[] = {
    CMDUTILS_COMMON_OPTIONS
    { "x", HAS_ARG, { .func_arg = opt_width }, "force displayed width", "width" },
    { "y", HAS_ARG, { .func_arg = opt_height }, "force displayed height", "height" },
    { "fs", OPT_BOOL, { &is_full_screen }, "force full screen" },
    { "an", OPT_BOOL, { &player_opts.streams.audio_disable }, "disable audio" },
    { "vn", OPT_BOOL, { &player_opts.streams.video_disable }, "disable video" },
    { "sn", OPT_BOOL, { &player_opts.streams.subtitle_disable }, "disable subtitling" },
    { "ast", OPT_STRING | HAS_ARG | OPT_EXPERT, { &player_opts.streams.wanted_stream_spec[AVMEDIA_TYPE_AUDIO] }, "select desired audio stream", "stream_specifier" },
    { "vst", OPT_STRING | HAS_ARG | OPT_EXPERT, { &player_opts.streams.wanted_stream_spec[AVMEDIA_TYPE_VIDEO] }, "select desired video stream", "stream_specifier" },
    { "sst", OPT_STRING | HAS_ARG | OPT_EXPERT, { &player_opts.streams.wanted_stream_spec[AVMEDIA_TYPE_SUBTITLE] }, "select desired subtitle stream", "stream_specifier" },
    { "ss", HAS_ARG, { .func_arg = opt_seek }, "seek to a given position in seconds", "pos" },
    { "t", HAS_ARG, { .func_arg = opt_duration }, "play  \"duration\" seconds of audio/video", "duration" },
    { "bytes", OPT_INT | HAS_ARG, { &player_opts.playback.seek_by_bytes }, "seek by bytes 0=off 1=on -1=auto", "val" },
    { "seek_interval", OPT_FLOAT | HAS_ARG, { &player_opts.playback.seek_interval }, "set seek interval for left/right keys, in seconds", "seconds" },
    { "nodisp", OPT_BOOL, { &player_opts.display.display_disable }, "disable graphical display" },
    { "noborder", OPT_BOOL, { &player_opts.display.borderless }, "borderless window" },
    { "alwaysontop", OPT_BOOL, { &player_opts.display.alwaysontop }, "window always on top" },
    { "volume", OPT_INT | HAS_ARG, { &player_opts.playback.startup_volume}, "set startup volume 0=min 100=max", "volume" },
    { "f", HAS_ARG, { .func_arg = opt_format }, "force format", "fmt" },
    { "hud", OPT_BOOL, { &player_opts.display.show_hud }, "show the debug stats overlay at the top-right corner (toggle with the i key)", "" },
    { "stats", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.show_status }, "show status", "" },
    { "fast", OPT_BOOL | OPT_EXPERT, { &player_opts.decode.fast }, "non spec compliant optimizations", "" },
    { "genpts", OPT_BOOL | OPT_EXPERT, { &player_opts.input.genpts }, "generate pts", "" },
    { "drp", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.decode.decoder_reorder_pts }, "let decoder reorder pts 0=off 1=on -1=auto", ""},
    { "lowres", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.decode.lowres }, "", "" },
    { "hwaccel", OPT_BOOL | OPT_EXPERT, { &player_opts.decode.hwaccel }, "prefer hardware video decoding (VideoToolbox on macOS), -nohwaccel to disable", "" },
    { "lowlatency", OPT_BOOL | OPT_EXPERT, { &player_opts.live.low_latency }, "low-latency live mode (video master, deadline-based display, jump to keyframe on backlog)", "" },
    { "latency_min", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.live.latency_min_ms }, "low-latency mode: minimum target delay in ms", "ms" },
    { "latency_max", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.live.latency_max_ms }, "low-latency mode: maximum target delay in ms", "ms" },
    { "live_reconnect", OPT_BOOL | OPT_EXPERT, { &player_opts.live.live_reconnect }, "reconnect live streams on network errors (default: on with -lowlatency)", "" },
    { "reconnect_max", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.live.reconnect_max }, "give up after this many consecutive failed reconnects without progress (0 = unlimited)", "count" },
    { "freeze_on_corrupt", OPT_BOOL | OPT_EXPERT, { &player_opts.live.freeze_on_corrupt }, "on packet loss / decode errors, hold the last good frame until a clean keyframe (default: on with -lowlatency)", "" },
    { "metrics_file", OPT_STRING | HAS_ARG | OPT_EXPERT, { &player_opts.live.metrics_file }, "write playback health metrics as JSON lines to this file", "file" },
    { "metrics_interval", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.live.metrics_interval }, "seconds between metrics lines (default 5)", "seconds" },
    { "audio_smooth", OPT_BOOL | OPT_EXPERT, { &player_opts.live.audio_smooth }, "fade out / cross-fade audio at dropouts and jumps to avoid clicks (default: on with -lowlatency)", "" },
    { "sync", HAS_ARG | OPT_EXPERT, { .func_arg = opt_sync }, "set audio-video sync. type (type=audio/video/ext)", "type" },
    { "autoexit", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.autoexit }, "exit at the end", "" },
    { "exitonkeydown", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.exit_on_keydown }, "exit on key down", "" },
    { "exitonmousedown", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.exit_on_mousedown }, "exit on mouse down", "" },
    { "loop", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.playback.loop }, "set number of times the playback shall be looped", "loop count" },
    { "framedrop", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.framedrop }, "drop frames when cpu is too slow", "" },
    { "infbuf", OPT_BOOL | OPT_EXPERT, { &player_opts.playback.infinite_buffer }, "don't limit the input buffer size (useful with realtime streams)", "" },
    { "window_title", OPT_STRING | HAS_ARG, { &player_opts.display.window_title }, "set window title", "window title" },
    { "left", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.display.screen_left }, "set the x position for the left of the window", "x pos" },
    { "top", OPT_INT | HAS_ARG | OPT_EXPERT, { &player_opts.display.screen_top }, "set the y position for the top of the window", "y pos" },
#if CONFIG_AVFILTER
    { "vf", OPT_EXPERT | HAS_ARG, { .func_arg = opt_add_vfilter }, "set video filters", "filter_graph" },
    { "af", OPT_STRING | HAS_ARG, { &player_opts.filter.afilters }, "set audio filters", "filter_graph" },
#endif
    { "rdftspeed", OPT_INT | HAS_ARG| OPT_AUDIO | OPT_EXPERT, { &player_opts.display.rdftspeed }, "rdft speed", "msecs" },
    { "showmode", HAS_ARG, { .func_arg = opt_show_mode}, "select show mode (0 = video, 1 = waves, 2 = RDFT)", "mode" },
    { "i", OPT_BOOL, { &dummy}, "read specified file", "input_file"},
    { "codec", HAS_ARG, { .func_arg = opt_codec}, "force decoder", "decoder_name" },
    { "acodec", HAS_ARG | OPT_STRING | OPT_EXPERT, {    &player_opts.decode.audio_codec_name }, "force audio decoder",    "decoder_name" },
    { "scodec", HAS_ARG | OPT_STRING | OPT_EXPERT, { &player_opts.decode.subtitle_codec_name }, "force subtitle decoder", "decoder_name" },
    { "vcodec", HAS_ARG | OPT_STRING | OPT_EXPERT, {    &player_opts.decode.video_codec_name }, "force video decoder",    "decoder_name" },
    { "autorotate", OPT_BOOL, { &player_opts.filter.autorotate }, "automatically rotate video", "" },
    { "find_stream_info", OPT_BOOL | OPT_INPUT | OPT_EXPERT, { &player_opts.input.find_stream_info },
        "read and decode the streams to fill missing information with heuristics" },
    { "filter_threads", HAS_ARG | OPT_INT | OPT_EXPERT, { &player_opts.filter.filter_nbthreads }, "number of filter threads per graph" },
    { NULL, },
};

void show_usage(void)
{
    av_log(NULL, AV_LOG_INFO, "Simple media player\n");
    av_log(NULL, AV_LOG_INFO, "usage: %s [options] input_file\n", program_name);
    av_log(NULL, AV_LOG_INFO, "\n");
}

void show_help_default(const char *opt, const char *arg)
{
    av_log_set_callback(log_callback_help);
    show_usage();
    show_help_options(options, "Main options:", 0, OPT_EXPERT, 0);
    show_help_options(options, "Advanced options:", OPT_EXPERT, 0, 0);
    printf("\n");
    show_help_children(avcodec_get_class(), AV_OPT_FLAG_DECODING_PARAM);
    show_help_children(avformat_get_class(), AV_OPT_FLAG_DECODING_PARAM);
#if !CONFIG_AVFILTER
    show_help_children(sws_get_class(), AV_OPT_FLAG_ENCODING_PARAM);
#else
    show_help_children(avfilter_get_class(), AV_OPT_FLAG_FILTERING_PARAM);
#endif
    printf("\nWhile playing:\n"
           "q, ESC              quit\n"
           "f                   toggle full screen\n"
           "p, SPC              pause\n"
           "m                   toggle mute\n"
           "9, 0                decrease and increase volume respectively\n"
           "/, *                decrease and increase volume respectively\n"
           "a                   cycle audio channel in the current program\n"
           "v                   cycle video channel\n"
           "t                   cycle subtitle channel in the current program\n"
           "c                   cycle program\n"
           "w                   cycle video filters or show modes\n"
           "i                   toggle debug stats overlay (HUD)\n"
           "s                   activate frame-step mode\n"
           "left/right          seek backward/forward 10 seconds or to custom interval if -seek_interval is set\n"
           "down/up             seek backward/forward 1 minute\n"
           "page down/page up   seek backward/forward 10 minutes\n"
           "right mouse click   seek to percentage in file corresponding to fraction of width\n"
           "left double-click   toggle full screen\n"
           );
}
