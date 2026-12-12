# 01 · serial：三个 serial 怎么配合着让旧数据作废

> 讲 `PacketQueue.serial`、`MyAVPacketList.serial`、`Decoder.pkt_serial` 三个变量：各是什么，谁写谁读，seek 时怎么一步步变化，少了任何一个会出什么问题。
> 下游的帧、时钟怎么继续用 serial，见 [docs/pipeline 第 5 节](../../pipeline/README.md#5-serial贯穿全链路的代号)。

---

## 0. 术语

| 词 | 意思 |
| --- | --- |
| **serial（代号）** | 一个只增不减的 `int`。"一代" = 两次清空包队列之间读进来的所有数据。 |
| **flush 包队列** | `packet_queue_flush`：释放队列里所有包，然后 `serial++`。发生在 seek、`-lowlatency` 跳关键帧、看门狗恢复时。 |
| **flush 解码器** | `avcodec_flush_buffers`：清空 FFmpeg 解码器内部缓存的参考帧、B 帧重排队列、待输出的帧。和上一条是两回事。 |
| **读线程** | `read_thread`，唯一往包队列里放包（put）、也是唯一 flush 包队列的线程。 |
| **解码线程** | 每路流一个（音频 / 视频 / 字幕），唯一从包队列取包（get）的线程。 |
| **①②③** | 本文用这三个编号指代三个变量，见第 2 节。 |

## 一句话回答

> 包队列有一个"当前代号" ①；每个包入队时抄一份盖在包上 ②；解码线程取包时把包上的代号记到自己身上 ③。seek 时读线程只做一件事：清空包队列并把 ① 加 1。解码线程每取一个包，就拿 ③ 和上一次比（变了就 flush 解码器），再拿 ③ 和 ① 比（不等就扔掉这个包）。读线程从头到尾不碰解码器。

---

## 1. 要解决什么问题

用户在 10 秒处按 → 跳到 20 秒。这一刻，10 秒附近的旧数据散落在 4 个地方：

| 旧数据在哪 | 属于哪个线程 |
| --- | --- |
| 包队列里还没取走的包 | 共享，有 mutex |
| 解码线程刚取出、还没送进解码器的包（`d->pkt`） | 解码线程 |
| 解码器内部的参考帧、B 帧重排缓存 | 解码线程 |
| 帧队列里已解码、待显示的帧；时钟的值 | 解码线程 / 主线程 / 声卡回调线程 |

seek 由读线程执行（`perform_seek_request`）。读线程只能安全地清空第一项，因为只有包队列有锁保护。剩下三项都在别的线程手里，读线程去清就是数据竞争。要清，就得让那些线程停下来等它，而音频回调线程是不能阻塞的。

**ffplay 的做法：读线程不去清别人的东西，只把代号加 1。每个线程用自己的数据时比较一下代号，不等就知道自己手里的是上一代的东西，自己扔掉。**

---

## 2. 三个变量各是什么

![三个 serial](01_serial_three_vars.svg)

```c
// src/pipeline/packet_queue.h
typedef struct MyAVPacketList {
    AVPacket *pkt;
    int serial;           ///< ② 入队时队列的 serial
} MyAVPacketList;

typedef struct PacketQueue {
    AVFifo *pkt_list;     ///< 存 MyAVPacketList 的 FIFO
    ...
    int serial;           ///< ① 当前代号，flush 时 +1
    ...
} PacketQueue;

// src/pipeline/decoder.h
typedef struct Decoder {
    ...
    int pkt_serial;       ///< ③ 当前包的 serial
    int finished;         ///< 解码到 EOF 时等于 pkt_serial
    ...
} Decoder;
```

| | ① `PacketQueue.serial` | ② `MyAVPacketList.serial` | ③ `Decoder.pkt_serial` |
| --- | --- | --- | --- |
| 回答的问题 | 现在是第几代？ | 这个包是哪一代的？ | 解码线程手里的包、解码器内部的状态是哪一代的？ |
| 有几份 | 每个包队列一份（音频 / 视频 / 字幕各一个队列） | 每个包一份 | 每个解码器一份 |
| 谁写 | 读线程 | 读线程 | 解码线程 |
| 什么时候变 | `flush`、`start` 时 +1 | `put` 时抄 ①，之后不变 | 每次 `get` 被覆盖成取出那个包的 ② |
| 初始值 | 0（`memset`），打开流时 `start` 变成 1 | — | -1（`decoder_init`） |

三处写入的代码，全部在 mutex 里：

```c
// packet_queue.c:18  put：盖戳（② = ①）
pkt1.pkt = pkt;
pkt1.serial = q->serial;

// packet_queue.c:91-99  flush：清空 + 换代（① + 1）
SDL_LockMutex(q->mutex);
while (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0) {
    av_packet_free(&pkt1.pkt);
}
q->nb_packets = 0;
q->size = 0;
q->duration = 0;
q->serial++;
SDL_UnlockMutex(q->mutex);

// packet_queue.c:147-150  get：把包上的戳交给调用者（③ = ②）
av_packet_move_ref(pkt, pkt1.pkt);
if (serial) {
    *serial = pkt1.serial;      // 调用方传进来的是 &d->pkt_serial
}
```

**③ 为什么不只是"手里这个包的代号"**：解码器是有状态的。H.264 的 P 帧要参考前面的帧，B 帧要等后面的帧才能输出，所以送进解码器的包会在它内部留下状态。③ 记录的是"最近送进解码器的包是哪一代"，也就等于"解码器内部的状态是哪一代"。这正是要用它决定"要不要 flush 解码器"的原因。

---

## 3. 一次 seek 的完整时序

![seek 时序](01_serial_timeline.svg)

图里故意挑了最难的时序：解码线程刚 `get` 出旧包 P3，还没执行下一行，读线程就 flush 了。逐步看：

| 时刻 | 发生了什么 | ① | ③ |
| --- | --- | --- | --- |
| t0 | `packet_queue_init` 清零；`decoder_init` 置 ③ = -1 | 0 | -1 |
| t1 | 打开流：`decoder_start` → `packet_queue_start`，① + 1 | 1 | -1 |
| t2 | 读线程 put P1、P2（戳 1）。解码线程 get P1：③ 从 -1 变成 1，**不等 → flush 解码器**（解码器是空的，无害） | 1 | 1 |
| t3 | 解码线程 get P3 返回，锁已释放，P3 在 `d->pkt` 里 | 1 | 1 |
| t4 | **用户 seek**。读线程 flush：释放 P4，① 变 2。P3 不在队列里，flush 够不着它 | 2 | 1 |
| t5 | 解码线程执行 `decoder.c:229`：① 是 2，③ 是 1，**不等 → 扔掉 P3**，重新取包 | 2 | 1 |
| t6 | get 到新位置的 Q1（戳 2）：③ 从 1 变 2，**不等 → `avcodec_flush_buffers`**，清掉第 1 代的参考帧 | 2 | 2 |
| t7 | ① == ③，把 Q1 送进解码器；下一轮从解码器收到的帧打上 serial = 2 | 2 | 2 |

两个要点：

- **t5 和 t6 是两次不同的检查**，一个扔包，一个清解码器。为什么要分开，见第 4 节。
- **flush 解码器是解码线程自己做的**（t6），读线程从头到尾没碰过 `AVCodecContext`。FFmpeg 的 `AVCodecContext` 不是线程安全的，两个线程同时操作它会崩溃。

---

## 4. 解码线程里的三处检查

![三处检查](01_serial_decoder_checks.svg)

全部在 [decoder.c](../../../src/pipeline/decoder.c) 里：

```c
// decoder.c:212  取一个属于当前代的包
static int fetch_packet_of_current_serial(Decoder *d)
{
    for (;;) {
        if (d->queue->nb_packets == 0) {
            SDL_CondSignal(d->empty_queue_cond);
        }
        if (d->packet_pending) {
            d->packet_pending = 0;                // 上次被解码器拒收的包，③ 不变
        } else {
            int old_serial = d->pkt_serial;
            if (packet_queue_get(d->queue, d->pkt, 1, &d->pkt_serial) < 0) {
                return -1;
            }
            if (old_serial != d->pkt_serial) {    // 检查 B：③ 变了
                reset_decoder_on_serial_change(d); // → avcodec_flush_buffers
            }
        }
        if (d->queue->serial == d->pkt_serial) {  // 检查 C：① == ③
            return 0;
        }
        av_packet_unref(d->pkt);                  // 不等：旧包，扔掉再取
    }
}

// decoder.c:286  主循环
for (;;) {
    if (d->queue->serial == d->pkt_serial) {      // 检查 A：① == ③
        ret = receive_frame_from_decoder(d, frame, ret);
        if (ret != AVERROR(EAGAIN)) {
            return ret;
        }
    }
    if (fetch_packet_of_current_serial(d) < 0) {
        return -1;
    }
    ...send_packet_to_decoder(d);
}
```

| 检查 | 比较 | 不通过时 | 挡住的是什么 |
| --- | --- | --- | --- |
| **A** `decoder.c:288` | ① vs ③ | 不从解码器收帧，直接去取包 | flush 时解码器里还缓着上一代的帧。不收它们，等取到新包时随 B 一起清掉 |
| **B** `decoder.c:225` | 取包后的 ③ vs 取包前的 ③ | `reset_decoder_on_serial_change`：flush 解码器，`finished = 0`，`next_pts` 归位，`corrupt_pending = 0` | 解码器内部的旧参考帧。不清的话，新位置的 P 帧会参考旧位置的画面，seek 后花屏 |
| **C** `decoder.c:229` | ① vs ③ | 扔掉这个包，再取 | 竞态窗口里溜出来的旧包（时序图 t5），以及挂在 `packet_pending` 上的旧包 |

**为什么 B 和 C 不能合并**：它们比的东西不一样。

- B 比的是 ③ 和自己上一次的值，回答"解码器内部要不要清"。它只在代号变化的那一刻触发一次。
- C 比的是 ③ 和 ①，回答"这个包还要不要"。以时序图为例：t5 时 ③ 没变（P3 还是第 1 代），B 不会触发，但 P3 已经过期，只有 C 能把它挡住。
- 反过来，t6 时 Q1 通过了 C，但解码器里还是第 1 代的状态，只有 B 会去清它。

---

## 5. 少一个行不行

| 去掉 | 后果 |
| --- | --- |
| ① | 没有"当前是第几代"的基准，下游拿什么比都不知道。整个机制不存在。 |
| ③ | 解码线程不知道解码器内部是哪一代。seek 后不会调用 `avcodec_flush_buffers`，新位置的头几帧会参考旧位置的画面：花屏、马赛克，或者先吐出几帧旧画面。下游 `Frame.serial` 也没有来源。 |
| ②，改成 get 返回后再读一次 ① | **会出错**。get 返回后已经出了锁，这时读 ①，读到的可能是 flush 之后的新值。时序图 t3–t4 就是这样：P3 是旧包，get 返回后读 ① 得到 2，P3 会被当成新一代送进解码器。 |
| ②，改成在 get 的锁里读 ① | 结果正确：flush 会把旧包全部释放，所以锁里队列中的包一定属于当前代，读到的 ① 就等于 ②。ffplay 选择在 put 时盖戳，让包自己带着身份，这样更直观，也不依赖"flush 一定清干净"这个前提。 |
| 检查 C | 时序图里的 P3 会被送进解码器，seek 后先闪一帧旧画面，或者旧参考帧混进新位置。 |
| 检查 A | flush 时解码器里缓着的旧帧会被收出来，打上旧代号送进帧队列。下游 `video_refresh` 发现 `vp->serial != packetq.serial` 会扔掉它，所以不会错，只是白白浪费一次颜色转换和入队。**这是第二道防线，不是唯一一道。** |

最后一行说明了一个设计习惯：**每一层都按代号自己过滤，不假设上游已经过滤干净。** 解码线程挡住了绝大部分旧数据，帧队列、显示、音频回调、时钟各自还会再检查一遍（列表见 [pipeline 第 5 节](../../pipeline/README.md#所有比较-serial-的地方)）。原因是"检查之后、使用之前"总可能再发生一次 flush，任何一层都不能保证交给下游的数据在下游使用时仍然有效。

---

## 6. ③ 之后去了哪

③ 是代号从包传到帧的唯一通道：

```
② 包上的戳 ──get──▶ ③ d->pkt_serial ──┬──▶ Frame.serial（queue_picture，video_decoder_thread.c:50）
                                       ├──▶ af->serial（audio_decoder_thread.c:47）
                                       ├──▶ d->finished（收到 EOF 时，decoder.c:182）
                                       └──▶ 滤镜图建图时的 last_serial（变了就重建滤镜图）
Frame.serial ──显示时──▶ vidclk.serial（video_refresh.c:186）
af->serial ──声卡回调──▶ audclk.serial（audio_output.c:240, 424）
```

`d->finished = d->pkt_serial` 值得单独说一下。读线程判断"是否播完"用的是 `decoder.finished == packetq.serial`（`read_thread.c:223`）。如果解码器在第 1 代收到了 EOF，用户随后 seek 回开头（① 变成 2），旧的 `finished = 1` 和 ① 不等，就不会被误判成"播完了"。所以 EOF 标记也是按代算的。

主线程还会**预测**下一代：HUD 统计 seek 耗时时，在发出 seek 请求的那一刻记下 `seek_target_serial = packetq.serial + 1`（`hud.c:31`），之后第一帧 `serial >= 它` 的画面上屏，就算 seek 完成。之所以能这样预测，是因为 serial 只增不减，而且 seek 正好让它 +1。

---

## 7. 面试追问

**Q1：seek 时为什么不直接把解码器、帧队列也清掉？**
它们属于其他线程。读线程去清就是跨线程操作 `AVCodecContext`，它不是线程安全的；要加锁，就得让解码线程、主线程、声卡回调都在锁上等，而声卡回调不能阻塞。代号的做法是：写方只改一个整数，各线程在自己的执行流里检查、自己清理，没有跨线程操作。

**Q2：`packet_queue_start` 为什么也要 serial++？**
打开流（包括看门狗重建解码器、重连后重新打开）就是开始新的一代。+1 之后，解码线程取到的第一个包一定和 ③ 的旧值不同，必然触发一次 `reset_decoder_on_serial_change`。③ 初始化为 -1 也是为了这个："第一个包一定被当成新一代"，不需要为"第一次"写特殊分支。

**Q3：`d->queue->serial` 是在锁外读的，安全吗？**
`decoder.c:229`、`:288` 和 `video_refresh` 都在锁外读 ①。严格按 C11 的标准，这是数据竞争，正确写法是 `atomic_int` 或者加锁读。实际上，对齐的 `int` 在主流平台上读写是原子的，最坏情况只是读到一个稍旧的值，后果是多循环一次或者把一帧旧数据放到下游，而下游还会再按代号检查一遍，所以没有正确性问题。面试时可以这样回答："知道这是 benign race（无害的竞争）；如果要过 TSan（ThreadSanitizer），就改成 atomic 的 relaxed 读。"

**Q4：serial 会溢出吗？**
`int` 是 32 位，每秒 seek 100 次也要 248 天才会溢出，实际不会发生。而且所有比较都只判断"等不等"，不判断大小，回绕之后仍然正确。只有 HUD 的 `frame_serial >= seek_target_serial`（`hud.c:45`）用了大小比较，那里只影响调试统计。

**Q5：和 ExoPlayer / ijkplayer 的做法比？**
ijkplayer 直接继承了 ffplay 的 serial。ExoPlayer 没有显式的整数代号：seek 时调用各 Renderer 的 `resetPosition` / `flush`，在同一个播放线程里同步完成，不需要跨线程作废。用代号是因为 ffplay 的读、解码、显示分在不同线程，又不想在 seek 时让所有线程停下来同步。

**Q6：一句话说清 `pkt_serial` 和 `PacketQueue.serial` 的区别？**
`PacketQueue.serial` 是"现在应该是第几代"，由读线程决定；`pkt_serial` 是"我手上实际是第几代"，由解码线程记录。两者不等，说明解码线程手里的东西过期了。

---

## 8. 代码位置

| 内容 | 位置 |
| --- | --- |
| 三个变量的定义 | [packet_queue.h:11-24](../../../src/pipeline/packet_queue.h#L11-L24)，[decoder.h:17](../../../src/pipeline/decoder.h#L17) |
| 盖戳 | [packet_queue.c:18](../../../src/pipeline/packet_queue.c#L18) |
| flush，① + 1 | [packet_queue.c:87](../../../src/pipeline/packet_queue.c#L87) |
| start，① + 1 | [packet_queue.c:121](../../../src/pipeline/packet_queue.c#L121) |
| get，③ = ② | [packet_queue.c:149](../../../src/pipeline/packet_queue.c#L149) |
| ③ 初始化为 -1 | [decoder.c:18](../../../src/pipeline/decoder.c#L18) |
| 检查 B、C | [decoder.c:212](../../../src/pipeline/decoder.c#L212)（`fetch_packet_of_current_serial`） |
| 检查 A | [decoder.c:288](../../../src/pipeline/decoder.c#L288) |
| flush 解码器 | [decoder.c:197](../../../src/pipeline/decoder.c#L197)（`reset_decoder_on_serial_change`） |
| 谁调用 flush | [read_thread.c:154](../../../src/demux/read_thread.c#L154)（seek），[read_thread.c:78](../../../src/demux/read_thread.c#L78)（跳关键帧），[live_watchdog.c:61](../../../src/live/live_watchdog.c#L61)（看门狗） |

## 相关

- [docs/pipeline/README.md 第 5 节](../../pipeline/README.md#5-serial贯穿全链路的代号)：代号怎么传到帧、时钟，以及所有比较 serial 的地方
- [技术要点总览](../README.md) 1.4
