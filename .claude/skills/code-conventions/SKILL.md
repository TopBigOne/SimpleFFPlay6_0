---
name: code-conventions
description: Use when writing, refactoring or splitting C code in this project (new functions, extracted helpers, renamed variables/structs, new modules), or when writing function/file comments. 规定命名必须见名知意、注释遵循项目 Doxygen 规范。
---

# 编码规范：见名知意 + 注释规范

新写、重构、拆分代码时都要遵守。重构时起的名字和写的注释，要和手写的代码同样认真。

## 一、命名：见名知意

**原则：只看名字，不看注释和函数体，就能知道它做什么、返回什么。**

### 函数
1. **动词开头，说清楚做了什么**，不要只写一个泛泛的名词或动词。
   - ✗ `read_loop` → ✓ `read_and_dispatch_packets`（不只是"读"，还要分发到队列）
   - ✗ `read_packet` → ✓ `read_packet_with_timeout`（名字要体现和普通读包的区别）
   - ✗ `dispatch_packet` → ✓ `enqueue_packet_to_stream_queue`
2. **不要用 `handle_xxx`、`process_xxx`、`do_xxx`、`xxx_state` 这类含糊的词**，写出具体动作。
   - ✗ `handle_seek_request` → ✓ `perform_seek_request`
   - ✗ `handle_pause_state` → ✓ `update_demuxer_pause_state`
   - ✗ `handle_playback_end` → ✓ `loop_or_exit_on_playback_end`
   - ✗ `handle_read_error` → ✓ `handle_eof_or_read_error`（实在要用 handle，就写明处理的是什么）
3. **返回布尔值的函数用 `is_` / `has_` / `xxx_are_` 这类判断式**：`packet_queues_are_full`、`packet_is_in_play_range`、`is_fatal_open_error`。
4. **名字里出现 `and`，说明一个函数做了两件事，应该拆开**。
   - ✗ `remember_stream_and_get_forced_codec` → ✓ 拆成 `record_last_opened_stream` + `get_forced_codec_name`
   - 例外：两步本来就是一件事的组成部分，比如 `create_and_open_decoder_context`、`read_and_dispatch_packets`。
5. **名字要体现和相似函数的区别**：已经有 `open_input`（重连用）时，新的首次连接函数叫 `open_input_first_time`，不要叫 `open_first_input` 这种容易和前者混淆的名字。
6. **名字要说清楚具体在配置什么**：✗ `configure_read_buffering` → ✓ `configure_infinite_buffer`；✗ `init_input_properties` → ✓ `init_playback_params_from_input`。

### 变量、结构体、枚举
- **局部变量写明是什么的结果**：✗ `ret2`、`video_ret` → ✓ `video_open_ret`。只在很短的作用域里用的 `i`、`ret`、`err` 可以保留。
- **结构体、枚举写明用途**：`ReadErrorAction`（读包出错后怎么办），枚举值带上前缀：`READ_ERROR_CONTINUE / STOP / FAIL`。
- **单位写进名字**：`_us`、`_ms`、`_sec`，例如 `LIVE_READ_TIMEOUT_US`、`latency_max_ms`。
- **沿用 FFmpeg 和 ffplay 的既有名字**（`ic`、`avctx`、`pkt`、`st_index`、`is`），不要为了改名而改名。

### 注释必须和名字对得上
调用处的注释、函数名、函数的 `@brief` 三者说的必须是同一件事：
```c
/* 阶段 3：循环读包，分发到各流的包队列，直到退出 */
ret = read_and_dispatch_packets(...);     // ✓ 名字和注释一致
```
```c
/* 阶段 3：读包 */
ret = read_loop(...);                     // ✗ 看不出"读包"和"loop"的关系，也没体现分发
```

### 改名时
- 先 `grep -rw 新名字 src origin`，确认没有和现有符号重名。
- 用整词替换，同时更新 `docs/`、`README.md` 里引用的函数名。
- 改完后重新编译；对行为做回归测试，见下面的"重构后验证"。

## 二、注释：项目 Doxygen 规范

和 `src/pipeline/decoder.h`、`src/demux/stream.h` 的写法保持一致：

```c
/**
 * @brief 一句话说明函数做什么（和函数名对得上）
 * @param[in]     is           播放状态
 * @param[in,out] pic          当前连接；重连成功后替换为新连接
 * @param[out]    out_avctx    成功时得到……
 * @return 0 = 成功；AVERROR_EXIT = ……；其他 <0 = ……
 * @note 补充说明，多条就写多个 @note；续行和上一行的正文对齐
 */
```

1. **每个参数都写 `@param`**，标明 `[in]`、`[out]` 或 `[in,out]`；说明文字列对齐。
2. **非 void 函数写 `@return`**，列出每种返回值的含义，不要只写"<0 = 失败"。
3. **补充说明放进 `@note`**，不要写在 `@brief` 下面的自由文本段里。
4. **static 辅助函数也要写全**。对外函数的注释只写在 `.h` 里，`.c` 里不重复。
5. **文件头**：`.h` 用 `/** @file @brief ... */`；从 ffplay.c 拆出来的 `.c` 保留 LGPL 版权说明，并注明是从哪里拆出的。
6. **分节标题**统一写成 `/* ---------------- 标题 ---------------- */`（16 个 `-`），和 `common/ffplay_common.h` 一致。
7. **结构体、枚举成员**用 `///<` 行尾注释。
8. 函数体内说明"为什么这么做"用 `//`，不要复述代码本身。

## 三、控制语句一律带 `{}`

`if`、`else if`、`else`、`for`、`while` 后面**必须**用 `{}`，哪怕只有一条语句；从 ffplay 搬过来、被重构到的代码也一样补上。

```c
// ✗
if (ret < 0)
    return ret;
for (i = 0; i < nb_streams; i++)
    ic->streams[i]->discard = AVDISCARD_ALL;
if (!codec) return NULL;

// ✓
if (ret < 0) {
    return ret;
}
for (i = 0; i < nb_streams; i++) {
    ic->streams[i]->discard = AVDISCARD_ALL;
}
if (!codec) {
    return NULL;
}
```

- `else` 和前面的 `}` 写在同一行：`} else {`、`} else if (...) {`。
- 不适用于 `do { ... } while (cond);` 末尾的 `while`，以及 `switch` 里的 `case X: return ...;`。
- 只加花括号不会改变编译结果。批量补完后，可以对比补之前和补之后的 `.o` 代码段（`otool -t`），确认完全一致。
- 注意原代码里"条件换行后 `{` 单独占一行"的写法（ffplay 字幕过期判断就是这样），自动补括号容易再套一层 `{`，补完先编译。

## 四、重构后验证

拆分或改名只改结构，不改行为。验证方法：
1. 先 `rm cmake-build-debug/SimpleFFPlay6_0` 再编译，**避免编译失败时用旧的可执行文件测出假的"通过"**。
2. 用重构前的版本编一份对照程序，同样的参数分别运行，`diff` 两边的日志。覆盖这些场景：正常播放、`-ss` 到片尾、`-nodisp`、不存在的文件、无效选项、`-vcodec` 不存在的解码器、`-ast` 匹配不到、`-lowlatency` 连不上的 rtsp 地址（走重连后放弃）。
3. 拆函数时把 `goto` 改成返回值或枚举（如 `VideoFrameAction`），**取反条件要保持语义**：浮点比较不能把 `a >= b` 改写成"`a < b` 就返回"，NaN 时两者结果不同，要写成 `!(a >= b)`。
4. 音频改动可以用 `SIMPLEFFPLAY_TEST_AUDIO_DUMP=<文件>` 导出送给声卡的 PCM，新旧两版去掉首尾静音后应逐字节相同。
5. 时序相关的计数（显示 / 丢帧数、重连次数）每次运行都会抖动，要新旧交替各跑几次比较分布，不能只跑一次就下结论。
