/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static、#include，并给控制语句补上 {}。
 */
#include "sync/av_sync.h"
#include "sync/clock.h"

int get_master_sync_type(VideoState *is) {
    if (is->sync.av_sync_type == AV_SYNC_VIDEO_MASTER) {
        if (is->video_track.st) {
            return AV_SYNC_VIDEO_MASTER;
        } else {
            return AV_SYNC_AUDIO_MASTER;
        }
    } else if (is->sync.av_sync_type == AV_SYNC_AUDIO_MASTER) {
        if (is->audio_track.st) {
            return AV_SYNC_AUDIO_MASTER;
        } else {
            return AV_SYNC_EXTERNAL_CLOCK;
        }
    } else {
        return AV_SYNC_EXTERNAL_CLOCK;
    }
}

/* get the current master clock value */
double get_master_clock(VideoState *is)
{
    double val;

    switch (get_master_sync_type(is)) {
        case AV_SYNC_VIDEO_MASTER:
            val = get_clock(&is->sync.vidclk);
            break;
        case AV_SYNC_AUDIO_MASTER:
            val = get_clock(&is->sync.audclk);
            break;
        default:
            val = get_clock(&is->sync.extclk);
            break;
    }
    return val;
}

void check_external_clock_speed(VideoState *is) {
   if (is->video_track.stream_index >= 0 && is->video_track.packetq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES ||
       is->audio_track.stream_index >= 0 && is->audio_track.packetq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES) {
       set_clock_speed(&is->sync.extclk, FFMAX(EXTERNAL_CLOCK_SPEED_MIN, is->sync.extclk.speed - EXTERNAL_CLOCK_SPEED_STEP));
   } else if ((is->video_track.stream_index < 0 || is->video_track.packetq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES) &&
              (is->audio_track.stream_index < 0 || is->audio_track.packetq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES)) {
       set_clock_speed(&is->sync.extclk, FFMIN(EXTERNAL_CLOCK_SPEED_MAX, is->sync.extclk.speed + EXTERNAL_CLOCK_SPEED_STEP));
   } else {
       double speed = is->sync.extclk.speed;
       if (speed != 1.0) {
           set_clock_speed(&is->sync.extclk, speed + EXTERNAL_CLOCK_SPEED_STEP * (1.0 - speed) / fabs(1.0 - speed));
       }
   }
}

double compute_target_delay(double delay, VideoState *is)
{
    double sync_threshold, diff = 0;

    /* update delay to follow master synchronisation source */
    if (get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER) {
        /* if video is slave, we try to correct big delays by
           duplicating or deleting a frame */
        diff = get_clock(&is->sync.vidclk) - get_master_clock(is);

        /* skip or repeat frame. We take into account the
           delay to compute the threshold. I still don't know
           if it is the best guess */
        sync_threshold = FFMAX(AV_SYNC_THRESHOLD_MIN, FFMIN(AV_SYNC_THRESHOLD_MAX, delay));
        if (!isnan(diff) && fabs(diff) < is->input.max_frame_duration) {
            if (diff <= -sync_threshold) {
                delay = FFMAX(0, delay + diff);
            } else if (diff >= sync_threshold && delay > AV_SYNC_FRAMEDUP_THRESHOLD) {
                delay = delay + diff;
            } else if (diff >= sync_threshold) {
                delay = 2 * delay;
            }
        }
    }

    av_log(NULL, AV_LOG_TRACE, "video: delay=%0.3f A-V=%f\n",
            delay, -diff);

    return delay;
}

/* return the wanted number of samples to get better sync if sync_type is video
 * or external master clock */
int synchronize_audio(VideoState *is, int nb_samples)
{
    int wanted_nb_samples = nb_samples;

    /* if not master, then we try to remove or add samples to correct the clock */
    if (get_master_sync_type(is) != AV_SYNC_AUDIO_MASTER) {
        double diff, avg_diff;
        int min_nb_samples, max_nb_samples;

        diff = get_clock(&is->sync.audclk) - get_master_clock(is);
        // 低延迟模式：音频稳定晚到时以"晚 audio_out.lag_accept 秒"为同步目标，否则采样补偿会把音频拉到断粮
        diff += is->audio_out.lag_accept;

        if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD) {
            is->audio_out.diff_cum = diff + is->audio_out.diff_avg_coef * is->audio_out.diff_cum;
            if (is->audio_out.diff_avg_count < AUDIO_DIFF_AVG_NB) {
                /* not enough measures to have a correct estimate */
                is->audio_out.diff_avg_count++;
            } else {
                /* estimate the A-V difference */
                avg_diff = is->audio_out.diff_cum * (1.0 - is->audio_out.diff_avg_coef);

                if (fabs(avg_diff) >= is->audio_out.diff_threshold) {
                    wanted_nb_samples = nb_samples + (int)(diff * is->audio_out.src.freq);
                    min_nb_samples = ((nb_samples * (100 - SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    max_nb_samples = ((nb_samples * (100 + SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    wanted_nb_samples = av_clip(wanted_nb_samples, min_nb_samples, max_nb_samples);
                }
                av_log(NULL, AV_LOG_TRACE, "diff=%f adiff=%f sample_diff=%d apts=%0.3f %f\n",
                        diff, avg_diff, wanted_nb_samples - nb_samples,
                        is->audio_out.clock, is->audio_out.diff_threshold);
            }
        } else {
            /* too big difference : may be initial PTS errors, so
               reset A-V filter */
            is->audio_out.diff_avg_count = 0;
            is->audio_out.diff_cum       = 0;
        }
    }

    return wanted_nb_samples;
}
