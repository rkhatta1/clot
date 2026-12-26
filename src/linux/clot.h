// Linux native layer: xdg-desktop-portal + PipeWire in, OpenGL ES in the
// middle, NVENC / VA-API / x264 out. Implements the same clot_* ABI as host.m.
#pragma once
#include <gio/gio.h>
#include <math.h>
#include <pipewire/pipewire.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

enum { AudioRate = 48000, AudioSystem = 1, AudioMic = 2 };
enum { ThemeBlood, ThemeMinimal, ThemeMacOS };

extern volatile sig_atomic_t ClotInterrupted;

static inline double Now(void) { return g_get_monotonic_time() / 1e6; }
static inline double Clamp(double v, double lo, double hi) { return fmin(hi, fmax(lo, v)); }

typedef struct {
    int width, height, fps, theme;
    unsigned audio;
    bool hevc, human, agent, display;
    double duration;
    char *path;
    float blur[8][4]; // left, top, right, bottom
    int blurs;
} Settings;

// portal.c: the desktop's own picker is the only way in.
typedef struct {
    char *session;
    guint closedSignal;
    int fd; // PipeWire remote, or -1 for the default one (tests)
    uint32_t node;
    int width, height;
    bool monitor, closed, cursor;
} Grant;
typedef struct { bool screencast; unsigned version, cursors, sources; } PortalInfo;
Grant *PortalPick(bool display, bool again, char **error);
void PortalRelease(Grant *g);
PortalInfo PortalProbe(void);
void Pump(double seconds);

// render.c
typedef struct {
    float box[4], zoom, pan[2], cursor[2], focus[2], ring;
    int theme;
} Scene;
typedef struct Renderer Renderer;
typedef struct { int fd; uint32_t offset, stride; } Plane;
Renderer *RenderOpen(const Settings *s, char **error);
const char *RenderVendor(Renderer *r);
int RenderModifiers(Renderer *r, uint32_t fourcc, uint64_t *out, int max);
bool RenderUpload(Renderer *r, const void *pixels, int w, int h, int stride, bool bgr);
bool RenderImport(Renderer *r, uint32_t fourcc, uint64_t modifier, const Plane *p, int planes, int w, int h);
void RenderAlpha(Renderer *r, bool on);
bool RenderSolid(Renderer *r, int *x, int *y, int *w, int *h);
void RenderCrop(Renderer *r, float x, float y, float w, float h);
// Draws a frame and hands back the previous one as NV12, or NULL when there is none yet.
const uint8_t *RenderFrame(Renderer *r, const Scene *c);
const uint8_t *RenderDrain(Renderer *r);
void RenderDone(Renderer *r);
void RenderClose(Renderer *r);

// capture.c
typedef struct {
    bool fresh;            // a new image was taken since the last call
    bool pointer;          // the pointer is over the source
    double x, y;           // normalized pointer
    int width, height;     // visible source size
} Look;
typedef struct Capture Capture;
Capture *CaptureOpen(Grant *g, Renderer *r, char **error);
Look CaptureTake(Capture *c);
long CaptureFrames(Capture *c, double *first, double *last, double *gap);
const char *CapturePath(Capture *c); // "dmabuf" or "shm"
char *CaptureFailure(Capture *c);
void CaptureClose(Capture *c);

// audio.c
typedef struct Audio Audio;
Audio *AudioOpen(unsigned mode, char **error);
void AudioStart(Audio *a, double start);
void AudioMix(Audio *a, float *left, float *right, int frames); // always fills
void AudioCounts(Audio *a, long *system, long *mic);
void AudioClose(Audio *a);

// movie.c
typedef struct {
    long written;
    char failure[256], encoder[32];
    bool hardware;
    double encodeTotal, encodeWorst;
} MovieStats;
typedef struct Movie Movie;
Movie *MovieOpen(const Settings *s, const char *vendor, Audio *audio);
MovieStats *MovieInfo(Movie *m);
bool MovieVideo(Movie *m, const uint8_t *nv12);
bool MovieAudio(Movie *m, long untilFrame);
bool MovieFinish(Movie *m, char **path, bool *recovered);
void MovieDiscard(Movie *m);
const char *MovieProbe(bool hevc, const char *vendor, bool *hardware);

// input.c: mouse and touchpad nodes only. Keyboards are never opened.
typedef struct Input Input;
Input *InputOpen(void);
int InputCount(Input *in);
bool InputClicked(Input *in);
void InputClose(Input *in);
