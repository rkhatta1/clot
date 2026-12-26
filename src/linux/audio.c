// System sound (the default output's monitor) and the default microphone, each
// placed on the video's clock. Whatever a source never delivered stays silent.
#include "clot.h"
#include <spa/param/audio/format-utils.h>

enum { Ring = AudioRate * 4 };
typedef struct {
    Audio *owner;
    struct pw_stream *stream;
    struct spa_hook hook;
    float *data;      // interleaved stereo ring, zero where nothing arrived
    int64_t at;       // next sample frame to write, on the movie timeline
    bool placed;
    long received;
} Source;
struct Audio {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    Source source[2];
    double start;
    int64_t read;
    unsigned mode;
};

static void Process(void *data) {
    Source *s = data;
    Audio *a = s->owner;
    struct pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
    if (!b) return;
    struct spa_data *d = &b->buffer->datas[0];
    if (d->data && a->start > 0) {
        const float *in = SPA_PTROFF(d->data, d->chunk->offset, float);
        int n = d->chunk->size / (2 * sizeof(float));
        int64_t due = llround((Now() - a->start) * AudioRate) - n;
        // Trust the stream's own continuity. Realign only at the start or after a real gap.
        if (!s->placed || llabs(due - s->at) > AudioRate / 10) s->at = due;
        s->placed = true;
        for (int i = 0; i < n; i++, s->at++) {
            if (s->at < a->read || s->at >= a->read + Ring) continue;
            int64_t k = s->at % Ring;
            s->data[2 * k] = in[2 * i];
            s->data[2 * k + 1] = in[2 * i + 1];
            s->received++;
        }
    }
    pw_stream_queue_buffer(s->stream, b);
}
static const struct pw_stream_events Events = {PW_VERSION_STREAM_EVENTS, .process = Process};

Audio *AudioOpen(unsigned mode, char **error) {
    Audio *a = g_new0(Audio, 1);
    a->mode = mode;
    a->loop = pw_thread_loop_new("clot-audio", NULL);
    a->context = pw_context_new(pw_thread_loop_get_loop(a->loop), NULL, 0);
    pw_thread_loop_start(a->loop);
    pw_thread_loop_lock(a->loop);
    a->core = pw_context_connect(a->context, NULL, 0);
    for (int i = 0; i < 2 && !*error; i++) {
        if (!(mode & (1u << i))) continue;
        Source *s = &a->source[i];
        s->owner = a;
        s->data = g_new0(float, Ring * 2);
        if (!a->core) {
            *error = g_strdup("PipeWire audio is not running.");
            break;
        }
        struct pw_properties *p = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Production",
                                                    PW_KEY_NODE_LATENCY, "1024/48000", NULL);
        if (i == 0) pw_properties_set(p, PW_KEY_STREAM_CAPTURE_SINK, "true");
        s->stream = pw_stream_new(a->core, i ? "clot microphone" : "clot system sound", p);
        pw_stream_add_listener(s->stream, &s->hook, &Events, s);
        uint8_t buffer[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
        const struct spa_pod *f = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
            &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .channels = 2, .rate = AudioRate,
                                     .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR}));
        if (pw_stream_connect(s->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                              PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, &f, 1) < 0)
            *error = g_strdup("Could not open the sound source.");
    }
    pw_thread_loop_unlock(a->loop);
    if (*error) {
        AudioClose(a);
        return NULL;
    }
    return a;
}
void AudioStart(Audio *a, double start) {
    pw_thread_loop_lock(a->loop);
    a->start = start;
    pw_thread_loop_unlock(a->loop);
}
void AudioMix(Audio *a, float *left, float *right, int frames) {
    pw_thread_loop_lock(a->loop);
    bool both = a->mode == (AudioSystem | AudioMic);
    for (int i = 0; i < frames; i++, a->read++) {
        float v[2] = {0};
        for (int s = 0; s < 2; s++) {
            if (!a->source[s].data) continue;
            float *p = &a->source[s].data[2 * (a->read % Ring)];
            v[0] += p[0];
            v[1] += p[1];
            p[0] = p[1] = 0;
        }
        float gain = both ? .7f : 1;
        left[i] = (float)Clamp(v[0] * gain, -1, 1);
        right[i] = (float)Clamp(v[1] * gain, -1, 1);
    }
    pw_thread_loop_unlock(a->loop);
}
void AudioCounts(Audio *a, long *system, long *mic) {
    pw_thread_loop_lock(a->loop);
    *system = a->source[0].received;
    *mic = a->source[1].received;
    pw_thread_loop_unlock(a->loop);
}
void AudioClose(Audio *a) {
    if (!a) return;
    pw_thread_loop_lock(a->loop);
    for (int i = 0; i < 2; i++)
        if (a->source[i].stream) pw_stream_destroy(a->source[i].stream);
    if (a->core) pw_core_disconnect(a->core);
    pw_thread_loop_unlock(a->loop);
    pw_thread_loop_stop(a->loop);
    pw_context_destroy(a->context);
    pw_thread_loop_destroy(a->loop);
    for (int i = 0; i < 2; i++) g_free(a->source[i].data);
    g_free(a);
}
