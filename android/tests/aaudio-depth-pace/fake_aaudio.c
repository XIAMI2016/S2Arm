/* Fake only Android's AAudio API; pcm_ring.c, aaudio_sink.c and the managed session are production code. */
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include "../../native/capacity_affinity.h"

#define MAX_STREAMS 8
struct fake_slot {
    int id;
    aaudio_data_callback_result_t (*callback)(AAudioStream *, void *, void *, int32_t);
    void *user;
    int active;
};

static struct fake_slot slots[MAX_STREAMS];
static int builder_token;
static aaudio_data_callback_result_t (*pending_cb)(AAudioStream *, void *, void *, int32_t);
static void *pending_user;
static int g_burst = 192;
static int g_buf = 384;

int eventfd(unsigned int n, int flags) { (void)n; (void)flags; return open("/dev/null", O_RDWR); }
int __android_log_print(int level, const char *tag, const char *fmt, ...) { (void)level; (void)tag; (void)fmt; return 0; }
int s2a_capacity_call_wide(int (*fn)(void *), void *arg, int *result) { (void)fn; (void)arg; (void)result; return 0; }
int s2a_audio_volume(void) { return 100; }

int AAudio_createStreamBuilder(AAudioStreamBuilder **b) { *b = (AAudioStreamBuilder *)&builder_token; return 0; }
#define SETTER(name) void AAudioStreamBuilder_set##name(AAudioStreamBuilder *b, int n) { (void)b; (void)n; }
SETTER(Direction) SETTER(Format) SETTER(SampleRate) SETTER(ChannelCount) SETTER(PerformanceMode) SETTER(SharingMode) SETTER(Usage) SETTER(ContentType)
void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, aaudio_data_callback_result_t (*fn)(AAudioStream *, void *, void *, int32_t), void *u) {
    (void)b; pending_cb = fn; pending_user = u;
}
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, void (*fn)(AAudioStream *, void *, aaudio_result_t), void *u) {
    (void)b; (void)fn; (void)u;
}
int AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **s) {
    (void)b;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (!slots[i].active) {
            slots[i].id = i + 1;
            slots[i].active = 1;
            slots[i].callback = pending_cb;
            slots[i].user = pending_user;
            *s = (AAudioStream *)&slots[i];
            return 0;
        }
    }
    return AAUDIO_ERROR_NO_MEMORY;
}
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b) { (void)b; return AAUDIO_OK; }

int AAudioStream_getFormat(AAudioStream *s) { (void)s; return AAUDIO_FORMAT_PCM_I16; }
int AAudioStream_getSampleRate(AAudioStream *s) { (void)s; return 48000; }
int AAudioStream_getChannelCount(AAudioStream *s) { (void)s; return 2; }
int AAudioStream_getFramesPerBurst(AAudioStream *s) { (void)s; return g_burst; }
int AAudioStream_getXRunCount(AAudioStream *s) { (void)s; return 0; }
int AAudioStream_getBufferSizeInFrames(AAudioStream *s) { (void)s; return g_buf; }
int AAudioStream_getBufferCapacityInFrames(AAudioStream *s) { (void)s; return 2048; }
int AAudioStream_getSharingMode(AAudioStream *s) { (void)s; return 1; }
int AAudioStream_getPerformanceMode(AAudioStream *s) { (void)s; return 12; }
int AAudioStream_close(AAudioStream *s) {
    for (int i = 0; i < MAX_STREAMS; i++) {
        if ((AAudioStream *)&slots[i] == s) { slots[i].active = 0; slots[i].callback = NULL; slots[i].user = NULL; }
    }
    return 0;
}
int AAudioStream_setBufferSizeInFrames(AAudioStream *s, int n) { (void)s; g_buf = n; return n; }
int AAudioStream_requestStart(AAudioStream *s) { (void)s; return 0; }
int AAudioStream_requestPause(AAudioStream *s) { (void)s; return 0; }
int AAudioStream_requestStop(AAudioStream *s) { (void)s; return 0; }

void test_set_burst(int burst) { g_burst = burst; g_buf = burst * 2; }
int test_pull(int frames) {
    if (frames <= 0 || frames > 2048) return -1;
    int pulled = 0;
    int16_t audio[2048 * 2];
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (slots[i].active && slots[i].callback) {
            slots[i].callback((AAudioStream *)&slots[i], slots[i].user, audio, frames);
            pulled++;
        }
    }
    return pulled > 0 ? 0 : -1;
}
