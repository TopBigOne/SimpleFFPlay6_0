#pragma once

/**
 * @file
 * @brief 播放器总状态 VideoState：一个打开的文件对应一个，所有线程共享
 * @note 原版 ffplay.c 的 VideoState 是 100 多个字段平铺的大结构体，这里按功能拆成子结构体：
 *       输入、读线程、播放控制、每路流（音频 / 视频 / 字幕）、音画同步、音频输出、视频显示、
 *       音频可视化、滤镜，以及低延迟直播新增的延迟估计、损坏冻结、看门狗、运行指标
 * @note 字段名去掉了子结构体已经表达的前缀，例如原来的 is->audio_buf 现在是 is->audio_out.buf
 */

#include "common/ffplay_common.h"
#include "pipeline/decoder.h"
#include "pipeline/frame_queue.h"
#include "pipeline/packet_queue.h"
#include "sync/clock.h"
#include "live/live_latency.h"
#include "live/audio_smooth.h"
#include "live/live_metrics.h"
#include "ui/hud.h"

/**
 * @brief 一组音频参数：采样率、声道布局、采样格式，以及推导出的帧大小和每秒字节数
 */
typedef struct AudioParams {
    int freq;
    AVChannelLayout ch_layout;
    enum AVSampleFormat fmt;
    int frame_size;       ///< 一个采样点（所有声道）的字节数
    int bytes_per_sec;
} AudioParams;

/* ---------------- 输入与读线程 ---------------- */

/**
 * @brief 输入：打开的文件 / 网络流本身
 */
typedef struct InputState {
    AVFormatContext *ic;                ///< 输入格式上下文；直播重连后会被替换
    const AVInputFormat *iformat;       ///< -f 强制指定的输入格式，可为 NULL
    char *filename;                     ///< 输入文件 / URL
    int realtime;                       ///< 1 = 实时流（rtp / rtsp / sdp / udp），读线程不限制队列大小
    int eof;                            ///< 1 = 读到了文件尾，已给各解码器送过空包
    double max_frame_duration;          ///< 帧间隔超过它就当作时间戳跳变（AVFMT_TS_DISCONT 格式 10 秒，否则 3600 秒）
    int64_t io_deadline;                ///< 直播重连：网络读写的截止时刻（av_gettime_relative 微秒），超过就中断；0 = 不限
} InputState;

/**
 * @brief 读线程自己的状态
 */
typedef struct ReadThreadState {
    SDL_Thread *tid;                    ///< 读线程
    SDL_cond *continue_read_cond;       ///< 解码线程取空了包队列、主线程 seek 时，用它唤醒等待中的读线程
    int queue_attachments_req;          ///< 1 = 请求读线程把封面图（attached pic）送进视频队列
    int last_paused;                    ///< 读线程上次看到的 control.paused，用于发现暂停状态变化
    int pause_return;                   ///< av_read_pause 的返回值
} ReadThreadState;

/* ---------------- 播放控制 ---------------- */

/**
 * @brief 主线程（按键、鼠标）发起、其他线程响应的控制请求
 */
typedef struct PlaybackControl {
    int abort_request;                  ///< 1 = 要退出，各线程尽快结束
    int paused;                         ///< 1 = 暂停
    int step;                           ///< 1 = 逐帧播放：显示下一帧后自动暂停
    int seek_req;                       ///< 1 = 有待读线程执行的 seek
    int seek_flags;                     ///< seek 标志，如 AVSEEK_FLAG_BYTE
    int64_t seek_pos;                   ///< seek 目标位置（AV_TIME_BASE 或字节）
    int64_t seek_rel;                   ///< 相对当前位置的偏移，用来给 avformat_seek_file 定范围
} PlaybackControl;

/* ---------------- 每路流（音频 / 视频 / 字幕各一份） ---------------- */

/**
 * @brief 一路流从读线程到显示 / 声卡的整条管线：包队列 → 解码器 → 帧队列
 */
typedef struct MediaTrack {
    int stream_index;                   ///< 当前打开的流在 ic->streams 中的下标；-1 = 没打开
    int last_stream_index;              ///< 最近一次打开的该类型流下标，切流（a / v / t 键）从这里往后找
    AVStream *st;                       ///< 当前打开的流；NULL = 没打开
    PacketQueue packetq;                ///< 读线程 → 解码线程的压缩包队列
    Decoder decoder;                    ///< 解码器及其解码线程
    FrameQueue frameq;                  ///< 解码线程 → 显示 / 声卡的帧队列
} MediaTrack;

/* ---------------- 音画同步 ---------------- */

/**
 * @brief 三个播放时钟和主时钟的选择
 */
typedef struct AVSyncState {
    Clock audclk;                       ///< 音频时钟：声卡实际播到的位置
    Clock vidclk;                       ///< 视频时钟：当前显示画面的 pts
    Clock extclk;                       ///< 外部时钟
    int av_sync_type;                   ///< 主时钟：AV_SYNC_AUDIO_MASTER / VIDEO_MASTER / EXTERNAL_CLOCK
} AVSyncState;

/* ---------------- 音频输出 ---------------- */

/**
 * @brief 音频从解码后的帧到交给声卡：重采样、缓冲、音量、音频时钟，以及低延迟模式的统计
 * @note 大部分字段由 SDL 音频回调线程读写
 */
typedef struct AudioOutputState {
    double clock;                       ///< 最近解码出的那一帧末尾的 pts（秒），用来更新 sync.audclk
    int clock_serial;                   ///< clock 对应的包 serial

    double diff_cum;                    ///< 音频与主时钟差值的加权累计（音频不是主时钟时用来纠偏）
    double diff_avg_coef;               ///< 加权平均系数
    double diff_threshold;              ///< 差值超过它才纠偏（秒），约等于一个硬件缓冲的时长
    int diff_avg_count;                 ///< 已累计的次数

    int hw_buf_size;                    ///< 声卡硬件缓冲大小（字节）
    uint8_t *buf;                       ///< 待送声卡的 PCM；指向解码帧数据或 buf1
    uint8_t *buf1;                      ///< 重采样输出缓冲
    unsigned int buf_size;              ///< buf 中的数据量（字节）
    unsigned int buf1_size;             ///< buf1 的容量（字节）
    int buf_index;                      ///< buf 中已送出的位置（字节）
    int write_buf_size;                 ///< buf 中还没送出的字节数，用来推算声卡实际播放位置

    int volume;                         ///< 音量，0 ~ SDL_MIX_MAXVOLUME
    int muted;                          ///< 1 = 静音

    AudioParams src;                    ///< 当前送进重采样的音频格式
    AudioParams tgt;                    ///< 声卡实际打开的音频格式
    struct SwrContext *swr_ctx;         ///< src → tgt 的重采样上下文

    AudioSmooth smooth;                 ///< -audio_smooth：音频衔接处的淡入淡出状态（只在音频回调线程用）
    int running;                        ///< 1 = 音频正在连续出声（上一段不是静音）
    int underruns;                      ///< 正在出声时突然没数据、只能输出静音的次数（断音）
    int waits;                          ///< 低延迟模式：音频帧还没到播放时刻、先输出静音等待的次数
    int drops;                          ///< 低延迟模式：音频帧落后视频太多被丢弃的帧数
    double lag_accept;                  ///< 低延迟模式：音频稳定晚到时接受的额外滞后（秒），同步时以"晚这么多"为目标
    int lag_warned;                     ///< 1 = 已经提示过音频滞后
} AudioOutputState;

/* ---------------- 视频显示 ---------------- */

/**
 * @brief 视频从帧队列到屏幕：窗口、纹理、显示计时、丢帧统计
 * @note 除 frame_last_* 由视频解码线程写外，其余由主线程读写
 */
typedef struct VideoDisplayState {
    enum ShowMode show_mode;            ///< 显示视频，还是音频波形 / 频谱
    int force_refresh;                  ///< 1 = 下次刷新时强制重画（窗口大小变了、暂停时 seek 等）
    int width, height;                  ///< 窗口大小
    int xleft, ytop;                    ///< 显示区域左上角

    double frame_timer;                 ///< 当前帧应该显示的时刻（秒，av_gettime_relative 基准）
    double frame_last_returned_time;    ///< 视频解码线程：上一帧从滤镜出来的时刻
    double frame_last_filter_delay;     ///< 视频解码线程：上一帧在滤镜里花的时间
    int frame_drops_early;              ///< 解码后、进帧队列前丢掉的帧数（已经晚了）
    int frame_drops_late;               ///< 显示时丢掉的帧数（来不及显示）

    struct SwsContext *img_convert_ctx; ///< 视频帧格式转换（纹理不支持的像素格式）
    struct SwsContext *sub_convert_ctx; ///< 位图字幕格式转换
    SDL_Texture *video_texture;         ///< 视频纹理
    SDL_Texture *subtitle_texture;      ///< 字幕纹理
} VideoDisplayState;

/**
 * @brief 音频可视化（-showmode 1 波形 / 2 频谱）
 */
typedef struct AudioVisualizerState {
    int16_t sample_array[SAMPLE_ARRAY_SIZE]; ///< 最近送进声卡的采样（环形缓冲）
    int sample_array_index;             ///< sample_array 的写入位置
    int last_i_start;                   ///< 上次绘制的起点，暂停时保持画面不动
    RDFTContext *rdft;                  ///< 频谱用的实数 FFT
    int rdft_bits;                      ///< FFT 长度的 log2
    FFTSample *rdft_data;               ///< FFT 输入输出缓冲
    int xpos;                           ///< 频谱图当前画到的列
    double last_vis_time;               ///< 上次绘制的时刻
    SDL_Texture *texture;               ///< 可视化纹理
} AudioVisualizerState;

/* ---------------- 滤镜 ---------------- */

#if CONFIG_AVFILTER
/**
 * @brief 音视频滤镜图（-vf / -af）
 */
typedef struct FilterGraphState {
    int vfilter_idx;                    ///< 当前使用第几个 -vf（w 键切换）
    AVFilterContext *in_video_filter;   ///< 视频滤镜链的第一个滤镜（buffer）
    AVFilterContext *out_video_filter;  ///< 视频滤镜链的最后一个滤镜（buffersink）
    AVFilterContext *in_audio_filter;   ///< 音频滤镜链的第一个滤镜（abuffer）
    AVFilterContext *out_audio_filter;  ///< 音频滤镜链的最后一个滤镜（abuffersink）
    AVFilterGraph *agraph;              ///< 音频滤镜图
    AudioParams audio_src;              ///< 送进音频滤镜的格式（即解码器输出格式）
} FilterGraphState;
#endif

/* ---------------- 低延迟直播（新增，原版 ffplay 没有） ---------------- */

/**
 * @brief -freeze_on_corrupt：丢包后冻结在最后一个好帧，等干净的关键帧再恢复（借鉴 WebRTC）
 */
typedef struct CorruptFreezeState {
    int waiting_keyframe;               ///< 1 = 正在等关键帧，解出的帧都丢弃
    int after_corruption;               ///< 1 = 这次等待是因为出现了损坏帧（而不只是 serial 变化）
    int last_pkt_serial;                ///< 上次检查时的包 serial；变化（seek / 跳关键帧 / 重连）后也要先等关键帧
    int64_t wait_start_us;              ///< 开始等关键帧的时刻（微秒）
    int dropped_frames;                 ///< 本次冻结丢掉的帧数
    int freeze_count;                   ///< 因损坏冻结的累计次数（-stats 显示）
} CorruptFreezeState;

/**
 * @brief 看门狗：数据一直在到、画面却长时间不更新时逐级恢复（借鉴 WebRTC 的等帧超时）
 */
typedef struct WatchdogState {
    int64_t last_video_pkt_us;          ///< 读线程：最近一次视频包入队的时刻（微秒）
    int64_t last_shown_us;              ///< 主线程：最近一次显示新画面的时刻（微秒）；0 = 还没显示过
    int pkts_since_shown;               ///< 读线程累加、主线程清零：上次出画面以来收到的视频包数
    int level;                          ///< 当前升级到第几级（0 = 正常）
    int64_t level_time_us;              ///< 上一次采取恢复动作的时刻（微秒）
    int trigger_count;                  ///< 累计触发次数（-stats 显示）
} WatchdogState;

/* ---------------- 播放器总状态 ---------------- */

typedef struct VideoState {
    InputState input;                   ///< 输入
    ReadThreadState read;               ///< 读线程
    PlaybackControl control;            ///< 退出 / 暂停 / 逐帧 / seek 请求

    MediaTrack audio_track;             ///< 音频流管线：audioq → auddec → sampq
    MediaTrack video_track;             ///< 视频流管线：videoq → viddec → pictq
    MediaTrack subtitle_track;          ///< 字幕流管线：subtitleq → subdec → subpq

    AVSyncState sync;                   ///< 音画同步
    AudioOutputState audio_out;         ///< 音频输出
    VideoDisplayState display;          ///< 视频显示
    AudioVisualizerState vis;           ///< 音频可视化
#if CONFIG_AVFILTER
    FilterGraphState filters;           ///< 滤镜
#endif

    LiveLatency live_latency;           ///< -lowlatency：延迟估计
    CorruptFreezeState freeze;          ///< -freeze_on_corrupt：损坏冻结
    WatchdogState watchdog;             ///< 低延迟模式：看门狗
    LiveMetrics metrics;                ///< -metrics_file：运行指标
    HudCounters hud;                    ///< 调试 HUD（-hud / i 键）用的计数器
} VideoState;
