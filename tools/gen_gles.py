#!/usr/bin/env python3
"""Generate the arm64 iOS OpenGL ES bridge tables.

Inputs: a list of the gl* symbols iOS's OpenGLES.framework exports (one per
line, with or without the leading underscore) and the Khronos headers
GLES3/gl3.h, GLES2/gl2ext.h and GLES/gl.h.

Outputs (into OUTDIR):
  ios_gles_guest_gen.h  guest wrappers (arm64-apple-ios) and their __interpose entries
  ios_gles_host_gen.h   the host function name of each call number
  ios_gles_OpenGLES.tbd the stub library the guest dylib links against

Usage: gen_gles.py EXPORTS GL3_H GL2EXT_H GL_H OUTDIR
"""
import re, sys, os

exports_file, gl3_h, gl2ext_h, gl_h, outdir = sys.argv[1:6]

PROTO = re.compile(r'GL_API(?:CALL)?\s+([\w\s\*]+?)\s*GL_APIENTRY\s+(gl\w+)\s*\(([^)]*)\)\s*;')


def protos(path):
    out = {}
    for m in PROTO.finditer(open(path).read()):
        ret, name, params = ' '.join(m.group(1).split()), m.group(2), ' '.join(m.group(3).split())
        out.setdefault(name, (ret, params))
    return out


core = protos(gl3_h)
ext = protos(gl2ext_h)
es1 = protos(gl_h)
exports = sorted({l.strip().lstrip('_') for l in open(exports_file) if l.strip().startswith(('gl', '_gl'))})

# ES 3.1 functions the extensions below map onto (not in gl3.h); their prototypes come from the extension.
ES31 = {'glActiveShaderProgram', 'glBindProgramPipeline', 'glCreateShaderProgramv', 'glDeleteProgramPipelines',
        'glGenProgramPipelines', 'glGetProgramPipelineInfoLog', 'glGetProgramPipelineiv', 'glIsProgramPipeline',
        'glUseProgramStages', 'glValidateProgramPipeline'} | {
        'glProgramUniform%s%s' % (n, t) for n in '1234' for t in ('f', 'fv', 'i', 'iv', 'ui', 'uiv')} | {
        'glProgramUniformMatrix%s' % m for m in ('2fv', '3fv', '4fv', '2x3fv', '3x2fv', '2x4fv', '4x2fv', '3x4fv', '4x3fv')}

# Hand-written in ios_gles_guest.c (they hand back memory the guest must own).
GUEST_SPECIAL = {'glGetString', 'glGetStringi', 'glMapBufferRange', 'glUnmapBuffer', 'glFlushMappedBufferRange',
                 'glGetBufferPointerv', 'glMapBufferOES', 'glUnmapBufferOES', 'glGetBufferPointervOES',
                 'glMapBufferRangeEXT', 'glFlushMappedBufferRangeEXT', 'glGetObjectLabelEXT'}
# Answered in the guest without the host: debugging annotations.
GUEST_NOP = {'glInsertEventMarkerEXT', 'glPushGroupMarkerEXT', 'glPopGroupMarkerEXT', 'glLabelObjectEXT'}
# Host functions of the same signature that adjust what iOS allows and the host does not.
HOST_WRAP = {'glCompressedTexImage2D': 'lunaria_glCompressedTexImage2D',
             'glCompressedTexSubImage2D': 'lunaria_glCompressedTexSubImage2D',
             'glTexImage2D': 'lunaria_glTexImage2D', 'glTexSubImage2D': 'lunaria_glTexSubImage2D',
             'glGetIntegerv': 'lunaria_glGetIntegerv',
             'glResolveMultisampleFramebufferAPPLE': 'lunaria_glResolveMultisampleFramebuffer'}
RENAME = {'glDiscardFramebufferEXT': 'glInvalidateFramebuffer',
          'glGetQueryObjectivEXT': 'glGetQueryObjectuiv'}
MANUAL = {'glGetTexLevelParameteriv': ('void', 'GLenum target, GLint level, GLenum pname, GLint *params'),
          'glGetTexLevelParameterfv': ('void', 'GLenum target, GLint level, GLenum pname, GLfloat *params')}


def strip_suffix(name):
    for s in ('OES', 'EXT', 'APPLE'):
        if name.endswith(s):
            return name[:-len(s)]
    return None


entries = []   # (guest name, host name, ret, params)
unimpl = []
special = []
for name in exports:
    if name in GUEST_SPECIAL:
        special.append(name)
        continue
    if name in GUEST_NOP:
        entries.append((name, None, *ext[name]))
        continue
    if name in core:
        entries.append((name, HOST_WRAP.get(name, name), *core[name]))
        continue
    if name in MANUAL:
        entries.append((name, name, *MANUAL[name]))
        continue
    base = strip_suffix(name)
    proto = ext.get(name) or (core.get(base) if base else None)
    host = HOST_WRAP.get(name) or RENAME.get(name)
    if not host and base and (base in core or base in ES31):
        host = HOST_WRAP.get(base, base)
    if proto and host:
        entries.append((name, host, *proto))
    else:
        unimpl.append(name)

FLOATS = {'GLfloat', 'GLclampf'}


def split_params(params):
    if params.strip() in ('', 'void'):
        return []
    out = []
    for p in params.split(','):
        p = p.strip()
        m = re.match(r'(.*?)(\w+)$', p)
        ptype, pname = m.group(1).strip(), m.group(2)
        if not ptype:  # unnamed parameter
            ptype, pname = p, None
        out.append((ptype, pname))
    return out


TYPEDEFS = '''typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef void GLvoid;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef int GLfixed;
typedef int GLclampx;
typedef long GLintptr;
typedef long GLsizeiptr;
typedef char GLchar;
typedef long long GLint64;
typedef unsigned long long GLuint64;
typedef unsigned short GLhalf;
typedef struct __GLsync *GLsync;
typedef long GLintptrEXT;
typedef long GLsizeiptrEXT;
typedef long long GLint64EXT;
typedef unsigned long long GLuint64EXT;
typedef void *GLeglImageOES;
'''

g = ['/* Generated by tools/gen_gles.py: do not edit. */', TYPEDEFS]
hostnames = []
for name, host, ret, params in entries:
    ps = split_params(params)
    named = []
    for k, (t, n) in enumerate(ps):
        named.append((t, n or 'a%d' % k))
    decl = ', '.join('%s %s' % (t, n) for t, n in named) or 'void'
    body = []
    if host is None:
        body.append('    ' + ' '.join('(void)%s;' % n for _, n in named))
        if ret != 'void':
            body.append('    return 0;')
    else:
        idx = len(hostnames)
        hostnames.append(host)
        ni = nf = 0
        body.append('    struct ios_gles_args a;')
        for t, n in named:
            if t in FLOATS:
                body.append('    a.f[%d] = %s;' % (nf, n)); nf += 1
            else:
                body.append('    a.i[%d] = (unsigned long long)(long)(%s);' % (ni, n)); ni += 1
        assert ni <= 12 and nf <= 8, name
        call = 'ios_gles_call(%d, &a)' % idx
        if ret == 'void':
            body.append('    %s;' % call)
        elif '*' in ret or ret == 'GLsync':
            body.append('    return (%s)(unsigned long)%s;' % (ret, call))
        else:
            body.append('    return (%s)%s;' % (ret, call))
    g.append('extern void %s(void);' % name)
    g.append('static %s w_%s(%s)\n{\n%s\n}' % (ret, name, decl, '\n'.join(b for b in body if b.strip())))
    g.append('IOS_GLES_INTERPOSE(w_%s, %s)' % (name, name))
for name in unimpl:
    g.append('extern void %s(void);' % name)
    g.append('static unsigned long w_%s(void) { ios_gles_unimplemented("%s"); return 0; }' % (name, name))
    g.append('IOS_GLES_INTERPOSE(w_%s, %s)' % (name, name))
for name in special:
    g.append('extern void %s(void);' % name)
g.append('#define IOS_GLES_SPECIAL_INTERPOSE \\\n' + ' \\\n'.join(
    '    IOS_GLES_INTERPOSE(w_%s, %s)' % (n, n) for n in special))
open(os.path.join(outdir, 'ios_gles_guest_gen.h'), 'w', newline='\n').write('\n'.join(g) + '\n')

h = ['/* Generated by tools/gen_gles.py: do not edit. */',
     '#define IOS_GLES_FUNCTIONS %d' % len(hostnames),
     'static const char *const ios_gles_host_names[IOS_GLES_FUNCTIONS] = {']
h += ['    "%s",' % n for n in hostnames]
h.append('};')
open(os.path.join(outdir, 'ios_gles_host_gen.h'), 'w', newline='\n').write('\n'.join(h) + '\n')

tbd = ['--- !tapi-tbd', 'tbd-version: 4', 'targets: [ arm64-ios ]',
       'install-name: /System/Library/Frameworks/OpenGLES.framework/OpenGLES', 'current-version: 1',
       'exports:', '  - targets: [ arm64-ios ]', '    symbols: [ %s ]' % ', '.join('_' + n for n in exports), '...']
open(os.path.join(outdir, 'ios_gles_OpenGLES.tbd'), 'w', newline='\n').write('\n'.join(tbd) + '\n')
print('bridged %d, guest-only %d, unimplemented %d' % (len(hostnames), len(GUEST_NOP), len(unimpl)))
print('unimplemented:', ' '.join(unimpl))
