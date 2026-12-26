#include "clot.h"
#include <errno.h>
#include <glib/gstdio.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <unistd.h>

struct Movie {
    MovieStats stats;
    AVFormatContext *file;
    AVCodecContext *video, *sound;
    AVStream *videoStream, *soundStream;
    AVBufferRef *device;
    AVFrame *frame, *samples;
    AVPacket *packet;
    Audio *audio;
    char *temp, *path;
    int width, height, fps;
    int64_t audioAt, sent;
    bool header;
    // A congested disk can block a write for seconds. Packets wait in memory on
    // this queue, so the camera and the encoder never wait for the disk.
    GThread *writer;
    GAsyncQueue *queue;
    int64_t queued;    // bytes, atomic
    int writeError;    // atomic
};
static char Finished;  // queue sentinel

static bool Fail(Movie *m, const char *what, int rc) {
    char why[128] = "";
    if (rc < 0) av_strerror(rc, why, sizeof why);
    if (!m->stats.failure[0]) g_snprintf(m->stats.failure, sizeof m->stats.failure, "%s%s%s", what, rc < 0 ? ": " : "", why);
    return false;
}

static gpointer Write(gpointer data) {
    Movie *m = data;
    void *item;
    while ((item = g_async_queue_pop(m->queue)) != &Finished) {
        AVPacket *p = item;
        int64_t size = p->size;
        if (!g_atomic_int_get(&m->writeError)) {
            int rc = av_interleaved_write_frame(m->file, p);
            if (rc < 0) g_atomic_int_set(&m->writeError, rc);
        }
        av_packet_free(&p);
        __atomic_fetch_sub(&m->queued, size, __ATOMIC_RELAXED);
    }
    return NULL;
}

static AVCodecContext *Open(const char *name, int w, int h, int fps, AVBufferRef **device) {
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    if (!codec) return NULL;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    c->width = w;
    c->height = h;
    c->time_base = (AVRational){1, fps};
    c->framerate = (AVRational){fps, 1};
    c->pix_fmt = AV_PIX_FMT_NV12;
    c->gop_size = fps * 2;
    c->max_b_frames = 0;
    c->color_range = AVCOL_RANGE_MPEG;
    c->colorspace = AVCOL_SPC_BT709;
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (strstr(name, "hevc") || strstr(name, "265")) c->codec_tag = MKTAG('h', 'v', 'c', '1');
    bool ok = true;
    if (strstr(name, "nvenc")) {
        av_opt_set(c->priv_data, "preset", "p4", 0);
        av_opt_set(c->priv_data, "rc", "vbr", 0);
        av_opt_set(c->priv_data, "cq", "20", 0);
    } else if (strstr(name, "vaapi")) {
        ok = false;
        for (int i = 128; i < 132 && !ok; i++) {
            char node[32];
            g_snprintf(node, sizeof node, "/dev/dri/renderD%d", i);
            av_buffer_unref(device);
            av_buffer_unref(&c->hw_frames_ctx);
            if (g_access(node, R_OK | W_OK) || av_hwdevice_ctx_create(device, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0) < 0) continue;
            c->hw_frames_ctx = av_hwframe_ctx_alloc(*device);
            AVHWFramesContext *f = (void *)c->hw_frames_ctx->data;
            f->format = AV_PIX_FMT_VAAPI;
            f->sw_format = AV_PIX_FMT_NV12;
            f->width = w;
            f->height = h;
            f->initial_pool_size = 8;
            ok = av_hwframe_ctx_init(c->hw_frames_ctx) >= 0;
        }
        c->pix_fmt = AV_PIX_FMT_VAAPI;
        c->global_quality = 21;
        av_opt_set(c->priv_data, "rc_mode", "CQP", 0);
    } else {
        av_opt_set(c->priv_data, "preset", "veryfast", 0);
        av_opt_set(c->priv_data, "crf", "19", 0);
        c->thread_count = MIN(6, g_get_num_processors());
    }
    if (ok && avcodec_open2(c, codec, NULL) >= 0) return c;
    avcodec_free_context(&c);
    av_buffer_unref(device);
    return NULL;
}

// Prefer the encoder beside the GPU that draws, then the other one, then the CPU.
static AVCodecContext *Best(bool hevc, const char *vendor, int w, int h, int fps, AVBufferRef **device, const char **name) {
    const char *nv = hevc ? "hevc_nvenc" : "h264_nvenc", *va = hevc ? "hevc_vaapi" : "h264_vaapi", *cpu = hevc ? "libx265" : "libx264";
    bool nvidia = vendor && strstr(vendor, "NVIDIA");
    const char *order[] = {nvidia ? nv : va, nvidia ? va : nv, cpu}, *only = g_getenv("CLOT_ENCODER");
    int level = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);
    AVCodecContext *c = NULL;
    for (int i = 0; i < 3 && !c; i++)
        if (!only || strstr(order[i], only)) c = Open(*name = order[i], w, h, fps, device);
    av_log_set_level(level);
    return c;
}

const char *MovieProbe(bool hevc, const char *vendor, bool *hardware) {
    const char *name = NULL;
    AVBufferRef *device = NULL;
    AVCodecContext *c = Best(hevc, vendor, 1920, 1080, 60, &device, &name);
    if (!c) return NULL;
    avcodec_free_context(&c);
    av_buffer_unref(&device);
    *hardware = !strstr(name, "lib");
    return name;
}

Movie *MovieOpen(const Settings *s, const char *vendor, Audio *audio) {
    av_log_set_level(AV_LOG_ERROR);
    Movie *m = g_new0(Movie, 1);
    m->width = s->width;
    m->height = s->height;
    m->fps = s->fps;
    m->audio = audio;
    m->path = g_strdup(s->path);
    const char *name = "";
    m->video = Best(s->hevc, vendor, s->width, s->height, s->fps, &m->device, &name);
    if (!m->video) {
        Fail(m, "No usable video encoder. Install ffmpeg, or try --codec h264", 0);
        return m;
    }
    g_strlcpy(m->stats.encoder, name, sizeof m->stats.encoder);
    m->stats.hardware = !strstr(name, "lib");
    g_autofree char *dir = g_path_get_dirname(s->path);
    m->temp = g_strdup_printf("%s/.clot-%d-%08x.mp4", dir, getpid(), g_random_int());
    int rc = avformat_alloc_output_context2(&m->file, NULL, "mp4", m->temp);
    if (rc < 0) return Fail(m, "MP4", rc), m;
    m->videoStream = avformat_new_stream(m->file, NULL);
    avcodec_parameters_from_context(m->videoStream->codecpar, m->video);
    m->videoStream->time_base = m->video->time_base;
    m->videoStream->avg_frame_rate = m->video->framerate;
    if (audio) {
        const AVCodec *aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
        m->sound = avcodec_alloc_context3(aac);
        m->sound->sample_fmt = AV_SAMPLE_FMT_FLTP;
        m->sound->sample_rate = AudioRate;
        m->sound->bit_rate = 192000;
        m->sound->time_base = (AVRational){1, AudioRate};
        m->sound->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        av_channel_layout_default(&m->sound->ch_layout, 2);
        if ((rc = avcodec_open2(m->sound, aac, NULL)) < 0) return Fail(m, "AAC", rc), m;
        m->soundStream = avformat_new_stream(m->file, NULL);
        avcodec_parameters_from_context(m->soundStream->codecpar, m->sound);
        m->soundStream->time_base = m->sound->time_base;
        m->samples = av_frame_alloc();
        m->samples->format = AV_SAMPLE_FMT_FLTP;
        m->samples->nb_samples = m->sound->frame_size;
        m->samples->sample_rate = AudioRate;
        av_channel_layout_copy(&m->samples->ch_layout, &m->sound->ch_layout);
        av_frame_get_buffer(m->samples, 0);
    }
    m->frame = av_frame_alloc();
    m->packet = av_packet_alloc();
    if ((rc = avio_open(&m->file->pb, m->temp, AVIO_FLAG_WRITE)) < 0) return Fail(m, "Could not write here", rc), m;
    AVDictionary *o = NULL;
    av_dict_set(&o, "movflags", "+faststart", 0);
    rc = avformat_write_header(m->file, &o);
    av_dict_free(&o);
    if (rc < 0) return Fail(m, "MP4", rc), m;
    m->header = true;
    m->queue = g_async_queue_new();
    m->writer = g_thread_new("clot-writer", Write, m);
    return m;
}
MovieStats *MovieInfo(Movie *m) { return &m->stats; }

static bool Drain(Movie *m, AVCodecContext *c, AVStream *stream) {
    int rc;
    while ((rc = avcodec_receive_packet(c, m->packet)) >= 0) {
        if (c == m->video) {
            m->stats.written++;
            if (!m->packet->duration) m->packet->duration = 1;
        }
        av_packet_rescale_ts(m->packet, c->time_base, stream->time_base);
        m->packet->stream_index = stream->index;
        AVPacket *own = av_packet_alloc();
        av_packet_move_ref(own, m->packet);
        int64_t held = __atomic_add_fetch(&m->queued, own->size, __ATOMIC_RELAXED);
        g_async_queue_push(m->queue, own);
        if (held > 512 << 20) return Fail(m, "The disk is too slow to save this recording", 0);
        if ((rc = g_atomic_int_get(&m->writeError)) < 0) return Fail(m, "Could not write the movie", rc);
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? true : Fail(m, "Encoder", rc);
}

bool MovieVideo(Movie *m, const uint8_t *nv12) {
    if (m->stats.failure[0]) return false;
    double began = Now();
    AVFrame *f = m->frame;
    av_frame_unref(f);
    f->width = m->width;
    f->height = m->height;
    f->format = AV_PIX_FMT_NV12;
    int rc;
    if (m->video->hw_frames_ctx) {
        AVFrame *hw = av_frame_alloc();
        f->data[0] = (uint8_t *)nv12;
        f->data[1] = (uint8_t *)nv12 + m->width * m->height;
        f->linesize[0] = f->linesize[1] = m->width;
        rc = av_hwframe_get_buffer(m->video->hw_frames_ctx, hw, 0);
        if (rc >= 0) rc = av_hwframe_transfer_data(hw, f, 0);
        f->data[0] = f->data[1] = NULL;
        av_frame_unref(f);
        av_frame_move_ref(f, hw);
        av_frame_free(&hw);
    } else {
        // The mapped pixels go away after this call, so the encoder needs its own copy.
        rc = av_frame_get_buffer(f, 0);
        for (int y = 0; rc >= 0 && y < m->height; y++) memcpy(f->data[0] + y * f->linesize[0], nv12 + y * m->width, m->width);
        for (int y = 0; rc >= 0 && y < m->height / 2; y++)
            memcpy(f->data[1] + y * f->linesize[1], nv12 + (m->height + y) * m->width, m->width);
    }
    if (rc < 0) return Fail(m, "Could not hand a frame to the encoder", rc);
    f->pts = m->sent++;
    f->color_range = AVCOL_RANGE_MPEG;
    f->colorspace = AVCOL_SPC_BT709;
    f->color_primaries = AVCOL_PRI_BT709;
    f->color_trc = AVCOL_TRC_BT709;
    if ((rc = avcodec_send_frame(m->video, f)) < 0) return Fail(m, "Encoder", rc);
    bool ok = Drain(m, m->video, m->videoStream);
    double took = Now() - began;
    m->stats.encodeTotal += took;
    m->stats.encodeWorst = fmax(m->stats.encodeWorst, took);
    return ok;
}

// Encode sound up to the start of the given video frame.
bool MovieAudio(Movie *m, long untilFrame) {
    int64_t end = (int64_t)untilFrame * AudioRate / m->fps;
    while (m->sound && !m->stats.failure[0] && m->audioAt + m->samples->nb_samples <= end) {
        av_frame_make_writable(m->samples);
        AudioMix(m->audio, (float *)m->samples->data[0], (float *)m->samples->data[1], m->samples->nb_samples);
        m->samples->pts = m->audioAt;
        m->audioAt += m->samples->nb_samples;
        int rc = avcodec_send_frame(m->sound, m->samples);
        if (rc < 0) return Fail(m, "AAC", rc);
        if (!Drain(m, m->sound, m->soundStream)) return false;
    }
    return !m->stats.failure[0];
}

static void Join(Movie *m) {
    if (!m->writer) return;
    g_async_queue_push(m->queue, &Finished);
    g_thread_join(m->writer);
    g_async_queue_unref(m->queue);
    m->writer = NULL;
}

static void Free(Movie *m) {
    Join(m);
    if (m->file) {
        if (m->file->pb) avio_closep(&m->file->pb);
        avformat_free_context(m->file);
    }
    avcodec_free_context(&m->video);
    avcodec_free_context(&m->sound);
    av_buffer_unref(&m->device);
    av_frame_free(&m->frame);
    av_frame_free(&m->samples);
    av_packet_free(&m->packet);
    m->file = NULL;
}

bool MovieFinish(Movie *m, char **path, bool *recovered) {
    if (!m->stats.failure[0]) {
        avcodec_send_frame(m->video, NULL);
        Drain(m, m->video, m->videoStream);
        if (m->sound) {
            avcodec_send_frame(m->sound, NULL);
            Drain(m, m->sound, m->soundStream);
        }
    }
    Join(m);
    if (m->writeError < 0) Fail(m, "Could not write the movie", m->writeError);
    int rc = m->header ? av_write_trailer(m->file) : 0;
    if (rc < 0) Fail(m, "Could not finish the movie", rc);
    if (!m->stats.written) Fail(m, "No frames were recorded", 0);
    Free(m);
    if (m->stats.failure[0]) {
        if (m->temp) g_unlink(m->temp);
        return false;
    }
    // link() refuses to replace, so a file that appeared during the take survives.
    if (link(m->temp, m->path) == 0) {
        g_unlink(m->temp);
        *path = g_strdup(m->path);
    } else {
        g_autofree char *stem = g_strndup(m->path, strlen(m->path) - 4);
        *path = g_strdup_printf("%s-recovered-%08x.mp4", stem, g_random_int());
        *recovered = true;
        if (rename(m->temp, *path)) {
            g_free(*path);
            *path = g_strdup(m->temp);
        }
    }
    return true;
}
void MovieDiscard(Movie *m) {
    if (!m) return;
    if (m->file) {
        Free(m);
        if (m->temp) g_unlink(m->temp);
    }
    g_free(m->temp);
    g_free(m->path);
    g_free(m);
}
