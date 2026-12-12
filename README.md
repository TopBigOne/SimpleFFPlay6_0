# SimpleFFPlay6.0

把 FFmpeg 6.0 的 `fftools/ffplay.c` 移植成独立的 CMake 项目，可以在 CLion 里断点调试。原来 3766 行的单文件按职责拆成了多个模块。在
ffplay 原有功能之外，面向 **安防直播**补了低延迟和可靠性：

| 能力                    | 选项                  | 效果                                                     | 借鉴                 |
|-------------------------|-----------------------|----------------------------------------------------------|----------------------|
| VideoToolbox 硬解       | `-hwaccel`（默认开）  | Mac 上视频默认硬解，失败自动退回软解                     | —                    |
| 低延迟直播（追帧）      | `-lowlatency`         | 稳态额外延迟约 50~70ms（原版约 1 秒），卡顿后约 3 秒回落 | WebRTC               |
| 断线重连 / 首次连接重试 | `-live_reconnect`     | 断线后按 0/1/2/3/4/5 秒退避重试，恢复后自动续播          | ExoPlayer、ijkplayer |
| 丢包不花屏              | `-freeze_on_corrupt`  | 丢包时停在最后一个好帧，等关键帧恢复                     | WebRTC               |
| 看门狗                  | 随 `-lowlatency` 开启 | 解码器卡死时逐级自动恢复                                 | WebRTC               |
| 音频衔接                | `-audio_smooth`       | 断音、跳变处淡入淡出，咔哒声从每秒约 13 次降到 0         | WebRTC NetEq         |
| 运行指标                | `-metrics_file`       | 每 N 秒一行 JSON：帧率、码率、延迟分位、冻结、重连等     | WebRTC getStats      |

详细的设计、数据和取舍见下面的[文档导航](#文档导航)。

---

## 快速开始

### 1. 依赖

| 依赖   | 版本   | 说明                                                      |
|--------|--------|-----------------------------------------------------------|
| FFmpeg | 6.0    | 需要本机编译的 macOS 动态库（只需要安装目录，不需要源码） |
| SDL2   | 2.x    | `brew install sdl2`                                       |
| CMake  | >= 4.0 | CLion 自带的即可                                          |

### 2. 编译 FFmpeg 6.0（macOS）

```bash
cd FFmpeg-6.0
./configure \
  --prefix=<安装目录> \
  --enable-shared --disable-static --enable-gpl \
  --install-name-dir='@rpath' \
  --enable-debug=3 --disable-optimizations --disable-stripping
make -j$(sysctl -n hw.ncpu) && make install
```

- `--install-name-dir='@rpath'`：让 dylib 不记绝对路径，安装目录挪了也能运行（否则会报 `dyld: Library not loaded`
  ）。原因和检查方法见 [no-hardcoded-paths skill](.claude/skills/no-hardcoded-paths/SKILL.md)。
- `--enable-debug=3 --disable-optimizations --disable-stripping`：保留完整符号、不优化，方便单步跟进 FFmpeg 内部。

### 3. 指定 FFmpeg 安装目录

项目里库的位置只从 `FFMPEG_PREFIX` 一个变量来，三选一：

- CLion → Settings → Build, Execution, Deployment → CMake → **CMake options** 填 `-DFFMPEG_PREFIX=<安装目录>`
- 设置环境变量 `FFMPEG_PREFIX`
- 改 [CMakeLists.txt](CMakeLists.txt) 里的默认值

路径不对时 CMake 会直接报错提示。FFmpeg 库用 `find_library(... NO_DEFAULT_PATH)` 只在 `FFMPEG_PREFIX/lib` 里找，避免误链到系统里的其他
FFmpeg 版本。SDL2 用 `find_package(SDL2 CONFIG)` 自动查找。

### 4. 编译与运行

```bash
cmake -S . -B cmake-build-debug && cmake --build cmake-build-debug -j8

# 本地文件
cmake-build-debug/SimpleFFPlay6_0 -x 800 video.mp4

# 安防摄像头：低延迟 + RTSP 走 TCP + 状态行 + 运行指标
cmake-build-debug/SimpleFFPlay6_0 -lowlatency -rtsp_transport tcp -stats -metrics_file cam.jsonl rtsp://<摄像头地址>
```

> 如果 shell 里设置了其他项目的 `LDFLAGS` / `CPPFLAGS`（比如 Qt），首次 configure 时它们会被写进 CMake 缓存。可以用
> `env -u LDFLAGS -u CPPFLAGS cmake ...` 排除。

---

## 命令行选项

ffplay 原有选项全部保留（`-h` 查看）。新增的选项：

| 选项                                  | 默认               | 作用                                                                        |
|---------------------------------------|--------------------|-----------------------------------------------------------------------------|
| `-hwaccel` / `-nohwaccel`             | 开                 | VideoToolbox 硬解                                                           |
| `-lowlatency`                         | 关                 | 低延迟直播模式总开关：视频做主时钟、按截止时间显示 / 丢帧、积压过多跳关键帧 |
| `-latency_min` / `-latency_max`       | 30 / 300（ms）     | 目标延迟范围；积压超过上限的 2 倍时跳到下一个关键帧                         |
| `-live_reconnect`                     | 跟随 `-lowlatency` | 断线重连与首次连接重试                                                      |
| `-reconnect_max`                      | 6                  | 连续无进展的最大重试次数，0 = 无限                                          |
| `-freeze_on_corrupt`                  | 跟随 `-lowlatency` | 丢包不花屏                                                                  |
| `-audio_smooth`                       | 跟随 `-lowlatency` | 音频衔接（淡入淡出）                                                        |
| `-metrics_file` / `-metrics_interval` | 不输出 / 5 秒      | 运行指标，每行一个 JSON，退出时写汇总                                       |

"跟随 `-lowlatency`" 的选项默认值为 -1：开了 `-lowlatency` 就开，也可以单独用 1 / 0 强制开关。

`-stats` 状态行在低延迟模式下会多出这些字段：

| 字段               | 含义                                             |
|--------------------|--------------------------------------------------|
| `lag`              | 当前画面比"最顺利情况"晚多少                     |
| `tgt`              | 目标延迟                                         |
| `jump`             | 跳关键帧次数                                     |
| `frz`              | 损坏冻结次数                                     |
| `wd`               | 看门狗触发次数                                   |
| `au` / `aw` / `ad` | 音频断音次数 / 等待播放时刻次数 / 落后被丢的帧数 |

---

## 文档导航

| 文档                                                                               | 内容                                                                                                                                                           | 适合                                           |
|------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------|------------------------------------------------|
| [docs/pipeline/README.md](docs/pipeline/README.md)                                 | 7 张图解：PacketQueue、Decoder、FrameQueue 在线程间怎么接力，serial 代号如何让 seek 后的旧数据逐层作废，三个时钟与 video_refresh 的音画同步                    | **基础**：看不懂 ffplay 骨架时先读             |
| [docs/tech_highlights/README.md](docs/tech_highlights/README.md)                   | 从源码里挑出的 43 个实现要点：线程与队列、解码与硬解、时钟与控制、音频输出、视频渲染、直播可靠性；每条带一句话结论、机制、代码位置和面试追问，末尾列出已知局限 | 准备面试、快速了解这个工程值得讲什么           |
| [docs/sync_startup_catchup/README.md](docs/sync_startup_catchup/README.md)         | 4 张图解三个问题：音画差多少才纠正、谁等谁；起播攒多少才播（答案：没有起播水位）；卡顿后数据涌入怎么追帧。每个问题都对比默认模式和 `-lowlatency`               | 想快速搞清同步 / 起播 / 追帧的具体数值         |
| [docs/live_streaming_tuning.md](docs/live_streaming_tuning.md)                     | 原版 ffplay 的调优常量逐个解释：延迟藏在哪、卡顿时谁等谁、外部时钟怎么追帧；不改代码时直播能调哪些参数                                                         | **先读这篇**，理解原版 ffplay 为什么不适合直播 |
| [docs/live_reference_ijkplayer_webrtc.md](docs/live_reference_ijkplayer_webrtc.md) | ijkplayer、WebRTC、ExoPlayer 分别怎么做抗卡顿、追帧、重连，以及移植到本项目的分阶段方案                                                                        | 想了解方案从哪来、为什么这样选                 |
| [docs/live_catchup_algorithm.md](docs/live_catchup_algorithm.md)                   | `-lowlatency` 追帧算法：base 与抖动估计、按截止时刻显示 / 丢帧、跳关键帧兜底、音频怎么跟上、丢包不花屏；附实测数据                                             | 改追帧逻辑前必读                               |
| [docs/live_reliability.md](docs/live_reliability.md)                               | 看门狗的判定和逐级恢复、抖动估计限幅、音频衔接与音画滞后、运行指标格式                                                                                         | 排查卡死、断音、读指标                         |
| [docs/优化记录.md](docs/优化记录.md)                                               | 每项优化的动机、做法、提交号和效果；新增选项汇总；提交时间线                                                                                                   | 按提交回溯改动                                 |
| [docs/handoff.md](docs/handoff.md)                                                 | 交接说明：已完成的工作、怎么编译和测试、剩余任务、环境里的坑                                                                                                   | 接手项目时读                                   |
| [docs/TODO.md](docs/TODO.md)                                                       | 按优先级排列的待办（P0：真实摄像头端到端延迟实测）                                                                                                             | 决定下一步做什么                               |
| [tests/live/README.md](tests/live/README.md)                                       | 故障注入测试集怎么跑：11 个场景、参数、输出                                                                                                                    | 跑测试                                         |
| [tests/具体测试流程.md](tests/具体测试流程.md)                                     | 测试思路、测试源、工具、每个场景的步骤和判定标准                                                                                                               | 设计或补充测试场景                             |

推荐阅读顺序：`pipeline/README` → `live_streaming_tuning` → `live_reference_ijkplayer_webrtc` →
`live_catchup_algorithm` → `live_reliability`。

---

## 项目结构

```
SimpleFFPlay6.0/
├── CMakeLists.txt
├── docs/                             # 设计文档（见"文档导航"）
├── tests/live/                       # 直播故障注入测试集
├── .claude/skills/                   # 开发约定（见"开发约定"）
└── src/
    ├── fftools/                      # FFmpeg 自带：cmdutils、opt_common、config.h（原样）
    ├── common/
    │   ├── ffplay_common.h           # FFmpeg/SDL 头文件、调优常量、同步/显示模式枚举
    │   └── player_options.h/.c       # 命令行选项：全局 player_opts，按输入/流/显示/播放/解码/滤镜/直播分组
    ├── pipeline/                     # 数据管线
    │   ├── packet_queue.h/.c         # 压缩包队列（读线程 → 解码线程）
    │   ├── frame_queue.h/.c          # 解码帧环形队列（解码线程 → 显示/声卡）
    │   ├── decoder.h/.c              # 解码器封装、启停解码线程
    │   └── decoder_context.h/.c      # 为流选解码器、按命令行选项打开 AVCodecContext
    ├── sync/
    │   ├── clock.h/.c                # 播放时钟
    │   └── av_sync.h/.c              # 主时钟选择、视频等待时间、音频采样补偿
    ├── player/
    │   ├── video_state.h             # VideoState 总状态，按功能拆成输入、读线程、每路流、音频输出、显示等子结构体
    │   └── player_control.h/.c       # seek、暂停、静音、音量、逐帧、全屏、章节
    ├── demux/
    │   ├── read_thread.h/.c          # 读线程：读包、分发到各流队列，处理 seek / 暂停 / 循环 / 读错误
    │   ├── input_open.h/.c           # 打开输入（首次连接）、选流、开流
    │   └── stream.h/.c               # stream_open/close、打开/关闭单个流、切换流
    ├── live/                         # 低延迟直播
    │   ├── live_latency.h/.c         # 延迟估计：base、抖动、目标延迟、截止时刻（借鉴 WebRTC）
    │   ├── audio_smooth.h/.c         # 音频衔接：断音、跳变处淡入淡出（借鉴 WebRTC NetEq）
    │   ├── live_metrics.h/.c         # 运行指标（-metrics_file）
    │   ├── live_reconnect.h/.c       # 断线重连（ExoPlayer 退避策略）
    │   └── live_watchdog.h/.c        # 看门狗：画面卡死时逐级恢复
    ├── audio/
    │   ├── audio_decoder_thread.h/.c # 音频解码线程（含音频滤镜）
    │   └── audio_output.h/.c         # SDL 音频设备、回调、重采样、更新音频时钟
    ├── video/
    │   ├── video_decoder_thread.h/.c # 视频解码线程（含损坏冻结、视频滤镜）
    │   ├── video_refresh.h/.c        # 显示调度：何时显示 / 丢弃哪一帧、状态行
    │   ├── video_render.h/.c         # 纹理上传、视频 / 字幕绘制、窗口
    │   ├── audio_visualizer.h/.c     # 波形 / 频谱显示
    │   ├── videotoolbox_hwaccel.h/.c # VideoToolbox 硬解，不可用时退回软解
    │   └── sdl_texture_format.h      # AVPixelFormat ↔ SDL 纹理格式对照表
    ├── subtitle/subtitle_thread.h/.c # 字幕解码线程
    ├── filter/av_filters.h/.c        # 音视频滤镜图（CONFIG_AVFILTER）
    ├── ui/
    │   ├── sdl_context.h/.c          # window / renderer / audio_dev 句柄
    │   └── event_loop.h/.c           # 主事件循环、键鼠处理、退出清理
    └── app/
        ├── ffplay_options.h/.c       # 命令行选项表、帮助信息
        └── main.c                    # 入口
```

和原版 ffplay.c 相比，模块里的代码做了这些调整：

- 拆出的大函数（`read_thread`、`video_refresh`、`event_loop`、`audio_decode_frame` 等）按职责分成了多个 static 函数，`goto`
  改为返回值或枚举。
- 散落的全局变量收进了结构体：选项在 `player_opts`，播放状态在 `VideoState` 的子结构体里。
- 控制语句统一带 `{}`。

每次重构都和重构前的版本做过回归对比，行为一致。想对照原版逻辑时看 FFmpeg 6.0 的 `fftools/ffplay.c`，或
`git show 16178da:origin/ffplay.c`。

### 线程关系

```
main 线程      main → stream_open → event_loop ⟲（video_refresh → video_display）
read_thread    av_read_frame → audio_track / video_track / subtitle_track 的 packetq
解码线程       audio_thread / video_thread / subtitle_thread：packetq → Decoder → frameq
SDL 音频线程   sdl_audio_callback → audio_decode_frame（audio_track.frameq）→ 声卡，更新 audclk
```

---

## 测试

```bash
# 直播故障注入（11 个场景，约 4 分钟，会弹窗口，需在桌面会话里运行）
python3 -I tests/live/run_live_tests.py
python3 -I tests/live/run_live_tests.py --only clean,stall_6s   # 只跑部分场景
python3 -I tests/live/run_live_tests.py --nohwaccel             # 软解

# 音频咔哒 / 断音 A/B 对比
tests/live/audio_ab.sh clean_on --
tests/live/audio_ab.sh clean_off -- -noaudio_smooth
```

测试专用的环境变量：

| 变量                                      | 作用                                                                                                    |
|-------------------------------------------|---------------------------------------------------------------------------------------------------------|
| `SIMPLEFFPLAY_TEST_STALL_DECODER_AT=<秒>` | 启动这么多秒后让视频解码线程卡住，用来验证看门狗                                                        |
| `SIMPLEFFPLAY_TEST_AUDIO_DUMP=<文件>`     | 把送给声卡的 PCM 写到文件（头 12 字节：`SFPA` + 采样率 + 声道数）；重构时可以用来对比新旧版本的音频输出 |

---

## TODO

### 设置面板（计划 2026-12 第 3 周，用 Nuklear）

目标：在播放窗口里按 `s` 键弹出设置面板，图形化修改 `PlayerOptions`（[player_options.h](src/common/player_options.h)）里的选项。

**技术选型**：[Nuklear](https://github.com/Immediate-Mode-UI/Nuklear)，一个纯 C 的单头文件即时模式 GUI 库（immediate-mode
GUI：每帧用代码重新声明一遍界面，没有控件对象树），自带 SDL_Renderer 后端。

- SDL 本身没有控件，手写按钮、下拉框、输入框等于自己写一个 GUI 库。
- Dear ImGui 要引入 C++。
- Qt 需要重写事件循环和视频输出。
- Nuklear 能保持项目纯 C99 + SDL2 的技术栈。参考：VLC 也是"界面模块（Qt / Cocoa）+ 纯 C 内核"分层。

**关键设计：选项分两类**

`player_opts` 被解码线程、读包线程只读访问，所以面板只编辑一份草稿副本，点"应用"后在主线程处理：

| 类别             | 例子                                                                                                                | 应用方式                                                                           |
|------------------|---------------------------------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------|
| 热生效           | 音量、`show_mode`、`show_hud`、`framedrop`、`seek_interval`、`latency_min/max`、`audio_smooth`、`freeze_on_corrupt` | 直接写进 `VideoState` 或对应模块的运行时字段                                       |
| 需要重新打开流   | `-f`、流选择（`-an/-vn/-sn`）、指定解码器、`hwaccel`、`lowres`、滤镜、`lowlatency`、`live_reconnect`                | 关闭流 → 草稿拷回 `player_opts` → 重新打开（评估复用 `live_reconnect` 的重开流程） |
| 只在启动时有意义 | 窗口尺寸/位置、`borderless`、`alwaysontop`、`autoexit`                                                              | 面板只读展示，或下次启动生效                                                       |

`av_sync_type`（音视频同步主时钟）能否热切换需要实测。

**步骤**

- [ ] CMake 加可选开关 `ENABLE_SETTINGS_UI`，与 SDL2_ttf/HUD 的处理方式一样：找不到依赖也能编译
- [ ] 新增 `src/ui/nk_backend.c`（Nuklear 实现 + SDL 后端）和 `src/ui/settings_panel.c/.h`（面板布局）
- [ ] `event_loop`：`s` 键开关面板；面板打开时鼠标键盘事件先交给 Nuklear，不触发 seek / 暂停
- [ ] `video_render`：画完视频和 HUD 之后叠加面板
- [ ] 第一期只接热生效项；第二期做"应用并重新打开"，需要重开的项在界面上标注"重新打开后生效"
- [ ] 中文显示：加载中文字体并烘焙所需字形

---

## 开发约定

项目约定写在 Claude Code 的 skill 里，人工开发时也按这些规则来：

- [code-conventions](.claude/skills/code-conventions/SKILL.md)：命名必须见名知意；注释用 Doxygen（`@brief` /
  `@param[in|out]` / `@return` / `@note`）；控制语句一律带 `{}`；重构后先删掉旧的可执行文件再编译，并和重构前的版本对比回归。
- [no-hardcoded-paths](.claude/skills/no-hardcoded-paths/SKILL.md)：不写死目录。库的位置只从 `FFMPEG_PREFIX` 来，dylib 的
  install name 用 `@rpath`，并给出检查方法和修复脚本。

---

## 移植背景

- 源文件来自 FFmpeg 6.0 的 `fftools/`：`ffplay.c`、`cmdutils.c/h`、`opt_common.c/h`。`config.h` 按本机编译环境适配。
- `cmdutils.c` 用到 FFmpeg 不对外安装的两个内部头文件 `libavutil/getenv_utf8.h`、`libavutil/libm.h`，已拷贝到
  `src/fftools/libavutil/`，只把 `#include "mem.h"` 这类相对路径改成了 `"libavutil/mem.h"`。
- 和 4.4 相比：6.0 的 `fftools/` 新增了 `opt_common.c/h`，通用选项从 `cmdutils` 中拆了出来；部分 API 有废弃或签名变化；
  `config.h` 和编译选项强相关，不能复用 4.4 的。

## 参考资料

- [ffplay.c 源码分析](https://www.cnblogs.com/juju-go/p/16489044.html)
- [AVFifoBuffer](https://ffmpeg.xianwaizhiyin.net/api-ffmpeg/avfifobuffer.html)
- [ffplay Mac CLion Debug 调试](https://cfm880.github.io/2019/04/27/audio_video/001_ffplay_clion/)
- [./configure && make && make install 详解](https://www.cnblogs.com/dsc65749924/p/5852177.html)
