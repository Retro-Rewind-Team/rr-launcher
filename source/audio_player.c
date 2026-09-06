/*
    audio_player.c - background "channel music" playback (WAV/MP3)

    Copyright (C) 2025  Retro Rewind Team

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    --------------------------------------------------------------------
    HONESTY NOTE (please read before relying on this on real hardware):

    WAV playback below is a straightforward, standard RIFF/WAVE parser -
    that part should just work.

    WAV playback below is a small PCM parser feeding ASND directly.

    MP3 playback is delegated to libogc's built-in libmad MP3Player.
    MP3Player_PlayFile() uses a reader callback and manages its own
    decode/output thread, so MP3 playback intentionally does not use
    this file's ASND double-buffer path.
    --------------------------------------------------------------------
*/

#include "audio_player.h"

#include <asndlib.h>
#include <gctypes.h>
#include <gccore.h>
#include <mp3player.h>
#include <ogc/lwp.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#define RRC_MUSIC_FOLDER "/RetroRewindChannel/ChannelMusic"

#define RR_MUSIC_CHANNELS_MAX 2
#define RR_MUSIC_BUF_FRAMES   8192   /* stereo frames per ASND buffer */
#define RR_MUSIC_BUF_SAMPLES  (RR_MUSIC_BUF_FRAMES * RR_MUSIC_CHANNELS_MAX)
#define RR_MUSIC_VOICE        0

typedef enum
{
    RR_MUSIC_FMT_NONE = 0,
    RR_MUSIC_FMT_WAV,
    RR_MUSIC_FMT_MP3,
} rr_music_format_t;

static void *rr_music_thread_func(void *arg);

static int16_t s_buf[2][RR_MUSIC_BUF_SAMPLES] ATTRIBUTE_ALIGN(32);
static volatile bool s_buf_needs_refill[2];
static int s_active_buf = 0;
static bool s_playing = false;

/* Background refill thread for WAV/PCM ASND playback. */
#define RR_MUSIC_THREAD_STACK_SIZE (16 * 1024)
static u8 s_music_thread_stack[RR_MUSIC_THREAD_STACK_SIZE] ATTRIBUTE_ALIGN(32);
static lwp_t s_music_thread = LWP_THREAD_NULL;
static volatile bool s_thread_should_stop = false;

static FILE *s_file = NULL;
static rr_music_format_t s_format = RR_MUSIC_FMT_NONE;
static int s_channels = 2;
static uint32_t s_sample_rate = 32000;

/* WAV state */
static long s_wav_data_start = 0;
static long s_wav_data_size = 0;
static long s_wav_pos = 0;
static int s_wav_bits = 16;

/* ------------------------------------------------------------------ */
/* Folder scan / random pick                                           */
/* ------------------------------------------------------------------ */

static bool rr_music_is_candidate(const char *name)
{
    size_t len = strlen(name);

    if (len >= 4 && strcasecmp(name + len - 4, ".wav") == 0)
        return true;

    if (len >= 4 && strcasecmp(name + len - 4, ".mp3") == 0)
        return true;

    return false;
}

static bool rr_music_pick_random_file(char *out_path, size_t out_size)
{
    DIR *dir = opendir(RRC_MUSIC_FOLDER);
    if (!dir)
        return false;

    int count = 0;
    struct dirent *entry;

    while ((entry = readdir(dir)) != NULL)
    {
        if (rr_music_is_candidate(entry->d_name))
            count++;
    }

    if (count == 0)
    {
        closedir(dir);
        return false;
    }

    srand((unsigned)time(NULL));
    int choice = rand() % count;

    rewinddir(dir);
    int i = 0;
    bool found = false;

    while ((entry = readdir(dir)) != NULL)
    {
        if (!rr_music_is_candidate(entry->d_name))
            continue;

        if (i == choice)
        {
            snprintf(out_path, out_size, "%s/%s", RRC_MUSIC_FOLDER, entry->d_name);
            found = true;
            break;
        }

        i++;
    }

    closedir(dir);
    return found;
}

/* ------------------------------------------------------------------ */
/* WAV                                                                  */
/* ------------------------------------------------------------------ */

static bool rr_music_open_wav(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 ||
        memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVE", 4) != 0)
    {
        fclose(f);
        return false;
    }

    uint16_t audio_format = 0, channels = 0, bits_per_sample = 0;
    uint32_t sample_rate = 0;
    long data_start = 0;
    long data_size = 0;
    bool have_fmt = false;

    for (;;)
    {
        uint8_t chunk_hdr[8];
        if (fread(chunk_hdr, 1, 8, f) != 8)
            break;

        uint32_t chunk_size =
            (uint32_t)chunk_hdr[4] | ((uint32_t)chunk_hdr[5] << 8) |
            ((uint32_t)chunk_hdr[6] << 16) | ((uint32_t)chunk_hdr[7] << 24);

        if (memcmp(chunk_hdr, "fmt ", 4) == 0)
        {
            uint8_t fmt[16];

            if (chunk_size < 16 || fread(fmt, 1, 16, f) != 16)
            {
                fclose(f);
                return false;
            }

            audio_format = (uint16_t)(fmt[0] | (fmt[1] << 8));
            channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            sample_rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                          ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            bits_per_sample = (uint16_t)(fmt[14] | (fmt[15] << 8));
            have_fmt = true;

            long skip = (long)chunk_size - 16;
            if (skip > 0)
                fseek(f, skip, SEEK_CUR);
        }
        else if (memcmp(chunk_hdr, "data", 4) == 0)
        {
            data_start = ftell(f);
            data_size = (long)chunk_size;
            break;
        }
        else
        {
            fseek(f, (long)chunk_size, SEEK_CUR);
        }

        if (chunk_size % 2 == 1)
            fseek(f, 1, SEEK_CUR);
    }

    if (!have_fmt || data_start == 0 ||
        audio_format != 1 ||
        (bits_per_sample != 16 && bits_per_sample != 8) ||
        (channels != 1 && channels != 2))
    {
        fclose(f);
        return false;
    }

    s_file = f;
    s_format = RR_MUSIC_FMT_WAV;
    s_channels = channels;
    s_sample_rate = sample_rate;
    s_wav_data_start = data_start;
    s_wav_data_size = data_size;
    s_wav_pos = 0;
    s_wav_bits = bits_per_sample;

    fseek(f, data_start, SEEK_SET);
    return true;
}

static void rr_music_decode_wav_chunk(int16_t *out, int frames)
{
    /* ASND's VOICE_STEREO_16BIT_LE expects the raw WAV little-endian
     * sample bytes in memory. On Wii/PPC, an int16_t value stored in
     * memory is big-endian, so converting the samples to int16_t here
     * would swap the byte order. For 16-bit PCM, copy the WAV bytes
     * directly into the ASND buffer instead. */
    if (s_wav_bits == 16 && s_channels == 2)
    {
        size_t bytes = (size_t)frames * 4;
        size_t got = fread((uint8_t *)out, 1, bytes, s_file);

        if (got < bytes)
        {
            s_wav_pos = 0;
            fseek(s_file, s_wav_data_start, SEEK_SET);

            size_t remaining = bytes - got;
            size_t got2 = fread((uint8_t *)out + got, 1, remaining, s_file);

            if (got2 < remaining)
            {
                /* File is shorter than one whole buffer - pad the rest
                 * with silence rather than looping forever within this
                 * single call. */
                memset((uint8_t *)out + got + got2, 0, remaining - got2);
                s_wav_pos = 0;
                fseek(s_file, s_wav_data_start, SEEK_SET);
            }
            else
            {
                s_wav_pos = (long)got2;
            }
        }
        else
        {
            s_wav_pos += (long)bytes;
        }
        return;
    }

    /* Keep the conversion path for 8-bit and mono WAV files. */
    for (int i = 0; i < frames; ++i)
    {
        if (s_wav_pos >= s_wav_data_size)
        {
            s_wav_pos = 0;
            fseek(s_file, s_wav_data_start, SEEK_SET);
        }

        int16_t left, right;

        if (s_wav_bits == 16)
        {
            uint8_t b[4] = {0};
            size_t want = (size_t)s_channels * 2;
            size_t got = fread(b, 1, want, s_file);
            if (got < want)
                memset(b + got, 0, want - got);

            left = (int16_t)(b[0] | (b[1] << 8));
            right = (s_channels == 2) ? (int16_t)(b[2] | (b[3] << 8)) : left;
            s_wav_pos += (long)want;
        }
        else
        {
            uint8_t b[2] = {128, 128};
            size_t want = (size_t)s_channels;
            size_t got = fread(b, 1, want, s_file);
            if (got < want)
                memset(b + got, 128, want - got);

            left = (int16_t)(((int)b[0] - 128) << 8);
            right = (s_channels == 2) ? (int16_t)(((int)b[1] - 128) << 8) : left;
            s_wav_pos += (long)want;
        }

        out[i * 2 + 0] = left;
        out[i * 2 + 1] = right;
    }
}

/* ------------------------------------------------------------------ */
/* ASND streaming glue                                                  */
/* ------------------------------------------------------------------ */

static void rr_music_decode_into(int16_t *out, int frames)
{
    if (s_format == RR_MUSIC_FMT_WAV)
        rr_music_decode_wav_chunk(out, frames);
    else
        memset(out, 0, (size_t)frames * 2 * sizeof(int16_t));
}

/* libogc/libmad calls this reader from its MP3 decoding thread. */
static s32 rr_mp3_reader(void *cb_data, void *buffer, s32 length)
{
    FILE *f = (FILE *)cb_data;

    if (!f || length <= 0)
        return 0;

    return (s32)fread(buffer, 1, (size_t)length, f);
}

/* ASSUMPTION: fires once per buffer that ASND has finished consuming,
 * in IRQ context - kept minimal on purpose (just flags, no decoding
 * here). The real refill happens in the background thread (see
 * rr_music_thread_func below), not directly in this IRQ handler. */
static void rr_music_asnd_callback(s32 voice)
{
    (void)voice;
    s_buf_needs_refill[s_active_buf] = true;
    s_active_buf ^= 1;
}

bool rrc_music_start(void)
{
    char path[256];

    if (!rr_music_pick_random_file(path, sizeof(path)))
        return false;

    size_t len = strlen(path);

    if (len >= 4 && strcasecmp(path + len - 4, ".mp3") == 0)
    {
        FILE *f = fopen(path, "rb");
        if (!f)
            return false;

        /* This libogc build's MP3Player is built against the SND/ASND
         * interface (libmad references ASND_* symbols). Therefore ASND
         * must be initialized before starting the MP3Player. */
        ASND_Init();
        ASND_Pause(0);
        MP3Player_Init();
        MP3Player_Volume(255);

        if (MP3Player_PlayFile(f, rr_mp3_reader, NULL) < 0)
        {
            fclose(f);
            return false;
        }

        s_file = f;
        s_format = RR_MUSIC_FMT_MP3;
        s_thread_should_stop = false;
        s_playing = true;

        /* Reuse the music thread as a lightweight EOF watcher. The MP3
         * decoder itself remains entirely inside libogc/libmad. */
        if (LWP_CreateThread(&s_music_thread, rr_music_thread_func, NULL,
                             s_music_thread_stack, RR_MUSIC_THREAD_STACK_SIZE, 64) < 0)
        {
            MP3Player_Stop();
            ASND_End();
            fclose(f);
            s_file = NULL;
            s_format = RR_MUSIC_FMT_NONE;
            s_playing = false;
            return false;
        }

        return true;
    }

    if (!rr_music_open_wav(path))
    {
        if (s_file)
        {
            fclose(s_file);
            s_file = NULL;
        }
        return false;
    }

    ASND_Init();
    ASND_Pause(0);

    s_active_buf = 0;
    s_buf_needs_refill[0] = false;
    s_buf_needs_refill[1] = false;

    rr_music_decode_into(s_buf[0], RR_MUSIC_BUF_FRAMES);
    rr_music_decode_into(s_buf[1], RR_MUSIC_BUF_FRAMES);

    s_playing = true;

    ASND_SetVoice(RR_MUSIC_VOICE, VOICE_STEREO_16BIT_LE, (int)s_sample_rate, 0,
                 s_buf[0], RR_MUSIC_BUF_SAMPLES * (int)sizeof(int16_t),
                 255, 255, rr_music_asnd_callback);
    ASND_AddVoice(RR_MUSIC_VOICE, s_buf[1], RR_MUSIC_BUF_SAMPLES * (int)sizeof(int16_t));

    s_thread_should_stop = false;
    if (LWP_CreateThread(&s_music_thread, rr_music_thread_func, NULL,
                        s_music_thread_stack, RR_MUSIC_THREAD_STACK_SIZE, 64) < 0)
    {
        ASND_StopVoice(RR_MUSIC_VOICE);
        ASND_End();
        fclose(s_file);
        s_file = NULL;
        s_format = RR_MUSIC_FMT_NONE;
        s_playing = false;
        return false;
    }

    return true;
}

static void rr_music_poll_internal(void)
{
    if (!s_playing)
        return;

    /* libogc/libmad owns the MP3 decoder buffers.  When playback reaches
     * EOF, rewind the same FILE and start the decoder again. */
    if (s_format == RR_MUSIC_FMT_MP3)
    {
        if (!MP3Player_IsPlaying())
        {
            fseek(s_file, 0, SEEK_SET);
            MP3Player_PlayFile(s_file, rr_mp3_reader, NULL);
        }
        return;
    }

    for (int b = 0; b < 2; ++b)
    {
        if (s_buf_needs_refill[b])
        {
            s_buf_needs_refill[b] = false;
            rr_music_decode_into(s_buf[b], RR_MUSIC_BUF_FRAMES);
            ASND_AddVoice(RR_MUSIC_VOICE, s_buf[b],
                         RR_MUSIC_BUF_SAMPLES * (int)sizeof(int16_t));
        }
    }
}

static void *rr_music_thread_func(void *arg)
{
    (void)arg;

    /* Avoid treating the short startup window as EOF. */
    usleep(50000);

    while (!s_thread_should_stop)
    {
        rr_music_poll_internal();
        usleep(20000);
    }

    return NULL;
}

void rrc_music_stop(void)
{
    if (s_playing)
    {
        if (s_format == RR_MUSIC_FMT_MP3)
        {
            s_thread_should_stop = true;
            LWP_JoinThread(s_music_thread, NULL);
            s_music_thread = LWP_THREAD_NULL;

            MP3Player_Stop();
            ASND_End();
            s_playing = false;
        }
        else if (s_format == RR_MUSIC_FMT_WAV)
        {
            s_thread_should_stop = true;
            LWP_JoinThread(s_music_thread, NULL);
            s_music_thread = LWP_THREAD_NULL;

            ASND_StopVoice(RR_MUSIC_VOICE);
            ASND_End();
            s_playing = false;
        }
    }

    if (s_file)
    {
        fclose(s_file);
        s_file = NULL;
    }

    s_format = RR_MUSIC_FMT_NONE;
}
