/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host OpenGL ES for the ARM64 iOS guest (see ios_gles.h): the host half.
 *
 * Each EAGLContext is a host OpenGL ES 3.2 context without a surface; contexts made with a share group
 * share their objects. The guest's threads all run on the one host thread that runs the image, so a
 * call makes its context current there when another one is. A presented renderbuffer goes to the
 * window compositor as the Metal path's frames do.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#include "ios_gles.h"
#include "ios_gles_host_gen.h"

extern int arm_exec_host_egl_init(void);
extern void arm_exec_host_framebuffer_size(int *width, int *height);
extern int arm_exec_host_egl_handles(void **display, void **config);
extern void *arm_exec_a64_image_pointer(uint64_t address, size_t size, unsigned prot);
extern bool luna_comp_submit_framebuffer(int w, int h, int swap_interval, unsigned int framebuffer, bool top_first);
extern void luna_comp_submit_pixels_bottom_up(int w, int h, const void *pixels, int stride, bool bgra, int swap_interval);
extern int ios_pvrtc_decode(const uint8_t *data, unsigned w, unsigned h, unsigned width, unsigned channels, int opaque, uint8_t *out);

#define CONTEXTS 32
struct context { EGLContext egl; unsigned share; unsigned api; GLuint present_fbo; };
static struct context contexts[CONTEXTS];
static EGLDisplay display;
static EGLConfig config;
static int trace = -1;
static int host_pvrtc = -1;

typedef uint64_t (*generic_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               float, float, float, float, float, float, float, float);
static void *functions[IOS_GLES_FUNCTIONS];
static bool resolved;

static struct context *context_at(uint64_t handle)
{
    return handle && handle <= CONTEXTS && contexts[handle-1].egl ? &contexts[handle-1] : NULL;
}

static bool use(struct context *c)
{
    return eglGetCurrentContext() == c->egl || eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, c->egl);
}

/* ---- host functions that bridge what iOS's OpenGL ES accepts and the host's does not ------------------------ */

static bool pvrtc_format(GLenum format)
{
    return format >= GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG && format <= GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG;
}

static bool software_pvrtc(void)
{
    if (host_pvrtc < 0) {
        const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
        host_pvrtc = extensions && strstr(extensions, "GL_IMG_texture_compression_pvrtc") != NULL;
    }
    return !host_pvrtc;
}

/* PVRTC, the A7's texture compression, decoded to RGB(A) when the host GPU has none. */
static uint8_t *pvrtc_pixels(GLenum format, GLsizei w, GLsizei h, GLsizei size, const void *data, GLenum *base)
{
    if (w <= 0 || h <= 0 || (w & (w-1)) || (h & (h-1)) || !data) return NULL;
    unsigned width = (format & 1) ? 8 : 4;
    uint64_t bytes = 8ull * (w/width < 2 ? 2 : w/width) * (h/4 < 2 ? 2 : h/4);
    if (bytes != (uint64_t)size) return NULL;
    int opaque = format < GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG;
    unsigned channels = opaque ? 3 : 4;
    uint8_t *pixels = malloc((size_t)w * h * channels);
    if (pixels && !ios_pvrtc_decode(data, w, h, width, channels, opaque, pixels)) { free(pixels); return NULL; }
    *base = opaque ? GL_RGB : GL_RGBA;
    return pixels;
}

void lunaria_glCompressedTexImage2D(GLenum target, GLint level, GLenum format, GLsizei w, GLsizei h, GLint border,
                                    GLsizei size, const void *data)
{
    if (pvrtc_format(format) && software_pvrtc()) {
        GLenum base = GL_RGBA;
        uint8_t *pixels = data ? pvrtc_pixels(format, w, h, size, data, &base) : NULL;
        if (data && !pixels) return;
        if (!data) base = format < GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG ? GL_RGB : GL_RGBA;
        GLint alignment;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(target, level, base, w, h, 0, base, GL_UNSIGNED_BYTE, pixels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        free(pixels);
        return;
    }
    glCompressedTexImage2D(target, level, format, w, h, border, size, data);
}

void lunaria_glCompressedTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                       GLenum format, GLsizei size, const void *data)
{
    if (pvrtc_format(format) && software_pvrtc()) {
        GLenum base = GL_RGBA;
        uint8_t *pixels = pvrtc_pixels(format, w, h, size, data, &base);
        if (!pixels) return;
        GLint alignment;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(target, level, x, y, w, h, base, GL_UNSIGNED_BYTE, pixels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        free(pixels);
        return;
    }
    glCompressedTexSubImage2D(target, level, x, y, w, h, format, size, data);
}

/* iOS takes BGRA pixels into an RGBA texture (APPLE_texture_format_BGRA8888) and ES 2's half float type;
 * the host takes BGRA only into a BGRA texture and has its own half float. */
void lunaria_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border,
                          GLenum format, GLenum type, const void *pixels)
{
    if (format == GL_BGRA_EXT && internal == GL_RGBA) internal = GL_BGRA_EXT;
    if (type == GL_HALF_FLOAT_OES) type = GL_HALF_FLOAT;
    glTexImage2D(target, level, internal, w, h, border, format, type, pixels);
}

void lunaria_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                             GLenum format, GLenum type, const void *pixels)
{
    if (type == GL_HALF_FLOAT_OES) type = GL_HALF_FLOAT;
    glTexSubImage2D(target, level, x, y, w, h, format, type, pixels);
}

void lunaria_glGetIntegerv(GLenum name, GLint *values)
{
    glGetIntegerv(name, values);
    if (!values || !software_pvrtc()) return;
    if (name == GL_NUM_COMPRESSED_TEXTURE_FORMATS) *values += 4;
    if (name == GL_COMPRESSED_TEXTURE_FORMATS) {
        GLint n = 0;
        glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n);
        for (int i = 0; i < 4; i++) values[n+i] = GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG + i;
    }
}

/* APPLE_framebuffer_multisample: resolve the read framebuffer into the draw framebuffer, whole. */
void lunaria_glResolveMultisampleFramebuffer(void)
{
    GLint type = 0, name = 0, rb = 0, w = 0, h = 0;
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    if (type != GL_RENDERBUFFER || !name) return;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, name);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

static const struct { const char *name; void *fn; } wrappers[] = {
    {"lunaria_glCompressedTexImage2D", (void *)lunaria_glCompressedTexImage2D},
    {"lunaria_glCompressedTexSubImage2D", (void *)lunaria_glCompressedTexSubImage2D},
    {"lunaria_glTexImage2D", (void *)lunaria_glTexImage2D},
    {"lunaria_glTexSubImage2D", (void *)lunaria_glTexSubImage2D},
    {"lunaria_glGetIntegerv", (void *)lunaria_glGetIntegerv},
    {"lunaria_glResolveMultisampleFramebuffer", (void *)lunaria_glResolveMultisampleFramebuffer},
};

static void resolve(void)
{
    resolved = true;
    for (unsigned i = 0; i < IOS_GLES_FUNCTIONS; i++) {
        const char *name = ios_gles_host_names[i];
        for (unsigned k = 0; k < sizeof wrappers / sizeof *wrappers; k++)
            if (!strcmp(wrappers[k].name, name)) functions[i] = wrappers[k].fn;
        if (!functions[i]) functions[i] = (void *)eglGetProcAddress(name);
    }
}

/* ---- mapped buffers --------------------------------------------------------------------------------------- */

struct mapping { unsigned share; GLuint buffer; void *memory; GLintptr offset; GLsizeiptr length; GLbitfield access; };
static struct mapping mappings[64];

static GLenum binding_of(GLenum target)
{
    switch (target) {
    case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case GL_COPY_READ_BUFFER: return GL_COPY_READ_BUFFER_BINDING;
    case GL_COPY_WRITE_BUFFER: return GL_COPY_WRITE_BUFFER_BINDING;
    case GL_PIXEL_PACK_BUFFER: return GL_PIXEL_PACK_BUFFER_BINDING;
    case GL_PIXEL_UNPACK_BUFFER: return GL_PIXEL_UNPACK_BUFFER_BINDING;
    case GL_TRANSFORM_FEEDBACK_BUFFER: return GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
    case GL_UNIFORM_BUFFER: return GL_UNIFORM_BUFFER_BINDING;
    }
    return 0;
}

static struct mapping *mapping_of(struct context *c, GLenum target, bool create)
{
    GLenum binding = binding_of(target);
    GLint buffer = 0;
    if (!binding) return NULL;
    glGetIntegerv(binding, &buffer);
    if (!buffer) return NULL;
    struct mapping *free_slot = NULL;
    for (unsigned i = 0; i < sizeof mappings / sizeof *mappings; i++) {
        if (mappings[i].memory && mappings[i].share == c->share && mappings[i].buffer == (GLuint)buffer) return &mappings[i];
        if (!mappings[i].memory && !free_slot) free_slot = &mappings[i];
    }
    if (!create || !free_slot) return NULL;
    free_slot->share = c->share;
    free_slot->buffer = buffer;
    return free_slot;
}

/* ---- entry from the guest's system call --------------------------------------------------------------------- */

static int64_t create_context(uint64_t api, uint64_t share_handle)
{
    if (!display) {
        void *d, *cfg;
        if (!arm_exec_host_egl_handles(&d, &cfg) && (!arm_exec_host_egl_init() || !arm_exec_host_egl_handles(&d, &cfg))) {
            fprintf(stderr, "[gles-host] host EGL handles unavailable\n");
            return 0;
        }
        display = (EGLDisplay)d;
        config = (EGLConfig)cfg;
    }
    unsigned slot = 0;
    while (slot < CONTEXTS && contexts[slot].egl) slot++;
    if (slot == CONTEXTS) return 0;
    struct context *share = context_at(share_handle);
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext egl = eglCreateContext(display, config, share ? share->egl : EGL_NO_CONTEXT, attrs);
    if (egl == EGL_NO_CONTEXT) {
        fprintf(stderr, "[gles-host] eglCreateContext failed (0x%x)\n", eglGetError());
        return 0;
    }
    contexts[slot] = (struct context){egl, share ? share->share : slot + 1, (unsigned)api, 0};
    if (!resolved) resolve();
    if (trace) fprintf(stderr, "[gles-host] context %u (OpenGL ES %u%s)\n", slot + 1, (unsigned)api, share ? ", shared" : "");
    return slot + 1;
}

static int64_t present(struct context *c)
{
    GLint rb = 0, w = 0, h = 0, read = 0;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    if (!rb) return 0;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
    if (w <= 0 || h <= 0) return 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    if (!c->present_fbo) glGenFramebuffers(1, &c->present_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, c->present_fbo);
    glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (!luna_comp_submit_framebuffer(w, h, 1, c->present_fbo, false)) {
        static uint8_t *pixels;
        static size_t capacity;
        size_t bytes = (size_t)w * h * 4;
        if (bytes > capacity) {
            uint8_t *next = realloc(pixels, bytes);
            if (next) { pixels = next; capacity = bytes; }
        }
        if (bytes <= capacity) {
            GLint pack;
            glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            glPixelStorei(GL_PACK_ALIGNMENT, pack);
            luna_comp_submit_pixels_bottom_up(w, h, pixels, w * 4, false, 1);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    if (trace) {
        static unsigned frames;
        if (++frames % 60 == 1) fprintf(stderr, "[gles-host] presented frame %u (%dx%d)\n", frames, w, h);
    }
    return 1;
}

/* The string a context reports: an ES 2 context names itself one; PVRTC is decoded here when the host has none. */
static int64_t string(struct context *c, GLenum name, int64_t index, char *buffer, uint64_t size)
{
    char text[64];
    const char *s = NULL, *extra = "";
    if (index >= 0) s = (const char *)glGetStringi(name, (GLuint)index);
    else if (c->api == 2 && name == GL_VERSION) {
        snprintf(text, sizeof text, "OpenGL ES 2.0 Lunaria");
        s = text;
    } else if (c->api == 2 && name == GL_SHADING_LANGUAGE_VERSION) s = "OpenGL ES GLSL ES 1.00";
    else s = (const char *)glGetString(name);
    if (!s) return 0;
    if (index < 0 && name == GL_EXTENSIONS)
        extra = software_pvrtc() ? " GL_IMG_texture_compression_pvrtc GL_APPLE_texture_format_BGRA8888 GL_OES_mapbuffer"
                                 : " GL_APPLE_texture_format_BGRA8888 GL_OES_mapbuffer";
    size_t n = strlen(s), m = strlen(extra);
    if (buffer) {
        if (size < n + m + 1) return 0;
        memcpy(buffer, s, n);
        memcpy(buffer + n, extra, m + 1);
    }
    return n + m + 1;
}

int64_t ios_gles_call(uint64_t op, uint64_t block)
{
    if (trace < 0) trace = getenv("LUNARIA_TRACE_GLES") != NULL;
    if (op == GLES_CALL) {
        const struct ios_gles_args *a = arm_exec_a64_image_pointer(block, sizeof *a, 1);
        struct context *c = a ? context_at(a->ctx) : NULL;
        if (!c || a->fn >= IOS_GLES_FUNCTIONS || !use(c)) return 0;
        generic_fn fn = (generic_fn)functions[a->fn];
        if (!fn) {
            static unsigned char reported[IOS_GLES_FUNCTIONS];
            if (!reported[a->fn]++) fprintf(stderr, "[gles-host] no host %s\n", ios_gles_host_names[a->fn]);
            return 0;
        }
        uint64_t result = fn(a->i[0], a->i[1], a->i[2], a->i[3], a->i[4], a->i[5], a->i[6], a->i[7], a->i[8], a->i[9],
                             a->i[10], a->i[11], a->f[0], a->f[1], a->f[2], a->f[3], a->f[4], a->f[5], a->f[6], a->f[7]);
        if (trace > 0 && getenv("LUNARIA_TRACE_GLES_CALLS")) {
            GLenum error = glGetError();
            fprintf(stderr, "[gles-host] %s(%#llx, %#llx, %#llx, %#llx) -> %#llx%s%x\n", ios_gles_host_names[a->fn],
                    (unsigned long long)a->i[0], (unsigned long long)a->i[1], (unsigned long long)a->i[2],
                    (unsigned long long)a->i[3], (unsigned long long)result, error ? " error " : "", error);
        }
        return (int64_t)result;
    }
    const uint64_t *w = arm_exec_a64_image_pointer(block, 8 * 6, 1);
    if (!w) return 0;
    if (op == GLES_CONTEXT_CREATE) return create_context(w[0], w[1]);
    struct context *c = context_at(w[0]);
    if (!c) return 0;
    if (op == GLES_CONTEXT_DESTROY) {
        if (eglGetCurrentContext() == c->egl) eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display, c->egl);
        c->egl = NULL;
        return 1;
    }
    if (!use(c)) return 0;
    switch (op) {
    case GLES_DRAWABLE_STORAGE: {
        if (w[1] != GL_RENDERBUFFER) return 0;
        GLsizei width = (GLsizei)w[2], height = (GLsizei)w[3];
        /* The guest's screen is the phone's, portrait, and its interface does not turn; a game that
         * runs in landscape still draws for landscape, which is the host window's shape, so its
         * storage is made in the window's orientation. */
        int window_width = 0, window_height = 0;
        arm_exec_host_framebuffer_size(&window_width, &window_height);
        if (height > width && window_width > window_height) {
            GLsizei t = width;
            width = height;
            height = t;
        }
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
        if (trace) fprintf(stderr, "[gles-host] drawable %dx%d\n", width, height);
        return glGetError() == GL_NO_ERROR;
    }
    case GLES_PRESENT:
        return w[1] == GL_RENDERBUFFER ? present(c) : 0;
    case GLES_STRING: {
        char *buffer = w[3] ? arm_exec_a64_image_pointer(w[3], w[4], 2) : NULL;
        if (w[3] && !buffer) return 0;
        return string(c, (GLenum)w[1], (int64_t)w[2], buffer, w[4]);
    }
    case GLES_BUFFER_SIZE: {
        GLint64 size = 0;
        glGetBufferParameteri64v((GLenum)w[1], GL_BUFFER_SIZE, &size);
        return size;
    }
    case GLES_MAP: {
        GLenum target = (GLenum)w[1];
        GLintptr offset = (GLintptr)w[2];
        GLsizeiptr length = (GLsizeiptr)w[3];
        GLbitfield access = (GLbitfield)w[4];
        void *memory = arm_exec_a64_image_pointer(w[5], length, 2);
        struct mapping *m = memory ? mapping_of(c, target, true) : NULL;
        if (!m) return 0;
        /* Whatever the guest leaves alone keeps the buffer's contents, so start from them. */
        if (!(access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT))) {
            void *contents = glMapBufferRange(target, offset, length, GL_MAP_READ_BIT);
            if (contents) { memcpy(memory, contents, length); glUnmapBuffer(target); }
        }
        m->memory = memory;
        m->offset = offset;
        m->length = length;
        m->access = access;
        return 1;
    }
    case GLES_FLUSH: {
        struct mapping *m = mapping_of(c, (GLenum)w[1], false);
        GLintptr offset = (GLintptr)w[2];
        GLsizeiptr length = (GLsizeiptr)w[3];
        if (!m || offset < 0 || length < 0 || offset + length > m->length) return 0;
        glBufferSubData((GLenum)w[1], m->offset + offset, length, (const uint8_t *)m->memory + offset);
        return 1;
    }
    case GLES_MAP_POINTER: {
        struct mapping *m = mapping_of(c, (GLenum)w[1], false);
        return m ? (int64_t)(uintptr_t)m->memory : 0;
    }
    case GLES_UNMAP: {
        uint64_t *out = arm_exec_a64_image_pointer(block + 16, 8, 2);
        struct mapping *m = mapping_of(c, (GLenum)w[1], false);
        if (!m || !out) return 0;
        if ((m->access & GL_MAP_WRITE_BIT) && !(m->access & GL_MAP_FLUSH_EXPLICIT_BIT))
            glBufferSubData((GLenum)w[1], m->offset, m->length, m->memory);
        *out = (uint64_t)(uintptr_t)m->memory;
        m->memory = NULL;
        return GL_TRUE;
    }
    }
    return 0;
}
