/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host OpenAL for the ARM64 iOS guest: the guest half, built into libMetalHost.dylib.
 *
 * iOS's OpenAL.framework renders through an AURemoteIO unit served by mediaserverd, which is not
 * there, so alcOpenDevice fails and a game is left without sound (or, as many engines assume a
 * device, without the mixer they build on it). Every function OpenAL.framework exports is
 * interposed instead: the standard ones are made on the host's OpenAL (ios_al_host.c) with the same
 * arguments, as ios_gles.h describes for OpenGL ES; the strings they return are copied into guest
 * memory; Apple's own extensions are answered here.
 */
#include <stdint.h>
#include <stddef.h>
#include "ios_gles.h"

extern void *malloc(unsigned long);
extern void free(void *);

static long al_host(unsigned long op, void *args)
{
    register long x0 __asm__("x0") = (long)op;
    register void *x1 __asm__("x1") = args;
    register long x16 __asm__("x16") = IOS_GLES_SYSCALL;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x1), "r"(x16) : "memory", "cc");
    return x0;
}

static unsigned long long ios_al_call(unsigned long long fn, struct ios_gles_args *a)
{
    a->fn = fn;
    a->ctx = 0;
    return (unsigned long long)al_host(AL_CALL, a);
}

struct interpose { const void *replacement, *replacee; };
#define IOS_AL_INTERPOSE(replacement, replacee) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct interpose \
        interpose_##replacee = {(const void *)replacement, (const void *)replacee};

#include "ios_al_guest_gen.h"

/* ---- strings: OpenAL hands back its own memory, which is the host's, so each is copied here once ---------- */

#define STRINGS 48
static struct { unsigned long kind, device, name; char *text; } strings[STRINGS];

static const char *host_string(unsigned long kind, unsigned long device, unsigned long name)
{
    unsigned i;
    for (i = 0; i < STRINGS && strings[i].text; i++)
        if (strings[i].kind == kind && strings[i].device == device && strings[i].name == name) return strings[i].text;
    unsigned long long w[5] = {kind, device, name, 0, 0};
    long size = al_host(AL_STRING, w);
    if (size <= 0) return 0;
    char *text = malloc(size);
    if (!text) return 0;
    w[3] = (unsigned long long)(unsigned long)text;
    w[4] = size;
    if (al_host(AL_STRING, w) != size) { free(text); return 0; }
    if (i == STRINGS) return text; /* not kept: a game that asks this often has bigger problems */
    strings[i].kind = kind;
    strings[i].device = device;
    strings[i].name = name;
    strings[i].text = text;
    return text;
}

static const char *w_alGetString(int name) { return host_string(0, 0, (unsigned)name); }
static const char *w_alcGetString(void *device, int name)
{
    return host_string(1, (unsigned long)device, (unsigned)name);
}

/* ---- values the standard API returns by value that are not words --------------------------------------- */

static float w_alGetFloat(int name)
{
    float value = 0;
    struct ios_gles_args a;
    a.i[0] = (unsigned)name;
    a.i[1] = (unsigned long)&value;
    ios_al_call(IOS_AL_alGetFloatv, &a);
    return value;
}

static double w_alGetDouble(int name)
{
    double value = 0;
    struct ios_gles_args a;
    a.i[0] = (unsigned)name;
    a.i[1] = (unsigned long)&value;
    ios_al_call(IOS_AL_alGetDoublev, &a);
    return value;
}

/* ---- Apple's extensions ------------------------------------------------------------------------------- */

/* A static buffer's samples stay the app's; the host copies them, which is the same as long as the app
 * leaves them alone while the buffer lives, as the extension requires. */
static void w_alBufferDataStatic(int buffer, int format, const void *data, int size, int frequency)
{
    struct ios_gles_args a;
    a.i[0] = (unsigned)buffer;
    a.i[1] = (unsigned)format;
    a.i[2] = (unsigned long)data;
    a.i[3] = (unsigned)size;
    a.i[4] = (unsigned)frequency;
    ios_al_call(IOS_AL_alBufferData, &a);
}

static double mixer_rate = 44100;
static int mixer_busses = 64, rendering_quality = 'rqhi', render_channels = 0;
static void w_alcMacOSXMixerOutputRate(double rate) { if (rate > 0) mixer_rate = rate; }
static double w_alcMacOSXGetMixerOutputRate(void) { return mixer_rate; }
static void w_alcMacOSXMixerMaxiumumBusses(int busses) { if (busses > 0) mixer_busses = busses; }
static int w_alcMacOSXGetMixerMaxiumumBusses(void) { return mixer_busses; }
static void w_alcMacOSXRenderingQuality(int quality) { rendering_quality = quality; }
static int w_alcMacOSXGetRenderingQuality(void) { return rendering_quality; }
static void w_alMacOSXRenderChannelCount(int channels) { render_channels = channels; }
static int w_alMacOSXGetRenderChannelCount(void) { return render_channels; }

#define AL_INVALID_OPERATION 0xA004
/* Spatial audio (ASA), source notifications and render callbacks, output capture: not offered. A
 * notification that never comes is what a game sees of a source that never finishes, so it polls. */
static int w_alcASAGetListener(int property, void *data, void *size) { (void)property; (void)data; (void)size; return AL_INVALID_OPERATION; }
static int w_alcASAGetSource(int property, int source, void *data, void *size) { (void)property; (void)source; (void)data; (void)size; return AL_INVALID_OPERATION; }
static int w_alcASASetListener(int property, void *data, int size) { (void)property; (void)data; (void)size; return AL_INVALID_OPERATION; }
static int w_alcASASetSource(int property, int source, void *data, int size) { (void)property; (void)source; (void)data; (void)size; return AL_INVALID_OPERATION; }
static int w_alSourceAddNotification(int source, int id, void *proc, void *data) { (void)source; (void)id; (void)proc; (void)data; return 0; }
static void w_alSourceRemoveNotification(int source, int id, void *proc, void *data) { (void)source; (void)id; (void)proc; (void)data; }
static int w_alSourceSetRenderCallback(int source, void *proc, void *data) { (void)source; (void)proc; (void)data; return AL_INVALID_OPERATION; }
static void w_alSourceRenderingQuality(int source, int quality) { (void)source; (void)quality; }
static int w_alSourceGetRenderingQuality(int source) { (void)source; return rendering_quality; }
static void w_alSetInteger(int name, int value) { (void)name; (void)value; }
static int w_alcOutputCapturerAvailableSamples(void) { return 0; }
static void w_alcOutputCapturerPrepare(int frequency, int format, int size) { (void)frequency; (void)format; (void)size; }
static void w_alcOutputCapturerSamples(void *buffer, int samples) { (void)buffer; (void)samples; }
static void w_alcOutputCapturerStart(void) { }
static void w_alcOutputCapturerStop(void) { }

static void *w_alGetProcAddress(const char *name);
static void *w_alcGetProcAddress(void *device, const char *name);
static const struct { const char *name; void *function; } ios_al_procedures[] = { IOS_AL_PROCEDURES };

static int same_text(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

/* The interposer, so a function found by name reaches the host as one linked to does. */
static void *w_alGetProcAddress(const char *name)
{
    if (!name) return 0;
    for (unsigned i = 0; i < sizeof ios_al_procedures / sizeof *ios_al_procedures; i++)
        if (same_text(ios_al_procedures[i].name, name)) return ios_al_procedures[i].function;
    return 0;
}

static void *w_alcGetProcAddress(void *device, const char *name)
{
    (void)device;
    return w_alGetProcAddress(name);
}

IOS_AL_SPECIAL_INTERPOSE
