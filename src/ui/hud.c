/*
 * 调试 HUD（新增，原版 ffplay 没有）：视频窗口右上角的统计面板，参考 ijkplayer 的 InfoHudViewHolder。
 */
#include <stdarg.h>

#include "ui/hud.h"
#include "common/player_options.h"
#include "player/video_state.h"
#include "sync/av_sync.h"
#include "ui/sdl_context.h"

#if HAVE_SDL2_TTF
#include <SDL_ttf.h>
#endif

/* ---------------- 计数器（任何构建都可用） ---------------- */

void hud_counters_init(HudCounters *counters)
{
    memset(counters, 0, sizeof(*counters));
    counters->open_start_us  = av_gettime_relative();
    counters->first_frame_ms = -1;
    counters->last_seek_ms   = -1;
}

void hud_on_seek_requested(VideoState *is)
{
    HudCounters *counters = &is->hud;

    counters->seek_start_us      = av_gettime_relative();
    counters->seek_target_serial = is->video_track.packetq.serial + 1;
    counters->seek_pending       = 1;
}

void hud_on_video_frame_displayed(VideoState *is, int frame_serial)
{
    HudCounters *counters = &is->hud;
    int64_t now_us = av_gettime_relative();

    counters->frames_displayed++;
    if (counters->first_frame_ms < 0) {
        counters->first_frame_ms = (now_us - counters->open_start_us) / 1000;
    }
    // serial 是递增的"代号"，>= 目标说明已经是 seek 之后解出来的帧
    if (counters->seek_pending && frame_serial >= counters->seek_target_serial) {
        counters->last_seek_ms = (now_us - counters->seek_start_us) / 1000;
        counters->seek_pending = 0;
    }
}

#if HAVE_SDL2_TTF

/* ---------------- 面板参数 ---------------- */

#define HUD_FONT_POINT_SIZE   13    ///< 字号（磅）
#define HUD_MARGIN_PX         10    ///< 面板离窗口右边、上边的距离
#define HUD_PADDING_PX        8     ///< 面板内边距
#define HUD_COLUMN_GAP_PX     12    ///< 标签列和数值列之间的间距
#define HUD_ROW_GAP_PX        2     ///< 行间距
#define HUD_BACKGROUND_ALPHA  160   ///< 背景黑色的不透明度（0~255）
#define HUD_MAX_ROWS          16
#define HUD_LABEL_LEN         48
#define HUD_VALUE_LEN         96

/**
 * @brief 候选字体，按顺序找第一个能打开的；都需要包含中文字形
 * @note 环境变量 SIMPLEFFPLAY_HUD_FONT 可以指定字体文件，优先于这个列表
 */
static const char *const hud_font_candidates[] = {
    "/System/Library/Fonts/PingFang.ttc",
    "/System/Library/Fonts/Hiragino Sans GB.ttc",
    "/System/Library/Fonts/STHeiti Light.ttc",
    "/System/Library/Fonts/STHeiti Medium.ttc",
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    "C:/Windows/Fonts/msyh.ttc",
    "C:/Windows/Fonts/simhei.ttf",
};

/** HUD 的一行：标签 | 数值 */
typedef struct HudRow {
    char label[HUD_LABEL_LEN];      ///< 左列标签，如"视频缓冲"
    char value[HUD_VALUE_LEN];      ///< 右列数值，如"1.25 s / 512 KB"
} HudRow;

/** 两次刷新之间的计数器快照，用来算区间帧率和码率 */
typedef struct HudRateSampler {
    int64_t last_sample_us;         ///< 上次采样时刻（微秒）；0 = 还没采样过
    int64_t last_frames_decoded;    ///< 上次采样时的 frames_decoded
    int64_t last_frames_displayed;  ///< 上次采样时的 frames_displayed
    int64_t last_bytes_read;        ///< 上次采样时的 metrics.bytes_read
    double  decode_fps;             ///< 最近一个区间的解码帧率
    double  display_fps;            ///< 最近一个区间的输出帧率
    double  bitrate_kbps;           ///< 最近一个区间读到的码率（kbps）
} HudRateSampler;

static int hud_visible = -1;                ///< 1 = 显示；-1 = 还没从 -hud 选项读初值
static int hud_font_load_failed = 0;        ///< 1 = 字体加载失败过，不再尝试
static TTF_Font *hud_font = NULL;           ///< 面板字体；第一次显示时加载
static SDL_Texture *hud_texture = NULL;     ///< 缓存的面板纹理（背景 + 文字）
static int hud_texture_w, hud_texture_h;    ///< hud_texture 的尺寸
static int64_t hud_last_rebuild_us = 0;     ///< 上次重建纹理的时刻（微秒）
static HudRateSampler hud_rates;            ///< 帧率、码率采样
static int hud_pixel_density = 1;           ///< 物理像素/逻辑点（Retina = 2）；字体和面板尺寸按它放大

/* ---------------- 字体 ---------------- */

/**
 * @brief 按 SIMPLEFFPLAY_HUD_FONT、候选列表的顺序打开第一个可用字体
 * @return 打开的字体；都打不开时为 NULL
 */
static TTF_Font *open_first_available_font(int point_size) {
    const char *env_font_path = getenv("SIMPLEFFPLAY_HUD_FONT");
    TTF_Font *font;
    int i;

    if (env_font_path && (font = TTF_OpenFont(env_font_path, point_size))) {
        TTF_SetFontHinting(font, TTF_HINTING_LIGHT);
        return font;
    }
    for (i = 0; i < FF_ARRAY_ELEMS(hud_font_candidates); i++) {
        if ((font = TTF_OpenFont(hud_font_candidates[i], point_size))) {
            av_log(NULL, AV_LOG_VERBOSE, "HUD font: %s (%d px)\n", hud_font_candidates[i], point_size);
            TTF_SetFontHinting(font, TTF_HINTING_LIGHT);   // 轻度 hinting，字形更接近系统渲染
            return font;
        }
    }
    return NULL;
}

/**
 * @brief 取当前渲染输出的 物理像素/逻辑点 比例（Retina 为 2，普通屏为 1）
 * @return 像素比例，至少为 1
 */
static int get_pixel_density(void) {
    int window_w, window_h, output_w, output_h;

    SDL_GetWindowSize(window, &window_w, &window_h);
    if (window_w <= 0 || SDL_GetRendererOutputSize(renderer, &output_w, &output_h) != 0) {
        return 1;
    }
    return FFMAX(1, (output_w + window_w / 2) / window_w);
}

/**
 * @brief 确保字体已按当前像素比例加载（加载失败只报一次）；比例变化（换屏）时重开字体
 * @return 1 = 字体可用；0 = 不可用，HUD 不画
 */
static int hud_font_is_ready(void) {
    int density = get_pixel_density();

    if (hud_font && density != hud_pixel_density) {
        TTF_CloseFont(hud_font);
        hud_font = NULL;
        hud_last_rebuild_us = 0;
    }
    hud_pixel_density = density;
    if (hud_font) {
        return 1;
    }
    if (hud_font_load_failed) {
        return 0;
    }
    if (!TTF_WasInit() && TTF_Init() < 0) {
        av_log(NULL, AV_LOG_WARNING, "HUD disabled: TTF_Init failed: %s\n", TTF_GetError());
        hud_font_load_failed = 1;
        return 0;
    }
    hud_font = open_first_available_font(HUD_FONT_POINT_SIZE * hud_pixel_density);
    if (!hud_font) {
        av_log(NULL, AV_LOG_WARNING, "HUD disabled: no usable CJK font found (set SIMPLEFFPLAY_HUD_FONT=<font file>)\n");
        hud_font_load_failed = 1;
        return 0;
    }
    return 1;
}

/* ---------------- 采样：把播放状态整理成一行行文字 ---------------- */

/**
 * @brief 把字节数格式化成 "512 KB" / "1.25 MB"
 * @param[out] buf       输出缓冲
 * @param[in]  buf_size  缓冲大小
 * @param[in]  bytes     字节数
 */
static void format_byte_size(char *buf, size_t buf_size, int64_t bytes) {
    if (bytes >= 1024 * 1024) {
        snprintf(buf, buf_size, "%.2f MB", bytes / (1024.0 * 1024.0));
    } else {
        snprintf(buf, buf_size, "%"PRId64" KB", bytes / 1024);
    }
}

/**
 * @brief 往行表里追加一行
 * @param[in,out] rows      行表
 * @param[in,out] nb_rows   已有行数；成功追加后 +1
 * @param[in]     label     标签
 * @param[in]     value_fmt 数值的 printf 格式串
 * @note 行表满了就丢弃
 */
static void append_hud_row(HudRow *rows, int *nb_rows, const char *label, const char *value_fmt, ...) {
    va_list args;
    HudRow *row;

    if (*nb_rows >= HUD_MAX_ROWS) {
        return;
    }
    row = &rows[(*nb_rows)++];
    av_strlcpy(row->label, label, sizeof(row->label));
    va_start(args, value_fmt);
    vsnprintf(row->value, sizeof(row->value), value_fmt, args);
    va_end(args);
}

/**
 * @brief 用两次采样之间的计数器增量更新解码帧率、输出帧率、码率
 * @param[in] is      播放状态
 * @param[in] now_us  当前时刻（微秒）
 */
static void update_rate_sampler(VideoState *is, int64_t now_us) {
    HudRateSampler *s = &hud_rates;
    int64_t decoded   = is->hud.frames_decoded;
    int64_t displayed = is->hud.frames_displayed;
    int64_t bytes     = is->metrics.bytes_read;

    if (s->last_sample_us) {
        double secs = (now_us - s->last_sample_us) / 1000000.0;
        if (secs > 0) {
            s->decode_fps   = (decoded - s->last_frames_decoded) / secs;
            s->display_fps  = (displayed - s->last_frames_displayed) / secs;
            s->bitrate_kbps = (bytes - s->last_bytes_read) * 8 / 1000.0 / secs;
        }
    }
    s->last_sample_us        = now_us;
    s->last_frames_decoded   = decoded;
    s->last_frames_displayed = displayed;
    s->last_bytes_read       = bytes;
}

/**
 * @brief 视频解码方式和分辨率两行
 * @param[in]     is       播放状态
 * @param[in,out] rows     行表
 * @param[in,out] nb_rows  行数
 */
static void append_video_decoder_rows(VideoState *is, HudRow *rows, int *nb_rows) {
    // 直播重连时读线程会关闭并重建解码器，avctx 可能短暂为 NULL
    AVCodecContext *avctx = is->video_track.decoder.avctx;
    AVStream *st = is->video_track.st;

    if (!st || !avctx || !avctx->codec) {
        append_hud_row(rows, nb_rows, "视频解码", "-");
        return;
    }
    // 不看 avctx->hw_device_ctx：VideoToolbox 初始化失败退回软解后它仍然在；
    // 也不看 avctx->hwaccel：帧级多线程解码时它只设在内部线程的上下文上。以实际解出的帧为准
    if (is->video_track.decoder.last_frame_is_hw) {
        append_hud_row(rows, nb_rows, "视频解码", "硬解 (VideoToolbox) %s", avctx->codec->name);
    } else {
        append_hud_row(rows, nb_rows, "视频解码", "软解 (FFmpeg avcodec) %s", avctx->codec->name);
    }
    append_hud_row(rows, nb_rows, "分辨率", "%d x %d", st->codecpar->width, st->codecpar->height);
}

/**
 * @brief 某一路流包队列的缓冲时长和大小
 * @param[in]     track    这一路流
 * @param[in]     label    行标签
 * @param[in,out] rows     行表
 * @param[in,out] nb_rows  行数
 */
static void append_packet_buffer_row(MediaTrack *track, const char *label, HudRow *rows, int *nb_rows) {
    char size_str[32];
    double duration_sec;

    if (!track->st) {
        append_hud_row(rows, nb_rows, label, "-");
        return;
    }
    duration_sec = track->packetq.duration * av_q2d(track->st->time_base);
    format_byte_size(size_str, sizeof(size_str), track->packetq.size);
    append_hud_row(rows, nb_rows, label, "%.2f s / %s (%d 包)", duration_sec, size_str, track->packetq.nb_packets);
}

/**
 * @brief 音画同步差和主时钟两行
 * @param[in]     is       播放状态
 * @param[in,out] rows     行表
 * @param[in,out] nb_rows  行数
 */
static void append_av_sync_rows(VideoState *is, HudRow *rows, int *nb_rows) {
    static const char *const sync_type_names[] = { "音频", "视频", "外部时钟" };
    int sync_type = get_master_sync_type(is);
    double master_sec = get_master_clock(is);

    if (is->audio_track.st && is->video_track.st) {
        double av_diff_sec = get_clock(&is->sync.audclk) - get_clock(&is->sync.vidclk);
        if (isnan(av_diff_sec)) {
            append_hud_row(rows, nb_rows, "音视频同步差", "-");
        } else {
            append_hud_row(rows, nb_rows, "音视频同步差", "%+.0f ms (A-V)", av_diff_sec * 1000);
        }
    } else {
        append_hud_row(rows, nb_rows, "音视频同步差", "- (单路流)");
    }
    append_hud_row(rows, nb_rows, "主时钟", "%s  %.2f s",
                   sync_type >= 0 && sync_type < FF_ARRAY_ELEMS(sync_type_names) ? sync_type_names[sync_type] : "?",
                   isnan(master_sec) ? 0.0 : master_sec);
}

/**
 * @brief 起播耗时、seek 耗时两行
 * @param[in]     is       播放状态
 * @param[in,out] rows     行表
 * @param[in,out] nb_rows  行数
 */
static void append_latency_cost_rows(VideoState *is, HudRow *rows, int *nb_rows) {
    if (is->hud.first_frame_ms >= 0) {
        append_hud_row(rows, nb_rows, "起播耗时", "%"PRId64" ms", is->hud.first_frame_ms);
    } else {
        append_hud_row(rows, nb_rows, "起播耗时", "-");
    }
    if (is->hud.seek_pending) {
        append_hud_row(rows, nb_rows, "seek 耗时", "进行中…");
    } else if (is->hud.last_seek_ms >= 0) {
        append_hud_row(rows, nb_rows, "seek 耗时", "%"PRId64" ms", is->hud.last_seek_ms);
    } else {
        append_hud_row(rows, nb_rows, "seek 耗时", "-");
    }
}

/**
 * @brief -lowlatency 时的直播延迟、重连、冻结统计
 * @param[in]     is       播放状态
 * @param[in]     now_us   当前时刻（微秒）
 * @param[in,out] rows     行表
 * @param[in,out] nb_rows  行数
 */
static void append_live_rows(VideoState *is, int64_t now_us, HudRow *rows, int *nb_rows) {
    double lag_sec = NAN;

    if (!player_opts.live.low_latency) {
        return;
    }
    if (is->video_track.st && is->sync.vidclk.serial == is->video_track.packetq.serial) {
        lag_sec = live_latency_lag(&is->live_latency, is->sync.vidclk.pts, now_us / 1000000.0);
    }
    append_hud_row(rows, nb_rows, "直播延迟", "%.0f ms (目标 %.0f ms)",
                   isnan(lag_sec) ? 0.0 : lag_sec * 1000, live_latency_target(&is->live_latency) * 1000);
    append_hud_row(rows, nb_rows, "重连 / 冻结 / 跳帧", "%d / %d / %d",
                   is->metrics.reconnects, is->freeze.freeze_count, is->live_latency.flushes);
}

/**
 * @brief 采集一次所有统计，整理成行表
 * @param[in]  is      播放状态
 * @param[in]  now_us  当前时刻（微秒）
 * @param[out] rows    行表，至少 HUD_MAX_ROWS 行
 * @return 行数
 */
static int collect_hud_rows(VideoState *is, int64_t now_us, HudRow *rows) {
    int nb_rows = 0;

    update_rate_sampler(is, now_us);
    append_video_decoder_rows(is, rows, &nb_rows);
    append_hud_row(rows, &nb_rows, "帧率 (解码/输出)", "%.1f / %.1f fps", hud_rates.decode_fps, hud_rates.display_fps);
    append_hud_row(rows, &nb_rows, "丢帧", "%d", is->display.frame_drops_early + is->display.frame_drops_late);
    append_packet_buffer_row(&is->video_track, "视频缓冲", rows, &nb_rows);
    append_packet_buffer_row(&is->audio_track, "音频缓冲", rows, &nb_rows);
    append_av_sync_rows(is, rows, &nb_rows);
    append_hud_row(rows, &nb_rows, "码率 (读取/平均)", "%.0f / %.0f kbps",
                   hud_rates.bitrate_kbps, is->input.ic ? is->input.ic->bit_rate / 1000.0 : 0.0);
    append_latency_cost_rows(is, rows, &nb_rows);
    append_live_rows(is, now_us, rows, &nb_rows);
    return nb_rows;
}

/* ---------------- 绘制：行表 → 纹理 → 屏幕 ---------------- */

/**
 * @brief 把一段文字渲染成白色抗锯齿 surface
 * @param[in] text  UTF-8 文字
 * @return 渲染结果，调用方负责 SDL_FreeSurface；失败或空串时为 NULL
 */
static SDL_Surface *render_text_surface(const char *text) {
    static const SDL_Color text_color = { 255, 255, 255, 255 };

    if (!text[0]) {
        return NULL;
    }
    return TTF_RenderUTF8_Blended(hud_font, text, text_color);
}

/**
 * @brief 把行表画进一张带半透明背景的 surface（左列标签、右列数值）
 * @param[in] rows     行表
 * @param[in] nb_rows  行数
 * @return 画好的 surface，调用方负责释放；失败时为 NULL
 */
static SDL_Surface *draw_rows_to_panel_surface(const HudRow *rows, int nb_rows) {
    SDL_Surface *labels[HUD_MAX_ROWS] = { NULL };
    SDL_Surface *values[HUD_MAX_ROWS] = { NULL };
    SDL_Surface *panel;
    int line_height = TTF_FontLineSkip(hud_font);
    int label_col_w = 0, value_col_w = 0;
    int panel_w, panel_h, i;

    for (i = 0; i < nb_rows; i++) {
        labels[i] = render_text_surface(rows[i].label);
        values[i] = render_text_surface(rows[i].value);
        if (labels[i]) {
            label_col_w = FFMAX(label_col_w, labels[i]->w);
        }
        if (values[i]) {
            value_col_w = FFMAX(value_col_w, values[i]->w);
        }
    }
    int padding = HUD_PADDING_PX * hud_pixel_density;
    int column_gap = HUD_COLUMN_GAP_PX * hud_pixel_density;
    int row_gap = HUD_ROW_GAP_PX * hud_pixel_density;

    panel_w = padding * 2 + label_col_w + column_gap + value_col_w;
    panel_h = padding * 2 + nb_rows * (line_height + row_gap);

    panel = SDL_CreateRGBSurfaceWithFormat(0, panel_w, panel_h, 32, SDL_PIXELFORMAT_ARGB8888);
    if (panel) {
        SDL_FillRect(panel, NULL, SDL_MapRGBA(panel->format, 0, 0, 0, HUD_BACKGROUND_ALPHA));
        for (i = 0; i < nb_rows; i++) {
            SDL_Rect label_dst = { padding, padding + i * (line_height + row_gap), 0, 0 };
            SDL_Rect value_dst = { padding + label_col_w + column_gap, label_dst.y, 0, 0 };
            if (labels[i]) {
                SDL_BlitSurface(labels[i], NULL, panel, &label_dst);
            }
            if (values[i]) {
                SDL_BlitSurface(values[i], NULL, panel, &value_dst);
            }
        }
    }
    for (i = 0; i < nb_rows; i++) {
        SDL_FreeSurface(labels[i]);
        SDL_FreeSurface(values[i]);
    }
    return panel;
}

/**
 * @brief 重新采集统计并重建缓存的面板纹理
 * @param[in] is      播放状态
 * @param[in] now_us  当前时刻（微秒）
 */
static void rebuild_hud_texture(VideoState *is, int64_t now_us) {
    HudRow rows[HUD_MAX_ROWS];
    int nb_rows = collect_hud_rows(is, now_us, rows);
    SDL_Surface *panel = draw_rows_to_panel_surface(rows, nb_rows);

    hud_last_rebuild_us = now_us;
    if (!panel) {
        return;
    }
    if (hud_texture) {
        SDL_DestroyTexture(hud_texture);
    }
    hud_texture = SDL_CreateTextureFromSurface(renderer, panel);
    if (hud_texture) {
        SDL_SetTextureBlendMode(hud_texture, SDL_BLENDMODE_BLEND);
        hud_texture_w = panel->w;
        hud_texture_h = panel->h;
    }
    SDL_FreeSurface(panel);
}

/**
 * @brief 第一次调用时从 -hud 选项读取初始显示状态
 */
static void init_hud_visible_from_options(void) {
    if (hud_visible < 0) {
        hud_visible = player_opts.display.show_hud ? 1 : 0;
    }
}

void hud_toggle_visible(VideoState *is)
{
    init_hud_visible_from_options();
    hud_visible = !hud_visible;
    hud_last_rebuild_us = 0;   // 重新打开时立刻刷新，不显示过期的旧数据
    is->display.force_refresh = 1;
}

void hud_render(VideoState *is)
{
    int64_t now_us;
    SDL_Rect dst;
    float scale_x, scale_y;

    init_hud_visible_from_options();
    if (!hud_visible || !renderer || !hud_font_is_ready()) {
        return;
    }
    now_us = av_gettime_relative();
    if (!hud_texture || now_us - hud_last_rebuild_us >= HUD_REFRESH_INTERVAL_US) {
        rebuild_hud_texture(is, now_us);
    }
    if (!hud_texture) {
        return;
    }
    // 纹理按物理像素生成，绘制时临时去掉逻辑缩放，1:1 贴到屏幕上才不会被拉伸变糊
    SDL_RenderGetScale(renderer, &scale_x, &scale_y);
    SDL_RenderSetScale(renderer, 1.0f, 1.0f);
    dst.w = hud_texture_w;
    dst.h = hud_texture_h;
    dst.x = FFMAX((is->display.xleft + is->display.width - HUD_MARGIN_PX) * hud_pixel_density - hud_texture_w, 0);
    dst.y = (is->display.ytop + HUD_MARGIN_PX) * hud_pixel_density;
    SDL_RenderCopy(renderer, hud_texture, NULL, &dst);
    SDL_RenderSetScale(renderer, scale_x, scale_y);
}

void hud_destroy(void)
{
    if (hud_texture) {
        SDL_DestroyTexture(hud_texture);
        hud_texture = NULL;
    }
    if (hud_font) {
        TTF_CloseFont(hud_font);
        hud_font = NULL;
    }
    if (TTF_WasInit()) {
        TTF_Quit();
    }
}

#else /* !HAVE_SDL2_TTF */

/* ---------------- 没有 SDL2_ttf：HUD 不可用 ---------------- */

void hud_toggle_visible(VideoState *is)
{
    static int warned = 0;

    if (!warned) {
        av_log(NULL, AV_LOG_WARNING, "HUD unavailable: built without SDL2_ttf\n");
        warned = 1;
    }
}

void hud_render(VideoState *is)
{
}

void hud_destroy(void)
{
}

#endif /* HAVE_SDL2_TTF */
