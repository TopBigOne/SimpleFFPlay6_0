#pragma once

/**
 * @file
 * @brief 用户通过命令行设置的播放器选项
 * @note 原版 ffplay.c 里是 50 多个零散的 static 全局变量；这里按功能归到 PlayerOptions 的子结构体里，
 *       全局只有一个实例 player_opts，默认值集中写在 player_options.c。
 *       命令行解析表（OptionDef options[]）在 app/ffplay_options.c，直接写 player_opts 的成员
 */

#include "common/ffplay_common.h"

/* ---------------- 输入 ---------------- */

/** 打开输入、探测流信息时用的选项 */
typedef struct InputOptions {
    const char *filename;                  ///< 输入文件 / URL
    const AVInputFormat *forced_format;    ///< -f 强制输入格式（NULL = 自动探测）
    int find_stream_info;                  ///< -find_stream_info 打开后调用 avformat_find_stream_info
    int genpts;                            ///< -genpts 缺 pts 时由 demuxer 生成
} InputOptions;

/* ---------------- 流选择 ---------------- */

/** 播放哪些流 */
typedef struct StreamSelectOptions {
    int audio_disable;                                ///< -an 不播音频
    int video_disable;                                ///< -vn 不播视频
    int subtitle_disable;                             ///< -sn 不显示字幕
    const char *wanted_stream_spec[AVMEDIA_TYPE_NB];  ///< -ast / -vst / -sst 指定要播放的流
} StreamSelectOptions;

/* ---------------- 窗口与显示 ---------------- */

/** 窗口和画面显示相关的选项 */
typedef struct DisplayOptions {
    int display_disable;          ///< -nodisp 不创建窗口
    const char *window_title;     ///< -window_title
    int default_width;            ///< 窗口默认宽（没有视频时）
    int default_height;           ///< 窗口默认高
    int screen_width;             ///< -x 强制窗口宽
    int screen_height;            ///< -y 强制窗口高
    int screen_left;              ///< -left 窗口 x 坐标
    int screen_top;               ///< -top 窗口 y 坐标
    int borderless;               ///< -noborder
    int alwaysontop;              ///< -alwaysontop
    enum ShowMode show_mode;      ///< -showmode 显示视频 / 波形 / 频谱
    double rdftspeed;             ///< -rdftspeed 频谱 / 波形刷新间隔（秒）
    unsigned sws_flags;           ///< sws_scale 的缩放算法，upload_texture 把不支持的像素格式转 BGRA 时用
    int show_hud;                 ///< -hud 启动时显示右上角调试统计面板（运行中按 i 键切换）
} DisplayOptions;

/* ---------------- 播放控制 ---------------- */

/** 播放范围、seek、同步、缓存和退出条件 */
typedef struct PlaybackOptions {
    int64_t start_time;           ///< -ss 起播位置（微秒，AV_NOPTS_VALUE = 从头）
    int64_t duration;             ///< -t 播放时长（微秒，AV_NOPTS_VALUE = 不限）
    int loop;                     ///< -loop 循环次数（0 = 无限）
    int seek_by_bytes;            ///< -bytes 按字节 seek（-1 = 自动）
    float seek_interval;          ///< -seek_interval 左右方向键 seek 的秒数
    int startup_volume;           ///< -volume 起播音量 0~100
    int av_sync_type;             ///< -sync audio / video / ext
    int framedrop;                ///< -framedrop 视频落后时丢帧（-1 = 自动）
    int infinite_buffer;          ///< -infbuf 不限制缓存大小（-1 = 自动）
    int show_status;              ///< -stats 控制台打印 A-V 差值等状态（-1 = 自动）
    int autoexit;                 ///< -autoexit 播完退出
    int exit_on_keydown;          ///< -exitonkeydown 按任意键退出
    int exit_on_mousedown;        ///< -exitonmousedown 点鼠标退出
} PlaybackOptions;

/* ---------------- 解码 ---------------- */

/** 解码器选择和解码参数 */
typedef struct DecodeOptions {
    const char *audio_codec_name;     ///< -acodec 强制音频解码器
    const char *video_codec_name;     ///< -vcodec 强制视频解码器
    const char *subtitle_codec_name;  ///< -scodec 强制字幕解码器
    int hwaccel;                      ///< -hwaccel 视频优先硬解（macOS 用 VideoToolbox），默认开，-nohwaccel 关闭
    int fast;                         ///< -fast 允许不符合规范的加速
    int lowres;                       ///< -lowres 低分辨率解码
    int decoder_reorder_pts;          ///< -drp 用解码器重排后的 pts（-1 = 自动）
} DecodeOptions;

/* ---------------- 滤镜 ---------------- */

/** 音视频滤镜 */
typedef struct FilterOptions {
#if CONFIG_AVFILTER
    const char **vfilters_list;       ///< -vf 可多次指定，按 w 键循环切换
    int nb_vfilters;                  ///< vfilters_list 的个数
    char *afilters;                   ///< -af
#endif
    int autorotate;                   ///< -autorotate 按 displaymatrix 自动旋转
    int filter_nbthreads;             ///< -filter_threads 滤镜线程数（0 = 自动）
} FilterOptions;

/* ---------------- 低延迟直播 ---------------- */

/** 低延迟直播模式、断线重连和运行指标（见 live/ 目录） */
typedef struct LiveOptions {
    int low_latency;                  ///< -lowlatency 安防低延迟直播模式（见 live/live_latency.h）
    int latency_min_ms;               ///< -latency_min 目标延迟下限（毫秒）
    int latency_max_ms;               ///< -latency_max 目标延迟上限（毫秒），积压超过 2 倍时跳到关键帧
    int live_reconnect;               ///< -live_reconnect 断线自动重连：1 = 开，0 = 关，-1 = 跟随 -lowlatency
    int reconnect_max;                ///< -reconnect_max 连续多少次没有进展才放弃（默认 6，同 ExoPlayer）；0 = 无限重试
    int freeze_on_corrupt;            ///< -freeze_on_corrupt 视频损坏时冻结等关键帧：1 = 开，0 = 关，-1 = 跟随 -lowlatency
    int audio_smooth;                 ///< -audio_smooth 断音 / 跳变处淡入淡出消除爆音：1 = 开，0 = 关，-1 = 跟随 -lowlatency
    const char *metrics_file;         ///< -metrics_file 运行指标 JSON 行输出文件（NULL = 不输出）
    int metrics_interval;             ///< -metrics_interval 运行指标输出间隔（秒）
} LiveOptions;

/* ---------------- 全部选项 ---------------- */

/** 播放器的全部命令行选项，按功能分组 */
typedef struct PlayerOptions {
    InputOptions input;               ///< 输入
    StreamSelectOptions streams;      ///< 流选择
    DisplayOptions display;           ///< 窗口与显示
    PlaybackOptions playback;         ///< 播放控制
    DecodeOptions decode;             ///< 解码
    FilterOptions filter;             ///< 滤镜
    LiveOptions live;                 ///< 低延迟直播
} PlayerOptions;

/** 全局唯一的选项实例：命令行解析时写入，之后各模块只读 */
extern PlayerOptions player_opts;
