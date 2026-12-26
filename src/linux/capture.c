#include "clot.h"
#include <drm/drm_fourcc.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/dynamic.h>
#include <sys/mman.h>
#include <fcntl.h>

struct Capture {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook hook;
    struct pw_buffer *latest;
    struct spa_video_info_raw format;
    bool dma, pointer, crop, fell;
    Renderer *renderer;
    Grant *grant;
    double cx, cy, first, last, gap;
    struct spa_region region, whole, solid; // whole: the last picture measured, solid: its visible part
    long asked, frames, seen, inside; // cursor metadata: buffers carrying it, and with the pointer over the source
    char *failure;
    uint64_t mods[4][64];
    int nmods[4];
    int width, height;
};

static const struct { uint32_t spa, drm; bool bgr; } Formats[] = {
    {SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888, true},
    {SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888, true},
    {SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888, false},
    {SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888, false},
};

static int Index(uint32_t spa) {
    for (int i = 0; i < 4; i++)
        if (Formats[i].spa == spa) return i;
    return -1;
}

static const struct spa_pod *Offer(struct spa_pod_builder *b, int i, const uint64_t *mods, int n) {
    struct spa_pod_frame f[2];
    spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(Formats[i].spa), 0);
    if (n) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(b, (int64_t)mods[0]);
        for (int k = 0; k < n; k++) spa_pod_builder_long(b, (int64_t)mods[k]);
        spa_pod_builder_pop(b, &f[1]);
    }
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(16384, 16384)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(1000, 1)), 0);
    return spa_pod_builder_pop(b, &f[0]);
}

static int Offers(Capture *c, struct spa_pod_builder *b, const struct spa_pod **out) {
    int n = 0;
    // Formats with alpha come first (i ^ 1): without it, a GNOME window's see-through margin arrives as solid black.
    for (int i = 0; i < 4; i++)
        if (c->nmods[i ^ 1]) out[n++] = Offer(b, i ^ 1, c->mods[i ^ 1], c->nmods[i ^ 1]);
    for (int i = 0; i < 4; i++) out[n++] = Offer(b, i ^ 1, NULL, 0);
    return n;
}

static void StateChanged(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    Capture *c = data;
    if (state == PW_STREAM_STATE_ERROR && !c->failure) c->failure = g_strdup_printf("PipeWire: %s", error ?: "stream error");
    if (state == PW_STREAM_STATE_UNCONNECTED && old == PW_STREAM_STATE_STREAMING && !c->failure)
        c->failure = g_strdup("The selected source closed or stopped sharing.");
}

static void ParamChanged(void *data, uint32_t id, const struct spa_pod *param) {
    Capture *c = data;
    if (!param || id != SPA_PARAM_Format || spa_format_video_raw_parse(param, &c->format) < 0) return;
    c->dma = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    int types = c->dma ? 1 << SPA_DATA_DmaBuf : (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
    const int cursorMax = sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 256 * 256 * 4;
    const int cursorMin = sizeof(struct spa_meta_cursor);
    const struct spa_pod *p[] = {
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(types)),
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(cursorMax, cursorMin, cursorMax * 4)),
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_region))),
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header))),
    };
    pw_stream_update_params(c->stream, p, 4);
}

// Runs on the PipeWire thread. Keep the newest picture, return the rest, and
// read the pointer from every buffer, including those that carry only that.
static void Process(void *data) {
    Capture *c = data;
    struct pw_buffer *b;
    while ((b = pw_stream_dequeue_buffer(c->stream))) {
        struct spa_buffer *s = b->buffer;
        struct spa_meta_cursor *cursor = spa_buffer_find_meta_data(s, SPA_META_Cursor, sizeof *cursor);
        if (cursor) {
            c->pointer = spa_meta_cursor_is_valid(cursor);
            c->seen++;
            c->inside += c->pointer;
            if (c->pointer) {
                c->cx = cursor->position.x;
                c->cy = cursor->position.y;
            }
        }
        struct spa_meta_header *head = spa_buffer_find_meta_data(s, SPA_META_Header, sizeof *head);
        bool bad = (head && head->flags & SPA_META_HEADER_FLAG_CORRUPTED) || !s->n_datas ||
                   s->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED || (s->datas[0].type != SPA_DATA_DmaBuf && !s->datas[0].chunk->size);
        if (bad) {
            pw_stream_queue_buffer(c->stream, b);
            continue;
        }
        if (c->latest) pw_stream_queue_buffer(c->stream, c->latest);
        c->latest = b;
        double now = Now();
        if (!c->frames++) c->first = now;
        else c->gap = fmax(c->gap, now - c->last);
        c->last = now;
    }
}

static void RemoveBuffer(void *data, struct pw_buffer *b) {
    Capture *c = data;
    if (c->latest == b) c->latest = NULL;
}

static const struct pw_stream_events Events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = StateChanged,
    .param_changed = ParamChanged,
    .remove_buffer = RemoveBuffer,
    .process = Process,
};

Capture *CaptureOpen(Grant *g, Renderer *r, char **error) {
    Capture *c = g_new0(Capture, 1);
    c->renderer = r;
    c->grant = g;
    for (int i = 0; i < 4; i++) c->nmods[i] = RenderModifiers(r, Formats[i].drm, c->mods[i], 64);
    c->loop = pw_thread_loop_new("clot", NULL);
    c->context = pw_context_new(pw_thread_loop_get_loop(c->loop), NULL, 0);
    pw_thread_loop_start(c->loop);
    pw_thread_loop_lock(c->loop);
    c->core = g->fd >= 0 ? pw_context_connect_fd(c->context, fcntl(g->fd, F_DUPFD_CLOEXEC, 3), NULL, 0)
                         : pw_context_connect(c->context, NULL, 0);
    int rc = -1;
    if (c->core) {
        c->stream = pw_stream_new(c->core, "clot", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                                     PW_KEY_MEDIA_ROLE, "Screen",
                                                                     // Some desktops (COSMIC) deliver one picture per audio cycle. The usual
                                                                     // 1024 samples would cap a 60 fps take at 46.9 pictures a second.
                                                                     PW_KEY_NODE_LATENCY, "512/48000", NULL));
        pw_stream_add_listener(c->stream, &c->hook, &Events, c);
        g_autofree uint8_t *buffer = g_malloc(32768);
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, 32768);
        const struct spa_pod *params[8];
        int n = Offers(c, &b, params);
        rc = pw_stream_connect(c->stream, PW_DIRECTION_INPUT, g->node, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, n);
    }
    pw_thread_loop_unlock(c->loop);
    double until = Now() + 8, ask = Now() + 1;
    while (rc >= 0 && !CaptureFrames(c, NULL, NULL, NULL) && !ClotInterrupted && !(*error = CaptureFailure(c)) && Now() < until) {
        Pump(.005);
        if (Now() < ask) continue;
        // GNOME sends one picture when a stream starts, then nothing until the window changes. If that
        // one was lost, a still window would never show up: pause and resume to be sent another.
        for (int on = 0; on < 2; on++) {
            pw_thread_loop_lock(c->loop);
            pw_stream_set_active(c->stream, on);
            pw_thread_loop_unlock(c->loop);
            if (!on) Pump(.1);
        }
        ask = Now() + 1;
        c->asked++;
    }
    if (!*error && ClotInterrupted) *error = g_strdup("Recording cancelled before start.");
    if (!*error && (rc < 0 || !CaptureFrames(c, NULL, NULL, NULL))) *error = g_strdup("The source sent no picture. Make sure it is visible, then retry.");
    if (*error) {
        CaptureClose(c);
        return NULL;
    }
    return c;
}

// Drop zero-copy and renegotiate if this GPU cannot read the compositor's buffers.
static void UseMemory(Capture *c) {
    memset(c->nmods, 0, sizeof c->nmods);
    c->fell = true;
    uint8_t buffer[8192];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const struct spa_pod *params[8];
    pw_stream_update_params(c->stream, params, Offers(c, &b, params));
}

static bool Take(Capture *c, struct spa_buffer *s, struct spa_region area) {
    int w = c->format.size.width, h = c->format.size.height, i = Index(c->format.format);
    if (i < 0) return false;
    RenderCrop(c->renderer, (float)area.position.x / w, (float)area.position.y / h, (float)area.size.width / w, (float)area.size.height / h);
    struct spa_data *d = &s->datas[0];
    if (d->type == SPA_DATA_DmaBuf) {
        Plane p[4];
        for (unsigned k = 0; k < s->n_datas && k < 4; k++)
            p[k] = (Plane){(int)s->datas[k].fd, s->datas[k].chunk->offset, s->datas[k].chunk->stride};
        // Import with alpha even when it is called unused: margins need it.
        return RenderImport(c->renderer, Formats[i | 1].drm, c->format.modifier, p, MIN(4, s->n_datas), w, h) ||
               RenderImport(c->renderer, Formats[i].drm, c->format.modifier, p, MIN(4, s->n_datas), w, h);
    }
    int stride = d->chunk->stride ?: w * 4;
    return d->data && (uint64_t)d->chunk->offset + (uint64_t)stride * h <= d->maxsize &&
           RenderUpload(c->renderer, (uint8_t *)d->data + d->chunk->offset, w, h, stride, Formats[i].bgr);
}

Look CaptureTake(Capture *c) {
    Look look = {0};
    pw_thread_loop_lock(c->loop);
    struct pw_buffer *b = c->latest;
    if (b) {
        c->latest = NULL;
        struct spa_buffer *s = b->buffer;
        int w = c->format.size.width, h = c->format.size.height;
        struct spa_meta_region *m = spa_buffer_find_meta_data(s, SPA_META_VideoCrop, sizeof *m);
        struct spa_region area = {.size = {w, h}};
        if (m && spa_meta_region_is_valid(m) && m->region.position.x >= 0 && m->region.position.y >= 0 &&
            m->region.position.x + m->region.size.width <= (unsigned)w && m->region.position.y + m->region.size.height <= (unsigned)h)
            area = m->region;
        if (memcmp(&area, &c->whole, sizeof area)) {
            // A new size: measure where the window really is before framing it.
            c->whole = c->solid = area;
            RenderAlpha(c->renderer, true);
            int x, y, sw, sh;
            if (Take(c, s, area) && RenderSolid(c->renderer, &x, &y, &sw, &sh))
                c->solid = (struct spa_region){{area.position.x + x, area.position.y + y}, {sw, sh}};
        }
        c->region = area = c->solid;
        look.fresh = Take(c, s, area);
        if (!look.fresh && s->datas[0].type == SPA_DATA_DmaBuf && !c->fell) UseMemory(c);
        pw_stream_queue_buffer(c->stream, b);
        if (look.fresh) {
            c->width = area.size.width;
            c->height = area.size.height;
        }
    }
    look.width = c->width;
    look.height = c->height;
    if (c->pointer && c->width) {
        look.x = (c->cx - c->region.position.x) / c->width;
        look.y = (c->cy - c->region.position.y) / c->height;
        look.pointer = look.x >= 0 && look.x < 1 && look.y >= 0 && look.y < 1;
    }
    pw_thread_loop_unlock(c->loop);
    return look;
}

long CaptureFrames(Capture *c, double *first, double *last, double *gap) {
    pw_thread_loop_lock(c->loop);
    long n = c->frames;
    if (first) *first = c->first;
    if (last) *last = c->last;
    if (gap) *gap = c->gap;
    pw_thread_loop_unlock(c->loop);
    return n;
}
const char *CapturePath(Capture *c) { return c->dma ? "dmabuf" : "shm"; }
char *CaptureFailure(Capture *c) {
    pw_thread_loop_lock(c->loop);
    char *why = g_strdup(c->failure);
    pw_thread_loop_unlock(c->loop);
    return why ?: c->grant->closed ? why ?: g_strdup("Sharing was stopped from the desktop.") : NULL;
}
void CaptureClose(Capture *c) {
    if (!c) return;
    pw_thread_loop_lock(c->loop);
    if (g_getenv("CLOT_DEBUG"))
        fprintf(stderr, "clot: %ld frames, pointer metadata in %ld, over the source in %ld, asked again %ld times\n", c->frames, c->seen, c->inside, c->asked);
    if (c->latest) pw_stream_queue_buffer(c->stream, c->latest);
    c->latest = NULL;
    if (c->stream) pw_stream_destroy(c->stream);
    if (c->core) pw_core_disconnect(c->core);
    pw_thread_loop_unlock(c->loop);
    pw_thread_loop_stop(c->loop);
    pw_context_destroy(c->context);
    pw_thread_loop_destroy(c->loop);
    g_free(c->failure);
    g_free(c);
}
