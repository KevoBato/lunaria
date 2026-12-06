/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host OpenAL for the ARM64 iOS guest: the host half (see ios_al_guest.c). The guest's OpenAL calls
 * are made on the host's OpenAL (OpenAL Soft), loaded when the first one comes so that a host without
 * it runs games silently: alcOpenDevice then fails as on a device without audio.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "ios_gles.h"
#include "ios_al_host_gen.h"

extern void *arm_exec_a64_image_pointer(uint64_t address, size_t size, unsigned prot);

typedef uint64_t (*generic_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               float, float, float, float, float, float, float, float);
static void *functions[IOS_AL_FUNCTIONS];
static const char *(*al_get_string)(int);
static const char *(*alc_get_string)(void *, int);
static int state; /* 0 not loaded, 1 loaded, -1 not there */
static int trace = -1;

static bool load(void)
{
    if (state) return state > 0;
    static const char *const names[] = {"libopenal.so.1", "libopenal.so"};
    void *library = NULL;
    for (unsigned i = 0; i < 2 && !library; i++) library = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "[al-host] no host OpenAL (%s): games run without sound\n", dlerror());
        state = -1;
        return false;
    }
    for (unsigned i = 0; i < IOS_AL_FUNCTIONS; i++) {
        functions[i] = dlsym(library, ios_al_host_names[i]);
        if (!functions[i]) fprintf(stderr, "[al-host] host OpenAL has no %s\n", ios_al_host_names[i]);
    }
    al_get_string = (const char *(*)(int))dlsym(library, "alGetString");
    alc_get_string = (const char *(*)(void *, int))dlsym(library, "alcGetString");
    state = 1;
    return true;
}

/* A string's length: a list (ALC's device lists) runs to two NULs. */
static size_t string_size(const char *s, bool list)
{
    if (!list) return strlen(s) + 1;
    size_t n = 0;
    while (s[n]) n += strlen(s + n) + 1;
    return n + 1;
}

int64_t ios_al_call(uint64_t op, uint64_t block)
{
    if (trace < 0) trace = getenv("LUNARIA_TRACE_AL") != NULL;
    if (op == AL_CALL) {
        const struct ios_gles_args *a = arm_exec_a64_image_pointer(block, sizeof *a, 1);
        if (!a || a->fn >= IOS_AL_FUNCTIONS || !load() || !functions[a->fn]) return 0;
        uint64_t result = ((generic_fn)functions[a->fn])(a->i[0], a->i[1], a->i[2], a->i[3], a->i[4], a->i[5],
                                                          a->i[6], a->i[7], a->i[8], a->i[9], a->i[10], a->i[11],
                                                          a->f[0], a->f[1], a->f[2], a->f[3], a->f[4], a->f[5],
                                                          a->f[6], a->f[7]);
        if (trace) fprintf(stderr, "[al-host] %s(%#llx, %#llx, %#llx) -> %#llx\n", ios_al_host_names[a->fn],
                           (unsigned long long)a->i[0], (unsigned long long)a->i[1], (unsigned long long)a->i[2],
                           (unsigned long long)result);
        return (int64_t)result;
    }
    if (op == AL_STRING) {
        const uint64_t *w = arm_exec_a64_image_pointer(block, 8 * 5, 1);
        if (!w || !load()) return 0;
        int name = (int)w[2];
        const char *s;
        bool list = false;
        if (w[0] == 0) s = al_get_string ? al_get_string(name) : NULL;
        else {
            void *device = (void *)(uintptr_t)w[1];
            s = alc_get_string ? alc_get_string(device, name) : NULL;
            /* ALC_DEVICE_SPECIFIER, ALC_CAPTURE_DEVICE_SPECIFIER, ALC_ALL_DEVICES_SPECIFIER without a device */
            list = !device && (name == 0x1005 || name == 0x310 || name == 0x1013);
        }
        if (!s) return 0;
        size_t size = string_size(s, list);
        if (trace) fprintf(stderr, "[al-host] %s(%#x) -> \"%s\"\n", w[0] ? "alcGetString" : "alGetString", name, s);
        if (!w[3]) return (int64_t)size;
        if (w[4] < size) return 0;
        char *buffer = arm_exec_a64_image_pointer(w[3], size, 2);
        if (!buffer) return 0;
        memcpy(buffer, s, size);
        return (int64_t)size;
    }
    return 0;
}
