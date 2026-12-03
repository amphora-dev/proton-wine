/*
 * Android AAudio driver (unixlib)
 *
 * Copyright 2011 Andrew Eikum for CodeWeavers
 * Copyright 2021-2022 Huw Davies
 * Copyright 2026 Amphora Contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <pthread.h>
#include <aaudio/AAudio.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "initguid.h"
#include "mmdeviceapi.h"
#include "audioclient.h"
#include "mmddk.h"
#include "wine/debug.h"
#include "wine/unixlib.h"

#include "../mmdevapi/unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(aaudio);

#define AAUDIO_MAX_CHANNELS 8

enum aaudio_src_fmt
{
    AA_SRC_S16,
    AA_SRC_F32,
    AA_SRC_U8,
    AA_SRC_S24,
    AA_SRC_S32,
};

enum aaudio_buffer_mode
{
    AA_BUF_AUTO,
    AA_BUF_LOW,
    AA_BUF_STABLE,
};

struct aaudio_stream
{
    /* Ring-buffer lock: shared with AAudio's real-time callback thread.
     * NEVER hold this across any AAudioStream_* call or Wine syscall. */
    pthread_mutex_t lock;
    /* Lifecycle lock: held only by Wine threads around AAudioStream
     * open/close/start/pause/reopen. Never touched by callbacks. */
    pthread_mutex_t aa_lock;

    AAudioStream *aa_stream;
    aaudio_format_t aa_format;
    enum aaudio_src_fmt src_fmt;
    enum aaudio_buffer_mode buf_mode;
    UINT32 out_frame_bytes;
    int32_t frames_per_burst;
    int32_t target_bursts;
    int32_t max_bursts;
    int32_t last_xrun_count;
    uint32_t wine_underruns;      /* atomic: ring underruns seen in RT cb */
    uint32_t last_wine_underruns; /* timer_loop only */
    int64_t next_grow_qpc;        /* timer_loop cooldown for burst growth */
    int wake_fd;                  /* eventfd signaled by RT cb on consumption */
    UINT32 consumed_since_wake;

    EDataFlow flow;
    DWORD flags;
    AUDCLNT_SHAREMODE share;
    HANDLE event;

    BOOL playing;
    BOOL ever_filled;
    BOOL in_underrun;
    BOOL underrun_counts;
    UINT32 starved_frames;
    BOOL mute;
    BOOL unity_volume;
    float channel_vols[AAUDIO_MAX_CHANNELS];

    int please_quit;     /* atomic */
    int need_reopen;     /* atomic: set by error callback */
    int64_t next_reopen_qpc;

    REFERENCE_TIME period;
    UINT32 period_frames;
    UINT32 bufsize_frames;
    UINT32 lcl_offs_frames;
    UINT32 wri_offs_frames;
    UINT32 held_frames;
    UINT32 tmp_buffer_frames;
    UINT64 written_frames;
    UINT64 last_pos_frames;
    INT32 getbuf_last;

    WAVEFORMATEX *fmt;
    BYTE *local_buffer;
    BYTE *tmp_buffer;
};

static const REFERENCE_TIME def_period = 100000; /* 10 ms */
static const REFERENCE_TIME min_period = 50000;  /* 5 ms */

static ULONG_PTR zero_bits = 0;

static pthread_once_t native_rate_once = PTHREAD_ONCE_INIT;
static UINT32 cached_native_rate = 48000;

static NTSTATUS aaudio_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

static struct aaudio_stream *handle_get_stream(stream_handle h)
{
    return (struct aaudio_stream *)(UINT_PTR)h;
}

/* copied from kernelbase */
static int muldiv(int a, int b, int c)
{
    LONGLONG ret;

    if (!c) return -1;

    if (c < 0)
    {
        a = -a;
        c = -c;
    }

    if ((a < 0 && b < 0) || (a >= 0 && b >= 0))
        ret = (((LONGLONG)a * b) + (c / 2)) / c;
    else
        ret = (((LONGLONG)a * b) - (c / 2)) / c;

    if (ret > 2147483647 || ret < -2147483647) return -1;
    return ret;
}

static enum aaudio_buffer_mode get_buffer_mode(void)
{
    const char *env = getenv("WINE_AAUDIO_BUFFER");
    if (!env || !*env || !strcmp(env, "auto"))
        return AA_BUF_AUTO;
    if (!strcmp(env, "low"))
        return AA_BUF_LOW;
    if (!strcmp(env, "stable"))
        return AA_BUF_STABLE;
    return AA_BUF_AUTO;
}

static void probe_native_rate(void)
{
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *s = NULL;
    int32_t rate;

    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder)
        return;

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_NONE);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);

    if (AAudioStreamBuilder_openStream(builder, &s) == AAUDIO_OK && s)
    {
        rate = AAudioStream_getSampleRate(s);
        if (rate >= 8000 && rate <= 192000)
            cached_native_rate = (UINT32)rate;
        AAudioStream_close(s);
    }
    AAudioStreamBuilder_delete(builder);
}

static UINT32 get_native_sample_rate(void)
{
    pthread_once(&native_rate_once, probe_native_rate);
    return cached_native_rate;
}

static WAVEFORMATEX *clone_format(const WAVEFORMATEX *fmt)
{
    WAVEFORMATEX *ret;
    size_t size;

    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        size = sizeof(WAVEFORMATEXTENSIBLE);
    else
        size = sizeof(WAVEFORMATEX);

    if (!(ret = malloc(size)))
        return NULL;

    memcpy(ret, fmt, size);
    ret->cbSize = size - sizeof(WAVEFORMATEX);
    return ret;
}

static HRESULT aaudio_parse_format(const WAVEFORMATEX *fmt, enum aaudio_src_fmt *src_fmt,
                                   aaudio_format_t *aa_fmt, UINT32 *out_frame_bytes)
{
    const WAVEFORMATEXTENSIBLE *fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;
    BOOL is_pcm = FALSE, is_float = FALSE;

    if (!fmt)
        return E_POINTER;

    if (fmt->nChannels < 1 || fmt->nChannels > AAUDIO_MAX_CHANNELS)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;

    if (fmt->nSamplesPerSec < 8000 || fmt->nSamplesPerSec > 192000)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;

    if (fmt->wBitsPerSample == 0 || (fmt->wBitsPerSample % 8) != 0)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;

    if (fmt->nBlockAlign != fmt->nChannels * (fmt->wBitsPerSample / 8))
        return AUDCLNT_E_UNSUPPORTED_FORMAT;

    if (fmt->wFormatTag == WAVE_FORMAT_PCM)
    {
        is_pcm = TRUE;
    }
    else if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
    {
        is_float = TRUE;
    }
    else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (fmt->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))
            is_pcm = TRUE;
        else if (IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            is_float = TRUE;
        else
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    else
    {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    if (is_float)
    {
        if (fmt->wBitsPerSample != 32)
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (src_fmt) *src_fmt = AA_SRC_F32;
        if (aa_fmt) *aa_fmt = AAUDIO_FORMAT_PCM_FLOAT;
        if (out_frame_bytes) *out_frame_bytes = fmt->nChannels * sizeof(float);
        return S_OK;
    }

    if (is_pcm)
    {
        switch (fmt->wBitsPerSample)
        {
        case 8:
            if (src_fmt) *src_fmt = AA_SRC_U8;
            if (aa_fmt) *aa_fmt = AAUDIO_FORMAT_PCM_I16;
            if (out_frame_bytes) *out_frame_bytes = fmt->nChannels * sizeof(int16_t);
            return S_OK;
        case 16:
            if (src_fmt) *src_fmt = AA_SRC_S16;
            if (aa_fmt) *aa_fmt = AAUDIO_FORMAT_PCM_I16;
            if (out_frame_bytes) *out_frame_bytes = fmt->nChannels * sizeof(int16_t);
            return S_OK;
        case 24:
            if (src_fmt) *src_fmt = AA_SRC_S24;
            if (aa_fmt) *aa_fmt = AAUDIO_FORMAT_PCM_FLOAT;
            if (out_frame_bytes) *out_frame_bytes = fmt->nChannels * sizeof(float);
            return S_OK;
        case 32:
            if (src_fmt) *src_fmt = AA_SRC_S32;
            if (aa_fmt) *aa_fmt = AAUDIO_FORMAT_PCM_FLOAT;
            if (out_frame_bytes) *out_frame_bytes = fmt->nChannels * sizeof(float);
            return S_OK;
        default:
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
    }

    return AUDCLNT_E_UNSUPPORTED_FORMAT;
}

static void silence_local_buffer(struct aaudio_stream *stream, BYTE *buffer, UINT32 frames)
{
    if (stream->src_fmt == AA_SRC_U8)
        memset(buffer, 128, frames * stream->fmt->nBlockAlign);
    else
        memset(buffer, 0, frames * stream->fmt->nBlockAlign);
}

static void wrap_buffer_copy(BYTE *dst, UINT32 dst_offs, UINT32 dst_bytes,
                             const BYTE *src, UINT32 src_bytes)
{
    UINT32 chunk_bytes = dst_bytes - dst_offs;

    if (chunk_bytes < src_bytes)
    {
        memcpy(dst + dst_offs, src, chunk_bytes);
        memcpy(dst, src + chunk_bytes, src_bytes - chunk_bytes);
    }
    else
        memcpy(dst + dst_offs, src, src_bytes);
}

/* Convert/copy `frames` contiguous frames from `src` (in Wine's WAVEFORMAT)
 * to `dst` (in AAudio's PCM_I16 or PCM_FLOAT). Runs on AAudio's RT thread:
 * NO Wine calls, NO allocations, NO logging. */
static void convert_and_scale(const struct aaudio_stream *stream, void *dst,
                              const BYTE *src, UINT32 frames)
{
    UINT32 ch = stream->fmt->nChannels;
    UINT32 i, c;
    BOOL unity = stream->unity_volume;

    if (stream->mute)
    {
        memset(dst, 0, frames * stream->out_frame_bytes);
        return;
    }

    switch (stream->src_fmt)
    {
    case AA_SRC_S16:
        if (unity)
        {
            memcpy(dst, src, frames * stream->out_frame_bytes);
        }
        else
        {
            const int16_t *in = (const int16_t *)src;
            int16_t *out = (int16_t *)dst;
            for (i = 0; i < frames; i++)
            {
                for (c = 0; c < ch; c++)
                {
                    float v = (float)in[i * ch + c] * stream->channel_vols[c];
                    if (v > 32767.0f) v = 32767.0f;
                    else if (v < -32768.0f) v = -32768.0f;
                    out[i * ch + c] = (int16_t)v;
                }
            }
        }
        break;

    case AA_SRC_F32:
        if (unity)
        {
            memcpy(dst, src, frames * stream->out_frame_bytes);
        }
        else
        {
            const float *in = (const float *)src;
            float *out = (float *)dst;
            for (i = 0; i < frames; i++)
                for (c = 0; c < ch; c++)
                    out[i * ch + c] = in[i * ch + c] * stream->channel_vols[c];
        }
        break;

    case AA_SRC_U8:
    {
        int16_t *out = (int16_t *)dst;
        for (i = 0; i < frames; i++)
        {
            for (c = 0; c < ch; c++)
            {
                int32_t s = ((int32_t)src[i * ch + c] - 128) * 256;
                if (!unity)
                {
                    float v = (float)s * stream->channel_vols[c];
                    if (v > 32767.0f) v = 32767.0f;
                    else if (v < -32768.0f) v = -32768.0f;
                    s = (int32_t)v;
                }
                out[i * ch + c] = (int16_t)s;
            }
        }
        break;
    }

    case AA_SRC_S24:
    {
        float *out = (float *)dst;
        const float scale = 1.0f / 8388608.0f;
        for (i = 0; i < frames; i++)
        {
            for (c = 0; c < ch; c++)
            {
                const BYTE *p = src + (i * ch + c) * 3;
                int32_t s = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] * 65536);
                float v = (float)s * scale;
                if (!unity) v *= stream->channel_vols[c];
                out[i * ch + c] = v;
            }
        }
        break;
    }

    case AA_SRC_S32:
    {
        const int32_t *in = (const int32_t *)src;
        float *out = (float *)dst;
        const float scale = 1.0f / 2147483648.0f;
        for (i = 0; i < frames; i++)
        {
            for (c = 0; c < ch; c++)
            {
                float v = (float)in[i * ch + c] * scale;
                if (!unity) v *= stream->channel_vols[c];
                out[i * ch + c] = v;
            }
        }
        break;
    }
    }
}

/* RT-safe linear fade ramp (~1.3 ms at 48 kHz) to suppress audible clicks on
 * underrun entry and recovery. Runs on AAudio's RT thread: no syscalls/logs. */
#define AAUDIO_RAMP_FRAMES 64

static void apply_ramp(void *audio_data, aaudio_format_t fmt, UINT32 channels,
                       UINT32 start_frame, UINT32 count, BOOL fade_in)
{
    UINT32 i, c;
    if (count == 0)
        return;

    if (fmt == AAUDIO_FORMAT_PCM_FLOAT)
    {
        float *samples = (float *)audio_data + start_frame * channels;
        for (i = 0; i < count; i++)
        {
            float g = fade_in ? ((float)(i + 1) / (float)count)
                              : ((float)(count - 1 - i) / (float)count);
            for (c = 0; c < channels; c++)
                samples[i * channels + c] *= g;
        }
    }
    else if (fmt == AAUDIO_FORMAT_PCM_I16)
    {
        int16_t *samples = (int16_t *)audio_data + start_frame * channels;
        for (i = 0; i < count; i++)
        {
            float g = fade_in ? ((float)(i + 1) / (float)count)
                              : ((float)(count - 1 - i) / (float)count);
            for (c = 0; c < channels; c++)
                samples[i * channels + c] = (int16_t)((float)samples[i * channels + c] * g);
        }
    }
}

/* AAudio real-time data callback.
 * Runs on a non-Wine thread (no TEB): NEVER call any Wine/ntdll API here. */
static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *aa_stream, void *user,
                                                    void *audio_data, int32_t num_frames)
{
    struct aaudio_stream *stream = user;
    UINT32 nframes, to_copy = 0, first_frames, src_align, out_align, channels;
    BOOL should_wake = FALSE, do_fade_in = FALSE, do_fade_out = FALSE;

    if (num_frames <= 0)
        return AAUDIO_CALLBACK_RESULT_CONTINUE;

    nframes = (UINT32)num_frames;
    out_align = stream->out_frame_bytes;
    channels = stream->fmt->nChannels;

    pthread_mutex_lock(&stream->lock);

    if (stream->playing && stream->held_frames > 0)
    {
        src_align = stream->fmt->nBlockAlign;
        to_copy = min(nframes, stream->held_frames);
        first_frames = min(to_copy, stream->bufsize_frames - stream->lcl_offs_frames);

        convert_and_scale(stream, audio_data,
                          stream->local_buffer + stream->lcl_offs_frames * src_align,
                          first_frames);

        if (to_copy > first_frames)
        {
            convert_and_scale(stream, (BYTE *)audio_data + first_frames * out_align,
                              stream->local_buffer,
                              to_copy - first_frames);
        }

        stream->lcl_offs_frames = (stream->lcl_offs_frames + to_copy) % stream->bufsize_frames;
        stream->held_frames -= to_copy;

        if (stream->in_underrun)
        {
            do_fade_in = TRUE;
            stream->in_underrun = FALSE;
            if (stream->underrun_counts &&
                stream->starved_frames <= (UINT32)(stream->frames_per_burst * stream->max_bursts))
                __atomic_fetch_add(&stream->wine_underruns, 1, __ATOMIC_RELAXED);
            stream->starved_frames = 0;
            stream->underrun_counts = FALSE;
        }

        stream->consumed_since_wake += to_copy;
        if (stream->consumed_since_wake >= stream->period_frames)
        {
            stream->consumed_since_wake %= stream->period_frames;
            should_wake = TRUE;
        }
    }

    if (stream->playing && to_copy < nframes)
    {
        UINT32 missing = nframes - to_copy;
        if (to_copy > 0)
            do_fade_out = TRUE;
        if (!stream->in_underrun)
        {
            stream->in_underrun = TRUE;
            stream->starved_frames = 0;
            stream->underrun_counts = stream->ever_filled;
            if (stream->ever_filled)
                should_wake = TRUE;
        }
        if (UINT32_MAX - stream->starved_frames > missing)
            stream->starved_frames += missing;
        else
            stream->starved_frames = UINT32_MAX;
    }

    pthread_mutex_unlock(&stream->lock);

    if (do_fade_in && to_copy > 0)
        apply_ramp(audio_data, stream->aa_format, channels, 0, min(to_copy, AAUDIO_RAMP_FRAMES), TRUE);
    if (do_fade_out && to_copy > 0)
    {
        UINT32 ramp = min(to_copy, AAUDIO_RAMP_FRAMES);
        apply_ramp(audio_data, stream->aa_format, channels, to_copy - ramp, ramp, FALSE);
    }

    if (nframes > to_copy)
        memset((BYTE *)audio_data + to_copy * out_align, 0, (nframes - to_copy) * out_align);

    if (should_wake && stream->wake_fd >= 0)
    {
        uint64_t one = 1;
        ssize_t ignored = write(stream->wake_fd, &one, sizeof(one));
        (void)ignored;
    }

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

/* AAudio error/disconnect callback.
 * Runs on a non-Wine thread (no TEB): ONLY set atomic flag; never close stream here. */
static void aaudio_error_cb(AAudioStream *aa_stream, void *user, aaudio_result_t error)
{
    struct aaudio_stream *stream = user;
    __atomic_store_n(&stream->need_reopen, 1, __ATOMIC_RELEASE);
}

/* Caller must hold stream->aa_lock and must NOT hold stream->lock. */
static HRESULT aaudio_open_backend(struct aaudio_stream *stream)
{
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *s = NULL;
    aaudio_result_t res;
    aaudio_performance_mode_t perf_mode;
    int32_t burst, cap, target;

    res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK || !builder)
    {
        WARN("AAudio_createStreamBuilder failed: %d\n", res);
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }

    switch (stream->buf_mode)
    {
    case AA_BUF_LOW:
        perf_mode = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
        break;
    case AA_BUF_STABLE:
        perf_mode = AAUDIO_PERFORMANCE_MODE_NONE;
        break;
    case AA_BUF_AUTO:
    default:
        perf_mode = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
        break;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, perf_mode);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setSampleRate(builder, (int32_t)stream->fmt->nSamplesPerSec);
    AAudioStreamBuilder_setChannelCount(builder, (int32_t)stream->fmt->nChannels);
    AAudioStreamBuilder_setFormat(builder, stream->aa_format);
    AAudioStreamBuilder_setDataCallback(builder, aaudio_data_cb, stream);
    AAudioStreamBuilder_setErrorCallback(builder, aaudio_error_cb, stream);

    res = AAudioStreamBuilder_openStream(builder, &s);
    AAudioStreamBuilder_delete(builder);

    if (res != AAUDIO_OK || !s)
    {
        WARN("AAudioStreamBuilder_openStream failed: %d (rate=%u ch=%u fmt=%d)\n",
             res, (unsigned)stream->fmt->nSamplesPerSec, (unsigned)stream->fmt->nChannels,
             (int)stream->aa_format);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    if (AAudioStream_getFormat(s) != stream->aa_format ||
        AAudioStream_getChannelCount(s) != (int32_t)stream->fmt->nChannels)
    {
        WARN("AAudio stream format mismatch: got fmt=%d ch=%d, want fmt=%d ch=%u\n",
             (int)AAudioStream_getFormat(s), AAudioStream_getChannelCount(s),
             (int)stream->aa_format, (unsigned)stream->fmt->nChannels);
        AAudioStream_close(s);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    burst = AAudioStream_getFramesPerBurst(s);
    cap = AAudioStream_getBufferCapacityInFrames(s);
    if (burst <= 0) burst = 192;

    if (stream->target_bursts > 0 && cap > 0)
    {
        target = burst * stream->target_bursts;
        if (target > cap) target = cap;
        AAudioStream_setBufferSizeInFrames(s, target);
    }

    stream->aa_stream = s;
    stream->frames_per_burst = burst;
    stream->last_xrun_count = AAudioStream_getXRunCount(s);

    TRACE("opened AAudio stream: rate=%d ch=%d fmt=%d perf=%d burst=%d buf=%d/%d\n",
          AAudioStream_getSampleRate(s),
          AAudioStream_getChannelCount(s),
          (int)AAudioStream_getFormat(s),
          (int)AAudioStream_getPerformanceMode(s),
          burst,
          AAudioStream_getBufferSizeInFrames(s),
          cap);

    return S_OK;
}

/* Caller must hold stream->aa_lock and must NOT hold stream->lock. */
static void aaudio_close_backend(struct aaudio_stream *stream)
{
    if (!stream->aa_stream)
        return;
    AAudioStream_requestStop(stream->aa_stream);
    AAudioStream_close(stream->aa_stream);
    stream->aa_stream = NULL;
}

/* Caller must hold stream->aa_lock and must NOT hold stream->lock. */
static void aaudio_reopen_backend(struct aaudio_stream *stream)
{
    LARGE_INTEGER now, freq;
    BOOL was_playing;
    HRESULT hr;

    NtQueryPerformanceCounter(&now, &freq);
    if (stream->next_reopen_qpc && now.QuadPart < stream->next_reopen_qpc)
        return;

    aaudio_close_backend(stream);
    /* Clear after close so a late error callback on the old stream cannot
     * re-arm need_reopen for the new stream. */
    __atomic_store_n(&stream->need_reopen, 0, __ATOMIC_RELEASE);

    hr = aaudio_open_backend(stream);
    if (FAILED(hr))
    {
        WARN("AAudio reopen failed: %#x, will retry in 200ms\n", (unsigned)hr);
        __atomic_store_n(&stream->need_reopen, 1, __ATOMIC_RELEASE);
        stream->next_reopen_qpc = now.QuadPart + freq.QuadPart / 5;
        return;
    }

    stream->next_reopen_qpc = 0;

    pthread_mutex_lock(&stream->lock);
    was_playing = stream->playing;
    pthread_mutex_unlock(&stream->lock);

    if (was_playing)
    {
        aaudio_result_t res = AAudioStream_requestStart(stream->aa_stream);
        if (res != AAUDIO_OK)
        {
            WARN("AAudioStream_requestStart after reopen failed: %d\n", res);
            __atomic_store_n(&stream->need_reopen, 1, __ATOMIC_RELEASE);
            stream->next_reopen_qpc = now.QuadPart + freq.QuadPart / 5;
        }
    }
}

static NTSTATUS aaudio_process_attach(void *args)
{
#ifdef _WIN64
    if (NtCurrentTeb()->WowTebOffset)
    {
        SYSTEM_BASIC_INFORMATION info;

        NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
        zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    }
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_main_loop(void *args)
{
    struct main_loop_params *params = args;
    NtSetEvent(params->event, NULL);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_test_connect(void *args)
{
    struct test_connect_params *params = args;
    AAudioStreamBuilder *builder = NULL;
    aaudio_result_t res;

    res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK || !builder)
    {
        WARN("Priority_Unavailable: AAudio_createStreamBuilder returned %d\n", res);
        params->priority = Priority_Unavailable;
        return STATUS_SUCCESS;
    }

    AAudioStreamBuilder_delete(builder);
    TRACE("Priority_Preferred: Android AAudio available\n");
    params->priority = Priority_Preferred;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_endpoint_ids(void *args)
{
    struct get_endpoint_ids_params *params = args;
    static const WCHAR nameW[] = {'A','n','d','r','o','i','d',' ','A','A','u','d','i','o',0};
    static const char dev_id[] = "default";
    unsigned int needed, offset;
    size_t name_bytes, dev_bytes;

    params->default_idx = 0;

    if (params->flow == eCapture)
    {
        params->num = 0;
        params->result = S_OK;
        return STATUS_SUCCESS;
    }
    if (params->flow != eRender)
    {
        params->num = 0;
        params->result = E_INVALIDARG;
        return STATUS_SUCCESS;
    }

    name_bytes = sizeof(nameW);
    dev_bytes = sizeof(dev_id);
    offset = sizeof(*params->endpoints);
    needed = offset + (unsigned int)name_bytes + (unsigned int)((dev_bytes + 1) & ~1u);

    params->num = 1;
    if (needed > params->size)
    {
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        return STATUS_SUCCESS;
    }

    params->endpoints[0].name = offset;
    memcpy((char *)params->endpoints + offset, nameW, name_bytes);
    offset += (unsigned int)name_bytes;

    params->endpoints[0].device = offset;
    memcpy((char *)params->endpoints + offset, dev_id, dev_bytes);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_create_stream(void *args)
{
    struct create_stream_params *params = args;
    struct aaudio_stream *stream;
    SIZE_T size;
    UINT32 i;

    if (params->flow != eRender)
    {
        params->result = AUDCLNT_E_UNSUPPORTED_FORMAT;
        return STATUS_SUCCESS;
    }

    if (!(stream = calloc(1, sizeof(*stream))))
    {
        params->result = E_OUTOFMEMORY;
        return STATUS_SUCCESS;
    }
    stream->wake_fd = -1;

    {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        pthread_mutex_init(&stream->lock, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    pthread_mutex_init(&stream->aa_lock, NULL);

    stream->unity_volume = TRUE;
    stream->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    for (i = 0; i < AAUDIO_MAX_CHANNELS; i++)
        stream->channel_vols[i] = 1.0f;

    params->result = aaudio_parse_format(params->fmt, &stream->src_fmt,
                                         &stream->aa_format, &stream->out_frame_bytes);
    if (FAILED(params->result))
        goto fail;

    if (!(stream->fmt = clone_format(params->fmt)))
    {
        params->result = E_OUTOFMEMORY;
        goto fail;
    }

    stream->flow = params->flow;
    stream->flags = params->flags;
    stream->share = params->share;
    stream->buf_mode = get_buffer_mode();
    switch (stream->buf_mode)
    {
    case AA_BUF_LOW:
        stream->target_bursts = 2;
        stream->max_bursts = 0;
        break;
    case AA_BUF_STABLE:
        stream->target_bursts = 0;
        stream->max_bursts = 0;
        break;
    case AA_BUF_AUTO:
    default:
        stream->target_bursts = 4;
        stream->max_bursts = 12;
        break;
    }

    stream->period = (params->period > 0 && params->period <= 100000000LL) ? params->period : def_period;
    {
        UINT64 pframes = ((UINT64)stream->period * stream->fmt->nSamplesPerSec + 5000000ULL) / 10000000ULL;
        UINT64 dframes;
        REFERENCE_TIME dur = params->duration;

        if (pframes == 0)
            pframes = max(1ULL, ((UINT64)def_period * stream->fmt->nSamplesPerSec + 5000000ULL) / 10000000ULL);
        if (pframes > 0x0fffffffULL) pframes = 0x0fffffffULL;
        stream->period_frames = (UINT32)pframes;

        if (dur < 0) dur = stream->period;
        if (dur > 600000000LL) dur = 600000000LL; /* cap at 60 s */
        dframes = ((UINT64)dur * stream->fmt->nSamplesPerSec + 5000000ULL) / 10000000ULL;
        if (params->share == AUDCLNT_SHAREMODE_SHARED)
        {
            /* Games often pass hnsBufferDuration=0 or 20ms in shared mode; ensure
             * enough ring headroom to absorb mobile CPU scheduling bursts. */
            UINT64 min_shared = (stream->buf_mode == AA_BUF_LOW) ? (pframes * 2ULL) : (pframes * 4ULL);
            if (dframes < min_shared) dframes = min_shared;
        }
        else if (dframes < pframes)
        {
            dframes = pframes;
        }
        if (dframes > 0x0fffffffULL) dframes = 0x0fffffffULL;
        stream->bufsize_frames = (UINT32)dframes;
    }
    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE && stream->bufsize_frames >= stream->period_frames)
        stream->bufsize_frames -= stream->bufsize_frames % stream->period_frames;

    size = (SIZE_T)stream->bufsize_frames * stream->fmt->nBlockAlign;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, zero_bits,
                                &size, MEM_COMMIT, PAGE_READWRITE))
    {
        params->result = E_OUTOFMEMORY;
        goto fail;
    }
    silence_local_buffer(stream, stream->local_buffer, stream->bufsize_frames);

    /* Pre-allocate wrap scratch buffer so get_render_buffer never performs
     * virtual memory syscalls while holding stream->lock (shared with RT cb). */
    size = (SIZE_T)stream->bufsize_frames * stream->fmt->nBlockAlign;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, zero_bits,
                                &size, MEM_COMMIT, PAGE_READWRITE))
    {
        params->result = E_OUTOFMEMORY;
        goto fail;
    }
    stream->tmp_buffer_frames = stream->bufsize_frames;

    pthread_mutex_lock(&stream->aa_lock);
    params->result = aaudio_open_backend(stream);
    pthread_mutex_unlock(&stream->aa_lock);
    if (FAILED(params->result))
        goto fail;

    *params->channel_count = stream->fmt->nChannels;
    *params->stream = (stream_handle)(UINT_PTR)stream;
    params->result = S_OK;
    return STATUS_SUCCESS;

fail:
    if (stream->wake_fd >= 0)
        close(stream->wake_fd);
    if (stream->local_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
    }
    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
    }
    free(stream->fmt);
    pthread_mutex_destroy(&stream->aa_lock);
    pthread_mutex_destroy(&stream->lock);
    free(stream);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_release_stream(void *args)
{
    struct release_stream_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    SIZE_T size;

    if (params->timer_thread)
    {
        __atomic_store_n(&stream->please_quit, 1, __ATOMIC_RELEASE);
        if (stream->wake_fd >= 0)
        {
            uint64_t one = 1;
            ssize_t ignored = write(stream->wake_fd, &one, sizeof(one));
            (void)ignored;
        }
        NtWaitForSingleObject(params->timer_thread, FALSE, NULL);
        NtClose(params->timer_thread);
    }

    pthread_mutex_lock(&stream->aa_lock);
    aaudio_close_backend(stream);
    pthread_mutex_unlock(&stream->aa_lock);

    if (stream->wake_fd >= 0)
    {
        close(stream->wake_fd);
        stream->wake_fd = -1;
    }

    if (stream->local_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
    }
    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
    }

    free(stream->fmt);
    pthread_mutex_destroy(&stream->aa_lock);
    pthread_mutex_destroy(&stream->lock);
    free(stream);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_start(void *args)
{
    struct start_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->aa_lock);

    pthread_mutex_lock(&stream->lock);
    if ((stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !stream->event)
    {
        params->result = AUDCLNT_E_EVENTHANDLE_NOT_SET;
        pthread_mutex_unlock(&stream->lock);
        pthread_mutex_unlock(&stream->aa_lock);
        return STATUS_SUCCESS;
    }
    if (stream->playing)
    {
        params->result = AUDCLNT_E_NOT_STOPPED;
        pthread_mutex_unlock(&stream->lock);
        pthread_mutex_unlock(&stream->aa_lock);
        return STATUS_SUCCESS;
    }
    stream->playing = TRUE;
    pthread_mutex_unlock(&stream->lock);

    if (__atomic_load_n(&stream->need_reopen, __ATOMIC_ACQUIRE) || !stream->aa_stream)
    {
        stream->next_reopen_qpc = 0;
        aaudio_reopen_backend(stream);
    }
    else
    {
        aaudio_result_t res = AAudioStream_requestStart(stream->aa_stream);
        if (res != AAUDIO_OK)
        {
            WARN("AAudioStream_requestStart failed: %d, reopening\n", res);
            __atomic_store_n(&stream->need_reopen, 1, __ATOMIC_RELEASE);
            stream->next_reopen_qpc = 0;
            aaudio_reopen_backend(stream);
        }
    }

    pthread_mutex_unlock(&stream->aa_lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_stop(void *args)
{
    struct stop_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->aa_lock);

    pthread_mutex_lock(&stream->lock);
    if (!stream->playing)
    {
        params->result = S_FALSE;
        pthread_mutex_unlock(&stream->lock);
        pthread_mutex_unlock(&stream->aa_lock);
        return STATUS_SUCCESS;
    }
    stream->playing = FALSE;
    pthread_mutex_unlock(&stream->lock);

    if (stream->aa_stream && !__atomic_load_n(&stream->need_reopen, __ATOMIC_ACQUIRE))
        AAudioStream_requestPause(stream->aa_stream);

    pthread_mutex_unlock(&stream->aa_lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_reset(void *args)
{
    struct reset_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->aa_lock);
    pthread_mutex_lock(&stream->lock);

    if (stream->playing)
        params->result = AUDCLNT_E_NOT_STOPPED;
    else if (stream->getbuf_last)
        params->result = AUDCLNT_E_BUFFER_OPERATION_PENDING;
    else
    {
        stream->written_frames = 0;
        stream->last_pos_frames = 0;
        stream->held_frames = 0;
        stream->lcl_offs_frames = 0;
        stream->wri_offs_frames = 0;
        stream->consumed_since_wake = 0;
        stream->ever_filled = FALSE;
        stream->in_underrun = FALSE;
        stream->underrun_counts = FALSE;
        stream->starved_frames = 0;
        params->result = S_OK;
    }

    pthread_mutex_unlock(&stream->lock);

    if (SUCCEEDED(params->result) && stream->aa_stream &&
        !__atomic_load_n(&stream->need_reopen, __ATOMIC_ACQUIRE))
    {
        aaudio_stream_state_t state = AAudioStream_getState(stream->aa_stream);
        if (state == AAUDIO_STREAM_STATE_PAUSING)
        {
            aaudio_stream_state_t next = state;
            AAudioStream_waitForStateChange(stream->aa_stream, state, &next, 50000000LL);
        }
        AAudioStream_requestFlush(stream->aa_stream);
    }

    pthread_mutex_unlock(&stream->aa_lock);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_timer_loop(void *args)
{
    struct timer_loop_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    LARGE_INTEGER delay, next, last, freq;
    LONGLONG adjust;
    int period_ms;

    /* Protect the audio feeder thread from shader-compilation CPU contention
     * without lowering priority if wineserver already raised it (e.g. -19). */
    errno = 0;
    {
        int cur_prio = getpriority(PRIO_PROCESS, 0);
        if (errno == 0 && cur_prio > -10)
            setpriority(PRIO_PROCESS, 0, -10);
    }

    period_ms = (int)((stream->period + 9999LL) / 10000LL);
    if (period_ms < 2) period_ms = 2;
    else if (period_ms > 50) period_ms = 50;

    delay.QuadPart = -stream->period;
    NtQueryPerformanceCounter(&last, &freq);
    next.QuadPart = last.QuadPart + stream->period;

    while (!__atomic_load_n(&stream->please_quit, __ATOMIC_ACQUIRE))
    {
        HANDLE ev;

        if (__atomic_load_n(&stream->need_reopen, __ATOMIC_ACQUIRE))
        {
            pthread_mutex_lock(&stream->aa_lock);
            if (__atomic_load_n(&stream->need_reopen, __ATOMIC_ACQUIRE))
                aaudio_reopen_backend(stream);
            pthread_mutex_unlock(&stream->aa_lock);
        }
        else if (stream->buf_mode == AA_BUF_AUTO)
        {
            uint32_t wine_xruns = __atomic_load_n(&stream->wine_underruns, __ATOMIC_RELAXED);
            pthread_mutex_lock(&stream->aa_lock);
            if (stream->aa_stream && stream->target_bursts < stream->max_bursts)
            {
                int32_t aa_xruns = AAudioStream_getXRunCount(stream->aa_stream);
                BOOL aa_grew = aa_xruns > stream->last_xrun_count;
                BOOL wine_grew = wine_xruns > stream->last_wine_underruns;

                if (aa_grew || wine_grew)
                {
                    LARGE_INTEGER now;
                    NtQueryPerformanceCounter(&now, NULL);
                    stream->last_xrun_count = aa_xruns;
                    stream->last_wine_underruns = wine_xruns;

                    if (now.QuadPart >= stream->next_grow_qpc)
                    {
                        int32_t cap = AAudioStream_getBufferCapacityInFrames(stream->aa_stream);
                        int32_t target;
                        stream->target_bursts += wine_grew ? 2 : 1;
                        if (stream->target_bursts > stream->max_bursts)
                            stream->target_bursts = stream->max_bursts;
                        target = stream->frames_per_burst * stream->target_bursts;
                        if (cap > 0 && target > cap) target = cap;
                        AAudioStream_setBufferSizeInFrames(stream->aa_stream, target);
                        stream->next_grow_qpc = now.QuadPart + freq.QuadPart / 2; /* 500 ms cooldown */
                        TRACE("Underrun (aa=%d wine=%u), bumped buffer to %d bursts (%d frames)\n",
                              aa_xruns, wine_xruns, stream->target_bursts, target);
                    }
                }
            }
            pthread_mutex_unlock(&stream->aa_lock);
        }

        pthread_mutex_lock(&stream->lock);
        ev = stream->event;
        pthread_mutex_unlock(&stream->lock);

        if (ev)
            NtSetEvent(ev, NULL);

        if (stream->wake_fd >= 0)
        {
            /* Lock wakeup cadence to AAudio's actual RT callback consumption to
             * eliminate QPC-vs-DAC clock drift, with period_ms fallback when idle. */
            struct pollfd pfd = { .fd = stream->wake_fd, .events = POLLIN };
            int ret = poll(&pfd, 1, period_ms);
            if (ret > 0 && (pfd.revents & POLLIN))
            {
                uint64_t val;
                while (read(stream->wake_fd, &val, sizeof(val)) > 0) {}
            }
        }
        else
        {
            NtDelayExecution(FALSE, &delay);
            NtQueryPerformanceCounter(&last, NULL);

            if (last.QuadPart - next.QuadPart > stream->period)
            {
                next.QuadPart = last.QuadPart + stream->period;
                delay.QuadPart = -stream->period;
            }
            else
            {
                adjust = next.QuadPart - last.QuadPart;
                if (adjust > stream->period / 2)
                    adjust = stream->period / 2;
                else if (adjust < -(stream->period / 2))
                    adjust = -(stream->period / 2);

                delay.QuadPart = -(stream->period + adjust);
                next.QuadPart += stream->period;
            }
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->lock);

    if (stream->getbuf_last)
    {
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        goto end;
    }
    if (!params->frames)
    {
        params->result = S_OK;
        goto end;
    }
    if (params->frames > stream->bufsize_frames - stream->held_frames)
    {
        params->result = AUDCLNT_E_BUFFER_TOO_LARGE;
        goto end;
    }

    if (stream->wri_offs_frames + params->frames > stream->bufsize_frames)
    {
        *params->data = stream->tmp_buffer;
        stream->getbuf_last = -(INT32)params->frames;
    }
    else
    {
        *params->data = stream->local_buffer + stream->wri_offs_frames * stream->fmt->nBlockAlign;
        stream->getbuf_last = (INT32)params->frames;
    }

    silence_local_buffer(stream, *params->data, params->frames);
    params->result = S_OK;

end:
    pthread_mutex_unlock(&stream->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    BYTE *buffer;

    pthread_mutex_lock(&stream->lock);

    if (!params->written_frames)
    {
        stream->getbuf_last = 0;
        params->result = S_OK;
    }
    else if (!stream->getbuf_last)
        params->result = AUDCLNT_E_OUT_OF_ORDER;
    else if (params->written_frames > (UINT32)(stream->getbuf_last >= 0 ? stream->getbuf_last : -stream->getbuf_last))
        params->result = AUDCLNT_E_INVALID_SIZE;
    else
    {
        if (stream->getbuf_last >= 0)
            buffer = stream->local_buffer + stream->wri_offs_frames * stream->fmt->nBlockAlign;
        else
            buffer = stream->tmp_buffer;

        if (params->flags & AUDCLNT_BUFFERFLAGS_SILENT)
            silence_local_buffer(stream, buffer, params->written_frames);

        if (stream->getbuf_last < 0)
            wrap_buffer_copy(stream->local_buffer,
                             stream->wri_offs_frames * stream->fmt->nBlockAlign,
                             stream->bufsize_frames * stream->fmt->nBlockAlign,
                             buffer, params->written_frames * stream->fmt->nBlockAlign);

        stream->wri_offs_frames = (stream->wri_offs_frames + params->written_frames) % stream->bufsize_frames;
        stream->held_frames += params->written_frames;
        stream->written_frames += params->written_frames;
        stream->ever_filled = TRUE;
        stream->getbuf_last = 0;
        params->result = S_OK;
    }

    pthread_mutex_unlock(&stream->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;
    params->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;
    params->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;

    if (params->flow != eRender)
    {
        params->result = AUDCLNT_E_UNSUPPORTED_FORMAT;
        return STATUS_SUCCESS;
    }

    params->result = aaudio_parse_format(params->fmt_in, NULL, NULL, NULL);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    WAVEFORMATEXTENSIBLE *fmt = params->fmt;

    if (params->flow != eRender)
    {
        params->result = AUDCLNT_E_UNSUPPORTED_FORMAT;
        return STATUS_SUCCESS;
    }

    fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt->Format.nChannels = 2;
    fmt->Format.nSamplesPerSec = get_native_sample_rate();
    fmt->Format.wBitsPerSample = 32;
    fmt->Format.nBlockAlign = (fmt->Format.wBitsPerSample * fmt->Format.nChannels) / 8;
    fmt->Format.nAvgBytesPerSec = fmt->Format.nSamplesPerSec * fmt->Format.nBlockAlign;
    fmt->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_device_period(void *args)
{
    struct get_device_period_params *params = args;

    if (params->def_period)
        *params->def_period = def_period;
    if (params->min_period)
        *params->min_period = min_period;

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->lock);
    *params->frames = stream->bufsize_frames;
    pthread_mutex_unlock(&stream->lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    int32_t hw_frames = 0;

    pthread_mutex_lock(&stream->aa_lock);
    if (stream->aa_stream)
        hw_frames = AAudioStream_getBufferSizeInFrames(stream->aa_stream);
    if (hw_frames <= 0)
        hw_frames = stream->frames_per_burst * 2;
    pthread_mutex_unlock(&stream->aa_lock);

    *params->latency = muldiv(hw_frames, 10000000, (int)stream->fmt->nSamplesPerSec) + stream->period;
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->lock);
    *params->padding = stream->held_frames;
    pthread_mutex_unlock(&stream->lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    *params->frames = 0;
    params->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    if (stream->share == AUDCLNT_SHAREMODE_SHARED)
        *params->freq = (UINT64)stream->fmt->nSamplesPerSec * stream->fmt->nBlockAlign;
    else
        *params->freq = stream->fmt->nSamplesPerSec;

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_position(void *args)
{
    struct get_position_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT64 pos;

    if (params->device)
    {
        FIXME("Device position reporting not implemented\n");
        params->result = E_NOTIMPL;
        return STATUS_SUCCESS;
    }

    pthread_mutex_lock(&stream->lock);

    pos = stream->written_frames - stream->held_frames;
    if (pos < stream->last_pos_frames)
        pos = stream->last_pos_frames;
    stream->last_pos_frames = pos;

    if (stream->share == AUDCLNT_SHAREMODE_SHARED)
        pos *= stream->fmt->nBlockAlign;

    *params->pos = pos;
    pthread_mutex_unlock(&stream->lock);

    if (params->qpctime)
    {
        LARGE_INTEGER stamp;
        NtQueryPerformanceCounter(&stamp, NULL);
        *params->qpctime = stamp.QuadPart;
    }

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    BOOL unity = TRUE;
    UINT32 i;

    pthread_mutex_lock(&stream->lock);

    stream->mute = (params->master_volume == 0.0f);
    for (i = 0; i < stream->fmt->nChannels && i < AAUDIO_MAX_CHANNELS; i++)
    {
        float v = params->master_volume * params->volumes[i] * params->session_volumes[i];
        if (v < 0.0f) v = 0.0f;
        stream->channel_vols[i] = v;
        if (fabsf(v - 1.0f) > 1e-6f)
            unity = FALSE;
    }
    stream->unity_volume = unity;

    pthread_mutex_unlock(&stream->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;

    pthread_mutex_lock(&stream->lock);
    if (!(stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        hr = AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
    else if (stream->event)
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    else
        stream->event = params->event;
    pthread_mutex_unlock(&stream->lock);

    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_is_started(void *args)
{
    struct is_started_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    pthread_mutex_lock(&stream->lock);
    params->result = stream->playing ? S_OK : S_FALSE;
    pthread_mutex_unlock(&stream->lock);

    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_prop_value(void *args)
{
    struct get_prop_value_params *params = args;
    params->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

/* MIDI and AUX are not supported on Android AAudio.
 * Fail midi_init with DRV_FAILURE so mmdevapi never spawns the MIDI notify
 * thread, and initialize all out-params cleanly on direct calls. */
static NTSTATUS aaudio_midi_init(void *args)
{
    struct midi_init_params *params = args;
    *params->err = DRV_FAILURE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_midi_notify_wait(void *args)
{
    struct midi_notify_wait_params *params = args;
    params->notify->send_notify = FALSE;
    *params->quit = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_midi_out_message(void *args)
{
    struct midi_out_message_params *params = args;
    params->notify->send_notify = FALSE;
    *params->err = (params->msg == MODM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_midi_in_message(void *args)
{
    struct midi_in_message_params *params = args;
    params->notify->send_notify = FALSE;
    *params->err = (params->msg == MIDM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_aux_message(void *args)
{
    struct aux_message_params *params = args;
    *params->err = (params->msg == AUXDM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    aaudio_process_attach,
    aaudio_not_implemented,
    aaudio_main_loop,
    aaudio_get_endpoint_ids,
    aaudio_create_stream,
    aaudio_release_stream,
    aaudio_start,
    aaudio_stop,
    aaudio_reset,
    aaudio_timer_loop,
    aaudio_get_render_buffer,
    aaudio_release_render_buffer,
    aaudio_get_capture_buffer,
    aaudio_release_capture_buffer,
    aaudio_is_format_supported,
    aaudio_not_implemented,
    aaudio_get_mix_format,
    aaudio_get_device_period,
    aaudio_get_buffer_size,
    aaudio_get_latency,
    aaudio_get_current_padding,
    aaudio_get_next_packet_size,
    aaudio_get_frequency,
    aaudio_get_position,
    aaudio_set_volumes,
    aaudio_set_event_handle,
    aaudio_not_implemented,
    aaudio_test_connect,
    aaudio_is_started,
    aaudio_get_prop_value,
    aaudio_not_implemented,
    aaudio_midi_init,
    aaudio_not_implemented,
    aaudio_midi_out_message,
    aaudio_midi_in_message,
    aaudio_midi_notify_wait,
    aaudio_aux_message,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS aaudio_wow64_test_connect(void *args)
{
    struct
    {
        PTR32 name;
        enum driver_priority priority;
    } *params32 = args;
    struct test_connect_params params =
    {
        .name = ULongToPtr(params32->name),
    };
    aaudio_test_connect(&params);
    params32->priority = params.priority;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_main_loop(void *args)
{
    struct
    {
        PTR32 event;
    } *params32 = args;
    struct main_loop_params params =
    {
        .event = ULongToHandle(params32->event),
    };
    return aaudio_main_loop(&params);
}

static NTSTATUS aaudio_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size,
    };
    aaudio_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        UINT flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream),
    };
    aaudio_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 timer_thread;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
        .timer_thread = ULongToHandle(params32->timer_thread),
    };
    aaudio_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data,
    };
    aaudio_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos),
    };
    aaudio_get_capture_buffer(&params);
    params32->result = params.result;
    if (params32->data)
        *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    aaudio_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt),
    };
    aaudio_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    aaudio_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames),
    };
    aaudio_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency),
    };
    aaudio_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding),
    };
    aaudio_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames),
    };
    aaudio_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq),
    };
    aaudio_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime),
    };
    aaudio_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return aaudio_set_volumes(&params);
}

static NTSTATUS aaudio_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event),
    };
    aaudio_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_prop_value(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer;
        PTR32 buffer_size;
    } *params32 = args;
    params32->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_midi_init(void *args)
{
    struct
    {
        PTR32 err;
    } *params32 = args;
    *(UINT *)ULongToPtr(params32->err) = DRV_FAILURE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_midi_notify_wait(void *args)
{
    struct
    {
        PTR32 quit;
        PTR32 notify;
    } *params32 = args;
    *(BOOL *)ULongToPtr(params32->notify) = FALSE; /* notify->send_notify */
    *(BOOL *)ULongToPtr(params32->quit) = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_midi_out_message(void *args)
{
    struct
    {
        UINT dev_id;
        UINT msg;
        UINT user;
        UINT param_1;
        UINT param_2;
        PTR32 err;
        PTR32 notify;
    } *params32 = args;
    *(BOOL *)ULongToPtr(params32->notify) = FALSE; /* notify->send_notify */
    *(UINT *)ULongToPtr(params32->err) = (params32->msg == MODM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_midi_in_message(void *args)
{
    struct
    {
        UINT dev_id;
        UINT msg;
        UINT user;
        UINT param_1;
        UINT param_2;
        PTR32 err;
        PTR32 notify;
    } *params32 = args;
    *(BOOL *)ULongToPtr(params32->notify) = FALSE; /* notify->send_notify */
    *(UINT *)ULongToPtr(params32->err) = (params32->msg == MIDM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_aux_message(void *args)
{
    struct
    {
        UINT dev_id;
        UINT msg;
        UINT user;
        UINT param_1;
        UINT param_2;
        PTR32 err;
    } *params32 = args;
    *(UINT *)ULongToPtr(params32->err) = (params32->msg == AUXDM_GETNUMDEVS) ? 0 : MMSYSERR_NOTSUPPORTED;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    aaudio_process_attach,
    aaudio_not_implemented,
    aaudio_wow64_main_loop,
    aaudio_wow64_get_endpoint_ids,
    aaudio_wow64_create_stream,
    aaudio_wow64_release_stream,
    aaudio_start,
    aaudio_stop,
    aaudio_reset,
    aaudio_timer_loop,
    aaudio_wow64_get_render_buffer,
    aaudio_release_render_buffer,
    aaudio_wow64_get_capture_buffer,
    aaudio_release_capture_buffer,
    aaudio_wow64_is_format_supported,
    aaudio_not_implemented,
    aaudio_wow64_get_mix_format,
    aaudio_wow64_get_device_period,
    aaudio_wow64_get_buffer_size,
    aaudio_wow64_get_latency,
    aaudio_wow64_get_current_padding,
    aaudio_wow64_get_next_packet_size,
    aaudio_wow64_get_frequency,
    aaudio_wow64_get_position,
    aaudio_wow64_set_volumes,
    aaudio_wow64_set_event_handle,
    aaudio_not_implemented,
    aaudio_wow64_test_connect,
    aaudio_is_started,
    aaudio_wow64_get_prop_value,
    aaudio_not_implemented,
    aaudio_wow64_midi_init,
    aaudio_not_implemented,
    aaudio_wow64_midi_out_message,
    aaudio_wow64_midi_in_message,
    aaudio_wow64_midi_notify_wait,
    aaudio_wow64_aux_message,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
