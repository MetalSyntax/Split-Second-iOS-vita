/**
 * @file gles.c
 * @brief OpenGL ES 1.1 pipeline translation over vitaGL.
 * @details The game renders into a virtual 320x480 portrait renderbuffer created on iOS by EAGLView
 *          (with internal projection rotation to landscape). Here that renderbuffer is an FBO with a texture
 *          of the same size: viewport, scissor, and glCopyTexImage2D remain in iOS coordinate space untouched.
 *          During presentation (gles_present), the FBO is drawn rotated and scaled onto the native 960x544 screen.
 *
 *          All imported gl* functions take only integer/pointer arguments (*x variants): no SoftFP issues.
 *          GL_FIXED vertex arrays are converted to float immediately before draw calls.
 */
#include <stdlib.h>
#include <string.h>
#include <vitaGL.h>

#include "gles.h"
#include "hle.h"
#include "imports.h"
#include "input.h"
#include "log.h"
#ifndef HOSTTEST
#include "vita_menu.h"
#endif

#define FB_W 480
#define FB_H 320
int fb_w = FB_W, fb_h = FB_H;
#define SCR_W 960
#define SCR_H 544
// Destination rectangle: 480x320 scaled to Vita screen height (1.7x) and centered horizontally.
#define DST_H SCR_H
#define DST_W (DST_H * FB_W / FB_H)
#define DST_X ((SCR_W - DST_W) / 2)

#define GL_FRAMEBUFFER_COMPLETE_OES 0x8CD5
#define GL_RENDERBUFFER_WIDTH_OES 0x8D42
#define GL_RENDERBUFFER_HEIGHT_OES 0x8D43
#define GL_COLOR_ATTACHMENT0_OES 0x8CE0
#define GL_DEPTH_ATTACHMENT_OES 0x8D00

static GLuint fbo, fbo_tex;

// Cached state overwritten during blit that glGet cannot fully query:
typedef struct {
    GLint size;
    GLenum type;
    GLsizei stride;
    const void *ptr;
} array_ptr;
static array_ptr vtx, tc[2];
static int client_unit; // glClientActiveTexture - GL_TEXTURE0
static GLint env_mode = GL_MODULATE;
static GLfixed color[4] = {0x10000, 0x10000, 0x10000, 0x10000};

// ---------------------------------------------------------------- GL_FIXED arrays

static float *conv_buf[3];
static int conv_cap[3];

static const void *fixed_to_float(const array_ptr *a, int n, int slot) {
    int need = n * a->size;
    if (need > conv_cap[slot]) {
        conv_buf[slot] = realloc(conv_buf[slot], need * sizeof(float));
        conv_cap[slot] = need;
    }
    int step = a->stride ? a->stride / 4 : a->size;
    const int32_t *src = a->ptr;
    float *dst = conv_buf[slot];
    for (int i = 0; i < n; i++)
        for (int c = 0; c < a->size; c++)
            dst[i * a->size + c] = src[i * step + c] * (1.0f / 65536.0f);
    return dst;
}

static void apply_vertex(int n) {
    if (!vtx.size || (vtx.type == GL_FIXED && !n)) // GL_FIXED arrays are converted at draw time
        return;
    if (vtx.type == GL_FIXED)
        glVertexPointer(vtx.size, GL_FLOAT, 0, fixed_to_float(&vtx, n, 0));
    else
        glVertexPointer(vtx.size, vtx.type, vtx.stride, vtx.ptr);
}

static void apply_texcoord(int unit, int n) {
    array_ptr *a = &tc[unit];
    if (!a->size || (a->type == GL_FIXED && !n))
        return;
    glClientActiveTexture(GL_TEXTURE0 + unit);
    if (a->type == GL_FIXED)
        glTexCoordPointer(a->size, GL_FLOAT, 0, fixed_to_float(a, n, 1 + unit));
    else
        glTexCoordPointer(a->size, a->type, a->stride, a->ptr);
    glClientActiveTexture(GL_TEXTURE0 + client_unit);
}

static void g_glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *ptr) {
    vtx = (array_ptr){size, type, stride, ptr};
    apply_vertex(0);
}

static void g_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *ptr) {
    tc[client_unit] = (array_ptr){size, type, stride, ptr};
    apply_texcoord(client_unit, 0);
}

static void g_glClientActiveTexture(GLenum unit) {
    client_unit = (unit - GL_TEXTURE0) & 1;
    glClientActiveTexture(unit);
}

static uint32_t gles_draw_calls;

uint32_t gles_get_draw_calls(void) {
    return gles_draw_calls;
}

static void g_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    gles_draw_calls++;
    int n = first + count;
    if (vtx.type == GL_FIXED)
        apply_vertex(n);
    for (int u = 0; u < 2; u++)
        if (tc[u].type == GL_FIXED)
            apply_texcoord(u, n);
    glDrawArrays(mode, first, count);
}

static void g_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *idx) {
    gles_draw_calls++;
    if ((vtx.size && vtx.type == GL_FIXED) || (tc[0].size && tc[0].type == GL_FIXED) || (tc[1].size && tc[1].type == GL_FIXED)) {
        int maxi = 0;
        for (int i = 0; idx && i < count; i++) {
            int v = type == GL_UNSIGNED_BYTE ? ((const uint8_t *)idx)[i] : ((const uint16_t *)idx)[i];
            if (v > maxi) maxi = v;
        }
        if (vtx.type == GL_FIXED) apply_vertex(maxi + 1);
        for (int u = 0; u < 2; u++)
            if (tc[u].type == GL_FIXED) apply_texcoord(u, maxi + 1);
    }
    glDrawElements(mode, count, type, idx);
}

static void g_glGetPointerv(GLenum pname, void **out) {
    if (pname == GL_VERTEX_ARRAY_POINTER)
        *out = (void *)vtx.ptr;
    else if (pname == GL_TEXTURE_COORD_ARRAY_POINTER)
        *out = (void *)tc[client_unit].ptr;
    else
        glGetPointerv(pname, out);
}

// ---------------------------------------------------------------- *x state

static void g_glColor4x(GLfixed r, GLfixed g, GLfixed b, GLfixed a) {
    color[0] = r, color[1] = g, color[2] = b, color[3] = a;
    glColor4x(r, g, b, a);
}

static void g_glTexEnvi(GLenum target, GLenum pname, GLint v) {
    if (pname == GL_TEXTURE_ENV_MODE)
        env_mode = v;
    glTexEnvi(target, pname, v);
}

static void g_glTexEnvf(GLenum target, GLenum pname, GLfloat v) {
    if (pname == GL_TEXTURE_ENV_MODE || pname == GL_COMBINE_RGB || pname == GL_COMBINE_ALPHA ||
        (pname >= GL_SRC0_RGB && pname <= GL_OPERAND2_ALPHA))
        g_glTexEnvi(target, pname, (GLint)v);
    else
        glTexEnvf(target, pname, v);
}

static void g_glTexEnvxv(GLenum target, GLenum pname, const GLfixed *v) {
    if (pname == GL_TEXTURE_ENV_MODE) // enum value, not fixed point
        return g_glTexEnvi(target, pname, v[0]);
    glTexEnvxv(target, pname, (GLfixed *)v);
}

// Texture parameters used by the engine are enums (filters, wrap modes): pass unscaled.
static void g_glTexParameterx(GLenum target, GLenum pname, GLfixed v) { glTexParameteri(target, pname, v); }

static void g_glGetFixedv(GLenum pname, GLfixed *out) {
    float f[16];
    int n = 1;
    if (pname == GL_MODELVIEW_MATRIX || pname == GL_PROJECTION_MATRIX || pname == GL_TEXTURE_MATRIX)
        n = 16;
    else if (pname == GL_CURRENT_COLOR) {
        memcpy(out, color, sizeof(color));
        return;
    }
    glGetFloatv(pname, f);
    for (int i = 0; i < n; i++)
        out[i] = (GLfixed)(f[i] * 65536.0f);
}

static void g_glGetLightxv(GLenum light, GLenum pname, GLfixed *out) { memset(out, 0, 4 * sizeof(GLfixed)); }

// ---------------------------------------------------------------- EAGLView framebuffer emulation

#define MAX_NAMES 128
static struct {
    int is_drawable;
    GLuint vgl;
    int w, h;
} rbs[MAX_NAMES];
static struct {
    int screen;
    GLuint vgl;
    GLuint depth_rb;
} fbs[MAX_NAMES];
static GLuint next_rb = 1, next_fb = 1, cur_rb, cur_fb;

static void g_glGenRenderbuffersOES(GLsizei n, GLuint *ids) {
    for (int i = 0; i < n; i++) {
        ids[i] = next_rb < MAX_NAMES ? next_rb++ : 0;
        if (ids[i]) memset(&rbs[ids[i]], 0, sizeof(rbs[0]));
    }
}
static void g_glGenFramebuffersOES(GLsizei n, GLuint *ids) {
    for (int i = 0; i < n; i++) {
        ids[i] = next_fb < MAX_NAMES ? next_fb++ : 0;
        if (ids[i]) memset(&fbs[ids[i]], 0, sizeof(fbs[0]));
    }
}
static void g_glBindRenderbufferOES(GLenum target, GLuint rb) { cur_rb = rb < MAX_NAMES ? rb : 0; }
static void g_glRenderbufferStorageOES(GLenum target, GLenum fmt, GLsizei w, GLsizei h) {
    if (cur_rb) { rbs[cur_rb].w = w; rbs[cur_rb].h = h; }
}
static void bind_fb(GLuint fb) {
    if (!fb || fbs[fb].screen || !fbs[fb].vgl)
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    else
        glBindFramebuffer(GL_FRAMEBUFFER, fbs[fb].vgl);
}
static void g_glBindFramebufferOES(GLenum target, GLuint fb) {
    cur_fb = fb < MAX_NAMES ? fb : 0;
    bind_fb(cur_fb);
}
static void attach_depth(GLuint fb) {
    GLuint rb = fbs[fb].depth_rb;
    if (!rb || !fbs[fb].vgl || fbs[fb].screen) return;
    if (!rbs[rb].vgl && rbs[rb].w > 0 && rbs[rb].h > 0) {
        glGenRenderbuffers(1, &rbs[rb].vgl);
        glBindRenderbuffer(GL_RENDERBUFFER, rbs[rb].vgl);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, rbs[rb].w, rbs[rb].h);
    }
    if (rbs[rb].vgl)
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rbs[rb].vgl);
}
static void g_glFramebufferRenderbufferOES(GLenum target, GLenum att, GLenum rbt, GLuint rb) {
    if (!cur_fb || rb >= MAX_NAMES) return;
    if (att == GL_DEPTH_ATTACHMENT_OES || att == 0x8D20) {
        fbs[cur_fb].depth_rb = rb;
        attach_depth(cur_fb);
        bind_fb(cur_fb);
        return;
    }
    if (att == GL_COLOR_ATTACHMENT0_OES && (!rbs[rb].w || (rbs[rb].w == FB_W && rbs[rb].h == FB_H))) {
        fbs[cur_fb].screen = 1;
        bind_fb(cur_fb);
    }
}
static void g_glFramebufferTexture2DOES(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level) {
    if (!cur_fb) return;
    if (!fbs[cur_fb].vgl)
        glGenFramebuffers(1, &fbs[cur_fb].vgl);
    glBindFramebuffer(GL_FRAMEBUFFER, fbs[cur_fb].vgl);
    if (att == GL_COLOR_ATTACHMENT0_OES) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, textarget, tex, level);
        attach_depth(cur_fb);
    }
}
static void g_glDeleteFramebuffersOES(GLsizei n, const GLuint *ids) {
    for (int i = 0; i < n; i++)
        if (ids[i] < MAX_NAMES && fbs[ids[i]].vgl) {
            glDeleteFramebuffers(1, &fbs[ids[i]].vgl);
            fbs[ids[i]].vgl = 0;
        }
}
static void g_glNoop(void) {}
static GLenum g_glCheckFramebufferStatusOES(GLenum target) { return GL_FRAMEBUFFER_COMPLETE_OES; }
static void g_glGetRenderbufferParameterivOES(GLenum target, GLenum pname, GLint *v) {
    *v = pname == GL_RENDERBUFFER_WIDTH_OES ? FB_W : pname == GL_RENDERBUFFER_HEIGHT_OES ? FB_H : 0;
}
static const GLubyte *g_glGetString(GLenum name) {
    switch (name) {
    case GL_VENDOR: return (const GLubyte *)"Imagination Technologies";
    case GL_RENDERER: return (const GLubyte *)"PowerVR SGX 535";
    case GL_VERSION: return (const GLubyte *)"OpenGL ES-CM 1.1 IMGSGX535-63.14.2";
    case GL_EXTENSIONS:
        return (const GLubyte *)"GL_OES_blend_subtract GL_OES_compressed_paletted_texture GL_OES_depth24 "
                                "GL_OES_draw_texture GL_OES_framebuffer_object GL_OES_mapbuffer GL_OES_point_size_array "
                                "GL_OES_point_sprite GL_OES_read_format GL_OES_rgb8_rgba8 GL_OES_texture_mirrored_repeat "
                                "GL_EXT_texture_filter_anisotropic GL_EXT_texture_lod_bias GL_IMG_read_format "
                                "GL_IMG_texture_compression_pvrtc GL_IMG_texture_format_BGRA8888 "
                                "GL_APPLE_texture_2D_limited_npot";
    }
    return glGetString(name);
}
static GLfloat game_cc[4];
static void g_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    game_cc[0] = r; game_cc[1] = g; game_cc[2] = b; game_cc[3] = a;
    glClearColor(r, g, b, a);
}
static void g_glClearColorx(GLfixed r, GLfixed g, GLfixed b, GLfixed a) {
    g_glClearColor(r / 65536.0f, g / 65536.0f, b / 65536.0f, a / 65536.0f);
}

// ---------------------------------------------------------------- init / present

static int ss_aspect_original = 1;
static int ss_filter_nearest = 0;

#ifndef HOSTTEST
static void on_ss_menu_apply(const vita_menu_config_t *cfg, void *ctx) {
    (void)ctx;
    ss_aspect_original = cfg->aspect_original;
    ss_filter_nearest = cfg->filter_nearest;
    if (fbo_tex) {
        GLint f = ss_filter_nearest ? GL_NEAREST : GL_LINEAR;
        glBindTexture(GL_TEXTURE_2D, fbo_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
    }
}
#endif

void gles_init(void) {
    vglUseTripleBuffering(GL_FALSE);
#ifndef HOSTTEST
    static const vita_menu_desc_t menu_desc = {
        .game_title = "SPLIT/SECOND",
        .data_slug = "splitsecond",
        .app_version = "1.0.0",
        .github_repo = "MetalSyntax/Split-Second-iOS-vita",
        .base_w = 480,
        .base_h = 320,
        .capabilities = VITA_CAP_ASPECT | VITA_CAP_FILTER | VITA_CAP_MSAA |
                        VITA_CAP_SHADER | VITA_CAP_POWER_PROFILE | VITA_CAP_FPS_COUNTER |
                        VITA_CAP_VSYNC | VITA_CAP_GITHUB_UPDATE | VITA_CAP_GITHUB_ISSUE,
        .on_apply = on_ss_menu_apply,
    };
    vita_menu_init(&menu_desc);
    on_ss_menu_apply(vita_menu_get_config(), NULL);
    vglInitExtended(0, SCR_W, SCR_H, 8 * 1024 * 1024, vita_menu_msaa_mode());
#else
    vglInitExtended(0, SCR_W, SCR_H, 8 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
#endif
    glGenTextures(1, &fbo_tex);
    glBindTexture(GL_TEXTURE_2D, fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FB_W, FB_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLint f = ss_filter_nearest ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glViewport(0, 0, FB_W, FB_H);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    l_info("vitaGL: FBO %ux%u -> screen %ux%u at x=%d", FB_W, FB_H, DST_W, DST_H, DST_X);
}

void gles_present(void) {
    static const GLenum caps[] = {GL_BLEND, GL_ALPHA_TEST, GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_CULL_FACE, GL_FOG, GL_LIGHTING, GL_TEXTURE_2D};
    enum { NCAPS = sizeof(caps) / sizeof(caps[0]) };
    GLboolean on[NCAPS], tca, va, ca, na;
    GLint tex, mode, active, vp[4];
    for (int i = 0; i < NCAPS; i++)
        on[i] = glIsEnabled(caps[i]);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glClientActiveTexture(GL_TEXTURE0);
    tca = glIsEnabled(GL_TEXTURE_COORD_ARRAY);
    va = glIsEnabled(GL_VERTEX_ARRAY);
    ca = glIsEnabled(GL_COLOR_ARRAY);
    na = glIsEnabled(GL_NORMAL_ARRAY);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glGetIntegerv(GL_VIEWPORT, vp);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SCR_W, SCR_H);
    for (int i = 0; i < NCAPS - 1; i++)
        glDisable(caps[i]);
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    glBindTexture(GL_TEXTURE_2D, fbo_tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrthof(0, SCR_W, SCR_H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(game_cc[0], game_cc[1], game_cc[2], game_cc[3]);
    // Screen corners (top-left, top-right, bottom-left, bottom-right) -> landscape FBO texture.
    static const float uv[] = {0, 1, 1, 1, 0, 0, 1, 0};
    int dx = ss_aspect_original ? DST_X : 0;
    int dw = ss_aspect_original ? DST_W : SCR_W;
    const float xy[] = {dx, 0, dx + dw, 0, dx, SCR_H, dx + dw, SCR_H};
    glVertexPointer(2, GL_FLOAT, 0, xy);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
#ifndef HOSTTEST
    vita_menu_render();
    vita_menu_mark_stable();
#endif
    vglSwapBuffers(ime_active()); // GL_TRUE while system dialog is active

    // Restore guest OpenGL state.
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(mode);
    bind_fb(cur_fb);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, env_mode);
    for (int i = 0; i < NCAPS; i++)
        on[i] ? glEnable(caps[i]) : glDisable(caps[i]);
    if (!va)
        glDisableClientState(GL_VERTEX_ARRAY);
    if (!tca)
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if (ca)
        glEnableClientState(GL_COLOR_ARRAY);
    if (na)
        glEnableClientState(GL_NORMAL_ARRAY);
    glColor4x(color[0], color[1], color[2], color[3]);
    apply_vertex(0);
    apply_texcoord(0, 0);
    glClientActiveTexture(GL_TEXTURE0 + client_unit);
    glActiveTexture(active);
}

// ---------------------------------------------------------------- import table

#define F(name, fn) {"_" #name, (uintptr_t)(fn)}
#define D(name) {"_" #name, (uintptr_t)(name)}

const import_entry gles_imports[] = {
    D(glActiveTexture), D(glAlphaFunc), D(glAlphaFuncx), D(glBindTexture), D(glBlendFunc), D(glClear),
    F(glClearColor, g_glClearColor), F(glClearColorx, g_glClearColorx), D(glClearDepthf), D(glClearStencil),
    D(glColorMask), D(glColorPointer), D(glCompressedTexImage2D), D(glCopyTexImage2D), D(glCopyTexSubImage2D),
    D(glCullFace), D(glDeleteBuffers), D(glDeleteTextures), D(glDepthFunc), D(glDepthMask), D(glDepthRangef),
    D(glDepthRangex), D(glDisable), D(glDisableClientState), F(glDrawElements, g_glDrawElements), D(glEnable),
    D(glEnableClientState), D(glFogf), D(glFogfv), D(glFrontFace), D(glGenTextures), D(glGetError),
    D(glGetIntegerv), F(glGetString, g_glGetString), D(glHint), D(glIsEnabled), D(glLoadIdentity),
    D(glLoadMatrixf), D(glLoadMatrixx), D(glMaterialx), D(glMaterialxv), D(glMatrixMode), D(glNormalPointer),
    D(glOrthox), D(glPopMatrix), D(glPushMatrix), D(glReadPixels), D(glRotatex), D(glScalex),
    D(glScissor), D(glShadeModel), D(glStencilFunc), D(glStencilOp), D(glTexImage2D), D(glTexParameteri),
    D(glTexSubImage2D), D(glTranslatex), D(glViewport),
    F(glColor4x, g_glColor4x), F(glTexEnvi, g_glTexEnvi), F(glTexEnvf, g_glTexEnvf), F(glTexEnvfv, glTexEnvfv),
    F(glTexEnvxv, g_glTexEnvxv), F(glTexParameterx, g_glTexParameterx), F(glGetFixedv, g_glGetFixedv),
    F(glGetLightxv, g_glGetLightxv), F(glVertexPointer, g_glVertexPointer), F(glTexCoordPointer, g_glTexCoordPointer),
    F(glClientActiveTexture, g_glClientActiveTexture), F(glDrawArrays, g_glDrawArrays),
    F(glGetPointerv, g_glGetPointerv),
    F(glGenFramebuffersOES, g_glGenFramebuffersOES), F(glGenRenderbuffersOES, g_glGenRenderbuffersOES),
    F(glBindFramebufferOES, g_glBindFramebufferOES), F(glBindRenderbufferOES, g_glBindRenderbufferOES),
    F(glDeleteFramebuffersOES, g_glDeleteFramebuffersOES), F(glDeleteRenderbuffersOES, g_glNoop),
    F(glRenderbufferStorageOES, g_glRenderbufferStorageOES), F(glFramebufferRenderbufferOES, g_glFramebufferRenderbufferOES),
    F(glFramebufferTexture2DOES, g_glFramebufferTexture2DOES),
    F(glCheckFramebufferStatusOES, g_glCheckFramebufferStatusOES),
    F(glGetRenderbufferParameterivOES, g_glGetRenderbufferParameterivOES),
};
const int gles_imports_count = sizeof(gles_imports) / sizeof(gles_imports[0]);
