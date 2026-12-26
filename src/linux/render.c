#include "clot.h"
#include "shaders.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES2/gl2ext.h>
#include <drm/drm_fourcc.h>

typedef struct { GLuint tex, fbo; int w, h; } Surface;
struct Renderer {
    EGLDisplay display;
    EGLContext context;
    GLuint vao, copy, reduce, gauss, composite, luma, chroma, staging, imported;
    Surface source, soft, temp, canvas, y, uv;
    GLuint pbo[2];
    GLsync fence[2];
    int frame;        // frames drawn so far; pbo[frame & 1] is written next
    bool mapped, bgr, alpha;
    float crop[4], blur[8][4];
    int blurs, w, h, stageW, stageH;
    char vendor[64];
    PFNEGLCREATEIMAGEKHRPROC createImage;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC modifiers;
};

static GLuint Shader(GLenum type, const char *code, char **error) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &code, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok && !*error) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        *error = g_strdup_printf("Shader: %s", log);
    }
    return s;
}
static GLuint Program(const char *fragment, char **error) {
    GLuint p = glCreateProgram(), v = Shader(GL_VERTEX_SHADER, VertexSrc, error), f = Shader(GL_FRAGMENT_SHADER, fragment, error);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok && !*error) *error = g_strdup("Shader link failed.");
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "src"), 0);
    return p;
}
static void Filter(void) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
static void Fit(Surface *s, GLenum format, int w, int h) {
    if (s->tex && s->w == w && s->h == h) return;
    if (s->tex) glDeleteTextures(1, &s->tex);
    if (!s->fbo) glGenFramebuffers(1, &s->fbo);
    glGenTextures(1, &s->tex);
    glBindTexture(GL_TEXTURE_2D, s->tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
    Filter();
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    s->w = w;
    s->h = h;
}
static GLint U(GLuint p, const char *n) { return glGetUniformLocation(p, n); }
static void Draw(GLuint program, GLuint from, Surface *to) {
    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, from);
    glBindFramebuffer(GL_FRAMEBUFFER, to->fbo);
    glViewport(0, 0, to->w, to->h);
    glUniform2f(U(program, "size"), to->w, to->h);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static bool Try(Renderer *r, EGLenum platform) {
    r->display = eglGetPlatformDisplay(platform, EGL_DEFAULT_DISPLAY, NULL);
    if (!r->display || !eglInitialize(r->display, NULL, NULL)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_DONT_CARE, EGL_NONE}, n = 0;
    EGLint version[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    EGLConfig config;
    if (eglChooseConfig(r->display, want, &config, 1, &n) && n) {
        r->context = eglCreateContext(r->display, config, EGL_NO_CONTEXT, version);
        if (r->context && eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, r->context)) return true;
    }
    eglTerminate(r->display);
    return false;
}

Renderer *RenderOpen(const Settings *s, char **error) {
    Renderer *r = g_new0(Renderer, 1);
    // The Wayland platform lands on the GPU that drives the desktop, which is
    // the one whose capture buffers can be shared without a copy.
    if (!Try(r, EGL_PLATFORM_WAYLAND_KHR) && !Try(r, EGL_PLATFORM_SURFACELESS_MESA)) {
        *error = g_strdup("OpenGL ES 3 is not available.");
        g_free(r);
        return NULL;
    }
    g_strlcpy(r->vendor, (const char *)glGetString(GL_VENDOR), sizeof r->vendor);
    r->w = s->width;
    r->h = s->height;
    r->blurs = s->blurs;
    memcpy(r->blur, s->blur, sizeof r->blur);
    RenderCrop(r, 0, 0, 1, 1);
    r->createImage = (void *)eglGetProcAddress("eglCreateImageKHR");
    r->destroyImage = (void *)eglGetProcAddress("eglDestroyImageKHR");
    r->target = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    const char *ext = eglQueryString(r->display, EGL_EXTENSIONS);
    if (ext && strstr(ext, "EGL_EXT_image_dma_buf_import_modifiers") && r->createImage && r->target)
        r->modifiers = (void *)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    glGenVertexArrays(1, &r->vao);
    glBindVertexArray(r->vao);
    glDisable(GL_DITHER);
    r->copy = Program(CopySrc, error);
    r->reduce = Program(ReduceSrc, error);
    r->gauss = Program(GaussSrc, error);
    r->composite = Program(CompositeSrc, error);
    glUniform1i(U(r->composite, "soft"), 1);
    r->luma = Program(LumaSrc, error);
    r->chroma = Program(ChromaSrc, error);
    Fit(&r->canvas, GL_RGBA8, r->w, r->h);
    Fit(&r->y, GL_R8, r->w, r->h);
    Fit(&r->uv, GL_RG8, r->w / 2, r->h / 2);
    glGenBuffers(2, r->pbo);
    for (int i = 0; i < 2; i++) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, r->w * r->h * 3 / 2, NULL, GL_STREAM_READ);
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if (!*error && glGetError()) *error = g_strdup("OpenGL setup failed.");
    if (*error) {
        RenderClose(r);
        return NULL;
    }
    return r;
}

const char *RenderVendor(Renderer *r) { return r->vendor; }

int RenderModifiers(Renderer *r, uint32_t fourcc, uint64_t *out, int max) {
    if (!r->modifiers || g_getenv("CLOT_NO_DMABUF")) return 0;
    EGLuint64KHR mods[128];
    EGLBoolean external[128];
    EGLint n = 0;
    int kept = 0;
    if (!r->modifiers(r->display, fourcc, 128, mods, external, &n)) return 0;
    for (int i = 0; i < n && kept < max; i++)
        if (!external[i]) out[kept++] = mods[i];
    return kept;
}

void RenderCrop(Renderer *r, float x, float y, float w, float h) {
    float c[] = {x, y, w, h};
    memcpy(r->crop, c, sizeof c);
}

// GTK windows arrive inside a transparent margin meant for their shadow. Find
// the solid part along the middle row and column. Desktops that leave the alpha
// byte unset read as not solid in the middle, and are then taken as opaque.
bool RenderSolid(Renderer *r, int *x, int *y, int *w, int *h) {
    int sw = r->source.w, sh = r->source.h;
    r->alpha = false;
    g_autofree uint8_t *row = g_malloc(sw * 4), *column = g_malloc(sh * 4);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, r->source.fbo);
    glReadPixels(0, sh / 2, sw, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
    glReadPixels(sw / 2, 0, 1, sh, GL_RGBA, GL_UNSIGNED_BYTE, column);
    int l = 0, t = 0, right = sw, bottom = sh;
    while (l < sw && row[l * 4 + 3] < 250) l++;
    while (right > l && row[right * 4 - 1] < 250) right--;
    while (t < sh && column[t * 4 + 3] < 250) t++;
    while (bottom > t && column[bottom * 4 - 1] < 250) bottom--;
    if (right - l < sw / 2 || bottom - t < sh / 2) return false;
    for (int i = l; i < right; i++)
        if (row[i * 4 + 3] < 250) return false;
    r->alpha = true;
    *x = l;
    *y = t;
    *w = right - l;
    *h = bottom - t;
    return true;
}
void RenderAlpha(Renderer *r, bool on) { r->alpha = on; }

static void Keep(Renderer *r, GLuint tex, int w, int h) {
    int cw = MAX(2, (int)lroundf(w * r->crop[2])), ch = MAX(2, (int)lroundf(h * r->crop[3]));
    Fit(&r->source, GL_RGBA8, cw, ch);
    glUseProgram(r->copy);
    glUniform4fv(U(r->copy, "crop"), 1, r->crop);
    glUniform1f(U(r->copy, "opaque"), r->alpha ? 0 : 1);
    Draw(r->copy, tex, &r->source);
    if (!r->blurs) return;
    int sw = (cw + 3) / 4, sh = (ch + 3) / 4;
    Fit(&r->soft, GL_RGBA8, sw, sh);
    Fit(&r->temp, GL_RGBA8, sw, sh);
    Draw(r->reduce, r->source.tex, &r->soft);
    glUseProgram(r->gauss);
    glUniform2f(U(r->gauss, "stride"), 1.f / sw, 0);
    Draw(r->gauss, r->soft.tex, &r->temp);
    glUniform2f(U(r->gauss, "stride"), 0, 1.f / sh);
    Draw(r->gauss, r->temp.tex, &r->soft);
}

bool RenderUpload(Renderer *r, const void *pixels, int w, int h, int stride, bool bgr) {
    glActiveTexture(GL_TEXTURE0);
    if (!r->staging || r->stageW != w || r->stageH != h) {
        if (r->staging) glDeleteTextures(1, &r->staging);
        glGenTextures(1, &r->staging);
        glBindTexture(GL_TEXTURE_2D, r->staging);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        Filter();
        r->stageW = w;
        r->stageH = h;
        r->bgr = false;
    }
    glBindTexture(GL_TEXTURE_2D, r->staging);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, bgr ? GL_BLUE : GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, bgr ? GL_RED : GL_BLUE);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    Keep(r, r->staging, w, h);
    return glGetError() == 0;
}

bool RenderImport(Renderer *r, uint32_t fourcc, uint64_t modifier, const Plane *p, int planes, int w, int h) {
    static const EGLint keys[4][5] = {
#define ROW(n) {EGL_DMA_BUF_PLANE##n##_FD_EXT, EGL_DMA_BUF_PLANE##n##_OFFSET_EXT, EGL_DMA_BUF_PLANE##n##_PITCH_EXT, \
                EGL_DMA_BUF_PLANE##n##_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE##n##_MODIFIER_HI_EXT}
        ROW(0), ROW(1), ROW(2), ROW(3)
#undef ROW
    };
    EGLint a[64] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_LINUX_DRM_FOURCC_EXT, (EGLint)fourcc};
    int n = 6;
    for (int i = 0; i < planes && i < 4; i++) {
        EGLint v[] = {p[i].fd, (EGLint)p[i].offset, (EGLint)p[i].stride, (EGLint)(modifier & 0xffffffff), (EGLint)(modifier >> 32)};
        for (int k = 0; k < (modifier == DRM_FORMAT_MOD_INVALID ? 3 : 5); k++) {
            a[n++] = keys[i][k];
            a[n++] = v[k];
        }
    }
    a[n] = EGL_NONE;
    EGLImageKHR image = r->createImage(r->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (!image) return false;
    glActiveTexture(GL_TEXTURE0);
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    r->target(GL_TEXTURE_2D, image);
    Filter();
    Keep(r, tex, w, h);
    // The compositor may reuse this buffer as soon as it is returned.
    GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glClientWaitSync(done, GL_SYNC_FLUSH_COMMANDS_BIT, 50000000);
    glDeleteSync(done);
    glDeleteTextures(1, &tex);
    r->destroyImage(r->display, image);
    return glGetError() == 0;
}

static const uint8_t *Map(Renderer *r, int slot) {
    if (!r->fence[slot]) return NULL;
    glClientWaitSync(r->fence[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000);
    glDeleteSync(r->fence[slot]);
    r->fence[slot] = NULL;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo[slot]);
    const uint8_t *p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, r->w * r->h * 3 / 2, GL_MAP_READ_BIT);
    r->mapped = p != NULL;
    return p;
}

const uint8_t *RenderFrame(Renderer *r, const Scene *c) {
    if (r->source.tex) {
        glUseProgram(r->composite);
        glUniform4fv(U(r->composite, "box"), 1, c->box);
        glUniform4f(U(r->composite, "camera"), c->zoom, c->pan[0], c->pan[1], c->theme);
        glUniform4f(U(r->composite, "pointer"), c->cursor[0], c->cursor[1], c->ring, r->h / 1080.f);
        glUniform2fv(U(r->composite, "focus"), 1, c->focus);
        glUniform4fv(U(r->composite, "rects"), 8, r->blur[0]);
        glUniform1i(U(r->composite, "blurs"), r->blurs);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, r->blurs ? r->soft.tex : r->source.tex);
        Draw(r->composite, r->source.tex, &r->canvas);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo[r->frame & 1]);
        Draw(r->luma, r->canvas.tex, &r->y);
        glReadPixels(0, 0, r->w, r->h, GL_RED, GL_UNSIGNED_BYTE, NULL);
        Draw(r->chroma, r->canvas.tex, &r->uv);
        glReadPixels(0, 0, r->w / 2, r->h / 2, GL_RG, GL_UNSIGNED_BYTE, (void *)(intptr_t)(r->w * r->h));
        r->fence[r->frame & 1] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        r->frame++;
    }
    return Map(r, r->frame & 1);
}
const uint8_t *RenderDrain(Renderer *r) { return r->frame ? Map(r, (r->frame - 1) & 1) : NULL; }
void RenderDone(Renderer *r) {
    if (r->mapped) glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    r->mapped = false;
}
void RenderClose(Renderer *r) {
    if (!r) return;
    eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(r->display, r->context);
    eglTerminate(r->display);
    g_free(r);
}
