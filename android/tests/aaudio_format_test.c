// Host fixture: fake Android API, but exercise the production open and reconnect paths.
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <aaudio/AAudio.h>
#include "../native/aaudio_sink.h"
#include "../native/pcm_ring.h"
#include "../native/capacity_affinity.h"
// This fixture exercises AAudio format/reconnect with default split behavior.
int s2a_capacity_call_wide(int (*operation)(void *), void *argument, int *result) {
    (void)operation; (void)argument; (void)result; return 0;
}
static AAudioStream stream;
static AAudioStreamBuilder builder;
static aaudio_result_t start_result;
static int actual_format, actual_rate = 48000, actual_channels = 2, closed, starts, pauses;
static void (*error_callback)(AAudioStream *, void *, aaudio_result_t);
static void *error_user;
static aaudio_data_callback_result_t (*data_callback)(AAudioStream *, void *, void *, int32_t);
static void *data_user;
int eventfd(unsigned int v, int flags) { (void)v; (void)flags; return open("/dev/null", O_RDWR); }
int __android_log_print(int level, const char *tag, const char *fmt, ...) { (void)level; (void)tag; (void)fmt; return 0; }
aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **b) { *b=&builder; return 0; }
#define SETTER(name) void AAudioStreamBuilder_set##name(AAudioStreamBuilder *b, int v) { (void)b; (void)v; }
SETTER(Direction) SETTER(Format) SETTER(SampleRate) SETTER(ChannelCount) SETTER(PerformanceMode) SETTER(SharingMode) SETTER(Usage) SETTER(ContentType)
void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, aaudio_data_callback_result_t (*cb)(AAudioStream *, void *, void *, int32_t), void *u) { (void)b; data_callback=cb; data_user=u; }
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, void (*cb)(AAudioStream *, void *, aaudio_result_t), void *u) { (void)b; error_callback=cb; error_user=u; }
int AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **s) { (void)b; *s=&stream; return 0; }
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b) { (void)b; return AAUDIO_OK; }
#define GETTER(name, value) int AAudioStream_get##name(AAudioStream *s) { (void)s; return (value); }
GETTER(Format, actual_format) GETTER(SampleRate, actual_rate) GETTER(ChannelCount, actual_channels) GETTER(FramesPerBurst, 128) GETTER(XRunCount, 0) GETTER(BufferSizeInFrames, 256) GETTER(BufferCapacityInFrames, 2048) GETTER(SharingMode, 0) GETTER(PerformanceMode, 0)
int AAudioStream_close(AAudioStream *s) { (void)s; closed++; return 0; }
int AAudioStream_setBufferSizeInFrames(AAudioStream *s, int n) { (void)s; return n; }
int AAudioStream_requestStart(AAudioStream *s) { (void)s; starts++; return start_result; }
int AAudioStream_requestPause(AAudioStream *s) { (void)s; pauses++; return 0; }
int AAudioStream_requestStop(AAudioStream *s) { (void)s; return 0; }
int main(void) {
    s2a_aaudio *a = NULL;
    actual_format=AAUDIO_FORMAT_PCM_FLOAT;
    assert(s2a_aaudio_open(S2A_PCM_I16, 48000, 2, 10, &a)==AAUDIO_ERROR_INVALID_FORMAT);
    assert(a==NULL && closed==1);
    actual_format=AAUDIO_FORMAT_PCM_I16;
    assert(s2a_aaudio_open(S2A_PCM_I16, 48000, 2, 10, &a)==0 && a);
    assert(s2a_aaudio_start(a)==0 && starts==1);
    /* Level window: known i16 peak/clip at s2a_aaudio_write, then empty-ring padding.
     * Expected values are the samples themselves, not the scanner's own output. */
    {
        int16_t quiet[2] = {1234, -1234}, loud[4] = {1000, -2000, 32767, -32768};
        int16_t got[6];
        struct s2a_aaudio_stats st;
        uint64_t peak = 0, clip = 0, nan = 0;
        assert(s2a_aaudio_write(a, quiet, sizeof quiet) == sizeof quiet);
        s2a_aaudio_stats(a, &st);
        assert(st.peak == 1234 && st.clip_samples == 0 && st.nan_samples == 0);
        data_callback(&stream, data_user, got, 1);
        assert(got[0] == 1234 && got[1] == -1234);
        s2a_aaudio_take_levels(a, &peak, &clip, &nan);
        assert(peak == 1234 && clip == 0 && nan == 0);
        s2a_aaudio_stats(a, &st);
        assert(st.peak == 0 && st.clip_samples == 0 && st.nan_samples == 0);
        assert(s2a_aaudio_write(a, loud, sizeof loud) == sizeof loud);
        s2a_aaudio_stats(a, &st);
        assert(st.peak == 32768 && st.clip_samples == 2 && st.nan_samples == 0);
        data_callback(&stream, data_user, got, 2);
        assert(got[0] == 1000 && got[1] == -2000 && got[2] == 32767 && got[3] == -32768);
        s2a_aaudio_take_levels(a, &peak, &clip, &nan);
        assert(peak == 32768 && clip == 2 && nan == 0);
        s2a_aaudio_stats(a, &st);
        data_callback(&stream, data_user, got, 3);
        {
            struct s2a_aaudio_stats after_pad;
            s2a_aaudio_stats(a, &after_pad);
            assert(after_pad.frames_padded == st.frames_padded + 3);
            assert(after_pad.peak == 0 && after_pad.clip_samples == 0);
        }
        assert(got[0] == 0 && got[1] == 0 && got[2] == 0 && got[3] == 0 && got[4] == 0 && got[5] == 0);
    }
    /* Foreground focus loss mutes but must return queued frames to the guest. */
    s2a_aaudio_set_output_allowed(0);
    int16_t queued[2]={1234,-1234}, actual[2]={1,1};
    assert(s2a_aaudio_write(a,queued,sizeof queued)==sizeof queued);
    struct s2a_aaudio_stats before, after;
    s2a_aaudio_stats(a,&before);
    data_callback(&stream,data_user,actual,1);
    s2a_aaudio_stats(a,&after);
    assert(actual[0]==0 && actual[1]==0);
    assert(after.frames_out==before.frames_out+1);
    s2a_aaudio_service(a);
    assert(pauses==0 && starts==1);
    s2a_aaudio_set_output_allowed(1);
    s2a_aaudio_service(a);
    assert(starts==1);
    /* Background pauses the stream and preserves queued frames until resume. */
    s2a_aaudio_set_foreground(0);
    s2a_aaudio_service(a);
    assert(pauses==1 && starts==1);
    assert(s2a_aaudio_write(a,queued,sizeof queued)==sizeof queued);
    s2a_aaudio_stats(a,&before);
    data_callback(&stream,data_user,actual,1);
    s2a_aaudio_stats(a,&after);
    assert(actual[0]==0 && actual[1]==0 && after.frames_out==before.frames_out);
    s2a_aaudio_set_foreground(1);
    s2a_aaudio_service(a);
    assert(starts==2);
    data_callback(&stream,data_user,actual,1);
    assert(actual[0]==queued[0] && actual[1]==queued[1]);
    starts=1;
    actual_format=AAUDIO_FORMAT_PCM_FLOAT;
    error_callback(&stream,error_user,AAUDIO_ERROR_DISCONNECTED);
    s2a_aaudio_service(a);
    assert(closed==3 && starts==1);
    assert(s2a_aaudio_start(a)==AAUDIO_ERROR_DISCONNECTED);
    actual_format=AAUDIO_FORMAT_PCM_I16;
    s2a_aaudio_service(a);
    assert(starts==2);
    s2a_aaudio_close(a);
    actual_format=AAUDIO_FORMAT_PCM_FLOAT;
    assert(s2a_aaudio_open(S2A_PCM_F32, 48000, 2, 10, &a)==0);
    {
        float in[4] = {0.5f, -0.25f, 1.0f, __builtin_nanf("")}, out[4];
        struct s2a_aaudio_stats st;
        s2a_aaudio_set_foreground(1);
        s2a_aaudio_set_output_allowed(1);
        assert(s2a_aaudio_start(a) == 0);
        assert(s2a_aaudio_write(a, in, sizeof in) == sizeof in);
        s2a_aaudio_stats(a, &st);
        assert(st.peak == 32768 && st.clip_samples == 1 && st.nan_samples == 1);
        data_callback(&stream, data_user, out, 2);
        assert(s2a_aaudio_pause(a) == 0);
    }
    // 同步启动失败没有错误回调。核对直接启动和前台恢复都由 service 重开旧流。
    for (int resume = 0; resume < 2; resume++) {
        s2a_aaudio_set_foreground(!resume);
        start_result = resume ? AAUDIO_ERROR_INTERNAL : AAUDIO_ERROR_DISCONNECTED;
        assert(s2a_aaudio_start(a) == (resume ? AAUDIO_OK : start_result));
        if (resume) {
            s2a_aaudio_set_foreground(1);
            s2a_aaudio_service(a);
        }
        int old_closed = closed;
        start_result = AAUDIO_OK;
        s2a_aaudio_service(a);
        assert(closed == old_closed + 1);
        s2a_aaudio_service(a);
        assert(closed == old_closed + 1);
        assert(s2a_aaudio_pause(a) == AAUDIO_OK);
    }
    s2a_aaudio_close(a);
    puts("AAudio format: mismatch rejected and closed on open/reopen; matching i16/f32 accepted");
}
