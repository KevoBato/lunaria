/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host OpenGL ES for the ARM64 iOS guest (see ios_gles.h).
 *
 * Built for the guest (arm64-apple-ios) into libMetalHost.dylib, which dyld inserts into the app.
 * Every gl* function of OpenGLES.framework is interposed (ios_gles_guest_gen.h); EAGLContext keeps its
 * class but its methods are replaced, so a context is a host context, renderbufferStorage:fromDrawable:
 * gives the bound renderbuffer storage of the layer's size, and presentRenderbuffer: shows it in the
 * host window. Like the Metal half it uses only the Objective-C runtime's C API and system calls.
 */
#include <stdint.h>
#include <stddef.h>
#include "ios_gles.h"

typedef void *id;
typedef void *Class;
typedef void *SEL;
typedef void *IMP;
typedef signed char BOOL;

extern id objc_getClass(const char *);
extern Class object_getClass(id);
extern Class class_getSuperclass(Class);
extern Class objc_allocateClassPair(Class, const char *, size_t);
extern void objc_registerClassPair(Class);
extern IMP class_replaceMethod(Class, SEL, IMP, const char *);
extern SEL sel_registerName(const char *);
extern id objc_msgSend(id, SEL, ...);
struct objc_super { id receiver; Class super_class; };
extern id objc_msgSendSuper(struct objc_super *, SEL, ...);
extern long write(int, const void *, unsigned long);
extern void *malloc(unsigned long);
extern void free(void *);
extern int pthread_key_create(unsigned long *, void (*)(void *));
extern void *pthread_getspecific(unsigned long);
extern int pthread_setspecific(unsigned long, const void *);

static unsigned long text_length(const char *s)
{
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

static void gles_say(const char *a, const char *b)
{
    write(2, "[gles-host] ", 12);
    write(2, a, text_length(a));
    if (b) write(2, b, text_length(b));
    write(2, "\n", 1);
}

static long gles_host(unsigned long op, void *args)
{
    register long x0 __asm__("x0") = (long)op;
    register void *x1 __asm__("x1") = args;
    register long x16 __asm__("x16") = IOS_GLES_SYSCALL;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x1), "r"(x16) : "memory", "cc");
    return x0;
}

/* A context: the EAGLContext object, its host context and its share group. */
struct gles_context { id object, sharegroup; unsigned long long host; unsigned long api; BOOL threaded; };
#define GLES_CONTEXTS 32
static struct gles_context contexts[GLES_CONTEXTS];
/* Each thread's current context, as on iOS. */
static unsigned long current_key;

static struct gles_context *context_of(id object)
{
    if (!object) return 0;
    for (unsigned i = 0; i < GLES_CONTEXTS; i++) if (contexts[i].object == object) return &contexts[i];
    return 0;
}

static struct gles_context *current(void)
{
    return pthread_getspecific(current_key);
}

static unsigned long long current_host(void)
{
    struct gles_context *c = current();
    return c ? c->host : 0;
}

static unsigned long long ios_gles_call(unsigned long long fn, struct ios_gles_args *a)
{
    a->fn = fn;
    a->ctx = current_host();
    return (unsigned long long)gles_host(GLES_CALL, a);
}

static void ios_gles_unimplemented(const char *name)
{
    static const char *reported[64];
    static unsigned count;
    for (unsigned i = 0; i < count; i++) if (reported[i] == name) return;
    if (count < 64) reported[count++] = name;
    gles_say("unimplemented ", name);
}

struct interpose { const void *replacement, *replacee; };
#define IOS_GLES_INTERPOSE(replacement, replacee) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct interpose \
        interpose_##replacee = {(const void *)replacement, (const void *)replacee};

#include "ios_gles_guest_gen.h"

/* ---- functions that hand back memory: strings and mapped buffers ------------------------------------------ */

#define GL_VENDOR 0x1F00
#define GL_EXTENSIONS 0x1F03
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_MAP_WRITE_BIT 0x0002
#define GL_BUFFER_MAP_POINTER 0x88BD

static const GLubyte *w_glGetString(GLenum name)
{
    /* GL_VENDOR, RENDERER, VERSION, EXTENSIONS and SHADING_LANGUAGE_VERSION, each copied once into memory
     * the guest can read, per API (an ES 2 context reports itself as one). */
    static char *strings[2][5];
    unsigned slot = name == GL_SHADING_LANGUAGE_VERSION ? 4 : name - GL_VENDOR;
    struct gles_context *c = current();
    if (!c || slot > 4 || (slot == 4 && name != GL_SHADING_LANGUAGE_VERSION)) return 0;
    unsigned api = c->api == 3;
    if (!strings[api][slot]) {
        unsigned long long args[5] = {c->host, name, (unsigned long long)-1, 0, 0};
        long size = gles_host(GLES_STRING, args);
        char *text = size > 0 ? malloc(size) : 0;
        if (!text) return 0;
        args[3] = (unsigned long long)text;
        args[4] = size;
        if (gles_host(GLES_STRING, args) <= 0) { free(text); return 0; }
        strings[api][slot] = text;
    }
    return (const GLubyte *)strings[api][slot];
}

static const GLubyte *w_glGetStringi(GLenum name, GLuint index)
{
    static char *names[512];
    struct gles_context *c = current();
    if (!c || name != GL_EXTENSIONS || index >= 512) return 0;
    if (!names[index]) {
        unsigned long long args[5] = {c->host, name, index, 0, 0};
        long size = gles_host(GLES_STRING, args);
        char *text = size > 0 ? malloc(size) : 0;
        if (!text) return 0;
        args[3] = (unsigned long long)text;
        args[4] = size;
        if (gles_host(GLES_STRING, args) <= 0) { free(text); return 0; }
        names[index] = text;
    }
    return (const GLubyte *)names[index];
}

/* A mapped buffer is guest memory: filled from the buffer when mapped, written back when unmapped. */
static void *w_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    struct gles_context *c = current();
    if (!c || length <= 0) return 0;
    void *memory = malloc(length);
    if (!memory) return 0;
    unsigned long long args[6] = {c->host, target, offset, length, access, (unsigned long long)memory};
    if (gles_host(GLES_MAP, args) != 1) { free(memory); return 0; }
    return memory;
}

static GLboolean w_glUnmapBuffer(GLenum target)
{
    struct gles_context *c = current();
    if (!c) return 0;
    unsigned long long args[3] = {c->host, target, 0};
    GLboolean kept = (GLboolean)gles_host(GLES_UNMAP, args);
    if (args[2]) free((void *)args[2]);
    return kept;
}

static void w_glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
{
    struct gles_context *c = current();
    if (!c) return;
    unsigned long long args[4] = {c->host, target, offset, length};
    gles_host(GLES_FLUSH, args);
}

static void w_glGetBufferPointerv(GLenum target, GLenum pname, void **params)
{
    struct gles_context *c = current();
    if (!params) return;
    *params = 0;
    if (!c || pname != GL_BUFFER_MAP_POINTER) return;
    unsigned long long args[2] = {c->host, target};
    *params = (void *)gles_host(GLES_MAP_POINTER, args);
}

static void *w_glMapBufferOES(GLenum target, GLenum access)
{
    (void)access; /* GL_WRITE_ONLY_OES, the only access OES_mapbuffer has */
    struct gles_context *c = current();
    if (!c) return 0;
    unsigned long long args[2] = {c->host, target};
    long size = gles_host(GLES_BUFFER_SIZE, args);
    return size > 0 ? w_glMapBufferRange(target, 0, size, GL_MAP_WRITE_BIT) : 0;
}

static GLboolean w_glUnmapBufferOES(GLenum target) { return w_glUnmapBuffer(target); }
static void w_glGetBufferPointervOES(GLenum target, GLenum pname, void **params) { w_glGetBufferPointerv(target, pname, params); }
static void *w_glMapBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    return w_glMapBufferRange(target, offset, length, access);
}
static void w_glFlushMappedBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length)
{
    w_glFlushMappedBufferRange(target, offset, length);
}
static void w_glGetObjectLabelEXT(GLenum type, GLuint object, GLsizei size, GLsizei *length, GLchar *label)
{
    (void)type; (void)object;
    if (length) *length = 0;
    if (label && size > 0) label[0] = 0;
}

IOS_GLES_SPECIAL_INTERPOSE

/* ---- EAGLContext --------------------------------------------------------------------------------------------- */

static Class sharegroup_class;

static id msg_id(id object, const char *selector)
{
    typedef id (*fn)(id, SEL);
    return ((fn)objc_msgSend)(object, sel_registerName(selector));
}

static id eagl_init_sharegroup(id self, SEL cmd, unsigned long api, id sharegroup)
{
    (void)cmd;
    if (api != 2 && api != 3) {
        gles_say("OpenGL ES 1 contexts are not supported on ARM64", 0);
        msg_id(self, "release");
        return 0;
    }
    struct gles_context *slot = 0, *share = 0;
    for (unsigned i = 0; i < GLES_CONTEXTS; i++) {
        if (!contexts[i].object && !slot) slot = &contexts[i];
        if (sharegroup && contexts[i].object && contexts[i].sharegroup == sharegroup && !share) share = &contexts[i];
    }
    unsigned long long args[2] = {api, share ? share->host : 0};
    unsigned long long host = slot ? (unsigned long long)gles_host(GLES_CONTEXT_CREATE, args) : 0;
    if (!host) {
        gles_say("no host context", 0);
        msg_id(self, "release");
        return 0;
    }
    if (!sharegroup) {
        if (!sharegroup_class) {
            sharegroup_class = objc_allocateClassPair(objc_getClass("NSObject"), "LunaEAGLSharegroup", 0);
            if (sharegroup_class) objc_registerClassPair(sharegroup_class);
            else sharegroup_class = objc_getClass("LunaEAGLSharegroup");
        }
        sharegroup = msg_id(msg_id(sharegroup_class, "alloc"), "init");
    } else msg_id(sharegroup, "retain");
    slot->object = self;
    slot->sharegroup = sharegroup;
    slot->host = host;
    slot->api = api;
    slot->threaded = 0;
    return self;
}

static id eagl_init(id self, SEL cmd, unsigned long api) { return eagl_init_sharegroup(self, cmd, api, 0); }

static unsigned long eagl_api(id self, SEL cmd)
{
    (void)cmd;
    struct gles_context *c = context_of(self);
    return c ? c->api : 0;
}

static id eagl_sharegroup(id self, SEL cmd)
{
    (void)cmd;
    struct gles_context *c = context_of(self);
    return c ? c->sharegroup : 0;
}

static BOOL eagl_set_current(id cls, SEL cmd, id context)
{
    (void)cls; (void)cmd;
    struct gles_context *next = context_of(context), *previous = current();
    if (context && !next) return 0;
    if (next == previous) return 1;
    if (next) msg_id(next->object, "retain");
    pthread_setspecific(current_key, next);
    if (previous) msg_id(previous->object, "release");
    return 1;
}

static id eagl_current(id cls, SEL cmd)
{
    (void)cls; (void)cmd;
    struct gles_context *c = current();
    return c ? c->object : 0;
}

static BOOL eagl_storage(id self, SEL cmd, unsigned long target, id drawable)
{
    (void)cmd;
    struct gles_context *c = context_of(self);
    if (!c || !drawable) return 0;
    typedef struct { double x, y, width, height; } rect;
    typedef rect (*bounds_fn)(id, SEL);
    typedef double (*scale_fn)(id, SEL);
    rect bounds = ((bounds_fn)objc_msgSend)(drawable, sel_registerName("bounds"));
    double scale = ((scale_fn)objc_msgSend)(drawable, sel_registerName("contentsScale"));
    if (scale < 1) scale = 1;
    unsigned long long args[4] = {c->host, target, (unsigned long long)(bounds.width * scale + 0.5),
                                  (unsigned long long)(bounds.height * scale + 0.5)};
    if (!args[2] || !args[3]) return 0;
    return gles_host(GLES_DRAWABLE_STORAGE, args) == 1;
}

static BOOL eagl_present(id self, SEL cmd, unsigned long target)
{
    (void)cmd;
    struct gles_context *c = context_of(self);
    if (!c) return 0;
    unsigned long long args[2] = {c->host, target};
    return gles_host(GLES_PRESENT, args) == 1;
}

static BOOL eagl_present_at(id self, SEL cmd, unsigned long target, double when) { (void)when; return eagl_present(self, cmd, target); }
static void eagl_set_threaded(id self, SEL cmd, BOOL on) { (void)cmd; struct gles_context *c = context_of(self); if (c) c->threaded = on; }
static BOOL eagl_threaded(id self, SEL cmd) { (void)cmd; struct gles_context *c = context_of(self); return c ? c->threaded : 0; }
static id eagl_label(id self, SEL cmd) { (void)self; (void)cmd; return 0; }
static void eagl_set_label(id self, SEL cmd, id label) { (void)self; (void)cmd; (void)label; }

static void eagl_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct gles_context *c = context_of(self);
    if (c) {
        unsigned long long args[1] = {c->host};
        gles_host(GLES_CONTEXT_DESTROY, args);
        if (c->sharegroup) msg_id(c->sharegroup, "release");
        c->object = 0;
        c->sharegroup = 0;
        c->host = 0;
    }
    /* EAGLContext's own dealloc would tear down a GPU context that was never made. */
    struct objc_super sup = {self, class_getSuperclass(objc_getClass("EAGLContext"))};
    objc_msgSendSuper(&sup, sel_registerName("dealloc"));
}

#define REPLACE(cls, name, fn, types) class_replaceMethod((cls), sel_registerName(name), (IMP)(fn), (types))

/* Accounts: accountsd is not offered (it is absent from the launchd services Lunaria answers), and
 * ACAccountStore waits without end for an answer from it. Its public calls are answered here as a
 * device with no social or cloud accounts answers them: no account types, no accounts, access refused. */
struct block_literal { void *isa; int flags, reserved; void (*invoke)(void *, ...); };

static id accounts_none(id self, SEL _cmd, id arg) { (void)self; (void)_cmd; (void)arg; return 0; }

static id accounts_empty(id self, SEL _cmd, id arg)
{
    (void)self; (void)_cmd; (void)arg;
    return msg_id((id)objc_getClass("NSArray"), "array");
}

static void accounts_refuse(id self, SEL _cmd, id type, id options, id completion)
{
    (void)self; (void)_cmd; (void)type; (void)options;
    if (completion) {
        typedef void (*done_fn)(void *, signed char, id);
        ((done_fn)((struct block_literal *)completion)->invoke)(completion, 0, 0);
    }
}

static void accounts_refuse_old(id self, SEL _cmd, id type, id completion)
{
    accounts_refuse(self, _cmd, type, 0, completion);
}

static void install_accounts(void)
{
    Class store = objc_getClass("ACAccountStore");
    if (!store) return;
    REPLACE(store, "accountTypeWithAccountTypeIdentifier:", accounts_none, "@24@0:8@16");
    REPLACE(store, "accountWithIdentifier:", accounts_none, "@24@0:8@16");
    REPLACE(store, "accountsWithAccountType:", accounts_empty, "@24@0:8@16");
    REPLACE(store, "accounts", accounts_empty, "@16@0:8");
    REPLACE(store, "requestAccessToAccountsWithType:options:completion:", accounts_refuse, "v40@0:8@16@24@?32");
    REPLACE(store, "requestAccessToAccountsWithType:withCompletionHandler:", accounts_refuse_old, "v32@0:8@16@?24");
}

__attribute__((constructor))
static void install_gles(void)
{
    install_accounts();
    Class eagl = objc_getClass("EAGLContext");
    if (!eagl) return;
    pthread_key_create(&current_key, 0);
    REPLACE(eagl, "initWithAPI:", eagl_init, "@24@0:8Q16");
    REPLACE(eagl, "initWithAPI:sharegroup:", eagl_init_sharegroup, "@32@0:8Q16@24");
    REPLACE(eagl, "API", eagl_api, "Q16@0:8");
    REPLACE(eagl, "sharegroup", eagl_sharegroup, "@16@0:8");
    REPLACE(eagl, "renderbufferStorage:fromDrawable:", eagl_storage, "B32@0:8Q16@24");
    REPLACE(eagl, "presentRenderbuffer:", eagl_present, "B24@0:8Q16");
    REPLACE(eagl, "presentRenderbuffer:atTime:", eagl_present_at, "B32@0:8Q16d24");
    REPLACE(eagl, "presentRenderbuffer:afterMinimumDuration:", eagl_present_at, "B32@0:8Q16d24");
    REPLACE(eagl, "setMultiThreaded:", eagl_set_threaded, "v20@0:8B16");
    REPLACE(eagl, "isMultiThreaded", eagl_threaded, "B16@0:8");
    REPLACE(eagl, "debugLabel", eagl_label, "@16@0:8");
    REPLACE(eagl, "setDebugLabel:", eagl_set_label, "v24@0:8@16");
    REPLACE(eagl, "dealloc", eagl_dealloc, "v16@0:8");
    REPLACE(object_getClass(eagl), "setCurrentContext:", eagl_set_current, "B24@0:8@16");
    REPLACE(object_getClass(eagl), "currentContext", eagl_current, "@16@0:8");
    gles_say("EAGLContext uses the host's OpenGL ES", 0);
}
