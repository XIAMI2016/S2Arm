#include "aaudio_sink.h"
#include "capacity_affinity.h"
#include "pcm_ring.h"
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

struct s2a_aaudio {
    struct s2a_pcm_ring ring;
    AAudioStream *stream;
    int format, sample_rate, channels;
    int running;                  // the C# session asked to play
    int output_started;           // a start request has been accepted for this stream
    struct s2a_aaudio *next;
    _Atomic int disconnected;     // set by the error callback, handled by s2a_aaudio_service
    uint32_t reopens;
    int wake_fd;                  // eventfd the managed thread sleeps on
    _Atomic uint64_t notify_at;   // frames_out that wakes it; UINT64_MAX = disarmed
    _Atomic uint64_t level_peak, level_clip, level_nan;   // window since last take_levels
};

/* Peak / clip / NaN of the PCM s2a_aaudio_write just accepted (before ring volume).
 * i16: abs, -32768 counts as 32768; clip at mag >= 32767. f32: NaN counted separately;
 * clip at |x| >= 1 or Inf; peak scaled to i16 (1.0 -> 32768). No alloc. */
static void scan_levels(struct s2a_aaudio *a, const void *audio, int32_t frames) {
    if (frames <= 0 || a->channels <= 0) return;
    uint32_t samples = (uint32_t)frames * (uint32_t)a->channels;
    uint32_t peak = 0;
    uint64_t clip = 0, nan = 0;
    if (a->format == S2A_PCM_I16) {
        const int16_t *s = audio;
        for (uint32_t i = 0; i < samples; i++) {
            int16_t v = s[i];
            uint32_t mag = v == -32768 ? 32768u : (uint32_t)(v < 0 ? -v : v);
            if (mag > peak) peak = mag;
            if (mag >= 32767) clip++;
        }
    } else {
        const float *f = audio;
        for (uint32_t i = 0; i < samples; i++) {
            float v = f[i];
            if (v != v) { nan++; continue; }
            float mag = v < 0 ? -v : v;
            if (mag >= 1.0f) clip++;
            uint32_t scaled = mag >= 1.0f ? 32768u : (uint32_t)(mag * 32768.0f);
            if (scaled > peak) peak = scaled;
        }
    }
    uint64_t prev = atomic_load_explicit(&a->level_peak, memory_order_relaxed);
    while (peak > prev && !atomic_compare_exchange_weak_explicit(
               &a->level_peak, &prev, peak, memory_order_relaxed, memory_order_relaxed)) {}
    if (clip) atomic_fetch_add_explicit(&a->level_clip, clip, memory_order_relaxed);
    if (nan) atomic_fetch_add_explicit(&a->level_nan, nan, memory_order_relaxed);
}

/* The activity only changes this policy and wakes the owner thread. All AAudio
 * stream operations remain serialized by the managed session lock. */
static _Atomic int output_allowed = 1;
static _Atomic int app_foreground = 1;
static pthread_mutex_t sinks_lock = PTHREAD_MUTEX_INITIALIZER;
static struct s2a_aaudio *sinks;

static void wake(struct s2a_aaudio *a) {
    uint64_t one = 1;
    while (write(a->wake_fd, &one, sizeof one) < 0 && errno == EINTR) {}   // non-blocking, never waits
}

static void wake_sinks(void) {
    pthread_mutex_lock(&sinks_lock);
    for (struct s2a_aaudio *a = sinks; a; a = a->next) wake(a);
    pthread_mutex_unlock(&sinks_lock);
}
void s2a_aaudio_set_output_allowed(int allowed) {
    atomic_store(&output_allowed, !!allowed);
    wake_sinks();
}
void s2a_aaudio_set_foreground(int foreground) {
    atomic_store(&app_foreground, !!foreground);
    wake_sinks();
}

static aaudio_data_callback_result_t on_data(AAudioStream *stream, void *user, void *audio, int32_t frames) {
    (void)stream;
    struct s2a_aaudio *a = user;
    if (!atomic_load(&app_foreground)) {
        memset(audio, 0, (size_t)frames * a->ring.frame_bytes);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    s2a_pcm_ring_read(&a->ring, audio, (uint32_t)frames);
    /* A foreground game must keep consuming buffers while it lacks focus. */
    if (!atomic_load(&output_allowed) || !atomic_load(&app_foreground))
        memset(audio, 0, (size_t)frames * a->ring.frame_bytes);
    uint64_t at = atomic_load_explicit(&a->notify_at, memory_order_relaxed);
    if (atomic_load_explicit(&a->ring.frames_out, memory_order_relaxed) >= at
        && atomic_compare_exchange_strong(&a->notify_at, &at, UINT64_MAX)) wake(a);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// AAudio forbids closing or reopening a stream from its callbacks.
static void on_error(AAudioStream *stream, void *user, aaudio_result_t error) {
    (void)stream;
    if (error != AAUDIO_ERROR_DISCONNECTED) return;
    atomic_store(&((struct s2a_aaudio *)user)->disconnected, 1);
    wake(user);
}

static aaudio_result_t open_candidate(struct s2a_aaudio *a, int requested_format, int power_save, AAudioStream **out) {
    *out = NULL;
    AAudioStreamBuilder *b = NULL;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);
    if (r != AAUDIO_OK) return r;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(b, requested_format);
    AAudioStreamBuilder_setSampleRate(b, a->sample_rate);
    AAudioStreamBuilder_setChannelCount(b, a->channels);
    AAudioStreamBuilder_setPerformanceMode(
        b, power_save ? AAUDIO_PERFORMANCE_MODE_POWER_SAVING : AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(
        b, power_save ? AAUDIO_SHARING_MODE_SHARED : AAUDIO_SHARING_MODE_EXCLUSIVE);   // AAudio falls back to shared
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
    AAudioStreamBuilder_setDataCallback(b, on_data, a);
    AAudioStreamBuilder_setErrorCallback(b, on_error, a);
    r = AAudioStreamBuilder_openStream(b, out);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) *out = NULL;
    return r;
}

static int32_t aaudio_target_buffer_frames(int32_t burst, int32_t cap, int power_save) {
    if (burst <= 0) return 0;
    int32_t target = 2 * burst;
    if (power_save && target < 960) {
        int32_t mult = (960 + burst - 1) / burst;
        target = mult * burst;
    }
    if (cap > 0 && target > cap) target = cap;
    return target;
}

static int open_stream_impl(void *arg) {
    struct s2a_aaudio *a = arg;
    const int requested_format = a->format == S2A_PCM_I16 ? AAUDIO_FORMAT_PCM_I16 : AAUDIO_FORMAT_PCM_FLOAT;
    // 先按低延迟打开（独占、FastMixer 路线）；设备拒绝时再退省电模式。省电模式走 deep_buffer，系统侧轨道延迟
    // 约 250 ms，声音明显落后画面，不能当首选。
    int power_save = 0;
    aaudio_result_t r = open_candidate(a, requested_format, power_save, &a->stream);
    if (r != AAUDIO_OK) {
        power_save = 1;
        r = open_candidate(a, requested_format, 1, &a->stream);
    }
    if (r != AAUDIO_OK) { a->stream = NULL; return r; }
    // Two bursts of device buffering; in power-save mode floor at >= 960 frames (~20 ms at 48 kHz) clamped to capacity.
    const int32_t burst = AAudioStream_getFramesPerBurst(a->stream);
    const int32_t cap = AAudioStream_getBufferCapacityInFrames(a->stream);
    const int32_t target_buf = aaudio_target_buffer_frames(burst, cap, power_save);
    if (target_buf > 0) AAudioStream_setBufferSizeInFrames(a->stream, target_buf);
    // 真机量延迟用：实际拿到的性能 / 共享模式、burst、缓冲与容量，以及是否回退；格式不符也先留这一行再关流。
    __android_log_print(ANDROID_LOG_INFO, "S2Arm",
        "AAudio open fallback=%d req_perf=%d act_perf=%d req_sharing=%d act_sharing=%d burst=%d buf=%d cap=%d "
        "requested_format=%d actual_format=%d requested_rate=%d actual_rate=%d requested_channels=%d actual_channels=%d",
        power_save,
        power_save ? AAUDIO_PERFORMANCE_MODE_POWER_SAVING : AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
        (int)AAudioStream_getPerformanceMode(a->stream),
        power_save ? AAUDIO_SHARING_MODE_SHARED : AAUDIO_SHARING_MODE_EXCLUSIVE,
        (int)AAudioStream_getSharingMode(a->stream),
        burst, AAudioStream_getBufferSizeInFrames(a->stream), cap,
        requested_format, AAudioStream_getFormat(a->stream), a->sample_rate, AAudioStream_getSampleRate(a->stream),
        a->channels, AAudioStream_getChannelCount(a->stream));
    // Rate / format / channels are what we asked for or the open fails; AAudio resamples.
    if (AAudioStream_getFormat(a->stream) != requested_format ||
        AAudioStream_getSampleRate(a->stream) != a->sample_rate || AAudioStream_getChannelCount(a->stream) != a->channels) {
        AAudioStream_close(a->stream);
        a->stream = NULL;
        return AAUDIO_ERROR_INVALID_FORMAT;
    }
    return AAUDIO_OK;
}

static int open_stream(struct s2a_aaudio *a) {
    int result;
    int handled = s2a_capacity_call_wide(open_stream_impl, a, &result);
    if (handled < 0) { __android_log_print(ANDROID_LOG_ERROR, "S2Arm", "AAudio affinity helper failed: %d", handled); return AAUDIO_ERROR_INTERNAL; }
    return handled ? result : open_stream_impl(a);
}

int s2a_aaudio_open(int format, int sample_rate, int channels, int ring_ms, s2a_aaudio **out) {
    *out = NULL;
    if (sample_rate <= 0 || ring_ms <= 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    struct s2a_aaudio *a = calloc(1, sizeof *a);
    if (!a) return AAUDIO_ERROR_NO_MEMORY;
    a->format = format; a->sample_rate = sample_rate; a->channels = channels;
    atomic_store(&a->notify_at, UINT64_MAX);
    a->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (a->wake_fd < 0) { free(a); return AAUDIO_ERROR_NO_MEMORY; }
    if (s2a_pcm_ring_init(&a->ring, format, (uint32_t)channels, (uint32_t)((int64_t)sample_rate * ring_ms / 1000))) {
        close(a->wake_fd);
        free(a);
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    int r = open_stream(a);
    if (r != AAUDIO_OK) { s2a_pcm_ring_free(&a->ring); close(a->wake_fd); free(a); return r; }
    pthread_mutex_lock(&sinks_lock);
    a->next = sinks; sinks = a;
    pthread_mutex_unlock(&sinks_lock);
    *out = a;
    return AAUDIO_OK;
}

static aaudio_result_t request_output(s2a_aaudio *a, int start) {
    aaudio_result_t r = start ? AAudioStream_requestStart(a->stream) : AAudioStream_requestPause(a->stream);
    if (r == AAUDIO_OK) a->output_started = start;
    else if (start || r == AAUDIO_ERROR_DISCONNECTED) atomic_store(&a->disconnected, 1);
    return r;
}

int s2a_aaudio_start(s2a_aaudio *a) {
    a->running = 1;
    if (!a->stream) return AAUDIO_ERROR_DISCONNECTED;
    if (!atomic_load(&app_foreground)) return AAUDIO_OK; /* deferred until foreground */
    return request_output(a, 1);
}

int s2a_aaudio_pause(s2a_aaudio *a) {
    a->running = 0;
    if (!a->stream || !a->output_started) return AAUDIO_OK;
    return request_output(a, 0);
}

void s2a_aaudio_service(s2a_aaudio *a) {
    if (atomic_exchange(&a->disconnected, 0) || !a->stream) {
        if (a->stream) { AAudioStream_close(a->stream); a->stream = NULL; }
        a->output_started = 0;
        if (!atomic_load(&app_foreground) || open_stream(a) != AAUDIO_OK) {
            atomic_store(&a->disconnected, 1); return;
        }
        a->reopens++;
        __android_log_print(ANDROID_LOG_INFO, "S2Arm", "AAudio stream reopened after a disconnect (%u)", a->reopens);
    }
    const int want = a->running && atomic_load(&app_foreground);
    if (want != a->output_started) {
        int r = request_output(a, want);
        if (r != AAUDIO_OK) __android_log_print(ANDROID_LOG_ERROR, "S2Arm", "AAudio focus transition failed: %d", r);
    }
}

void s2a_aaudio_notify_at(s2a_aaudio *a, uint64_t frames) { atomic_store(&a->notify_at, frames); }
void s2a_aaudio_wake(s2a_aaudio *a) { wake(a); }

int s2a_aaudio_wait(s2a_aaudio *a, int timeout_ms) {
    struct pollfd p = {.fd = a->wake_fd, .events = POLLIN};
    if (poll(&p, 1, timeout_ms) <= 0) return 0;
    uint64_t n;
    while (read(a->wake_fd, &n, sizeof n) < 0 && errno == EINTR) {}
    return 1;
}

uint32_t s2a_aaudio_space(s2a_aaudio *a) { return s2a_pcm_ring_space(&a->ring); }
uint32_t s2a_aaudio_write(s2a_aaudio *a, const void *pcm, uint32_t bytes) {
    uint32_t n = s2a_pcm_ring_write(&a->ring, pcm, bytes);
    if (n && a->ring.frame_bytes) scan_levels(a, pcm, (int32_t)(n / a->ring.frame_bytes));
    return n;
}
void s2a_aaudio_set_volume(s2a_aaudio *a, float volume) { s2a_pcm_ring_set_volume(&a->ring, volume); }

void s2a_aaudio_stats(s2a_aaudio *a, struct s2a_aaudio_stats *out) {
    memset(out, 0, sizeof *out);
    out->frames_out = atomic_load(&a->ring.frames_out);
    out->frames_padded = atomic_load(&a->ring.frames_padded);
    out->sample_rate = a->sample_rate;
    out->reopens = a->reopens;
    out->peak = atomic_load_explicit(&a->level_peak, memory_order_relaxed);
    out->clip_samples = atomic_load_explicit(&a->level_clip, memory_order_relaxed);
    out->nan_samples = atomic_load_explicit(&a->level_nan, memory_order_relaxed);
    if (!a->stream) return;
    out->xruns = (uint32_t)AAudioStream_getXRunCount(a->stream);
    out->burst_frames = AAudioStream_getFramesPerBurst(a->stream);
    out->buffer_frames = AAudioStream_getBufferSizeInFrames(a->stream);
    out->sharing = AAudioStream_getSharingMode(a->stream);
}

void s2a_aaudio_take_levels(s2a_aaudio *a, uint64_t *peak, uint64_t *clip_samples, uint64_t *nan_samples) {
    uint64_t p = 0, c = 0, n = 0;
    if (a) {
        p = atomic_exchange_explicit(&a->level_peak, 0, memory_order_relaxed);
        c = atomic_exchange_explicit(&a->level_clip, 0, memory_order_relaxed);
        n = atomic_exchange_explicit(&a->level_nan, 0, memory_order_relaxed);
    }
    if (peak) *peak = p;
    if (clip_samples) *clip_samples = c;
    if (nan_samples) *nan_samples = n;
}

void s2a_aaudio_close(s2a_aaudio *a) {
    if (!a) return;
    pthread_mutex_lock(&sinks_lock);
    struct s2a_aaudio **p = &sinks;
    while (*p && *p != a) p = &(*p)->next;
    if (*p) *p = a->next;
    pthread_mutex_unlock(&sinks_lock);
    if (a->stream) { AAudioStream_requestStop(a->stream); AAudioStream_close(a->stream); }
    s2a_pcm_ring_free(&a->ring);
    close(a->wake_fd);
    free(a);
}
