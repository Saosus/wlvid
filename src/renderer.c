/*
 * renderer.c - EGL/GLES2 drawing.
 *
 * One EGL context is shared by all monitors (one EGLSurface per monitor). Video planes
 * are uploaded ONCE per frame into "texture slots" and every monitor draws a full-screen
 * quad sampling them, so N monitors cost 1 upload + N cheap draws.
 *
 * Texture slots: slot[curr_idx] holds the current wallpaper, the other slot holds the
 * previous one while a crossfade runs. Texture units: 0-2 = current planes (Y,U,V or
 * Y,UV), 3-5 = previous planes.
 *
 * YUV->RGB happens in the fragment shader, which is why the CPU never touches pixels
 * for the common 8-bit 4:2:0 case.
 */
#include "wlvid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/eglext.h>

/* GPU-side copy of one video frame (up to 3 planes). */
typedef struct {
    GLuint textures[3];
    int width;
    int height;
    FrameFormat format;
    ColorMatrix cmatrix;
    bool valid;
} TexSlot;

struct Renderer {
    EGLDisplay egl_display;
    EGLConfig  egl_config;
    EGLContext egl_context;

    bool gl_ready;
    GLuint program;
    TexSlot slots[2];
    int curr_idx;

    GLint loc_pos, loc_uv;
    GLint loc_uv_scale, loc_format, loc_cmatrix;
    GLint loc_tex[3];
    GLint loc_prev_uv_scale, loc_prev_format, loc_prev_cmatrix;
    GLint loc_prev_tex[3];
    GLint loc_fade;

    /* Repack buffer for planes whose stride != width*bpp. GLES2 has no
     * GL_UNPACK_ROW_LENGTH, so such rows must be compacted before glTexImage2D. */
    uint8_t *scratch;
    size_t scratch_cap;
};

static const char *VERT_SRC =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

/*
 * Fragment shader. Notes for editing:
 *  - decode_yuv(): limited range expands Y by 255/219 (1.164384) after removing the
 *    16/255 offset (0.062745), and U/V by 255/224 (1.138393) around 128/255 (0.501961);
 *    full range only recentres U/V. cm: 0=709 limited 1=709 full 2=601 limited 3=601 full.
 *  - sample_*(): u_uv_scale maps screen UVs to video UVs around the centre. FILL uses
 *    scale < 1 on one axis (crop), FIT uses scale > 1 (UVs leave 0..1 -> drawn black).
 *  - NV12's interleaved chroma texture is uploaded as LUMINANCE_ALPHA, so U is .r and
 *    V is .a.
 *  - The previous-wallpaper branch only runs while u_fade < 1 (crossfade).
 */
static const char *FRAG_SRC =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex0;\n"
    "uniform sampler2D u_tex1;\n"
    "uniform sampler2D u_tex2;\n"
    "uniform vec2 u_uv_scale;\n"
    "uniform int u_format;\n"
    "uniform int u_cmatrix;\n"
    "uniform sampler2D u_prev_tex0;\n"
    "uniform sampler2D u_prev_tex1;\n"
    "uniform sampler2D u_prev_tex2;\n"
    "uniform vec2 u_prev_uv_scale;\n"
    "uniform int u_prev_format;\n"
    "uniform int u_prev_cmatrix;\n"
    "uniform float u_fade;\n"
    "vec3 decode_yuv(float y, float u, float v, int cm) {\n"
    "    if (cm == 0 || cm == 2) {\n"
    "        y = (y - 0.062745) * 1.164384;\n"
    "        u = (u - 0.501961) * 1.138393;\n"
    "        v = (v - 0.501961) * 1.138393;\n"
    "    } else {\n"
    "        u = u - 0.5;\n"
    "        v = v - 0.5;\n"
    "    }\n"
    "    vec3 rgb;\n"
    "    if (cm == 2 || cm == 3) {\n"
    "        rgb.r = y + 1.4020 * v;\n"
    "        rgb.g = y - 0.3441 * u - 0.7141 * v;\n"
    "        rgb.b = y + 1.7720 * u;\n"
    "    } else {\n"
    "        rgb.r = y + 1.5748 * v;\n"
    "        rgb.g = y - 0.1873 * u - 0.4681 * v;\n"
    "        rgb.b = y + 1.8556 * u;\n"
    "    }\n"
    "    return clamp(rgb, 0.0, 1.0);\n"
    "}\n"
    "vec3 sample_curr(vec2 raw_uv) {\n"
    "    vec2 uv = (raw_uv - 0.5) * u_uv_scale + 0.5;\n"
    "    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)\n"
    "        return vec3(0.0);\n"
    "    if (u_format == 0)\n"
    "        return texture2D(u_tex0, uv).rgb;\n"
    "    float y = texture2D(u_tex0, uv).r;\n"
    "    float u, v;\n"
    "    if (u_format == 1) {\n"
    "        u = texture2D(u_tex1, uv).r;\n"
    "        v = texture2D(u_tex2, uv).r;\n"
    "    } else {\n"
    "        vec4 p = texture2D(u_tex1, uv);\n"
    "        u = p.r;\n"
    "        v = p.a;\n"
    "    }\n"
    "    return decode_yuv(y, u, v, u_cmatrix);\n"
    "}\n"
    "vec3 sample_prev(vec2 raw_uv) {\n"
    "    vec2 uv = (raw_uv - 0.5) * u_prev_uv_scale + 0.5;\n"
    "    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)\n"
    "        return vec3(0.0);\n"
    "    if (u_prev_format == 0)\n"
    "        return texture2D(u_prev_tex0, uv).rgb;\n"
    "    float y = texture2D(u_prev_tex0, uv).r;\n"
    "    float u, v;\n"
    "    if (u_prev_format == 1) {\n"
    "        u = texture2D(u_prev_tex1, uv).r;\n"
    "        v = texture2D(u_prev_tex2, uv).r;\n"
    "    } else {\n"
    "        vec4 p = texture2D(u_prev_tex1, uv);\n"
    "        u = p.r;\n"
    "        v = p.a;\n"
    "    }\n"
    "    return decode_yuv(y, u, v, u_prev_cmatrix);\n"
    "}\n"
    "void main() {\n"
    "    vec3 curr = sample_curr(v_uv);\n"
    "    if (u_fade < 0.999) {\n"
    "        vec3 prev = sample_prev(v_uv);\n"
    "        gl_FragColor = vec4(mix(prev, curr, u_fade), 1.0);\n"
    "    } else {\n"
    "        gl_FragColor = vec4(curr, 1.0);\n"
    "    }\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "wlvid: shader error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* Lazily called on the first upload (needs a current context). Creates the program and
 * pre-fills every plane texture with a 1x1 black pixel so sampling is always valid. */
static bool init_gl_objects(Renderer *r) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VERT_SRC);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FRAG_SRC);
    if (!vs || !fs) return false;

    r->program = glCreateProgram();
    glAttachShader(r->program, vs);
    glAttachShader(r->program, fs);
    glLinkProgram(r->program);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(r->program, GL_LINK_STATUS, &ok);
    if (!ok) return false;

    r->loc_pos           = glGetAttribLocation(r->program, "a_pos");
    r->loc_uv            = glGetAttribLocation(r->program, "a_uv");
    r->loc_uv_scale      = glGetUniformLocation(r->program, "u_uv_scale");
    r->loc_format        = glGetUniformLocation(r->program, "u_format");
    r->loc_cmatrix       = glGetUniformLocation(r->program, "u_cmatrix");
    r->loc_tex[0]        = glGetUniformLocation(r->program, "u_tex0");
    r->loc_tex[1]        = glGetUniformLocation(r->program, "u_tex1");
    r->loc_tex[2]        = glGetUniformLocation(r->program, "u_tex2");
    r->loc_prev_uv_scale = glGetUniformLocation(r->program, "u_prev_uv_scale");
    r->loc_prev_format   = glGetUniformLocation(r->program, "u_prev_format");
    r->loc_prev_cmatrix  = glGetUniformLocation(r->program, "u_prev_cmatrix");
    r->loc_prev_tex[0]   = glGetUniformLocation(r->program, "u_prev_tex0");
    r->loc_prev_tex[1]   = glGetUniformLocation(r->program, "u_prev_tex1");
    r->loc_prev_tex[2]   = glGetUniformLocation(r->program, "u_prev_tex2");
    r->loc_fade          = glGetUniformLocation(r->program, "u_fade");

    static const uint8_t zero[4] = {0, 0, 0, 255};
    for (int s = 0; s < 2; s++) {
        glGenTextures(3, r->slots[s].textures);
        for (int i = 0; i < 3; i++) {
            glBindTexture(GL_TEXTURE_2D, r->slots[s].textures[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        }
    }

    r->gl_ready = true;
    return true;
}

Renderer *renderer_create(struct wl_display *display) {
    Renderer *r = calloc(1, sizeof(Renderer));
    if (!r) return NULL;

    /* Prefer the explicit Wayland platform; eglGetDisplay(wl_display*) is only a legacy Mesa heuristic. */
    r->egl_display = EGL_NO_DISPLAY;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!get_platform_display)
        get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplay");
    if (get_platform_display)
        r->egl_display = get_platform_display(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
    if (r->egl_display == EGL_NO_DISPLAY)
        r->egl_display = eglGetDisplay((EGLNativeDisplayType)display);
    if (r->egl_display == EGL_NO_DISPLAY) goto fail;
    if (!eglInitialize(r->egl_display, NULL, NULL)) goto fail;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) goto fail;

    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 0,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    EGLint count = 0;
    if (!eglChooseConfig(r->egl_display, cfg_attribs, &r->egl_config, 1, &count) || count < 1)
        goto fail;

    const EGLint ctx_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    r->egl_context = eglCreateContext(r->egl_display, r->egl_config, EGL_NO_CONTEXT, ctx_attribs);
    if (r->egl_context == EGL_NO_CONTEXT) goto fail;

    return r;

fail:
    fprintf(stderr, "wlvid: failed to initialize EGL\n");
    renderer_destroy(r);
    return NULL;
}

void renderer_destroy(Renderer *r) {
    if (!r) return;
    if (r->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(r->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (r->egl_context != EGL_NO_CONTEXT)
            eglDestroyContext(r->egl_display, r->egl_context);
        eglTerminate(r->egl_display);
    }
    free(r->scratch);
    free(r);
}

EGLSurface renderer_create_surface(Renderer *r, struct wl_egl_window *win) {
    return eglCreateWindowSurface(r->egl_display, r->egl_config, (EGLNativeWindowType)win, NULL);
}

void renderer_destroy_surface(Renderer *r, EGLSurface surf) {
    if (surf != EGL_NO_SURFACE)
        eglDestroySurface(r->egl_display, surf);
}

/* Uploads one plane. First upload or size/format change -> glTexImage2D (allocates);
 * otherwise glTexSubImage2D (no reallocation, cheaper and avoids GPU memory churn). */
static void upload_plane(Renderer *r, TexSlot *slot, int plane, GLenum fmt, int bpp,
                         int w, int h, const uint8_t *data, int linesize, bool realloc_tex) {
    glActiveTexture(GL_TEXTURE0 + plane);
    glBindTexture(GL_TEXTURE_2D, slot->textures[plane]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    int row_bytes = w * bpp;
    const uint8_t *src = data;

    if (linesize != row_bytes) {
        size_t need = (size_t)row_bytes * (size_t)h;
        if (need > r->scratch_cap) {
            uint8_t *tmp = realloc(r->scratch, need);
            if (!tmp) return;
            r->scratch = tmp;
            r->scratch_cap = need;
        }
        for (int y = 0; y < h; y++)
            memcpy(r->scratch + (size_t)y * row_bytes, data + (size_t)y * linesize, row_bytes);
        src = r->scratch;
    }

    if (realloc_tex)
        glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, src);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, src);
}

bool renderer_upload_frame(Renderer *r, EGLSurface any_surf, const VideoFrame *f) {
    if (!eglMakeCurrent(r->egl_display, any_surf, any_surf, r->egl_context))
        return false;
    /* Swap interval 0: eglSwapBuffers must never block waiting for the compositor's
     * frame callback. Pacing is done by our own timer in main.c, and a covered/hidden
     * surface could otherwise stall the whole single-threaded loop. */
    eglSwapInterval(r->egl_display, 0);

    if (!r->gl_ready && !init_gl_objects(r))
        return false;

    TexSlot *slot = &r->slots[r->curr_idx];
    bool realloc_tex = (!slot->valid || slot->width != f->width ||
                        slot->height != f->height || slot->format != f->format);
    slot->width   = f->width;
    slot->height  = f->height;
    slot->format  = f->format;
    slot->cmatrix = f->color_matrix;

    if (f->format == FMT_RGBA) {
        upload_plane(r, slot, 0, GL_RGBA, 4, f->width, f->height, f->data[0], f->linesize[0], realloc_tex);
    } else if (f->format == FMT_YUV420P) {
        upload_plane(r, slot, 0, GL_LUMINANCE, 1, f->width, f->height, f->data[0], f->linesize[0], realloc_tex);
        upload_plane(r, slot, 1, GL_LUMINANCE, 1, (f->width + 1) / 2, (f->height + 1) / 2, f->data[1], f->linesize[1], realloc_tex);
        upload_plane(r, slot, 2, GL_LUMINANCE, 1, (f->width + 1) / 2, (f->height + 1) / 2, f->data[2], f->linesize[2], realloc_tex);
    } else if (f->format == FMT_NV12) {
        upload_plane(r, slot, 0, GL_LUMINANCE, 1, f->width, f->height, f->data[0], f->linesize[0], realloc_tex);
        upload_plane(r, slot, 1, GL_LUMINANCE_ALPHA, 2, (f->width + 1) / 2, (f->height + 1) / 2, f->data[1], f->linesize[1], realloc_tex);
    }

    slot->valid = true;
    return true;
}

/* Start of a crossfade: keep the shown texture as "previous", draw into the other slot.
 * Does nothing (no fade) before the first frame exists. */
void renderer_begin_fade(Renderer *r) {
    if (!r || !r->gl_ready) return;
    if (!r->slots[r->curr_idx].valid) return;
    r->curr_idx = 1 - r->curr_idx;
    r->slots[r->curr_idx].valid = false;
}

/* Free the old wallpaper's GPU memory after a fade (or immediately when fading is off).
 * Textures are deleted and recreated as 1x1 placeholders instead of shrunk in place,
 * which makes the driver actually release the large allocation. */
void renderer_release_prev(Renderer *r, EGLSurface any_surf) {
    if (!r || !r->gl_ready || any_surf == EGL_NO_SURFACE) return;
    TexSlot *prev = &r->slots[1 - r->curr_idx];

    if (prev->valid && eglMakeCurrent(r->egl_display, any_surf, any_surf, r->egl_context)) {
        static const uint8_t zero[4] = {0, 0, 0, 255};
        glDeleteTextures(3, prev->textures);
        glGenTextures(3, prev->textures);
        for (int i = 0; i < 3; i++) {
            glActiveTexture(GL_TEXTURE3 + i);
            glBindTexture(GL_TEXTURE_2D, prev->textures[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        }
        glFlush();
        prev->width = 0;
        prev->height = 0;
        prev->valid = false;
    }

    free(r->scratch);
    r->scratch = NULL;
    r->scratch_cap = 0;
}

/*
 * UV scale around the texture centre (see the shader notes):
 *   FILL    (cover):  scale the axis that would overflow DOWN  -> that part is cropped
 *   FIT     (letter): scale the other axis UP                  -> outside 0..1 = black bars
 *   STRETCH:          1,1
 * va = video aspect, sa = screen aspect.
 */
static void compute_uv_scale(int vid_w, int vid_h, int scr_w, int scr_h, ScaleMode mode,
                             float *sx, float *sy) {
    *sx = 1.0f;
    *sy = 1.0f;
    if (vid_w <= 0 || vid_h <= 0 || scr_w <= 0 || scr_h <= 0) return;

    float va = (float)vid_w / (float)vid_h;
    float sa = (float)scr_w / (float)scr_h;

    if (mode == SCALE_FILL) {
        if (sa > va) *sy = va / sa;
        else         *sx = sa / va;
    } else if (mode == SCALE_FIT) {
        if (sa > va) *sx = sa / va;
        else         *sy = va / sa;
    }
}

void renderer_draw(Renderer *r, EGLSurface surf, int width, int height, ScaleMode mode, float fade_alpha) {
    if (!r->gl_ready) return;
    TexSlot *curr = &r->slots[r->curr_idx];
    TexSlot *prev = &r->slots[1 - r->curr_idx];
    if (!curr->valid) return;

    if (!eglMakeCurrent(r->egl_display, surf, surf, r->egl_context)) return;
    eglSwapInterval(r->egl_display, 0);

    glViewport(0, 0, width, height);
    glUseProgram(r->program);

    float sx, sy;
    compute_uv_scale(curr->width, curr->height, width, height, mode, &sx, &sy);
    glUniform2f(r->loc_uv_scale, sx, sy);
    glUniform1i(r->loc_format, (int)curr->format);
    glUniform1i(r->loc_cmatrix, (int)curr->cmatrix);

    for (int i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, curr->textures[i]);
        glUniform1i(r->loc_tex[i], i);
    }

    bool blending = (fade_alpha < 0.999f && prev->valid);
    if (blending) {
        float psx, psy;
        compute_uv_scale(prev->width, prev->height, width, height, mode, &psx, &psy);
        glUniform2f(r->loc_prev_uv_scale, psx, psy);
        glUniform1i(r->loc_prev_format, (int)prev->format);
        glUniform1i(r->loc_prev_cmatrix, (int)prev->cmatrix);
        for (int i = 0; i < 3; i++) {
            glActiveTexture(GL_TEXTURE3 + i);
            glBindTexture(GL_TEXTURE_2D, prev->textures[i]);
            glUniform1i(r->loc_prev_tex[i], 3 + i);
        }
        glUniform1f(r->loc_fade, fade_alpha);
    } else {
        for (int i = 0; i < 3; i++)
            glUniform1i(r->loc_prev_tex[i], 3 + i);
        glUniform1f(r->loc_fade, 1.0f);
    }

    static const GLfloat verts[] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
    };

    glEnableVertexAttribArray(r->loc_pos);
    glEnableVertexAttribArray(r->loc_uv);
    glVertexAttribPointer(r->loc_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts);
    glVertexAttribPointer(r->loc_uv,  2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts + 2);

    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    eglSwapBuffers(r->egl_display, surf);
}
