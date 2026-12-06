/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Wire format between the ARM64 iOS guest's OpenGL ES (ios_gles_guest.c, built into libMetalHost.dylib)
 * and the host (ios_gles_host.c).
 *
 * iOS's own OpenGL ES drives the A7 GPU directly, which is not there. Instead every gl* function the
 * guest's OpenGLES.framework exports is interposed with a wrapper that hands its arguments to the host,
 * which makes the same call on its own OpenGL ES 3.2 context; EAGLContext's methods are replaced so that
 * each context, its drawable and its presentation belong to the host as well.
 *
 * The guest address space is mapped at the same addresses in the host, so pointer arguments are passed
 * as they are. Integer and pointer arguments travel as 64-bit words in their order, float arguments in
 * theirs: that is how both AArch64 and x86-64 pass them, so the host calls its own function with the
 * same two lists.
 */
#ifndef IOS_GLES_H
#define IOS_GLES_H

/* BSD system call number of the host GL entry: x0 = operation, x1 = argument block. */
#define IOS_GLES_SYSCALL 901

enum ios_gles_op {
    GLES_CALL = 1,         /* struct ios_gles_args: call host function fn on context ctx */
    GLES_CONTEXT_CREATE,   /* {api, share context or 0}: the new context, 0 on failure */
    GLES_CONTEXT_DESTROY,  /* {context} */
    GLES_DRAWABLE_STORAGE, /* {context, target, width, height}: storage for the bound renderbuffer */
    GLES_PRESENT,          /* {context, target}: show the bound renderbuffer */
    GLES_STRING,           /* {context, name, index or -1, buffer, size}: the string's length + 1 */
    GLES_MAP,              /* {context, target, offset, length, access, memory}: 1 when mapped */
    GLES_UNMAP,            /* {context, target, out memory}: GL_TRUE when the contents were kept */
    GLES_FLUSH,            /* {context, target, offset, length} */
    GLES_MAP_POINTER,      /* {context, target}: the mapped memory or 0 */
    GLES_BUFFER_SIZE,      /* {context, target}: the bound buffer's size */
    /* Host OpenAL (ios_al_guest.c, ios_al_host.c), on the same entry. */
    AL_CALL = 32,          /* struct ios_gles_args, ctx unused: call host OpenAL function fn */
    AL_STRING              /* {0 = alGetString or 1 = alcGetString, device, name, buffer, size}: the size */
};

struct ios_gles_args {
    unsigned long long ctx, fn;
    unsigned long long i[12];
    float f[8];
};

#endif
