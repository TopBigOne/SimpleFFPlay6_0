/*
 * 本文件拆自 FFmpeg 6.0 fftools/ffplay.c（Copyright (c) 2003 Fabrice Bellard），
 * 遵循 GNU LGPL 2.1 或更高版本。函数体保持原样，仅调整 static、#include，并给控制语句补上 {}。
 */
#include "player/player_control.h"
#include "sync/av_sync.h"
#include "ui/sdl_context.h"

/* seek in the stream */
void stream_seek(VideoState *is, int64_t pos, int64_t rel, int by_bytes)
{
    if (!is->control.seek_req) {
        is->control.seek_pos = pos;
        is->control.seek_rel = rel;
        is->control.seek_flags &= ~AVSEEK_FLAG_BYTE;
        if (by_bytes) {
            is->control.seek_flags |= AVSEEK_FLAG_BYTE;
        }
        is->control.seek_req = 1;
        hud_on_seek_requested(is);
        SDL_CondSignal(is->read.continue_read_cond);
    }
}

/* pause or resume the video */
void stream_toggle_pause(VideoState *is)
{
    if (is->control.paused) {
        is->display.frame_timer += av_gettime_relative() / 1000000.0 - is->sync.vidclk.last_updated;
        if (is->read.pause_return != AVERROR(ENOSYS)) {
            is->sync.vidclk.paused = 0;
        }
        set_clock(&is->sync.vidclk, get_clock(&is->sync.vidclk), is->sync.vidclk.serial);
    }
    set_clock(&is->sync.extclk, get_clock(&is->sync.extclk), is->sync.extclk.serial);
    is->control.paused = is->sync.audclk.paused = is->sync.vidclk.paused = is->sync.extclk.paused = !is->control.paused;
}

void toggle_pause(VideoState *is)
{
    stream_toggle_pause(is);
    is->control.step = 0;
}

void toggle_mute(VideoState *is)
{
    is->audio_out.muted = !is->audio_out.muted;
}

void update_volume(VideoState *is, int sign, double step)
{
    double volume_level = is->audio_out.volume ? (20 * log(is->audio_out.volume / (double)SDL_MIX_MAXVOLUME) / log(10)) : -1000.0;
    int new_volume = lrint(SDL_MIX_MAXVOLUME * pow(10.0, (volume_level + sign * step) / 20.0));
    is->audio_out.volume = av_clip(is->audio_out.volume == new_volume ? (is->audio_out.volume + sign) : new_volume, 0, SDL_MIX_MAXVOLUME);
}

void step_to_next_frame(VideoState *is)
{
    /* if the stream is paused unpause it, then step */
    if (is->control.paused) {
        stream_toggle_pause(is);
    }
    is->control.step = 1;
}

void toggle_full_screen(VideoState *is)
{
    is_full_screen = !is_full_screen;
    SDL_SetWindowFullscreen(window, is_full_screen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}

void toggle_audio_display(VideoState *is)
{
    int next = is->display.show_mode;
    do {
        next = (next + 1) % SHOW_MODE_NB;
    } while (next != is->display.show_mode && (next == SHOW_MODE_VIDEO && !is->video_track.st || next != SHOW_MODE_VIDEO && !is->audio_track.st));
    if (is->display.show_mode != next) {
        is->display.force_refresh = 1;
        is->display.show_mode = next;
    }
}

void seek_chapter(VideoState *is, int incr)
{
    int64_t pos = get_master_clock(is) * AV_TIME_BASE;
    int i;

    if (!is->input.ic->nb_chapters) {
        return;
    }

    /* find the current chapter */
    for (i = 0; i < is->input.ic->nb_chapters; i++) {
        AVChapter *ch = is->input.ic->chapters[i];
        if (av_compare_ts(pos, AV_TIME_BASE_Q, ch->start, ch->time_base) < 0) {
            i--;
            break;
        }
    }

    i += incr;
    i = FFMAX(i, 0);
    if (i >= is->input.ic->nb_chapters) {
        return;
    }

    av_log(NULL, AV_LOG_VERBOSE, "Seeking to chapter %d.\n", i);
    stream_seek(is, av_rescale_q(is->input.ic->chapters[i]->start, is->input.ic->chapters[i]->time_base,
                                 AV_TIME_BASE_Q), 0, 0);
}
