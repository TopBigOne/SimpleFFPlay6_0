# 解码管线图解：PacketQueue、Decoder、serial 与音画同步

这篇讲清楚 `src/pipeline/packet_queue.c` 和 `src/pipeline/decoder.c` 在整个播放器里处在什么位置，以及它们和下面几件事的关系：

- 视频解码（`video_thread`）
- 画面渲染（`video_refresh` → `video_display`）
- serial（序列号 / 代号）管理
- 音视频同步（三个时钟、`compute_target_delay`）

建议按顺序读，每一节配一张图。代码位置都相对 `src/`。

| 图 | 内容 |
| --- | --- |
| [01_overview.svg](01_overview.svg) | 全景：5 个线程、6 个队列、3 个时钟 |
| [02_packet_queue.svg](02_packet_queue.svg) | PacketQueue 内部结构与每个函数对 serial 的影响 |
| [03_decoder_flow.svg](03_decoder_flow.svg) | `decoder_decode_frame` 的"收帧 ⇄ 送包"循环 |
| [07_frame_queue.svg](07_frame_queue.svg) | FrameQueue 环形缓冲与 keep_last |
| [04_serial_seek.svg](04_serial_seek.svg) | 一次 seek 之后，旧数据怎么被逐层扔掉 |
| [05_clock.svg](05_clock.svg) | Clock 的数学模型与 audclk 的延迟补偿 |
| [06_video_refresh_sync.svg](06_video_refresh_sync.svg) | `video_refresh` 每一轮的决策与音画同步 |

---

## 1. 先看全景：谁在哪个线程里

![全景](01_overview.svg)

整个播放器就是一条流水线，**每两级之间隔着一个带锁的队列**：

```
read_thread ──PacketQueue──▶ 解码线程 ──FrameQueue──▶ 声卡回调 / video_refresh ──▶ 扬声器 / 屏幕
  (读线程)     (压缩包)      (decoder.c)    (解码后的帧)        (消费端)
```

| 线程 | 入口 | 干什么 | 读 / 写哪个队列 |
| --- | --- | --- | --- |
| 读线程 | `demux/read_thread.c` `read_thread` | `av_read_frame` 读包，按流分发；处理 seek | 写 3 个 PacketQueue |
| 视频解码线程 | `video/video_decoder_thread.c` `video_thread` | 调 `decoder_decode_frame` 解出帧，冻结检查、滤镜，放进 pictq | 读 video packetq，写 pictq |
| 音频解码线程 | `audio/audio_decoder_thread.c` `audio_thread` | 同上，音频版 | 读 audio packetq，写 sampq |
| 字幕解码线程 | `subtitle/subtitle_thread.c` | 同上，字幕版 | 读 subtitle packetq，写 subpq |
| SDL 音频线程 | `audio/audio_output.c` `sdl_audio_callback` | 声卡要数据时取帧、重采样，**更新 audclk** | 读 sampq |
| 主线程 | `ui/event_loop.c` → `video/video_refresh.c` | 处理按键；最多每 10ms 调一次 `video_refresh`，决定显示哪帧，**更新 vidclk** | 读 pictq、subpq |

**`packet_queue.c` 和 `decoder.c` 的位置**：

- `packet_queue.c` 是第 1 级和第 2 级之间的那根管子，3 个流各一根。
- `decoder.c` 不是一个线程。它是一套函数，**运行在 3 个解码线程里**，负责"从 PacketQueue 取包 → 喂给 FFmpeg 解码器 → 拿回 AVFrame"这一步。`video_thread` 拿到帧之后的事（冻结、早丢帧、滤镜、入 pictq）不归它管。
- 三个 Decoder 实例分别叫 `audio_track.decoder`、`video_track.decoder`、`subtitle_track.decoder`，在 `demux/stream.c` 打开流时用 `decoder_init` + `decoder_start` 创建。

**队列之间怎么互相等**（背压）：

- 帧队列满了（pictq 只有 3 格）→ 解码线程阻塞在 `frame_queue_peek_writable` → 不再取包。
- 包队列攒够了 → 读线程 `packet_queues_are_full` 返回真 → 每次等 10ms。
- 包队列被取空了 → 解码器 `SDL_CondSignal(empty_queue_cond)`。这个条件变量就是 `read.continue_read_cond`，读线程被提前叫醒，马上接着读（图中红色虚线）。

---

## 2. PacketQueue：一根带"代号"的管子

![PacketQueue](02_packet_queue.svg)

结构很简单：一个 `AVFifo` 加一把 mutex 和一个 cond。特别之处只有一点：**每个包入队时都被盖上当前的 `q->serial`**（`MyAVPacketList.serial`）。

关键函数：

- `packet_queue_put`：读线程调用。包移进 FIFO，盖戳 `pkt1.serial = q->serial`，然后 signal。
- `packet_queue_get(q, pkt, block, &serial)`：解码器调用。取出包，**同时把这个包的 serial 告诉调用者**。队列空且 `block=1` 时睡在 cond 上。
- `packet_queue_flush`：释放所有包，然后 **`serial++`**。
- `packet_queue_start`：`abort_request = 0`，同样 `serial++`。打开流时由 `decoder_start` 调用。
- `packet_queue_abort`：置 `abort_request = 1` 并唤醒等待者。之后 `get` 返回 -1，FrameQueue 的 `peek_writable` / `peek_readable` 返回 NULL，所有线程都能退出。
- `packet_queue_put_nullpacket`：放一个 `data == NULL` 的空包，意思是"流结束了"。解码器收到后会把内部缓存的帧全部吐出来。在 EOF 和封面图时使用。

**为什么 flush 要 `serial++`，而不是把所有东西都清掉？** 因为 flush 只够得着自己队列里的包。flush 的那一刻：

- 解码器（FFmpeg 内部）还缓着参考帧和重排中的 B 帧，
- pictq 里还躺着最多 3 帧旧画面，
- sampq 里还有旧的音频，
- 时钟还停在旧的时间上。

这些东西分别属于别的线程，没法一把锁全部清掉。所以 flush 只做一件便宜的事：把代号加 1。下游每个环节把自己手里数据的 serial 和 `packetq.serial` 比一下，不相等就知道"这是上一代的东西"，自己扔掉。第 5 节专门讲这件事。

---

## 3. Decoder：`decoder_decode_frame` 的收帧 ⇄ 送包循环

![decoder_decode_frame](03_decoder_flow.svg)

FFmpeg 的解码 API 把"送包"和"收帧"拆开了：

- `avcodec_send_packet`：往解码器里塞一个压缩包。
- `avcodec_receive_frame`：从解码器里拿一帧。

两者不是一一对应的：H.264 有 B 帧时，送进去好几个包才出第一帧；一个音频包可能解出多帧。所以 `decoder_decode_frame` 写成一个循环（`pipeline/decoder.c:281`）：

1. **先收帧**（`receive_frame_from_decoder`）。前提是解码器正在处理的包属于当前代（`decoder.c:287`）。收到帧返回 1；收到 EOF 时记 `finished = pkt_serial` 并返回 0；收到 EAGAIN 说明解码器要更多数据，进入下一步。
2. **取包**（`fetch_packet_of_current_serial`）。从 PacketQueue 取一个**属于当前代**的包，旧代的包直接扔掉。
3. **送包**（`send_packet_to_decoder`）。送进解码器，然后回到第 1 步。

这个函数里有 **3 处 serial 检查**，正是 serial 机制在解码器一侧落地的地方：

| 位置 | 检查什么 | 作用 |
| --- | --- | --- |
| `decoder.c:287` | `queue->serial == pkt_serial` | 解码器手里还是上一代的数据时，不从它那里收帧 |
| `decoder.c:224` | 新取到的包的 serial ≠ 上一个包 | `reset_decoder_on_serial_change` → `avcodec_flush_buffers`，清空解码器内部缓存。**seek 之后"解码器被 flush"就发生在这里** |
| `decoder.c:228` | `queue->serial == pkt_serial` | 包在 flush 之前就被取出来了（或者 flush 和 get 正好交错），扔掉，继续取 |

本项目在原版 ffplay 基础上加了两点：

- **硬解下载**：VideoToolbox 解出的帧在 GPU 上，`transfer_hw_frame_to_memory` 把它下载成内存帧（通常是 NV12）。
- **损坏标记**：包上带 `AV_PKT_FLAG_CORRUPT`，或者送包失败时，记 `corrupt_pending = 1`，下一个解出的帧打上 `FF_DECODE_ERROR_INVALID_BITSTREAM`。`video_thread` 的 `frame_integrity_ok` 据此决定是否冻结画面、等关键帧（"丢包不花屏"）。

### decoder.c 之外，video_thread 还做了什么

`video/video_decoder_thread.c` 的主循环：

```
get_video_frame()
  ├─ decoder_decode_frame()            ← decoder.c
  ├─ frame_integrity_ok()              冻结检查：坏帧丢掉，等下一个关键帧（serial 变化后也先等关键帧）
  └─ 早丢帧（-framedrop）              帧 pts 已经落后主时钟就不入队；要求 pkt_serial == vidclk.serial
filter_and_queue_video_frame()        滤镜；serial 变了就重建滤镜图
  └─ queue_picture(..., serial)        frame_queue_peek_writable → 填 Frame → frame_queue_push
```

`queue_picture` 把 `decoder.pkt_serial` 写进 `Frame.serial`。**包的代号就这样传到了帧上**，下游的 `video_refresh` 靠它判断帧是否过期。

---

## 4. FrameQueue：屏幕上那一帧也住在队列里

![FrameQueue](07_frame_queue.svg)

`frame_queue.c` 是解码线程和消费端之间的环形缓冲。pictq 有 3 格，sampq 有 9 格，subpq 有 16 格。理解它的关键是 **keep_last / rindex_shown**：

- 视频和音频队列开了 `keep_last`。一帧被"显示"（`frame_queue_next`）的第一次，只把 `rindex_shown` 置 1，**帧不释放，读指针也不动**。
- 于是 `queue[rindex]` 就是"屏幕上正在显示的那一帧"，用 `frame_queue_peek_last()` 取到。`video_display()` 画的永远是它（`video/video_render.c:259`）。
- `frame_queue_peek()` = `queue[rindex + rindex_shown]`，是下一帧待显示的帧。
- 这样做有三个用处：暂停时或窗口重绘时可以重画；`vp_duration(lastvp, vp)` 能用两帧 pts 之差算出上一帧该显示多久；也能拿 `lastvp->serial` 判断是否跨代。

锁只保护 `size`，cond 用来让"满了的写方"和"空了的读方"互相等待。等待时判断的是 `f->pktq->abort_request`。这就是 FrameQueue 初始化时要传入对应 PacketQueue 指针的原因：**退出信号统一由包队列发出**。`decoder_abort` 先 `packet_queue_abort`，再 `frame_queue_signal` 唤醒可能睡在帧队列上的线程，最后等线程退出。

---

<a name="serial"></a>

## 5. serial：贯穿全链路的"代号"

![serial 机制](04_serial_seek.svg)

### 一句话

> **`packetq.serial` 是"当前这一代"的唯一真相。** 所有数据（包、解码器状态、帧、时钟）都带着自己出生时的代号，用的时候和 `packetq.serial` 比一下，不相等就是过期的。

### 代号怎么一路传下去

```
packet_queue_put        包.serial    = packetq.serial          （packet_queue.c:18）
packet_queue_get        decoder.pkt_serial = 包.serial          （packet_queue.c:145）
queue_picture           Frame.serial = decoder.pkt_serial       （video_decoder_thread.c:218）
audio_thread            af->serial   = decoder.pkt_serial       （audio_decoder_thread.c:47）
video_refresh 显示时     vidclk.serial = Frame.serial            （video_refresh.c:186）
声卡回调                 audclk.serial = audio_out.clock_serial = af->serial（audio_output.c:240, 424）
```

### 谁会让 serial 加 1

| 场景 | 代码 |
| --- | --- |
| 用户 seek（← → 键、拖动） | 主线程 `stream_seek` 只置 `seek_req`。读线程 `perform_seek_request`（`demux/read_thread.c:141`）执行 `avformat_seek_file` 后 flush 三个包队列 |
| `-lowlatency` 积压过多，跳到关键帧 | `live_on_packet`（`read_thread.c:40`）flush 三个包队列 |
| 看门狗一级恢复 | `live/live_watchdog.c` flush 三个包队列 |
| 二级恢复 / 重连 | `stream_component_close` → `decoder_abort`（flush），之后重新打开时 `decoder_start` → `packet_queue_start`（serial 再 +1） |
| 打开流 | `decoder_start` → `packet_queue_start` |

### seek 之后，每一层怎么发现自己过期了

拿 seek 来走一遍（图中三行）：

1. **seek 前**：一切都是 s2。
2. **读线程刚 flush 完**：packetq 清空，`serial = 3`，新位置的包开始带着 s3 进来。这时解码器、pictq、vidclk 还都是 s2，读线程够不着它们。不过 `get_clock(&vidclk)` 已经开始返回 NAN（`sync/clock.c:9`），因为 `vidclk.serial(2) != *queue_serial(3)`。同步逻辑遇到 NAN 就不做校正，不会被旧时间误导。
3. **几毫秒后，各层自己清理**：
   - 解码线程 `get` 到第一个 s3 包，发现和上一个包不同代，`avcodec_flush_buffers`（`decoder.c:224`）。
   - 滤镜发现 serial 变了，重建滤镜图（`video_decoder_thread.c:251`）。
   - `video_refresh` 看到队首帧 `vp->serial != packetq.serial`，`frame_queue_next` 把它扔掉（`video_refresh.c:268`）。
   - 第一个 s3 帧到达时，`lastvp->serial != vp->serial`，于是 `frame_timer = now` 重新计时（`video_refresh.c:273`），不会因为"上一帧显示了很久"而误判落后、连续丢帧。
   - 音频回调跳过 s2 的音频帧（`audio_output.c:116-130`）。
   - 第一个 s3 帧上屏后 `set_clock(vidclk, pts, 3)`，时钟恢复有效。

<a name="serial-checks"></a>

### 所有比较 serial 的地方

| 位置 | 比较 | 不相等时 |
| --- | --- | --- |
| `pipeline/decoder.c:287` | `queue->serial` vs `pkt_serial` | 不收帧，先取新包 |
| `pipeline/decoder.c:224` | 新包 vs 上一个包 | flush 解码器，清 `finished` / `next_pts` / `corrupt_pending` |
| `pipeline/decoder.c:228` | `queue->serial` vs 包 | 扔掉旧包 |
| `video/video_decoder_thread.c:86` | `pkt_serial` vs `freeze.last_pkt_serial` | 冻结逻辑：先等关键帧 |
| `video/video_decoder_thread.c:166` | `pkt_serial` vs `vidclk.serial` | 不同代时不做早丢帧 |
| `video/video_decoder_thread.c:251, 334` | 建滤镜图时的 serial | 重建滤镜图；不再取旧滤镜的输出 |
| `audio/audio_decoder_thread.c:70, 146` | 同上，音频 | 同上 |
| `video/video_refresh.c:268` | `vp->serial` vs `packetq.serial` | 丢掉旧帧 |
| `video/video_refresh.c:273` | `lastvp->serial` vs `vp->serial` | `frame_timer` 重新计时 |
| `video/video_refresh.c:34` | 两帧 serial | 跨代的帧时长算 0 |
| `video/video_refresh.c:236` | `sp->serial` | 旧字幕出队 |
| `audio/audio_output.c:116-134` | `af->serial` vs `packetq.serial` | 跳过旧音频帧，标记不连续（淡入淡出） |
| `sync/clock.c:9` | `clock.serial` vs `*queue_serial` | `get_clock` 返回 NAN |
| `demux/read_thread.c:223` | `decoder.finished` vs `packetq.serial` | 判断本代是否播完（旧的 EOF 标记不算数） |
| `pipeline/frame_queue.c` `frame_queue_last_pos` | 帧 serial vs `pktq->serial` | 按字节 seek 时不用旧帧位置 |

---

## 6. 时钟：把"播到哪了"变成可以随时读的值

![Clock](05_clock.svg)

`Clock` 只记录一次采样："系统时间 `last_updated` 时播到了 `pts`"。之后任何时候读，都按真实时间往前推算：

```c
get_clock = pts_drift + now                          // pts_drift = pts - last_updated
          - (now - last_updated) * (1 - speed)       // speed != 1 时修正（外部时钟变速）
```

另外两条规则：暂停时返回 `pts`；**`*queue_serial != serial` 时返回 NAN**。`init_clock` 把 `queue_serial` 绑定到对应包队列的 `serial` 字段（`demux/stream.c:379-381`），所以包队列一 flush，时钟立刻失效。

三个时钟：

| 时钟 | 谁更新 | 值是什么 |
| --- | --- | --- |
| `audclk` | `sdl_audio_callback` 每次回调（`audio_output.c:424`） | 喇叭**此刻真正在响**的那个采样的 pts |
| `vidclk` | `video_refresh` 选中一帧显示时（`video_refresh.c:186`） | 屏幕上那帧的 pts |
| `extclk` | 前两者每次更新后 `sync_clock_to_slave`；seek 时直接设为目标时间 | 跟随者。`-sync ext` 时它是主时钟，并按缓存水位微调速度 |

`audclk` 要减去一段时间。`audio_out.clock` 是"最后解出的那帧的结束 pts"，可这之前的数据有一部分还在 `audio_out.buf` 里没交出去（`write_buf_size`），另一部分在声卡硬件缓冲里（按 2 个周期估算，`2 * hw_buf_size`）。减掉这两段，才是喇叭此刻的位置。

**主时钟**由 `get_master_sync_type` 决定。默认 `-sync audio`：有音频就用 `audclk`，没有就退到 `extclk`。主时钟只被读，其余的去追它。

---

## 7. video_refresh：每一轮决定"画不画"，音画同步就藏在 delay 里

![video_refresh 与同步](06_video_refresh_sync.svg)

主线程的事件循环（`ui/event_loop.c:50`）在没有事件时反复调用 `video_refresh(is, &remaining_time)`，然后睡 `remaining_time`（最多 10ms）。`video_refresh` 的核心是 `advance_video_frame_queue`（`video_refresh.c:254`）。它每轮只回答一个问题：**队首这帧现在显示、继续等，还是丢掉？**

1. 队列里没有新帧：返回，屏幕保持上一帧。
2. `vp = peek()`（待显示的帧），`lastvp = peek_last()`（屏幕上的帧）。
3. **serial 检查**：`vp` 是旧代的就扔掉；`lastvp` 和 `vp` 不同代就把 `frame_timer` 重置为当前时间。
4. `delay = compute_target_delay(vp_duration(lastvp, vp))`，即上一帧"应该"显示多久，再按主时钟修正。
5. `now < frame_timer + delay`：还没到时间，算出还要等多久写进 `remaining_time`，返回。
6. 到时间了：`frame_timer += delay`，`set_clock(vidclk, vp->pts, vp->serial)`。
7. 如果连 `vp` 的显示时段都已经过了，并且后面还有帧、允许 framedrop：把 `vp` 也扔掉，从头再来（晚丢帧）。
8. `frame_queue_next`，`force_refresh = 1`。接着由 `video_display()` 把 `peek_last()`（也就是刚才的 `vp`）上传纹理并 Present。

### 音画同步：`compute_target_delay`（`sync/av_sync.c:60`）

默认音频是主时钟。声卡按自己的节奏要数据，音频从不等待，**只有视频去追音频**。追的手段就是调整上一帧的显示时长 `delay`：

```
diff      = vidclk - 主时钟（audclk）     // <0 画面慢了，>0 画面快了
threshold = clamp(delay, 40ms, 100ms)

diff <= -threshold           → delay = max(0, delay + diff)    画面慢：缩短，下一帧立刻上
diff >= +threshold
    且 delay > 100ms         → delay = delay + diff            低帧率：只多等差值
    否则                     → delay = 2 * delay               画面快：上一帧多停一帧
其他                         → delay 不变
```

`diff` 为 NAN（时钟过期，比如刚 seek 完）或者 `|diff|` 超过 `max_frame_duration` 时不做修正。这里 serial 和同步又接上了：过期的时钟不参与同步。

还有两个丢帧点，都是为了追赶：

- **早丢帧**，在解码线程里（`video_decoder_thread.c:161`）：帧刚解出来，pts 就已经落后主时钟，干脆不入队，省掉滤镜和上传的开销。
- **晚丢帧**，在 `video_refresh` 的第 7 步：入队了，但轮到它时它的显示时段已经过去。

反过来，用 `-sync video` 或 `-sync ext` 时，音频不是主时钟。这时 `synchronize_audio`（`av_sync.c:93`）计算 `audclk - 主时钟` 的平均差，让 swr 多输出或少输出最多 ±10% 的采样，把音频慢慢拉回主时钟。

`-lowlatency` 时，第 4、5、7 步改成按截止时间 `render_time = pts + base + target` 判断（`decide_frame_action_by_render_deadline`），详见 [live_catchup_algorithm.md](../live_catchup_algorithm.md)。

---

## 8. 一帧视频的一生（把上面串起来）

假设当前 `video packetq.serial = 5`：

1. **读线程**：`av_read_frame` 读到一个视频包，调 `packet_queue_put`，包被盖上 `serial = 5`，入队并 signal。
2. **视频解码线程**：`decoder_decode_frame` 先尝试收帧，得到 EAGAIN，于是 `fetch_packet_of_current_serial` → `packet_queue_get`，拿到包和 `pkt_serial = 5`。代号没变，不 flush，`send_packet_to_decoder` 把包送进去。下一轮 `receive_frame_from_decoder` 收到一帧，返回 1。
3. **视频解码线程**：`frame_integrity_ok` 检查完整性；早丢帧判断时 pts 没落后；过滤镜；`queue_picture` 等到 pictq 有空位，填入 `pts / duration / serial = 5`，再 `frame_queue_push`。
4. **主线程**：几轮 `video_refresh` 里，这帧都在队首等待，`now < frame_timer + delay`。`delay` 由 `compute_target_delay` 按 `vidclk - audclk` 修正过。
5. **主线程**：到点了，`set_clock(vidclk, pts, 5)`，`frame_queue_next`（它变成 `rindex` 处的"上一帧"），`video_display` 用 `peek_last()` 取到它，上传纹理，Present。
6. **主线程**：下一帧显示时，`frame_queue_next` 才真正 `av_frame_unref` 掉它，腾出一格。正在 `peek_writable` 上等的解码线程被唤醒。

如果第 2 步到第 5 步之间用户按了 seek，serial 变成 6，这帧会在第 5 步被 `vp->serial != packetq.serial` 拦下扔掉，永远不会上屏。

---

## 9. 常见疑问

**Q：既然 seek 要清掉一切，为什么不在 seek 时直接清空帧队列、flush 解码器？**
A：解码器只能在解码线程里安全使用（`avcodec_*` 不是线程安全的），帧队列的读指针归主线程或音频线程。跨线程去清，要么加大锁，要么有竞态。serial 让每个线程在自己的循环里自己清，不需要额外的锁。

**Q：`decoder.c:287` 和 `decoder.c:228` 看起来是同一个判断，为什么要做两次？**
A：判断的时机不同。`:228` 在取包时：拿到旧包就扔。`:287` 在收帧前：包在被取出、送进解码器之后才发生了 flush，这时解码器里装的是旧数据，不能再从它那里收帧，要先去取新包。新包一到，`:224` 就会 flush 解码器。

**Q：`empty_queue_cond` 和 `continue_read_cond` 是什么关系？**
A：是同一个条件变量。`decoder_init` 时传入的就是 `is->read.continue_read_cond`。读线程在队列满时睡在它上面（每次最多 10ms）；解码器发现包队列空了就 signal 它，读线程被提前叫醒继续读，避免解码饿着。

**Q：为什么 `get_clock` 返回 NAN 而不是旧值？**
A：旧值属于上一代时间轴。比如 seek 前 vidclk = 120s，seek 到 10s 后，如果还返回 120 附近的值，`compute_target_delay` 会以为视频超前了 110 秒。NAN 让所有使用者都跳过校正，等新一代的第一帧把时钟重新设好。

**Q：`finished` 为什么存的是 serial 而不是一个布尔值？**
A：EOF 是"某一代"的 EOF。播完后用 `-loop` seek 回开头，serial 变了，`finished == packetq.serial` 自动不成立，不用手动清标记（`read_thread.c:223`）。

**Q：pictq 只有 3 格，会不会太小？**
A：缓冲主要放在包队列里（压缩数据小）。帧队列只需要"上一帧 + 一两帧余量"，帧多了只会增加延迟和内存。

---

## 代码索引

| 主题 | 文件 |
| --- | --- |
| 包队列 | `pipeline/packet_queue.c/.h` |
| 解码器封装 | `pipeline/decoder.c/.h` |
| 帧队列 | `pipeline/frame_queue.c/.h` |
| 读线程、seek | `demux/read_thread.c` |
| 打开流、建队列、建时钟 | `demux/stream.c` |
| 视频解码线程 | `video/video_decoder_thread.c` |
| 显示决策 | `video/video_refresh.c` |
| 渲染 | `video/video_render.c` |
| 音频解码线程 / 声卡回调 | `audio/audio_decoder_thread.c`、`audio/audio_output.c` |
| 时钟 | `sync/clock.c` |
| 同步算法 | `sync/av_sync.c` |
| 事件循环 | `ui/event_loop.c` |
| 全局状态 | `player/video_state.h` |
