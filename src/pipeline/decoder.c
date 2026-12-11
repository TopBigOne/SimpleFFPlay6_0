/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体基本保持原样；decoder_decode_frame 按单一职责拆成了若干 static 辅助函数。
 */
#include "pipeline/decoder.h"
#include "common/player_options.h"

int decoder_init(Decoder *d, AVCodecContext *avctx, PacketQueue *queue, SDL_cond *empty_queue_cond) {
    memset(d, 0, sizeof(Decoder));
    d->pkt = av_packet_alloc();
    if (!d->pkt) {
        return AVERROR(ENOMEM);
    }
    d->avctx = avctx;
    d->queue = queue;
    d->empty_queue_cond = empty_queue_cond;
    d->start_pts = AV_NOPTS_VALUE;
    d->pkt_serial = -1;
    return 0;
}

/* ---------------- decoder_decode_frame 的辅助函数 ---------------- */

/*
 * 解码分两个方向：
 *   - 取帧：receive_frame_from_decoder 把解码器里已解好的帧取出来，直到解码器要更多数据（EAGAIN）
 *   - 送包：fetch_packet_of_current_serial 取一个当前 serial 的包，再由 send_packet_to_decoder 送进解码器
 *           （字幕没有 send/receive 接口，由 decode_subtitle_packet 一次解出）
 * serial 变化（seek、跳关键帧、重连）时，旧 serial 的包直接丢弃，解码器 flush。
 */

/**
 * @brief 把 GPU 上的硬解帧（如 VIDEOTOOLBOX）下载成内存帧（通常 NV12），再交给滤镜和渲染
 * @param[in]     d      解码器，用于打日志
 * @param[in,out] frame  硬解帧；成功时替换为内存帧，失败时被 unref
 * @return 0 = 成功；AVERROR(ENOMEM) = 分配失败；AVERROR(EAGAIN) = 下载失败，丢掉这一帧
 */
static int transfer_hw_frame_to_memory(Decoder *d, AVFrame *frame)
{
    AVFrame *sw = av_frame_alloc();
    int ret;

    if (!sw) {
        av_frame_unref(frame);
        return AVERROR(ENOMEM);
    }
    if ((ret = av_hwframe_transfer_data(sw, frame, 0)) >= 0) {
        ret = av_frame_copy_props(sw, frame);
    }
    if (ret < 0) {
        av_log(d->avctx, AV_LOG_ERROR, "Failed to transfer hardware frame: %s\n", av_err2str(ret));
        av_frame_free(&sw);
        av_frame_unref(frame);
        return AVERROR(EAGAIN);
    }
    av_frame_unref(frame);
    av_frame_move_ref(frame, sw);
    av_frame_free(&sw);
    return 0;
}

/**
 * @brief 之前送进解码器的包损坏或被拒收时，把这一帧标记为解码错误
 * @param[in,out] d      解码器；标记后清除 corrupt_pending
 * @param[in,out] frame  刚解出的视频帧
 * @note libavcodec 6.0 不会把包上的 AV_PKT_FLAG_CORRUPT 传到帧上，这里自己补：
 *       用 FF_DECODE_ERROR_INVALID_BITSTREAM 标记，交给 video_thread 决定是否冻结等关键帧
 */
static void mark_frame_corrupt_if_pending(Decoder *d, AVFrame *frame)
{
    if (d->corrupt_pending) {
        frame->decode_error_flags |= FF_DECODE_ERROR_INVALID_BITSTREAM;
        d->corrupt_pending = 0;
    }
}

/**
 * @brief 按 -drp 选项决定视频帧用哪个时间戳作为 pts
 * @param[in,out] frame  刚解出的视频帧
 * @note -drp -1（默认）用 best_effort_timestamp；0 用 pkt_dts；1 保留解码器给的 pts
 */
static void select_video_frame_pts(AVFrame *frame)
{
    if (player_opts.decode.decoder_reorder_pts == -1) {
        frame->pts = frame->best_effort_timestamp;
    } else if (!player_opts.decode.decoder_reorder_pts) {
        frame->pts = frame->pkt_dts;
    }
}

/**
 * @brief 从视频解码器取一帧：硬解帧先下载到内存，再补错误标记、选 pts
 * @param[in,out] d      解码器
 * @param[out]    frame  解出的视频帧
 * @return 0 = 拿到一帧；AVERROR(EAGAIN) = 要送新包（含硬解帧下载失败、丢掉这一帧的情况）；
 *         AVERROR_EOF = 解码结束；AVERROR(ENOMEM) = 下载硬解帧时分配失败；其他 <0 = 解码错误
 */
static int receive_video_frame(Decoder *d, AVFrame *frame)
{
    int ret = avcodec_receive_frame(d->avctx, frame);

    if (ret < 0) {
        return ret;
    }
    d->last_frame_is_hw = frame->hw_frames_ctx != NULL;
    if (frame->hw_frames_ctx && (ret = transfer_hw_frame_to_memory(d, frame)) < 0) {
        return ret;
    }
    mark_frame_corrupt_if_pending(d, frame);
    select_video_frame_pts(frame);
    return 0;
}

/**
 * @brief 把音频帧的 pts 换算到 1/采样率 的时间基；帧没有 pts 时按上一帧推算，并预测下一帧的 pts
 * @param[in,out] d      解码器；更新 next_pts / next_pts_tb
 * @param[in,out] frame  刚解出的音频帧
 */
static void compute_audio_frame_pts(Decoder *d, AVFrame *frame)
{
    AVRational tb = (AVRational){1, frame->sample_rate};

    if (frame->pts != AV_NOPTS_VALUE) {
        frame->pts = av_rescale_q(frame->pts, d->avctx->pkt_timebase, tb);
    } else if (d->next_pts != AV_NOPTS_VALUE) {
        frame->pts = av_rescale_q(d->next_pts, d->next_pts_tb, tb);
    }
    if (frame->pts != AV_NOPTS_VALUE) {
        d->next_pts = frame->pts + frame->nb_samples;
        d->next_pts_tb = tb;
    }
}

/**
 * @brief 从音频解码器取一帧，并算好 pts
 * @param[in,out] d      解码器
 * @param[out]    frame  解出的音频帧
 * @return avcodec_receive_frame 的返回值：0 = 拿到一帧；AVERROR(EAGAIN) = 要送新包；AVERROR_EOF = 解码结束
 */
static int receive_audio_frame(Decoder *d, AVFrame *frame)
{
    int ret = avcodec_receive_frame(d->avctx, frame);

    if (ret >= 0) {
        compute_audio_frame_pts(d, frame);
    }
    return ret;
}

/**
 * @brief 把解码器里已解好的帧取出来，直到拿到一帧、解码结束或解码器要更多数据
 * @param[in,out] d             解码器；解码结束时设置 finished 并 flush 解码器
 * @param[out]    frame         音视频帧
 * @param[in]     subtitle_ret  字幕：上一次 decode_subtitle_packet 的结果；音视频忽略
 * @return 1 = 拿到一帧；0 = 解码结束（EOF）；-1 = 包队列 abort；AVERROR(ENOMEM) = 分配失败；
 *         AVERROR(EAGAIN) = 解码器要更多数据，需要送新包
 * @note 字幕没有 receive 接口，"取帧"就是看上一次解字幕包的结果
 */
static int receive_frame_from_decoder(Decoder *d, AVFrame *frame, int subtitle_ret)
{
    int ret = subtitle_ret;

    do {
        if (d->queue->abort_request) {
            return -1;
        }

        switch (d->avctx->codec_type) {
        case AVMEDIA_TYPE_VIDEO:
            ret = receive_video_frame(d, frame);
            if (ret == AVERROR(ENOMEM)) {
                return ret;
            }
            break;
        case AVMEDIA_TYPE_AUDIO:
            ret = receive_audio_frame(d, frame);
            break;
        default:
            break;
        }
        if (ret == AVERROR_EOF) {
            d->finished = d->pkt_serial;
            avcodec_flush_buffers(d->avctx);
            return 0;
        }
        if (ret >= 0) {
            return 1;
        }
    } while (ret != AVERROR(EAGAIN));
    return AVERROR(EAGAIN);
}

/**
 * @brief 包的 serial 变了（seek、跳关键帧、重连）：flush 解码器，清掉和旧数据相关的状态
 * @param[in,out] d  解码器
 */
static void reset_decoder_on_serial_change(Decoder *d)
{
    avcodec_flush_buffers(d->avctx);
    d->corrupt_pending = 0;
    d->finished = 0;
    d->next_pts = d->start_pts;
    d->next_pts_tb = d->start_pts_tb;
}

/**
 * @brief 取出下一个属于当前 serial 的包放进 d->pkt；上次没送进去的包优先，旧 serial 的包直接丢弃
 * @param[in,out] d  解码器
 * @return 0 = 取到；-1 = 包队列 abort
 * @note 包队列空了会通知读线程继续读（empty_queue_cond）
 */
static int fetch_packet_of_current_serial(Decoder *d)
{
    for (;;) {
        if (d->queue->nb_packets == 0) {
            SDL_CondSignal(d->empty_queue_cond);
        }
        if (d->packet_pending) {
            d->packet_pending = 0;
        } else {
            int old_serial = d->pkt_serial;
            if (packet_queue_get(d->queue, d->pkt, 1, &d->pkt_serial) < 0) {
                return -1;
            }
            if (old_serial != d->pkt_serial) {
                reset_decoder_on_serial_change(d);
            }
        }
        if (d->queue->serial == d->pkt_serial) {
            return 0;
        }
        av_packet_unref(d->pkt);
    }
}

/**
 * @brief 解一个字幕包（字幕没有 send/receive 接口，一次解出）
 * @param[in,out] d    解码器；d->pkt 是要解的包，解完 unref
 * @param[out]    sub  解出的字幕
 * @return 0 = 解出一条字幕；AVERROR(EAGAIN) = 这个包没解出字幕或解码出错；AVERROR_EOF = 空包（冲刷）且没有更多字幕
 * @note 空包解出了字幕时设置 packet_pending，下次再用空包解一次，把剩下的字幕冲刷出来
 */
static int decode_subtitle_packet(Decoder *d, AVSubtitle *sub)
{
    int got_frame = 0;
    int ret = avcodec_decode_subtitle2(d->avctx, sub, &got_frame, d->pkt);

    if (ret < 0) {
        ret = AVERROR(EAGAIN);
    } else {
        if (got_frame && !d->pkt->data) {
            d->packet_pending = 1;
        }
        ret = got_frame ? 0 : (d->pkt->data ? AVERROR(EAGAIN) : AVERROR_EOF);
    }
    av_packet_unref(d->pkt);
    return ret;
}

/**
 * @brief 把 d->pkt 送进音视频解码器
 * @param[in,out] d  解码器；送进去后 unref 包，解码器拒收（EAGAIN）时设置 packet_pending 下次重送
 * @note 视频包在传输中损坏（如 MPEG-TS 连续计数器断了）或被解码器拒收（如硬解失败）时设置 corrupt_pending，
 *       下一个解出的帧会被标记为解码错误
 */
static void send_packet_to_decoder(Decoder *d)
{
    int send_ret = avcodec_send_packet(d->avctx, d->pkt);

    if (send_ret == AVERROR(EAGAIN)) {
        av_log(d->avctx, AV_LOG_ERROR, "Receive_frame and send_packet both returned EAGAIN, which is an API violation.\n");
        d->packet_pending = 1;
        return;
    }
    if (d->avctx->codec_type == AVMEDIA_TYPE_VIDEO &&
        ((d->pkt->flags & AV_PKT_FLAG_CORRUPT) || (send_ret < 0 && send_ret != AVERROR_EOF))) {
        d->corrupt_pending = 1;
    }
    av_packet_unref(d->pkt);
}

int decoder_decode_frame(Decoder *d, AVFrame *frame, AVSubtitle *sub) {
    // 字幕：上一次解字幕包的结果，下一轮确认 serial 没变后才返回；音视频每轮由 receive 重新得到
    int ret = AVERROR(EAGAIN);

    for (;;) {
        // 1. 包和解码器同属当前 serial 时，先把解码器里已解好的帧取出来
        if (d->queue->serial == d->pkt_serial) {
            ret = receive_frame_from_decoder(d, frame, ret);
            if (ret != AVERROR(EAGAIN)) {
                return ret;
            }
        }

        // 2. 解码器要更多数据：取一个当前 serial 的包
        if (fetch_packet_of_current_serial(d) < 0) {
            return -1;
        }

        // 3. 送进解码器；字幕直接解出，结果留到下一轮第 1 步返回
        if (d->avctx->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            ret = decode_subtitle_packet(d, sub);
        } else {
            send_packet_to_decoder(d);
        }
    }
}

void decoder_destroy(Decoder *d) {
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->avctx);
}

void decoder_abort(Decoder *d, FrameQueue *fq)
{
    packet_queue_abort(d->queue);
    frame_queue_signal(fq);
    SDL_WaitThread(d->decoder_tid, NULL);
    d->decoder_tid = NULL;
    packet_queue_flush(d->queue);
}

int decoder_start(Decoder *d, int (*fn)(void *), const char *thread_name, void* arg)
{
    packet_queue_start(d->queue);
    d->decoder_tid = SDL_CreateThread(fn, thread_name, arg);
    if (!d->decoder_tid) {
        av_log(NULL, AV_LOG_ERROR, "SDL_CreateThread(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    return 0;
}
