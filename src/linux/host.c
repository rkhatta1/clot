// The clot_* ABI: request parsing, one recording at a time, and the frame clock.
#include "clot.h"
#include "../motion.h"
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

volatile sig_atomic_t ClotInterrupted;
static void Interrupt(int sig) { ClotInterrupted = 1; }

// ---- Small JSON reader. Blood has already validated the grammar; this only
// ---- needs flat objects, plus the array of flat blur objects.
typedef struct { char *key, *text; double number; char type; const char *raw; } Field; // type: s n b z o
typedef struct { Field f[24]; int n; bool bad; } Args;

static const char *Space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}
static char *String(const char **at) {
    GString *s = g_string_new(NULL);
    const char *p = *at + 1;
    while (*p && *p != '"') {
        if (*p != '\\') {
            g_string_append_c(s, *p++);
            continue;
        }
        p++;
        gunichar u = 0;
        switch (*p) {
        case 'n': u = '\n'; break;
        case 't': u = '\t'; break;
        case 'r': u = '\r'; break;
        case 'b': u = '\b'; break;
        case 'f': u = '\f'; break;
        case 'u': {
            unsigned a = 0, b = 0;
            if (sscanf(p + 1, "%4x", &a) != 1) goto bad;
            p += 4;
            if (a >= 0xd800 && a < 0xdc00 && p[1] == '\\' && p[2] == 'u' && sscanf(p + 3, "%4x", &b) == 1) {
                p += 6;
                a = 0x10000 + ((a - 0xd800) << 10) + (b - 0xdc00);
            }
            u = a;
            break;
        }
        case 0: goto bad;
        default: u = (guchar)*p;
        }
        if (!u || !g_unichar_validate(u)) goto bad;
        g_string_append_unichar(s, u);
        p++;
    }
    if (*p != '"') goto bad;
    *at = p + 1;
    return g_string_free(s, FALSE);
bad:
    g_string_free(s, TRUE);
    return NULL;
}
static const char *Skip(const char *p) { // past one nested value
    int depth = 0;
    do {
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++)
                if (*p == '\\' && p[1]) p++;
            if (!*p) return p;
        } else if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        else if (!*p) return p;
        p++;
    } while (depth > 0);
    return p;
}
static const char *Object(const char *p, Args *a) {
    p = Space(p);
    if (*p != '{') return a->bad = true, p;
    p = Space(p + 1);
    while (*p && *p != '}') {
        if (a->n == 24 || *p != '"') return a->bad = true, p;
        Field *f = &a->f[a->n];
        if (!(f->key = String(&p))) return a->bad = true, p;
        a->n++;
        p = Space(p);
        if (*p != ':') return a->bad = true, p;
        p = f->raw = Space(p + 1);
        if (*p == '"') {
            f->type = 's';
            if (!(f->text = String(&p))) return a->bad = true, p;
        } else if (*p == '{' || *p == '[') f->type = 'o', p = Skip(p);
        else if (g_str_has_prefix(p, "true")) f->type = 'b', f->number = 1, p += 4;
        else if (g_str_has_prefix(p, "false")) f->type = 'b', p += 5;
        else if (g_str_has_prefix(p, "null")) f->type = 'z', p += 4;
        else {
            char *end;
            f->type = 'n';
            f->number = g_ascii_strtod(p, &end);
            if (end == p) return a->bad = true, p;
            p = end;
        }
        p = Space(p);
        if (*p == ',') p = Space(p + 1);
        else if (*p != '}') return a->bad = true, p;
    }
    if (!*p) a->bad = true;
    return p + (*p != 0);
}
static Args Parse(const void *bytes, size_t len) {
    Args a = {0};
    g_autofree char *text = g_strndup(bytes, len);
    // Raw views are only used for blur, which is read before this returns.
    Object(text, &a);
    for (int i = 0; i < a.n; i++) a.f[i].raw = a.f[i].type == 'o' ? g_strndup(a.f[i].raw, Skip(a.f[i].raw) - a.f[i].raw) : NULL;
    return a;
}
static void Free(Args *a) {
    for (int i = 0; i < a->n; i++) {
        g_free(a->f[i].key);
        g_free(a->f[i].text);
        g_free((char *)a->f[i].raw);
    }
}
static Field *Get(Args *a, const char *key) {
    for (int i = 0; i < a->n; i++)
        if (!strcmp(a->f[i].key, key)) return &a->f[i];
    return NULL;
}
static bool True(Args *a, const char *key) {
    Field *f = Get(a, key);
    return f && f->type == 'b' && f->number;
}
static bool Only(Args *a, const char *const *keys) {
    for (int i = 0; i < a->n; i++)
        if (!g_strv_contains(keys, a->f[i].key)) return false;
    return true;
}
static int Choice(Args *a, const char *key, const char *const *names) {
    Field *f = Get(a, key);
    if (!f) return 0;
    for (int i = 0; f->type == 's' && names[i]; i++)
        if (!strcmp(f->text, names[i])) return i;
    return -1;
}

// ---- JSON writer
static void Quote(GString *o, const char *s) {
    g_string_append_c(o, '"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') g_string_append_printf(o, "\\%c", *s);
        else if ((guchar)*s < 32) g_string_append_printf(o, "\\u%04x", *s);
        else g_string_append_c(o, *s);
    }
    g_string_append_c(o, '"');
}
static void Key(GString *o, const char *k) { g_string_append_printf(o, "%s\"%s\":", o->str[o->len - 1] == '{' ? "" : ",", k); }
static void PutS(GString *o, const char *k, const char *v) { Key(o, k); Quote(o, v); }
static void PutI(GString *o, const char *k, long v) { Key(o, k); g_string_append_printf(o, "%ld", v); }
static void PutB(GString *o, const char *k, bool v) { Key(o, k); g_string_append(o, v ? "true" : "false"); }
static void PutF(GString *o, const char *k, double v) {
    char t[G_ASCII_DTOSTR_BUF_SIZE];
    Key(o, k);
    g_string_append(o, isfinite(v) ? g_ascii_formatd(t, sizeof t, "%.4f", v) : "null");
}
static char *Problem(const char *why) {
    GString *o = g_string_new("{");
    PutS(o, "error", why);
    return g_string_free(g_string_append_c(o, '}'), FALSE);
}

// ---- Recorder
typedef struct {
    Settings s;
    Grant *grant;
    Renderer *renderer;
    Capture *capture;
    Movie *movie;
    Audio *audio;
    Input *input;
    double requested, start, lastCheck, clickTime, zoomTime, restTime, restX, restY, lateBy;
    double aimX, aimY, focusX, focusY;
    long drawn, submitted, limit, clicks, visible, fresh, late, zooms;
    Spring zoom, panX, panY, mouseX, mouseY;
    Look look;
    bool pointer, moved, done;
    char *failure, id[40];
} Recorder;

static Recorder *active;
static char *completed, *pendingID;
static const char *outputDir;
static char *slot;
static size_t slotSize;
static Grant *approved;      // a picked window waiting for its one take
static double expires;
static bool reuse;           // clot mcp --again

static uint64_t Hand(char *text) {
    g_free(slot);
    slot = text;
    return slotSize = text ? strlen(text) : 0;
}

static const char *Pointer(Recorder *r) {
    return r->s.agent ? "cues" : !r->s.human ? "hidden" : InputCount(r->input) ? "mouse_events" : "pointer_rest";
}
static void Focus(Recorder *r, double x, double y) {
    r->focusX = x;
    r->focusY = y;
    r->zoomTime = (double)r->drawn / r->s.fps;
    r->zooms++;
}
static void Cue(Recorder *r, double x, double y, bool click) {
    r->aimX = x;
    r->aimY = y;
    if (!r->pointer || click) {
        r->mouseX = (Spring){x, 0};
        r->mouseY = (Spring){y, 0};
    }
    if (click) {
        r->clicks++;
        r->clickTime = (double)r->drawn / r->s.fps;
        Focus(r, x, y);
    }
}

static void Sample(Recorder *r) {
    if (!r->s.human) return;
    bool click = InputClicked(r->input);
    Look *l = &r->look;
    if (!l->pointer) {
        r->aimX = r->aimY = -1;
        return;
    }
    Cue(r, l->x, l->y, click);
    if (InputCount(r->input)) return;
    // Without click access, follow attention: a pointer that travelled and then
    // came to rest gets the same zoom, but no ring, because no click was seen.
    double now = Now();
    if (r->restX < 0) { // the first sighting is a starting point, not a movement
        r->restX = r->focusX = l->x;
        r->restY = r->focusY = l->y;
    } else if (hypot(l->x - r->restX, l->y - r->restY) > .012) {
        if (hypot(l->x - r->focusX, l->y - r->focusY) > .10) r->moved = true;
        r->restX = l->x;
        r->restY = l->y;
        r->restTime = now;
    } else if (r->moved && now - r->restTime > .30) {
        r->moved = false;
        Focus(r, l->x, l->y);
    }
}

static void Release(Recorder *r) {
    CaptureClose(r->capture);
    r->capture = NULL;
    PortalRelease(r->grant);
    r->grant = NULL;
    InputClose(r->input);
    r->input = NULL;
}
static void Destroy(Recorder *r) {
    Release(r);
    MovieDiscard(r->movie);
    AudioClose(r->audio);
    RenderClose(r->renderer);
    g_free(r->failure);
    g_free(r->s.path);
    g_free(r);
}

static void Tick(Recorder *r) {
    if (r->done) return;
    MovieStats *m = MovieInfo(r->movie);
    double now = Now(), elapsed = now - r->start, dt = 1.0 / r->s.fps, t = r->drawn * dt;
    if (r->limit && r->drawn >= r->limit) {
        r->done = elapsed >= r->limit * dt;
        return;
    }
    if (elapsed < t) return;
    if (elapsed - t > dt) r->late++;
    r->lateBy = fmax(r->lateBy, elapsed - t);
    if (elapsed - t > 1.5) r->failure = g_strdup("Cannot maintain the requested rate. Try a lower resolution or frame rate.");
    if (!r->failure && now - r->lastCheck > .1) {
        r->lastCheck = now;
        r->failure = CaptureFailure(r->capture);
    }
    if (r->failure) {
        r->done = true;
        return;
    }
    Look l = CaptureTake(r->capture);
    r->fresh += l.fresh;
    r->look = l;
    Sample(r);
    double w = r->s.width, h = r->s.height;
    double factor = fmin(.89 * w / l.width, .855 * h / l.height);
    double bw = round(factor * l.width), bh = round(factor * l.height);
    double amount = t - r->zoomTime < 1.38 ? .46 : 0;
    Scene c = {.box = {round((w - bw) / 2), round((h - bh) / 2), bw, bh}, .theme = r->s.theme, .ring = t - r->clickTime,
               .focus = {r->focusX, r->focusY}, .cursor = {-1, -1}};
    c.zoom = Step(&r->zoom, 1 + amount, 10.6, dt);
    c.pan[0] = Step(&r->panX, amount * Framing(r->focusX), 10.6, dt);
    c.pan[1] = Step(&r->panY, amount * VerticalFraming(r->focusY), 10.6, dt);
    if ((r->pointer = r->aimX >= 0)) {
        r->visible++;
        c.cursor[0] = Step(&r->mouseX, r->aimX, 49, dt);
        c.cursor[1] = Step(&r->mouseY, r->aimY, 49, dt);
    }
    const uint8_t *ready = RenderFrame(r->renderer, &c);
    r->drawn++;
    if (ready) {
        MovieVideo(r->movie, ready);
        r->submitted++;
    }
    RenderDone(r->renderer);
    // Leave sound a quarter second to arrive before mixing it.
    MovieAudio(r->movie, r->drawn - r->s.fps / 4);
    if (m->failure[0]) r->done = true;
}

static char *Begin(Recorder *r) {
    char *why = NULL;
    r->requested = Now();
    r->limit = r->s.duration > 0 ? MAX(1, lround(r->s.duration * r->s.fps)) : 0;
    r->renderer = RenderOpen(&r->s, &why);
    if (!why && r->s.audio) r->audio = AudioOpen(r->s.audio, &why);
    if (!why) {
        r->movie = MovieOpen(&r->s, RenderVendor(r->renderer), r->audio);
        if (MovieInfo(r->movie)->failure[0]) why = g_strdup(MovieInfo(r->movie)->failure);
    }
    if (!why) r->capture = CaptureOpen(r->grant, r->renderer, &why);
    double until = Now() + 2;
    while (!why && !r->look.width && Now() < until) {
        r->look = CaptureTake(r->capture);
        if (!r->look.width) Pump(.01);
    }
    if (!why && !r->look.width) why = g_strdup("Could not read the shared picture.");
    if (why) {
        char *answer = Problem(why);
        g_free(why);
        Destroy(r);
        return answer;
    }
    if (r->s.human) r->input = InputOpen();
    InputClicked(r->input); // forget anything queued before the take
    r->aimX = r->aimY = r->focusX = r->focusY = r->restX = r->restY = -1;
    r->zoom.value = 1;
    r->clickTime = r->zoomTime = -100;
    r->start = r->lastCheck = r->restTime = Now();
    if (r->audio) AudioStart(r->audio, r->start);
    g_autofree char *uuid = g_uuid_string_random();
    g_strlcpy(r->id, uuid, sizeof r->id);
    active = r;
    Tick(r);
    GString *o = g_string_new("{");
    PutS(o, "backend", "PipeWire");
    PutS(o, "path", r->s.path);
    PutI(o, "window_id", r->grant->node);
    PutI(o, "width", r->s.width);
    PutI(o, "height", r->s.height);
    PutI(o, "fps", r->s.fps);
    PutS(o, "codec", r->s.hevc ? "hevc" : "h264");
    PutS(o, "encoder", MovieInfo(r->movie)->encoder);
    PutB(o, "hardware", MovieInfo(r->movie)->hardware);
    PutS(o, "recording_id", r->id);
    PutS(o, "input", Pointer(r));
    return g_string_free(g_string_append_c(o, '}'), FALSE);
}

static const char *const AudioNames[] = {"none", "system", "mic", "both", NULL};

static char *End(Recorder *r) {
    double stopped = Now(), first, last, gap;
    r->done = true;
    const char *input = Pointer(r), *share = CapturePath(r->capture);
    long frames = CaptureFrames(r->capture, &first, &last, &gap);
    if (r->audio) Pump(.25);
    const uint8_t *ready = RenderDrain(r->renderer);
    if (ready) MovieVideo(r->movie, ready);
    RenderDone(r->renderer);
    MovieAudio(r->movie, r->drawn);
    long system = 0, mic = 0;
    if (r->audio) AudioCounts(r->audio, &system, &mic);
    Release(r);
    char *path = NULL;
    bool recovered = false;
    MovieStats *m = MovieInfo(r->movie);
    if (!MovieFinish(r->movie, &path, &recovered)) {
        char *answer = Problem(m->failure);
        Destroy(r);
        return answer;
    }
    struct stat st = {0};
    g_stat(path, &st);
    GString *o = g_string_new("{");
    PutS(o, "backend", "PipeWire");
    PutS(o, "path", path);
    if (recovered) {
        PutB(o, "recovered", true);
        PutS(o, "requested_path", r->s.path);
    }
    if (r->failure) PutS(o, "warning", r->failure);
    PutI(o, "width", r->s.width);
    PutI(o, "height", r->s.height);
    PutI(o, "fps", r->s.fps);
    PutS(o, "codec", r->s.hevc ? "hevc" : "h264");
    PutS(o, "encoder", m->encoder);
    PutB(o, "hardware", m->hardware);
    PutS(o, "recording_id", r->id);
    PutS(o, "input", input);
    PutS(o, "transfer", share);
    PutI(o, "source_width", r->look.width);
    PutI(o, "source_height", r->look.height);
    PutI(o, "frames", m->written);
    PutF(o, "duration_s", (double)m->written / r->s.fps);
    PutI(o, "bytes", (long)st.st_size);
    PutI(o, "capture_frames", frames);
    PutI(o, "fresh_output_frames", r->fresh);
    PutI(o, "reused_frames", m->written - r->fresh);
    PutI(o, "late_by_frame", r->late);
    PutF(o, "worst_late_ms", r->lateBy * 1000);
    PutI(o, "clicks", r->clicks);
    PutI(o, "zooms", r->zooms);
    PutI(o, "pointer_frames", r->visible);
    PutF(o, "capture_fps", frames > 1 && last > first ? (frames - 1) / (last - first) : NAN);
    PutF(o, "largest_source_gap_ms", gap * 1000);
    PutF(o, "encode_fps", m->written / fmax(.001, stopped - r->start));
    PutF(o, "mean_encode_ms", 1000 * m->encodeTotal / MAX(1, m->written));
    PutF(o, "max_encode_ms", 1000 * m->encodeWorst);
    if (r->audio) {
        PutS(o, "audio", AudioNames[r->s.audio]);
        Key(o, "audio_frames");
        g_string_append_printf(o, "{\"system\":%ld,\"mic\":%ld}", system, mic);
    }
    PutF(o, "record_s", stopped - r->start);
    PutF(o, "finalize_s", Now() - stopped);
    g_string_append_c(o, '}');
    g_free(path);
    Destroy(r);
    return g_string_free(o, FALSE);
}

static char *Stop(void) {
    if (active) {
        Recorder *r = active;
        active = NULL;
        g_free(completed);
        completed = End(r);
    }
    return completed ? g_strdup(completed) : Problem("No recording in this session.");
}
static void Service(void) {
    while (g_main_context_iteration(NULL, FALSE)) {}
    if (!active) return;
    Tick(active);
    if (active->done || ClotInterrupted) g_free(Stop());
}
// Sleep until the next frame is due, in short enough steps to stay responsive.
static int Rest(void) {
    double left = active->start + (double)active->drawn / active->s.fps - Now();
    return (int)Clamp(ceil(left * 1000), 0, 4);
}

static char *Output(Field *out, bool server, const char **issue) {
    g_autofree char *name = NULL;
    if (out && out->type == 's') name = g_strdup(out->text);
    if (!out) {
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        g_autofree char *stamp = g_date_time_format(now, "%Y%m%d-%H%M%S");
        name = g_strdup_printf("clot-%s-%06x.mp4", stamp, g_random_int() & 0xffffff);
    }
    g_autofree char *lower = name ? g_ascii_strdown(name, -1) : NULL;
    bool control = false;
    for (const char *p = name; p && *p; p++) control |= (guchar)*p < 32 || *p == 127;
    if (!name || control || !g_str_has_suffix(lower, ".mp4") || strlen(name) < 5) return *issue = "Use a new filename ending in .mp4.", NULL;
    if (server && (strchr(name, '/') || *name == '~')) return *issue = "Pass a filename only. The MCP output directory is chosen locally.", NULL;
    g_autofree char *full = !server && g_str_has_prefix(name, "~/") ? g_build_filename(g_get_home_dir(), name + 2, NULL)
                          : g_path_is_absolute(name)               ? g_strdup(name)
                                                                   : g_build_filename(outputDir, name, NULL);
    g_autofree char *dir = g_path_get_dirname(full), *base = g_path_get_basename(full);
    char *real = realpath(dir, NULL);
    if (!real || !g_file_test(real, G_FILE_TEST_IS_DIR) || access(real, W_OK)) {
        free(real);
        return *issue = "The output directory must already exist and be writable.", NULL;
    }
    char *path = g_build_filename(real, base, NULL);
    free(real);
    struct stat st;
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        g_free(path);
        return *issue = "Output already exists or is inaccessible. Choose another .mp4 file.", NULL;
    }
    return path;
}

static const char *const NoDemo = "The built-in demo app is macOS only for now. Record one of your own windows instead.";

static char *Start(Args *a, bool server, bool oneShot) {
    static const char *const keys[] = {"window_id", "fps", "res", "theme", "duration", "codec", "audio", "blur", "out", "demo", NULL};
    if (active || pendingID) return Problem("A recording is already active.");
    if (server && !Only(a, keys)) return Problem("Unexpected recording option.");
    Field *fps = Get(a, "fps"), *duration = Get(a, "duration"), *wid = Get(a, "window_id"), *blur = Get(a, "blur");
    int res = Choice(a, "res", (const char *[]){"1080p", "4k", NULL}), codec = Choice(a, "codec", (const char *[]){"h264", "hevc", NULL});
    int theme = Choice(a, "theme", (const char *[]){"blood", "minimal", "macos", NULL}), audio = Choice(a, "audio", AudioNames);
    if (fps && (fps->type != 'n' || fps->number != floor(fps->number) || fps->number < 1 || fps->number > 60))
        return Problem("FPS must be an integer from 1 to 60.");
    if (duration && (duration->type != 'n' || duration->number < .1 || duration->number > (server ? 600 : 86400)))
        return Problem(server ? "Duration must be 0.1–600 seconds." : "Duration must be 0.1–86400 seconds.");
    if (res < 0) return Problem("Resolution must be 1080p or 4k.");
    if (theme < 0) return Problem("Theme must be blood, minimal or macos.");
    if (codec < 0) return Problem("Codec must be h264 or hevc.");
    if (audio < 0) return Problem("Audio must be none, system, mic or both.");
    if (Get(a, "demo") || (oneShot && !wid)) return Problem(NoDemo);
    if (!server && Get(a, "window"))
        return Problem("Wayland does not let apps look up windows by name. Run clot record and choose one, then clot record --again.");
    if (server && (!wid || wid->type != 'n')) return Problem("Choose exactly one approved window_id.");
    if (server && (!approved || Now() > expires || approved->closed || wid->number != approved->node))
        return Problem("Window unavailable or outside local scope. Use list_windows first.");

    Settings s = {.width = res ? 3840 : 1920, .height = res ? 2160 : 1080, .fps = fps ? (int)fps->number : 60, .theme = theme,
                  .audio = (unsigned)audio, .hevc = codec, .human = !server && !True(a, "no-pointer"), .agent = server,
                  .display = !server && True(a, "display"),
                  .duration = duration ? duration->number : server ? (oneShot ? 10 : 120) : 0};
    for (const char *p = blur && blur->type == 'o' ? blur->raw : NULL; p && (p = strchr(p, '{'));) {
        Args r = {0};
        p = Object(p, &r);
        Field *x = Get(&r, "x"), *y = Get(&r, "y"), *w = Get(&r, "w"), *h = Get(&r, "h");
        bool ok = !r.bad && r.n == 4 && x && y && w && h && s.blurs < 8;
        if (ok) {
            float v[] = {x->number, y->number, x->number + w->number, y->number + h->number};
            memcpy(s.blur[s.blurs++], v, sizeof v);
        }
        for (int i = 0; i < r.n; i++) r.f[i].raw = NULL;
        Free(&r);
        if (!ok) return Problem("Blur regions need x, y, w and h.");
    }
    const char *issue = NULL;
    if (!(s.path = Output(Get(a, "out"), server, &issue))) return Problem(issue);
    Grant *grant = approved;
    if (server) approved = NULL; // a pick is good for one take
    else {
        char *why = NULL;
        grant = PortalPick(s.display, True(a, "again"), &why);
        if (!grant) {
            char *answer = Problem(why);
            g_free(why);
            g_free(s.path);
            return answer;
        }
    }
    Recorder *r = g_new0(Recorder, 1);
    r->s = s;
    r->grant = grant;
    return Begin(r);
}

static char *List(Args *a) {
    bool pick = True(a, "pick");
    if (approved && (Now() > expires || approved->closed)) {
        PortalRelease(approved);
        approved = NULL;
    }
    if (pick || (reuse && !approved)) {
        char *why = NULL;
        PortalRelease(approved);
        approved = PortalPick(false, reuse && !pick, &why);
        if (!approved) {
            char *answer = Problem(why);
            g_free(why);
            return answer;
        }
        expires = Now() + 300;
    }
    if (!approved)
        return g_strdup("{\"windows\":[],\"hint\":\"Call list_windows with pick=true so the user can choose a window, or start clot mcp --again to "
                        "reuse the last approved one.\"}");
    return g_strdup_printf("{\"windows\":[{\"window_id\":%u,\"app\":\"Approved window\",\"title\":\"\",\"width\":%d,\"height\":%d}]}", approved->node,
                           approved->width, approved->height);
}

static char *Command(const char *op, Args *a, const char *id) {
    if (a->bad) return Problem("Expected an object for arguments.");
    if (!strcmp(op, "list_windows")) {
        if (active) return Problem("Finish the active take before changing window selection.");
        Field *p = Get(a, "pick");
        return !Only(a, (const char *[]){"pick", NULL}) || (p && p->type != 'b') ? Problem("Expected an optional pick boolean.") : List(a);
    }
    if (!strcmp(op, "stop_recording")) return a->n ? Problem("Stop takes no arguments.") : Stop();
    if (!strcmp(op, "move_cursor") || !strcmp(op, "click_cue")) {
        if (!active) return Problem("Cues require an active external window.");
        Field *x = Get(a, "x"), *y = Get(a, "y");
        if (a->n != 2 || !x || !y || x->type != 'n' || y->type != 'n' || x->number < 0 || x->number > 1 || y->number < 0 || y->number > 1)
            return Problem("Expected normalized x and y, each between 0 and 1.");
        Cue(active, x->number, y->number, *op == 'c');
        return g_strdup_printf("{\"clicks\":%ld}", active->clicks);
    }
    bool oneShot = !strcmp(op, "record_demo");
    char *answer = Start(a, true, oneShot);
    if (oneShot && active) {
        g_free(answer);
        pendingID = g_strdup(id);
        return NULL;
    }
    return answer;
}

static int Doctor(bool json) {
    PortalInfo p = PortalProbe();
    Settings s = {.width = 1920, .height = 1080, .fps = 60};
    char *why = NULL;
    Renderer *r = RenderOpen(&s, &why);
    bool hw = false, hw265 = false;
    const char *h264 = MovieProbe(false, r ? RenderVendor(r) : NULL, &hw), *hevc = MovieProbe(true, r ? RenderVendor(r) : NULL, &hw265);
    uint64_t mods[64];
    int shared = r ? RenderModifiers(r, 0x34325258, mods, 64) : 0;
    Input *in = InputOpen();
    int mice = InputCount(in);
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP") ?: "unknown", *session = g_getenv("XDG_SESSION_TYPE") ?: "unknown";
    bool ready = p.screencast && r && h264;
    if (json) {
        GString *o = g_string_new("{");
        PutS(o, "desktop", desktop);
        PutS(o, "session", session);
        PutI(o, "portal_version", p.version);
        PutB(o, "window_capture", p.sources & 2);
        PutB(o, "pointer_metadata", p.cursors & 4);
        PutS(o, "renderer", r ? RenderVendor(r) : "");
        PutB(o, "gpu_buffer_sharing", shared > 0);
        PutS(o, "h264", h264 ?: "");
        PutS(o, "hevc", hevc ?: "");
        PutB(o, "hardware_h264", hw);
        PutB(o, "hardware_hevc", hw265);
        PutI(o, "mouse_devices", mice);
        puts(g_string_append_c(o, '}')->str);
        g_string_free(o, TRUE);
    } else {
        printf("%s  ·  %s\n", desktop, session);
        if (p.screencast) printf("✓ Screen sharing portal v%u%s\n", p.version, p.sources & 2 ? "" : " (whole displays only)");
        else puts("! Screen sharing portal — Install xdg-desktop-portal and your desktop's backend.");
        puts(p.cursors & 4 ? "✓ Smooth pointer" : "· Smooth pointer unavailable — The desktop does not report pointer positions.");
        if (r) printf("✓ OpenGL ES on %s%s\n", RenderVendor(r), shared ? "" : ", through system memory");
        else printf("! %s\n", why);
        if (h264) printf("%s H.264 with %s%s\n", hw ? "✓" : "·", h264, hw ? "" : " (on the CPU)");
        else puts("! H.264 — Install ffmpeg.");
        if (hevc) printf("%s HEVC with %s%s\n", hw265 ? "✓" : "·", hevc, hw265 ? "" : " (on the CPU)");
        puts(mice ? "✓ Click zooms from mouse events" : "· Click access off — Zooms follow where the pointer rests. See README: Real clicks.");
    }
    InputClose(in);
    RenderClose(r);
    g_free(why);
    return ready ? 0 : 1;
}

static double Number(const char *json, const char *key) {
    g_autofree char *k = g_strdup_printf("\"%s\":", key);
    const char *p = strstr(json, k);
    return p ? g_ascii_strtod(p + strlen(k), NULL) : 0;
}

uint8_t clot_cli(const void *name, size_t n, const void *bytes, size_t len) {
    struct sigaction stop = {.sa_handler = Interrupt};
    sigaction(SIGINT, &stop, NULL);
    sigaction(SIGTERM, &stop, NULL);
    signal(SIGPIPE, SIG_IGN);
    pw_init(NULL, NULL);
    g_autofree char *op = g_strndup(name, n);
    Args a = Parse(bytes, len);
    if (a.bad) return fprintf(stderr, "clot: invalid command options\n"), 2;
    Field *dir = Get(&a, "output-dir");
    outputDir = realpath(dir ? dir->text : ".", NULL);
    if (!outputDir || !g_file_test(outputDir, G_FILE_TEST_IS_DIR)) return fprintf(stderr, "clot: output directory does not exist\n"), 2;
    bool json = True(&a, "json");
    if (!strcmp(op, "doctor")) return Doctor(json);
    if (!strcmp(op, "mcp")) {
        reuse = True(&a, "again");
        if (Get(&a, "allow-app") || Get(&a, "allow-window"))
            return fprintf(stderr, "clot: on Linux the desktop approves windows. Use clot mcp --again to reuse the last one.\n"), 1;
        return 0;
    }
    char *r;
    if (!strcmp(op, "windows")) r = Problem("Wayland does not let apps list windows. Run clot record and choose one in the dialog.");
    else if (!strcmp(op, "demo")) r = Problem(NoDemo);
    else {
        r = Start(&a, false, false);
        if (active) {
            if (!json) fprintf(stderr, "● Recording %d×%d at %d fps  ·  Ctrl-C to finish\n", active->s.width, active->s.height, active->s.fps);
            while (active) {
                Service();
                if (active) g_usleep(Rest() * 1000);
            }
            g_free(r);
            r = g_strdup(completed);
        }
    }
    Args result = Parse(r, strlen(r));
    Field *error = Get(&result, "error"), *warning = Get(&result, "warning"), *path = Get(&result, "path"), *enc = Get(&result, "encoder");
    if (json) puts(r);
    else if (error) fprintf(stderr, "clot: %s\n", error->text);
    else {
        if (Get(&result, "recovered")) fprintf(stderr, "clot: requested path unavailable. Saved the recording beside it.\n");
        if (warning) fprintf(stderr, "clot: saved a partial recording. %s\n", warning->text);
        printf("✓ %s\n  %.2f s  ·  %.0f×%.0f  ·  %.2f encode fps with %s  ·  %.2f MB\n", path->text, Number(r, "duration_s"), Number(r, "width"),
               Number(r, "height"), Number(r, "encode_fps"), enc->text, Number(r, "bytes") / 1e6);
    }
    fflush(stdout);
    int code = error ? 1 : 0;
    Free(&result);
    g_free(r);
    return (uint8_t)code;
}

uint64_t clot_execute(const void *name, size_t n, const void *bytes, size_t len, const void *request, size_t size) {
    g_autofree char *op = g_strndup(name, n), *id = g_strndup(request, size);
    Args a = Parse(bytes, len);
    uint64_t r = Hand(Command(op, &a, id));
    Free(&a);
    return r;
}
uint8_t clot_send(const uint8_t *bytes, size_t count) {
    int flags = fcntl(STDOUT_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) return 1;
    double deadline = Now() + 2;
    size_t off = 0;
    while (off < count && !ClotInterrupted && Now() < deadline) {
        ssize_t sent = write(STDOUT_FILENO, bytes + off, count - off);
        if (sent > 0) {
            off += (size_t)sent;
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent >= 0 || errno != EAGAIN) break;
        Service();
        struct pollfd fd = {.fd = STDOUT_FILENO, .events = POLLOUT};
        int rc = poll(&fd, 1, active ? 2 : 25);
        if ((rc < 0 && errno != EINTR) || (rc > 0 && fd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
    }
    fcntl(STDOUT_FILENO, F_SETFL, flags);
    return off == count ? 0 : 1;
}
uint64_t clot_close(void) {
    if (active) g_free(Stop());
    PortalRelease(approved);
    approved = NULL;
    return 0;
}
uint64_t clot_read(void *dst, size_t cap) {
    if (!slot || cap != slotSize) return 0;
    memcpy(dst, slot, cap);
    return cap;
}
uint64_t clot_cancel(const void *request, size_t size) {
    if (pendingID && strlen(pendingID) == size && !memcmp(pendingID, request, size)) {
        g_clear_pointer(&pendingID, g_free);
        g_free(Stop());
    }
    return 0;
}
uint64_t clot_deferred(void) {
    if (!pendingID || active) return 0;
    g_clear_pointer(&pendingID, g_free);
    return Hand(g_strdup(completed));
}
uint64_t clot_line(void) {
    static char data[4096];
    static size_t off, count;
    static GString *line;
    static bool overflow;
    if (!line) line = g_string_new(NULL);
    for (;;) {
        Service();
        if (pendingID && !active) return Hand(g_strdup(pendingID));
        if (ClotInterrupted) return 0;
        if (off == count) {
            struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
            int rc = poll(&fd, 1, active ? Rest() : approved ? 100 : -1);
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0) return 0;
            if (!rc) continue;
            ssize_t size = read(STDIN_FILENO, data, sizeof data);
            if (size < 0 && errno == EINTR) continue;
            if (size <= 0) return 0;
            off = 0;
            count = (size_t)size;
        }
        char *nl = memchr(data + off, '\n', count - off);
        size_t end = nl ? (size_t)(nl - data) : count;
        if (line->len + end - off > 65536) overflow = true;
        if (!overflow) g_string_append_len(line, data + off, (gssize)(end - off));
        off = end + (nl != NULL);
        if (!nl || (!line->len && !overflow)) continue;
        // An embedded NUL would shorten the line, so treat it as malformed too.
        bool bad = overflow || strlen(line->str) != line->len;
        uint64_t r = Hand(g_strdup(bad ? "!" : line->str));
        g_string_truncate(line, 0);
        overflow = false;
        return r;
    }
}
