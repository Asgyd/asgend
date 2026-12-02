/* gpu backend: an own window (X11 + GLX) or an offscreen surface (EGL
 * surfaceless) rendered with OpenGL 3.3 core / OpenGL ES 3.0.
 *
 *  - the cell grid is one instance per cell (position, atlas slot, colors,
 *    flags), drawn as instanced quads; glyph pixels are fetched with
 *    texelFetch from the shared glyph atlas, so the output matches the soft
 *    backend pixel for pixel up to rounding;
 *  - damage tracking: cells live in a persistent framebuffer object; a frame
 *    re-draws only the instances of changed rows, then the FBO is blitted to
 *    a screen FBO, the cursor is drawn on top and the result is presented;
 *  - vsync (swap interval 1), HiDPI scale from Xft.dpi / GDK_SCALE / config,
 *    mouse, keyboard with IME (XIM), CLIPBOARD selection, window resize.
 *
 * libX11, libGL and libEGL are loaded with dlopen: a binary with this backend
 * starts on machines without them and falls back to the terminal. */
#include "internal.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------------------------------------------------------- GL types */

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef char GLchar;
typedef unsigned char GLubyte, GLboolean;
typedef ptrdiff_t GLsizeiptr, GLintptr;

#define GL_TRIANGLES 0x0004
#define GL_TEXTURE_2D 0x0DE1
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT 0x1405
#define GL_ARRAY_BUFFER 0x8892
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_TEXTURE0 0x84C0
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_BLEND 0x0BE2
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_VERSION 0x1F02
#define GL_RENDERER 0x1F01

#define GLX_X_RENDERABLE 0x8012
#define GLX_DRAWABLE_TYPE 0x8010
#define GLX_WINDOW_BIT 0x0001
#define GLX_RENDER_TYPE 0x8011
#define GLX_RGBA_BIT 0x0001
#define GLX_X_VISUAL_TYPE 0x22
#define GLX_TRUE_COLOR 0x8002
#define GLX_RED_SIZE 8
#define GLX_GREEN_SIZE 9
#define GLX_BLUE_SIZE 10
#define GLX_DOUBLEBUFFER 5
#define GLX_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define GLX_CONTEXT_MINOR_VERSION_ARB 0x2092
#define GLX_CONTEXT_PROFILE_MASK_ARB 0x9126
#define GLX_CONTEXT_CORE_PROFILE_BIT_ARB 0x0001
#define GLX_CONTEXT_ES2_PROFILE_BIT_EXT 0x0004

typedef struct __GLXFBConfigRec *GLXFBConfig;
typedef struct __GLXcontextRec *GLXContext;
typedef XID GLXDrawable;

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface;
typedef int32_t EGLint;
typedef unsigned EGLBoolean;
#define EGL_NONE 0x3038
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_BIT 0x0008
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_OPENGL_API 0x30A2
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT 0x0001
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001

/* ---------------------------------------------------------------- loader */

typedef struct {
    void *x11, *gl, *egl;
    /* X11 */
    Status (*XInitThreads)(void);
    Display *(*XOpenDisplay)(const char *);
    int (*XCloseDisplay)(Display *);
    Window (*XCreateWindow)(Display *, Window, int, int, unsigned, unsigned, unsigned, int, unsigned, Visual *,
                            unsigned long, XSetWindowAttributes *);
    Colormap (*XCreateColormap)(Display *, Window, Visual *, int);
    int (*XFreeColormap)(Display *, Colormap);
    int (*XDestroyWindow)(Display *, Window);
    int (*XMapWindow)(Display *, Window);
    int (*XStoreName)(Display *, Window, const char *);
    Atom (*XInternAtom)(Display *, const char *, Bool);
    Status (*XSetWMProtocols)(Display *, Window, Atom *, int);
    int (*XPending)(Display *);
    int (*XNextEvent)(Display *, XEvent *);
    int (*XFlush)(Display *);
    int (*XSync)(Display *, Bool);
    int (*XConnectionNumber)(Display *);
    KeySym (*XLookupKeysym)(XKeyEvent *, int);
    int (*XLookupString)(XKeyEvent *, char *, int, KeySym *, XComposeStatus *);
    XIM (*XOpenIM)(Display *, struct _XrmHashBucketRec *, char *, char *);
    Status (*XCloseIM)(XIM);
    XIC (*XCreateIC)(XIM, ...);
    void (*XDestroyIC)(XIC);
    void (*XSetICFocus)(XIC);
    int (*Xutf8LookupString)(XIC, XKeyPressedEvent *, char *, int, KeySym *, Status *);
    Bool (*XFilterEvent)(XEvent *, Window);
    int (*XSetSelectionOwner)(Display *, Atom, Window, Time);
    int (*XConvertSelection)(Display *, Atom, Atom, Atom, Window, Time);
    int (*XGetWindowProperty)(Display *, Window, Atom, long, long, Bool, Atom, Atom *, int *, unsigned long *,
                              unsigned long *, unsigned char **);
    int (*XChangeProperty)(Display *, Window, Atom, Atom, int, int, const unsigned char *, int);
    Status (*XSendEvent)(Display *, Window, Bool, long, XEvent *);
    int (*XFree)(void *);
    char *(*XResourceManagerString)(Display *);
    int (*XDefaultScreen)(Display *);
    Window (*XRootWindow)(Display *, int);
    int (*XSetWMNormalHints)(Display *, Window, XSizeHints *);
    /* GLX */
    void *(*glXGetProcAddressARB)(const GLubyte *);
    GLXFBConfig *(*glXChooseFBConfig)(Display *, int, const int *, int *);
    XVisualInfo *(*glXGetVisualFromFBConfig)(Display *, GLXFBConfig);
    Bool (*glXMakeCurrent)(Display *, GLXDrawable, GLXContext);
    void (*glXSwapBuffers)(Display *, GLXDrawable);
    void (*glXDestroyContext)(Display *, GLXContext);
    const char *(*glXQueryExtensionsString)(Display *, int);
    GLXContext (*glXCreateContextAttribsARB)(Display *, GLXFBConfig, GLXContext, Bool, const int *);
    void (*glXSwapIntervalEXT)(Display *, GLXDrawable, int);
    int (*glXSwapIntervalMESA)(unsigned);
    /* EGL */
    void *(*eglGetProcAddress)(const char *);
    EGLDisplay (*eglGetDisplay)(void *);
    EGLDisplay (*eglGetPlatformDisplayEXT)(unsigned, void *, const EGLint *);
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*eglTerminate)(EGLDisplay);
    EGLBoolean (*eglBindAPI)(unsigned);
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext);
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    const char *(*eglQueryString)(EGLDisplay, EGLint);
} Lib;

typedef struct {
    void (*GenVertexArrays)(GLsizei, GLuint *);
    void (*BindVertexArray)(GLuint);
    void (*DeleteVertexArrays)(GLsizei, const GLuint *);
    void (*GenBuffers)(GLsizei, GLuint *);
    void (*BindBuffer)(GLenum, GLuint);
    void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
    void (*BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
    void (*DeleteBuffers)(GLsizei, const GLuint *);
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*CompileShader)(GLuint);
    void (*GetShaderiv)(GLuint, GLenum, GLint *);
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*DeleteShader)(GLuint);
    GLuint (*CreateProgram)(void);
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint *);
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*DeleteProgram)(GLuint);
    void (*UseProgram)(GLuint);
    GLint (*GetUniformLocation)(GLuint, const GLchar *);
    void (*Uniform1i)(GLint, GLint);
    void (*Uniform2f)(GLint, GLfloat, GLfloat);
    void (*Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    void (*VertexAttribIPointer)(GLuint, GLint, GLenum, GLsizei, const void *);
    void (*EnableVertexAttribArray)(GLuint);
    void (*VertexAttribDivisor)(GLuint, GLuint);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*DrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
    void (*GenTextures)(GLsizei, GLuint *);
    void (*BindTexture)(GLenum, GLuint);
    void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*PixelStorei)(GLenum, GLint);
    void (*ActiveTexture)(GLenum);
    void (*GenFramebuffers)(GLsizei, GLuint *);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*DeleteFramebuffers)(GLsizei, const GLuint *);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void (*Clear)(GLbitfield);
    void (*Enable)(GLenum);
    void (*Disable)(GLenum);
    void (*BlendFunc)(GLenum, GLenum);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    const GLubyte *(*GetString)(GLenum);
    void (*Finish)(void);
} GL;

/* ---------------------------------------------------------------- state */

typedef struct {
    uint16_t cx, cy, ax, ay;
    uint8_t fg[4], bg[4];
    uint32_t flags;          /* 1 glyph, 2 color, 4 underline, 8 strike, cells<<4, slot cells<<6, 0x100 bar */
} Instance;

enum { F_GLYPH = 1, F_COLOR = 2, F_UNDER = 4, F_STRIKE = 8, F_BAR = 0x100 };

typedef struct {
    Lib lib;
    GL gl;
    bool egl, es, headless;
    Display *dpy;
    Window win;
    Colormap colormap;
    GLXContext glx;
    GLXFBConfig fbconfig;
    EGLDisplay egl_dpy;
    EGLContext egl_ctx;
    XIM im;
    XIC ic;
    Atom wm_delete, clipboard, utf8, targets, selection_prop;
    char *clip_text;
    int wake[2];
    pthread_mutex_t lock;     /* GL context, sizes, flags */
    int px_w, px_h;           /* window pixels */
    int cols, rows;
    double scale;
    bool scale_changed, resize_pending;
    TuiFont *font;
    TuiAtlas *atlas;
    int cell_w, cell_h;
    /* GL objects */
    GLuint program, vao, vbo, cursor_vbo, image_program, image_vao;
    GLint u_cell, u_viewport, u_atlas, u_origin, i_rect, i_viewport, i_tex;
    GLuint atlas_tex;
    int atlas_tex_w, atlas_tex_h;
    GLuint fbo, fbo_tex, screen_fbo, screen_tex;
    int fbo_w, fbo_h;
    Instance *instances;
    size_t instance_capacity;
    int grid_cols, grid_rows;
    TuiPlacement placements[16];
    GLuint placement_tex[16];
    size_t placement_count;
    bool placements_dirty;
} GpuImpl;

/* ---------------------------------------------------------------- loading */

#define LOAD(handle, field, name)                                         \
    do {                                                                  \
        *(void **)(&L->field) = dlsym(handle, name);                      \
        if (!L->field) { tui_errf(err, err_size, "missing %s", name); return -1; } \
    } while (0)
#define LOAD_OPT(handle, field, name) (*(void **)(&L->field) = dlsym(handle, name))

static int load_x11(Lib *L, char *err, size_t err_size) {
    L->x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!L->x11) { tui_errf(err, err_size, "libX11 not available"); return -1; }
    LOAD(L->x11, XInitThreads, "XInitThreads");
    LOAD(L->x11, XOpenDisplay, "XOpenDisplay");
    LOAD(L->x11, XCloseDisplay, "XCloseDisplay");
    LOAD(L->x11, XCreateWindow, "XCreateWindow");
    LOAD(L->x11, XCreateColormap, "XCreateColormap");
    LOAD(L->x11, XFreeColormap, "XFreeColormap");
    LOAD(L->x11, XDestroyWindow, "XDestroyWindow");
    LOAD(L->x11, XMapWindow, "XMapWindow");
    LOAD(L->x11, XStoreName, "XStoreName");
    LOAD(L->x11, XInternAtom, "XInternAtom");
    LOAD(L->x11, XSetWMProtocols, "XSetWMProtocols");
    LOAD(L->x11, XPending, "XPending");
    LOAD(L->x11, XNextEvent, "XNextEvent");
    LOAD(L->x11, XFlush, "XFlush");
    LOAD(L->x11, XSync, "XSync");
    LOAD(L->x11, XConnectionNumber, "XConnectionNumber");
    LOAD(L->x11, XLookupKeysym, "XLookupKeysym");
    LOAD(L->x11, XLookupString, "XLookupString");
    LOAD(L->x11, XOpenIM, "XOpenIM");
    LOAD(L->x11, XCloseIM, "XCloseIM");
    LOAD(L->x11, XCreateIC, "XCreateIC");
    LOAD(L->x11, XDestroyIC, "XDestroyIC");
    LOAD(L->x11, XSetICFocus, "XSetICFocus");
    LOAD(L->x11, Xutf8LookupString, "Xutf8LookupString");
    LOAD(L->x11, XFilterEvent, "XFilterEvent");
    LOAD(L->x11, XSetSelectionOwner, "XSetSelectionOwner");
    LOAD(L->x11, XConvertSelection, "XConvertSelection");
    LOAD(L->x11, XGetWindowProperty, "XGetWindowProperty");
    LOAD(L->x11, XChangeProperty, "XChangeProperty");
    LOAD(L->x11, XSendEvent, "XSendEvent");
    LOAD(L->x11, XFree, "XFree");
    LOAD(L->x11, XResourceManagerString, "XResourceManagerString");
    LOAD(L->x11, XDefaultScreen, "XDefaultScreen");
    LOAD(L->x11, XRootWindow, "XRootWindow");
    LOAD(L->x11, XSetWMNormalHints, "XSetWMNormalHints");
    return 0;
}

static int load_glx(Lib *L, char *err, size_t err_size) {
    L->gl = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!L->gl) { tui_errf(err, err_size, "libGL not available"); return -1; }
    LOAD(L->gl, glXGetProcAddressARB, "glXGetProcAddressARB");
    LOAD(L->gl, glXChooseFBConfig, "glXChooseFBConfig");
    LOAD(L->gl, glXGetVisualFromFBConfig, "glXGetVisualFromFBConfig");
    LOAD(L->gl, glXMakeCurrent, "glXMakeCurrent");
    LOAD(L->gl, glXSwapBuffers, "glXSwapBuffers");
    LOAD(L->gl, glXDestroyContext, "glXDestroyContext");
    LOAD(L->gl, glXQueryExtensionsString, "glXQueryExtensionsString");
    *(void **)(&L->glXCreateContextAttribsARB) = L->glXGetProcAddressARB((const GLubyte *)"glXCreateContextAttribsARB");
    *(void **)(&L->glXSwapIntervalEXT) = L->glXGetProcAddressARB((const GLubyte *)"glXSwapIntervalEXT");
    *(void **)(&L->glXSwapIntervalMESA) = L->glXGetProcAddressARB((const GLubyte *)"glXSwapIntervalMESA");
    if (!L->glXCreateContextAttribsARB) { tui_errf(err, err_size, "GLX_ARB_create_context missing"); return -1; }
    return 0;
}

static int load_egl(Lib *L, char *err, size_t err_size) {
    L->egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!L->egl) { tui_errf(err, err_size, "libEGL not available"); return -1; }
    LOAD(L->egl, eglGetProcAddress, "eglGetProcAddress");
    LOAD(L->egl, eglGetDisplay, "eglGetDisplay");
    LOAD(L->egl, eglInitialize, "eglInitialize");
    LOAD(L->egl, eglTerminate, "eglTerminate");
    LOAD(L->egl, eglBindAPI, "eglBindAPI");
    LOAD(L->egl, eglChooseConfig, "eglChooseConfig");
    LOAD(L->egl, eglCreateContext, "eglCreateContext");
    LOAD(L->egl, eglDestroyContext, "eglDestroyContext");
    LOAD(L->egl, eglMakeCurrent, "eglMakeCurrent");
    LOAD(L->egl, eglQueryString, "eglQueryString");
    *(void **)(&L->eglGetPlatformDisplayEXT) = L->eglGetProcAddress("eglGetPlatformDisplayEXT");
    return 0;
}

static void *gl_proc(GpuImpl *g, const char *name) {
    void *p = NULL;
    if (g->egl) p = g->lib.eglGetProcAddress(name);
    else p = g->lib.glXGetProcAddressARB((const GLubyte *)name);
    if (!p && g->lib.gl) p = dlsym(g->lib.gl, name);
    return p;
}

static int load_gl(GpuImpl *g, char *err, size_t err_size) {
    GL *G = &g->gl;
    struct { void **slot; const char *name; } table[] = {
#define E(f) {(void **)&G->f, "gl" #f}
        E(GenVertexArrays), E(BindVertexArray), E(DeleteVertexArrays), E(GenBuffers), E(BindBuffer),
        E(BufferData), E(BufferSubData), E(DeleteBuffers), E(CreateShader), E(ShaderSource), E(CompileShader),
        E(GetShaderiv), E(GetShaderInfoLog), E(DeleteShader), E(CreateProgram), E(AttachShader), E(LinkProgram),
        E(GetProgramiv), E(GetProgramInfoLog), E(DeleteProgram), E(UseProgram), E(GetUniformLocation),
        E(Uniform1i), E(Uniform2f), E(Uniform4f), E(VertexAttribPointer), E(VertexAttribIPointer),
        E(EnableVertexAttribArray), E(VertexAttribDivisor), E(DrawArrays), E(DrawArraysInstanced), E(GenTextures),
        E(BindTexture), E(DeleteTextures), E(TexImage2D), E(TexSubImage2D), E(TexParameteri), E(PixelStorei),
        E(ActiveTexture), E(GenFramebuffers), E(BindFramebuffer), E(DeleteFramebuffers), E(FramebufferTexture2D),
        E(CheckFramebufferStatus), E(BlitFramebuffer), E(Viewport), E(ClearColor), E(Clear), E(Enable),
        E(Disable), E(BlendFunc), E(ReadPixels), E(GetString), E(Finish),
#undef E
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        *table[i].slot = gl_proc(g, table[i].name);
        if (!*table[i].slot) { tui_errf(err, err_size, "missing %s", table[i].name); return -1; }
    }
    return 0;
}

/* ---------------------------------------------------------------- shaders */

static const char *const CELL_VS =
    "layout(location = 0) in uvec4 a_cell;\n"
    "layout(location = 1) in vec4 a_fg;\n"
    "layout(location = 2) in vec4 a_bg;\n"
    "layout(location = 3) in uint a_flags;\n"
    "uniform vec2 u_cell;\n"
    "uniform vec2 u_viewport;\n"
    "uniform vec2 u_origin;\n"
    "flat out uvec2 v_atlas;\n"
    "flat out vec4 v_fg;\n"
    "flat out vec4 v_bg;\n"
    "flat out uint v_flags;\n"
    "out vec2 v_local;\n"
    "void main() {\n"
    "  int id = gl_VertexID;\n"
    "  vec2 corner = vec2((id == 1 || id == 2 || id == 4) ? 1.0 : 0.0, (id == 2 || id == 4 || id == 5) ? 1.0 : 0.0);\n"
    "  uint cells = (a_flags >> 4u) & 3u;\n"
    "  if (cells == 0u) { gl_Position = vec4(-2.0, -2.0, 0.0, 1.0); return; }\n"
    "  vec2 size = vec2(u_cell.x * float(cells), u_cell.y);\n"
    "  vec2 px = u_origin + vec2(a_cell.xy) * u_cell + corner * size;\n"
    "  v_local = corner * size;\n"
    "  v_atlas = a_cell.zw;\n"
    "  v_fg = a_fg; v_bg = a_bg; v_flags = a_flags;\n"
    "  gl_Position = vec4(px.x / u_viewport.x * 2.0 - 1.0, 1.0 - px.y / u_viewport.y * 2.0, 0.0, 1.0);\n"
    "}\n";

static const char *const CELL_FS =
    "uniform sampler2D u_atlas;\n"
    "uniform vec2 u_cell;\n"
    "flat in uvec2 v_atlas;\n"
    "flat in vec4 v_fg;\n"
    "flat in vec4 v_bg;\n"
    "flat in uint v_flags;\n"
    "in vec2 v_local;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() {\n"
    "  ivec2 p = ivec2(floor(v_local));\n"
    "  int cw = int(u_cell.x), ch = int(u_cell.y);\n"
    "  if ((v_flags & 256u) != 0u) {\n"
    "    int bar = cw >= 14 ? 2 : 1;\n"
    "    if (p.x >= bar) discard;\n"
    "    o_color = vec4(v_fg.rgb, 1.0); return;\n"
    "  }\n"
    "  vec3 c = v_bg.rgb;\n"
    "  int slot_w = int((v_flags >> 6u) & 3u) * cw;\n"
    "  if ((v_flags & 1u) != 0u && p.x < slot_w) {\n"
    "    vec4 g = texelFetch(u_atlas, ivec2(v_atlas) + p, 0);\n"
    "    if ((v_flags & 2u) != 0u) c = mix(c, g.rgb, g.a); else c = mix(c, v_fg.rgb, g.a);\n"
    "  }\n"
    "  int underline_y = ch - 1 - (ch >= 24 ? 2 : 1);\n"
    "  if (((v_flags & 4u) != 0u && p.y == underline_y) || ((v_flags & 8u) != 0u && p.y == ch / 2)) c = v_fg.rgb;\n"
    "  o_color = vec4(c, 1.0);\n"
    "}\n";

static const char *const IMAGE_VS =
    "uniform vec4 u_rect;\n"
    "uniform vec2 u_viewport;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  int id = gl_VertexID;\n"
    "  vec2 corner = vec2((id == 1 || id == 2 || id == 4) ? 1.0 : 0.0, (id == 2 || id == 4 || id == 5) ? 1.0 : 0.0);\n"
    "  vec2 px = u_rect.xy + corner * u_rect.zw;\n"
    "  v_uv = corner;\n"
    "  gl_Position = vec4(px.x / u_viewport.x * 2.0 - 1.0, 1.0 - px.y / u_viewport.y * 2.0, 0.0, 1.0);\n"
    "}\n";

static const char *const IMAGE_FS =
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() { o_color = texture(u_tex, v_uv); }\n";

static GLuint compile(GpuImpl *g, GLenum type, const char *body, char *err, size_t err_size) {
    const char *header = g->es ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
                               : "#version 330 core\n";
    const char *sources[2] = {header, body};
    GLuint shader = g->gl.CreateShader(type);
    g->gl.ShaderSource(shader, 2, sources, NULL);
    g->gl.CompileShader(shader);
    GLint ok = 0;
    g->gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        g->gl.GetShaderInfoLog(shader, sizeof(log), NULL, log);
        tui_errf(err, err_size, "shader: %s", log);
        g->gl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint link_program(GpuImpl *g, const char *vs, const char *fs, char *err, size_t err_size) {
    GLuint v = compile(g, GL_VERTEX_SHADER, vs, err, err_size);
    if (!v) return 0;
    GLuint f = compile(g, GL_FRAGMENT_SHADER, fs, err, err_size);
    if (!f) { g->gl.DeleteShader(v); return 0; }
    GLuint p = g->gl.CreateProgram();
    g->gl.AttachShader(p, v);
    g->gl.AttachShader(p, f);
    g->gl.LinkProgram(p);
    g->gl.DeleteShader(v);
    g->gl.DeleteShader(f);
    GLint ok = 0;
    g->gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        g->gl.GetProgramInfoLog(p, sizeof(log), NULL, log);
        tui_errf(err, err_size, "link: %s", log);
        g->gl.DeleteProgram(p);
        return 0;
    }
    return p;
}

/* ---------------------------------------------------------------- context */

static bool make_current(GpuImpl *g) {
    if (g->egl) return g->lib.eglMakeCurrent(g->egl_dpy, NULL, NULL, g->egl_ctx) != 0;
    return g->lib.glXMakeCurrent(g->dpy, g->win, g->glx) != 0;
}

static void release_current(GpuImpl *g) {
    if (g->egl) (void)g->lib.eglMakeCurrent(g->egl_dpy, NULL, NULL, NULL);
    else (void)g->lib.glXMakeCurrent(g->dpy, None, NULL);
}

static int create_egl(GpuImpl *g, char *err, size_t err_size) {
    if (load_egl(&g->lib, err, err_size) != 0) return -1;
    Lib *L = &g->lib;
    EGLDisplay dpy = NULL;
    if (L->eglGetPlatformDisplayEXT) dpy = L->eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    if (!dpy) dpy = L->eglGetDisplay(NULL);
    EGLint major = 0, minor = 0;
    if (!dpy || !L->eglInitialize(dpy, &major, &minor)) { tui_errf(err, err_size, "eglInitialize failed"); return -1; }
    const char *ext = L->eglQueryString(dpy, 0x3055 /* EGL_EXTENSIONS */);
    if (!ext || !strstr(ext, "EGL_KHR_surfaceless_context")) {
        L->eglTerminate(dpy);
        tui_errf(err, err_size, "EGL_KHR_surfaceless_context missing");
        return -1;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool es = attempt == 1;
        if (!L->eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API)) continue;
        const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                   es ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT, EGL_NONE};
        EGLConfig config = NULL;
        EGLint n = 0;
        if (!L->eglChooseConfig(dpy, cfg_attr, &config, 1, &n) || n < 1) continue;
        const EGLint gl_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
                                  EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
        const EGLint es_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
        EGLContext ctx = L->eglCreateContext(dpy, config, NULL, es ? es_attr : gl_attr);
        if (!ctx) continue;
        g->egl = true;
        g->es = es;
        g->egl_dpy = dpy;
        g->egl_ctx = ctx;
        if (!make_current(g)) {
            L->eglDestroyContext(dpy, ctx);
            g->egl_ctx = NULL;
            continue;
        }
        return 0;
    }
    L->eglTerminate(dpy);
    tui_errf(err, err_size, "no EGL OpenGL 3.3 / ES 3.0 context");
    return -1;
}

static double detect_scale(GpuImpl *g, double requested) {
    if (requested > 0) return requested;
    const char *env = getenv("LIBTUI_SCALE");
    if (!env || !*env) env = getenv("GDK_SCALE");
    if (env && *env && atof(env) > 0) return atof(env);
    if (g->dpy) {
        const char *rm = g->lib.XResourceManagerString(g->dpy);
        const char *dpi = rm ? strstr(rm, "Xft.dpi:") : NULL;
        if (dpi) {
            double v = atof(dpi + 8);
            if (v >= 48 && v <= 960) return v / 96.0;
        }
    }
    return 1.0;
}

static int create_window(GpuImpl *g, TuiBackend *backend, int width, int height, bool mapped, char *err, size_t err_size) {
    Lib *L = &g->lib;
    int screen = L->XDefaultScreen(g->dpy);
    static const int fb_attr[] = {GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE,
                                  GLX_RGBA_BIT, GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                                  GLX_BLUE_SIZE, 8, GLX_DOUBLEBUFFER, True, None};
    int count = 0;
    GLXFBConfig *configs = L->glXChooseFBConfig(g->dpy, screen, fb_attr, &count);
    if (!configs || count < 1) { tui_errf(err, err_size, "no GLX framebuffer config"); return -1; }
    g->fbconfig = configs[0];
    L->XFree(configs);
    XVisualInfo *vi = L->glXGetVisualFromFBConfig(g->dpy, g->fbconfig);
    if (!vi) { tui_errf(err, err_size, "no GLX visual"); return -1; }
    Window root = L->XRootWindow(g->dpy, screen);
    g->colormap = L->XCreateColormap(g->dpy, root, vi->visual, AllocNone);
    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof(swa));
    swa.colormap = g->colormap;
    swa.background_pixel = tui_role(TUI_BASE);
    swa.event_mask = KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                     StructureNotifyMask | ExposureMask | FocusChangeMask;
    g->win = L->XCreateWindow(g->dpy, root, 0, 0, (unsigned)width, (unsigned)height, 0, vi->depth, InputOutput,
                              vi->visual, CWColormap | CWEventMask | CWBackPixel, &swa);
    L->XFree(vi);
    if (!g->win) { tui_errf(err, err_size, "XCreateWindow failed"); return -1; }
    L->XStoreName(g->dpy, g->win, backend->title);
    g->wm_delete = L->XInternAtom(g->dpy, "WM_DELETE_WINDOW", False);
    L->XSetWMProtocols(g->dpy, g->win, &g->wm_delete, 1);
    XSizeHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = PResizeInc | PMinSize;
    hints.width_inc = g->cell_w;
    hints.height_inc = g->cell_h;
    hints.min_width = g->cell_w * 20;
    hints.min_height = g->cell_h * 6;
    L->XSetWMNormalHints(g->dpy, g->win, &hints);
    g->clipboard = L->XInternAtom(g->dpy, "CLIPBOARD", False);
    g->utf8 = L->XInternAtom(g->dpy, "UTF8_STRING", False);
    g->targets = L->XInternAtom(g->dpy, "TARGETS", False);
    g->selection_prop = L->XInternAtom(g->dpy, "LIBTUI_SELECTION", False);
    /* IME */
    g->im = L->XOpenIM(g->dpy, NULL, NULL, NULL);
    if (g->im) {
        g->ic = L->XCreateIC(g->im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow, g->win,
                             XNFocusWindow, g->win, (char *)NULL);
        if (g->ic) L->XSetICFocus(g->ic);
    }
    for (int attempt = 0; attempt < 2 && !g->glx; ++attempt) {
        bool es = attempt == 1;
        if (es) {
            const char *ext = L->glXQueryExtensionsString(g->dpy, screen);
            if (!ext || !strstr(ext, "GLX_EXT_create_context_es2_profile")) break;
        }
        const int attr[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 3, GLX_CONTEXT_MINOR_VERSION_ARB, es ? 0 : 3,
                            GLX_CONTEXT_PROFILE_MASK_ARB, es ? GLX_CONTEXT_ES2_PROFILE_BIT_EXT : GLX_CONTEXT_CORE_PROFILE_BIT_ARB,
                            None};
        g->glx = L->glXCreateContextAttribsARB(g->dpy, g->fbconfig, NULL, True, attr);
        g->es = es;
    }
    if (!g->glx) { tui_errf(err, err_size, "no OpenGL 3.3 / ES 3.0 context"); return -1; }
    if (mapped) L->XMapWindow(g->dpy, g->win);
    L->XSync(g->dpy, False);
    if (!make_current(g)) { tui_errf(err, err_size, "glXMakeCurrent failed"); return -1; }
    if (!backend->options.no_vsync) {
        if (L->glXSwapIntervalEXT) L->glXSwapIntervalEXT(g->dpy, g->win, 1);
        else if (L->glXSwapIntervalMESA) (void)L->glXSwapIntervalMESA(1);
    }
    return 0;
}

/* ---------------------------------------------------------------- resources */

static void upload_atlas(GpuImpl *g) {
    TuiAtlas *a = g->atlas;
    GL *G = &g->gl;
    G->ActiveTexture(GL_TEXTURE0);
    G->BindTexture(GL_TEXTURE_2D, g->atlas_tex);
    G->PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (a->width != g->atlas_tex_w || a->height != g->atlas_tex_h) {
        G->TexImage2D(GL_TEXTURE_2D, 0, (GLint)GL_RGBA8, a->width, a->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, a->pixels);
        g->atlas_tex_w = a->width;
        g->atlas_tex_h = a->height;
    } else if (a->dirty && a->dirty_y1 > a->dirty_y0) {
        int y0 = a->dirty_y0 < 0 ? 0 : a->dirty_y0, y1 = a->dirty_y1 > a->height ? a->height : a->dirty_y1;
        G->TexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, a->width, y1 - y0, GL_RGBA, GL_UNSIGNED_BYTE,
                         a->pixels + (size_t)y0 * (size_t)a->width * 4);
    }
    a->dirty = false;
}

static GLuint make_target(GpuImpl *g, GLuint *tex, int w, int h) {
    GL *G = &g->gl;
    GLuint fbo = 0;
    G->GenTextures(1, tex);
    G->BindTexture(GL_TEXTURE_2D, *tex);
    G->TexImage2D(GL_TEXTURE_2D, 0, (GLint)GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    G->GenFramebuffers(1, &fbo);
    G->BindFramebuffer(GL_FRAMEBUFFER, fbo);
    G->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    if (G->CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 0;
    TuiColor base = tui_role(TUI_BASE);
    G->ClearColor(((base >> 16) & 0xff) / 255.0f, ((base >> 8) & 0xff) / 255.0f, (base & 0xff) / 255.0f, 1.0f);
    G->Viewport(0, 0, w, h);
    G->Clear(GL_COLOR_BUFFER_BIT);
    return fbo;
}

static int ensure_targets(GpuImpl *g, int w, int h) {
    if (g->fbo && g->fbo_w == w && g->fbo_h == h) return 0;
    GL *G = &g->gl;
    if (g->fbo) { G->DeleteFramebuffers(1, &g->fbo); G->DeleteTextures(1, &g->fbo_tex); }
    if (g->screen_fbo) { G->DeleteFramebuffers(1, &g->screen_fbo); G->DeleteTextures(1, &g->screen_tex); }
    g->fbo = make_target(g, &g->fbo_tex, w, h);
    g->screen_fbo = make_target(g, &g->screen_tex, w, h);
    g->fbo_w = w;
    g->fbo_h = h;
    return g->fbo && g->screen_fbo ? 0 : -1;
}

static void bind_instance_attribs(GpuImpl *g, GLuint vbo, size_t first) {
    GL *G = &g->gl;
    G->BindBuffer(GL_ARRAY_BUFFER, vbo);
    const char *base = (const char *)(first * sizeof(Instance));
    G->VertexAttribIPointer(0, 4, GL_UNSIGNED_SHORT, sizeof(Instance), base);
    G->VertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, 1, sizeof(Instance), base + 8);
    G->VertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, sizeof(Instance), base + 12);
    G->VertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(Instance), base + 16);
}

static int gl_setup(GpuImpl *g, char *err, size_t err_size) {
    if (load_gl(g, err, err_size) != 0) return -1;
    GL *G = &g->gl;
    g->program = link_program(g, CELL_VS, CELL_FS, err, err_size);
    if (!g->program) return -1;
    g->image_program = link_program(g, IMAGE_VS, IMAGE_FS, err, err_size);
    if (!g->image_program) return -1;
    g->u_cell = G->GetUniformLocation(g->program, "u_cell");
    g->u_viewport = G->GetUniformLocation(g->program, "u_viewport");
    g->u_atlas = G->GetUniformLocation(g->program, "u_atlas");
    g->u_origin = G->GetUniformLocation(g->program, "u_origin");
    g->i_rect = G->GetUniformLocation(g->image_program, "u_rect");
    g->i_viewport = G->GetUniformLocation(g->image_program, "u_viewport");
    g->i_tex = G->GetUniformLocation(g->image_program, "u_tex");
    G->GenVertexArrays(1, &g->vao);
    G->BindVertexArray(g->vao);
    G->GenBuffers(1, &g->vbo);
    G->GenBuffers(1, &g->cursor_vbo);
    G->BindBuffer(GL_ARRAY_BUFFER, g->cursor_vbo);
    G->BufferData(GL_ARRAY_BUFFER, sizeof(Instance), NULL, GL_DYNAMIC_DRAW);
    for (GLuint i = 0; i < 4; ++i) {
        G->EnableVertexAttribArray(i);
        G->VertexAttribDivisor(i, 1);
    }
    G->GenVertexArrays(1, &g->image_vao);
    G->GenTextures(1, &g->atlas_tex);
    G->BindTexture(GL_TEXTURE_2D, g->atlas_tex);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g->atlas_tex_w = g->atlas_tex_h = 0;
    return 0;
}

static int open_font(GpuImpl *g, TuiBackend *backend, char *err, size_t err_size) {
    TuiFontOptions fo = backend->options.font;
    fo.family = backend->font_family[0] ? backend->font_family : NULL;
    fo.scale = g->scale;
    char font_err[256] = "";
    TuiFont *font = tui_font_open(&fo, font_err, sizeof(font_err));
    if (!font) { tui_errf(err, err_size, "font: %s", font_err); return -1; }
    TuiAtlas *atlas = tui_atlas_new(font);
    if (!atlas) { tui_font_close(font); tui_errf(err, err_size, "atlas allocation failed"); return -1; }
    tui_atlas_free(g->atlas);
    tui_font_close(g->font);
    g->font = font;
    g->atlas = atlas;
    tui_font_cell_size(font, &g->cell_w, &g->cell_h);
    g->atlas_tex_w = g->atlas_tex_h = 0;   /* full upload */
    backend->caps.cell_w = g->cell_w;
    backend->caps.cell_h = g->cell_h;
    backend->caps.scale = g->scale;
    (void)snprintf(backend->caps.font_engine, sizeof(backend->caps.font_engine), "%s", tui_font_engine(font));
    return 0;
}

static void update_grid(GpuImpl *g) {
    g->cols = g->px_w / g->cell_w;
    g->rows = g->px_h / g->cell_h;
    if (g->cols < 1) g->cols = 1;
    if (g->rows < 1) g->rows = 1;
}

/* ---------------------------------------------------------------- open/close */

static void gpu_destroy(GpuImpl *g) {
    if (!g) return;
    if (g->dpy || g->egl_dpy) {
        if (make_current(g) && g->gl.DeleteProgram) {
            GL *G = &g->gl;
            if (g->program) G->DeleteProgram(g->program);
            if (g->image_program) G->DeleteProgram(g->image_program);
            if (g->vbo) G->DeleteBuffers(1, &g->vbo);
            if (g->cursor_vbo) G->DeleteBuffers(1, &g->cursor_vbo);
            if (g->vao) G->DeleteVertexArrays(1, &g->vao);
            if (g->image_vao) G->DeleteVertexArrays(1, &g->image_vao);
            if (g->atlas_tex) G->DeleteTextures(1, &g->atlas_tex);
            if (g->fbo) { G->DeleteFramebuffers(1, &g->fbo); G->DeleteTextures(1, &g->fbo_tex); }
            if (g->screen_fbo) { G->DeleteFramebuffers(1, &g->screen_fbo); G->DeleteTextures(1, &g->screen_tex); }
            for (size_t i = 0; i < g->placement_count; ++i)
                if (g->placement_tex[i]) G->DeleteTextures(1, &g->placement_tex[i]);
            release_current(g);
        }
    }
    for (size_t i = 0; i < g->placement_count; ++i) tui_image_free(g->placements[i].image);
    if (g->egl_ctx) g->lib.eglDestroyContext(g->egl_dpy, g->egl_ctx);
    if (g->egl_dpy) g->lib.eglTerminate(g->egl_dpy);
    if (g->dpy) {
        if (g->glx) g->lib.glXDestroyContext(g->dpy, g->glx);
        if (g->ic) g->lib.XDestroyIC(g->ic);
        if (g->im) g->lib.XCloseIM(g->im);
        if (g->win) g->lib.XDestroyWindow(g->dpy, g->win);
        if (g->colormap) g->lib.XFreeColormap(g->dpy, g->colormap);
        g->lib.XCloseDisplay(g->dpy);
    }
    tui_atlas_free(g->atlas);
    tui_font_close(g->font);
    free(g->instances);
    free(g->clip_text);
    if (g->wake[0] >= 0) close(g->wake[0]);
    if (g->wake[1] >= 0) close(g->wake[1]);
    /* GL/X libraries stay loaded: drivers register atexit handlers. */
    pthread_mutex_destroy(&g->lock);
    free(g);
}

static int gpu_open(TuiBackend *backend, const TuiOptions *options, char *err, size_t err_size) {
    GpuImpl *g = calloc(1, sizeof(*g));
    if (!g) return -1;
    g->wake[0] = g->wake[1] = -1;
    pthread_mutex_init(&g->lock, NULL);
    backend->impl = g;
    g->headless = options->headless;
    if (pipe(g->wake) != 0) { tui_errf(err, err_size, "pipe failed"); goto fail; }
    for (int i = 0; i < 2; ++i) {
        (void)fcntl(g->wake[i], F_SETFL, fcntl(g->wake[i], F_GETFL) | O_NONBLOCK);
        (void)fcntl(g->wake[i], F_SETFD, FD_CLOEXEC);
    }
    const char *display = getenv("DISPLAY");
    bool have_display = display && *display;
    if (!g->headless && !have_display) { tui_errf(err, err_size, "no display (DISPLAY is not set)"); goto fail; }
    int want_cols = options->cols > 0 ? options->cols : 120;
    int want_rows = options->rows > 0 ? options->rows : 36;
    char reason[256] = "";
    if (g->headless) {
        /* offscreen: EGL surfaceless first, then an unmapped GLX window */
        g->scale = options->font.scale > 0 ? options->font.scale : 1.0;
        if (open_font(g, backend, err, err_size) != 0) goto fail;
        if (create_egl(g, reason, sizeof(reason)) != 0) {
            if (!have_display) { tui_errf(err, err_size, "headless: %s", reason); goto fail; }
            if (load_x11(&g->lib, err, err_size) != 0 || load_glx(&g->lib, err, err_size) != 0) goto fail;
            g->lib.XInitThreads();
            g->dpy = g->lib.XOpenDisplay(NULL);
            if (!g->dpy) { tui_errf(err, err_size, "cannot open display"); goto fail; }
            if (create_window(g, backend, want_cols * g->cell_w, want_rows * g->cell_h, false, err, err_size) != 0) goto fail;
        }
        g->px_w = want_cols * g->cell_w;
        g->px_h = want_rows * g->cell_h;
        (void)snprintf(backend->caps.window_system, sizeof(backend->caps.window_system), "%s",
                       g->egl ? "egl-surfaceless" : "x11-hidden");
    } else {
        if (load_x11(&g->lib, err, err_size) != 0 || load_glx(&g->lib, err, err_size) != 0) goto fail;
        g->lib.XInitThreads();
        g->dpy = g->lib.XOpenDisplay(NULL);
        if (!g->dpy) { tui_errf(err, err_size, "cannot open display %s", display); goto fail; }
        g->scale = detect_scale(g, options->font.scale);
        if (open_font(g, backend, err, err_size) != 0) goto fail;
        g->px_w = want_cols * g->cell_w;
        g->px_h = want_rows * g->cell_h;
        if (create_window(g, backend, g->px_w, g->px_h, true, err, err_size) != 0) goto fail;
        (void)snprintf(backend->caps.window_system, sizeof(backend->caps.window_system), "x11");
    }
    if (gl_setup(g, err, err_size) != 0) goto fail;
    update_grid(g);
    const char *version = (const char *)g->gl.GetString(GL_VERSION);
    const char *renderer = (const char *)g->gl.GetString(GL_RENDERER);
    (void)snprintf(backend->caps.gl_version, sizeof(backend->caps.gl_version), "%s", version ? version : "?");
    (void)snprintf(backend->caps.gl_renderer, sizeof(backend->caps.gl_renderer), "%s", renderer ? renderer : "?");
    release_current(g);
    backend->caps.gpu = true;
    backend->caps.headless = g->headless;
    backend->caps.color_depth = 24;
    backend->caps.mouse = true;
    backend->caps.focus_events = true;
    backend->caps.vulkan = false;
    (void)snprintf(backend->caps.terminal, sizeof(backend->caps.terminal), "%s", "window");
    return 0;
fail:
    gpu_destroy(g);
    backend->impl = NULL;
    return -1;
}

static void gpu_close(TuiBackend *backend) {
    gpu_destroy(backend->impl);
    backend->impl = NULL;
}

static void gpu_size(TuiBackend *backend, int *cols, int *rows) {
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    *cols = g->cols;
    *rows = g->rows;
    pthread_mutex_unlock(&g->lock);
}

/* ---------------------------------------------------------------- present */

static void fill_instance(GpuImpl *g, Instance *in, const TuiCell *c, int x, int y, const TuiGlyphSlot *shaped) {
    TuiColor fg = tui_cell_fg(c), bg = tui_cell_bg(c);
    in->cx = (uint16_t)x;
    in->cy = (uint16_t)y;
    in->fg[0] = (uint8_t)(fg >> 16); in->fg[1] = (uint8_t)(fg >> 8); in->fg[2] = (uint8_t)fg; in->fg[3] = 255;
    in->bg[0] = (uint8_t)(bg >> 16); in->bg[1] = (uint8_t)(bg >> 8); in->bg[2] = (uint8_t)bg; in->bg[3] = 255;
    uint32_t flags = (uint32_t)(c->width & 3) << 4;
    const TuiGlyphSlot *slot = c->width ? (shaped ? shaped : tui_atlas_glyph(g->atlas, g->font, c->cp, c->attr)) : NULL;
    if (slot) {
        flags |= F_GLYPH | (uint32_t)(slot->cells & 3) << 6;
        if (slot->color) flags |= F_COLOR;
        in->ax = (uint16_t)slot->x;
        in->ay = (uint16_t)slot->y;
    } else {
        in->ax = in->ay = 0;
    }
    if (c->attr & TUI_ATTR_UNDERLINE) flags |= F_UNDER;
    if (c->attr & TUI_ATTR_STRIKE) flags |= F_STRIKE;
    in->flags = flags;
}

static void fill_row(GpuImpl *g, const TuiBuffer *back, int y) {
    const TuiCell *cells = &back->cells[(size_t)y * (size_t)back->cols];
    const TuiGlyphSlot *shaped[4096];
    int n = back->cols < 4096 ? back->cols : 4096;
    bool any = tui_font_shape_row(g->font, g->atlas, cells, n, shaped) > 0;
    Instance *row = &g->instances[(size_t)y * (size_t)back->cols];
    for (int x = 0; x < back->cols; ++x)
        fill_instance(g, &row[x], &cells[x], x, y, any && x < n ? shaped[x] : NULL);
}

static void draw_cells(GpuImpl *g, GLuint vbo, size_t first, size_t count, int vw, int vh) {
    GL *G = &g->gl;
    G->UseProgram(g->program);
    G->BindVertexArray(g->vao);
    G->Uniform2f(g->u_cell, (GLfloat)g->cell_w, (GLfloat)g->cell_h);
    G->Uniform2f(g->u_viewport, (GLfloat)vw, (GLfloat)vh);
    G->Uniform2f(g->u_origin, 0, 0);
    G->Uniform1i(g->u_atlas, 0);
    G->ActiveTexture(GL_TEXTURE0);
    G->BindTexture(GL_TEXTURE_2D, g->atlas_tex);
    bind_instance_attribs(g, vbo, first);
    G->DrawArraysInstanced(GL_TRIANGLES, 0, 6, (GLsizei)count);
}

static void draw_placements(GpuImpl *g, int vw, int vh) {
    GL *G = &g->gl;
    if (!g->placement_count) return;
    G->UseProgram(g->image_program);
    G->BindVertexArray(g->image_vao);
    G->Uniform2f(g->i_viewport, (GLfloat)vw, (GLfloat)vh);
    G->Uniform1i(g->i_tex, 0);
    G->Enable(GL_BLEND);
    G->BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (size_t i = 0; i < g->placement_count; ++i) {
        TuiPlacement *p = &g->placements[i];
        if (!g->placement_tex[i]) {
            G->GenTextures(1, &g->placement_tex[i]);
            G->BindTexture(GL_TEXTURE_2D, g->placement_tex[i]);
            G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            G->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            G->TexImage2D(GL_TEXTURE_2D, 0, (GLint)GL_RGBA8, p->image->width, p->image->height, 0, GL_RGBA,
                          GL_UNSIGNED_BYTE, p->image->rgba);
        }
        double w = p->cells.w * g->cell_w, h = p->cells.h * g->cell_h;
        double s = fmin(w / p->image->width, h / p->image->height);
        double dw = p->image->width * s, dh = p->image->height * s;
        double x = p->cells.x * g->cell_w + (w - dw) / 2, y = p->cells.y * g->cell_h + (h - dh) / 2;
        G->ActiveTexture(GL_TEXTURE0);
        G->BindTexture(GL_TEXTURE_2D, g->placement_tex[i]);
        G->Uniform4f(g->i_rect, (GLfloat)x, (GLfloat)y, (GLfloat)dw, (GLfloat)dh);
        G->DrawArrays(GL_TRIANGLES, 0, 6);
    }
    G->Disable(GL_BLEND);
}

static int gpu_present(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back, const TuiSpan *spans,
                       size_t count, const TuiCursor *cursor, bool full) {
    (void)front;
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    if (!make_current(g)) { pthread_mutex_unlock(&g->lock); return -1; }
    GL *G = &g->gl;
    int vw = back->cols * g->cell_w, vh = back->rows * g->cell_h;
    size_t cells = (size_t)back->cols * (size_t)back->rows;
    if (cells > g->instance_capacity || back->cols != g->grid_cols || back->rows != g->grid_rows) {
        Instance *next = realloc(g->instances, cells * sizeof(*next));
        if (!next) { release_current(g); pthread_mutex_unlock(&g->lock); return -1; }
        g->instances = next;
        if (cells > g->instance_capacity) {
            G->BindBuffer(GL_ARRAY_BUFFER, g->vbo);
            G->BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(cells * sizeof(Instance)), NULL, GL_DYNAMIC_DRAW);
            g->instance_capacity = cells;
        }
        g->grid_cols = back->cols;
        g->grid_rows = back->rows;
        full = true;
    }
    if (ensure_targets(g, vw, vh) != 0) { release_current(g); pthread_mutex_unlock(&g->lock); return -1; }
    if (g->placements_dirty) full = true;
    /* dirty rows */
    int y0 = back->rows, y1 = -1;
    unsigned char *dirty = calloc((size_t)back->rows, 1);
    if (!dirty) { release_current(g); pthread_mutex_unlock(&g->lock); return -1; }
    if (full) {
        memset(dirty, 1, (size_t)back->rows);
        y0 = 0;
        y1 = back->rows - 1;
    } else {
        for (size_t i = 0; i < count; ++i) {
            int r = spans[i].row;
            if (r < 0 || r >= back->rows) continue;
            dirty[r] = 1;
            if (r < y0) y0 = r;
            if (r > y1) y1 = r;
        }
    }
    for (int y = y0; y <= y1; ++y)
        if (dirty[y]) fill_row(g, back, y);
    upload_atlas(g);
    G->BindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    G->Viewport(0, 0, vw, vh);
    if (y1 >= y0) {
        G->BindBuffer(GL_ARRAY_BUFFER, g->vbo);
        size_t first = (size_t)y0 * (size_t)back->cols, n = (size_t)(y1 - y0 + 1) * (size_t)back->cols;
        G->BufferSubData(GL_ARRAY_BUFFER, (GLintptr)(first * sizeof(Instance)), (GLsizeiptr)(n * sizeof(Instance)),
                         g->instances + first);
        /* draw contiguous groups of dirty rows */
        int y = y0;
        while (y <= y1) {
            if (!dirty[y]) { ++y; continue; }
            int start = y;
            while (y <= y1 && dirty[y]) ++y;
            draw_cells(g, g->vbo, (size_t)start * (size_t)back->cols, (size_t)(y - start) * (size_t)back->cols, vw, vh);
        }
        /* images over dirty rows are drawn again */
        bool overlap = full;
        for (size_t i = 0; i < g->placement_count && !overlap; ++i)
            for (int r = g->placements[i].cells.y; r < g->placements[i].cells.y + g->placements[i].cells.h; ++r)
                if (r >= 0 && r < back->rows && dirty[r]) overlap = true;
        if (overlap) draw_placements(g, vw, vh);
    }
    free(dirty);
    g->placements_dirty = false;
    /* screen = cells + cursor */
    G->BindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
    G->BindFramebuffer(GL_DRAW_FRAMEBUFFER, g->screen_fbo);
    G->BlitFramebuffer(0, 0, vw, vh, 0, 0, vw, vh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    G->BindFramebuffer(GL_FRAMEBUFFER, g->screen_fbo);
    if (cursor && cursor->visible && cursor->x >= 0 && cursor->y >= 0 && cursor->x < back->cols && cursor->y < back->rows) {
        TuiCell c = back->cells[(size_t)cursor->y * (size_t)back->cols + (size_t)cursor->x];
        if (c.width) {
            Instance in;
            if (cursor->block) c.attr ^= TUI_ATTR_REVERSE;
            fill_instance(g, &in, &c, cursor->x, cursor->y, NULL);
            if (!cursor->block) in.flags |= F_BAR;
            upload_atlas(g);
            G->BindBuffer(GL_ARRAY_BUFFER, g->cursor_vbo);
            G->BufferSubData(GL_ARRAY_BUFFER, 0, sizeof(in), &in);
            draw_cells(g, g->cursor_vbo, 0, 1, vw, vh);
        }
    }
    if (!g->headless) {
        G->BindFramebuffer(GL_READ_FRAMEBUFFER, g->screen_fbo);
        G->BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        G->Viewport(0, 0, g->px_w, g->px_h);
        TuiColor base = tui_role(TUI_BASE);
        G->ClearColor(((base >> 16) & 0xff) / 255.0f, ((base >> 8) & 0xff) / 255.0f, (base & 0xff) / 255.0f, 1.0f);
        G->Clear(GL_COLOR_BUFFER_BIT);
        /* the grid is anchored at the top-left corner of the window */
        int top = g->px_h - vh;
        G->BlitFramebuffer(0, 0, vw, vh, 0, top, vw, top + vh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        g->lib.glXSwapBuffers(g->dpy, g->win);
    } else {
        G->Finish();
    }
    release_current(g);
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static TuiImage *gpu_snapshot(TuiBackend *backend) {
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    TuiImage *image = NULL;
    if (g->screen_fbo && make_current(g)) {
        image = tui_image_new(g->fbo_w, g->fbo_h);
        if (image) {
            GL *G = &g->gl;
            G->BindFramebuffer(GL_FRAMEBUFFER, g->screen_fbo);
            G->PixelStorei(GL_PACK_ALIGNMENT, 4);
            G->ReadPixels(0, 0, g->fbo_w, g->fbo_h, GL_RGBA, GL_UNSIGNED_BYTE, image->rgba);
            /* GL rows are bottom-up */
            size_t stride = (size_t)g->fbo_w * 4;
            unsigned char *tmp = malloc(stride);
            if (tmp) {
                for (int y = 0; y < g->fbo_h / 2; ++y) {
                    unsigned char *a = image->rgba + (size_t)y * stride, *b = image->rgba + (size_t)(g->fbo_h - 1 - y) * stride;
                    memcpy(tmp, a, stride); memcpy(a, b, stride); memcpy(b, tmp, stride);
                }
                free(tmp);
            }
        }
        release_current(g);
    }
    pthread_mutex_unlock(&g->lock);
    return image;
}

/* ---------------------------------------------------------------- input */

static uint32_t map_keysym(KeySym sym) {
    switch (sym) {
    case XK_Return: case XK_KP_Enter: return TUI_KEY_ENTER;
    case XK_Tab: return TUI_KEY_TAB;
    case XK_ISO_Left_Tab: return TUI_KEY_BACKTAB;
    case XK_BackSpace: return TUI_KEY_BACKSPACE;
    case XK_Escape: return TUI_KEY_ESCAPE;
    case XK_Up: case XK_KP_Up: return TUI_KEY_UP;
    case XK_Down: case XK_KP_Down: return TUI_KEY_DOWN;
    case XK_Left: case XK_KP_Left: return TUI_KEY_LEFT;
    case XK_Right: case XK_KP_Right: return TUI_KEY_RIGHT;
    case XK_Home: case XK_KP_Home: return TUI_KEY_HOME;
    case XK_End: case XK_KP_End: return TUI_KEY_END;
    case XK_Prior: case XK_KP_Prior: return TUI_KEY_PAGE_UP;
    case XK_Next: case XK_KP_Next: return TUI_KEY_PAGE_DOWN;
    case XK_Insert: return TUI_KEY_INSERT;
    case XK_Delete: case XK_KP_Delete: return TUI_KEY_DELETE;
    default:
        if (sym >= XK_F1 && sym <= XK_F12) return TUI_KEY_F1 + (uint32_t)(sym - XK_F1);
        return 0;
    }
}

static void emit_key(TuiEmitFn emit, void *ctx, uint32_t key, uint32_t mods) {
    TuiEvent ev = {.type = TUI_EV_KEY, .key = key, .mods = mods, .time_ns = tui_now_ns()};
    emit(ctx, &ev);
}

static void request_paste(GpuImpl *g, Window win) {
    g->lib.XConvertSelection(g->dpy, g->clipboard, g->utf8, g->selection_prop, win, CurrentTime);
    g->lib.XFlush(g->dpy);
}

static void handle_selection_request(GpuImpl *g, XSelectionRequestEvent *req) {
    XEvent reply;
    memset(&reply, 0, sizeof(reply));
    reply.xselection.type = SelectionNotify;
    reply.xselection.requestor = req->requestor;
    reply.xselection.selection = req->selection;
    reply.xselection.target = req->target;
    reply.xselection.time = req->time;
    reply.xselection.property = None;
    if (req->target == g->targets) {
        Atom list[3] = {g->targets, g->utf8, XA_STRING};
        g->lib.XChangeProperty(g->dpy, req->requestor, req->property, XA_ATOM, 32, PropModeReplace,
                               (const unsigned char *)list, 3);
        reply.xselection.property = req->property;
    } else if ((req->target == g->utf8 || req->target == XA_STRING) && g->clip_text) {
        g->lib.XChangeProperty(g->dpy, req->requestor, req->property, req->target, 8, PropModeReplace,
                               (const unsigned char *)g->clip_text, (int)strlen(g->clip_text));
        reply.xselection.property = req->property;
    }
    g->lib.XSendEvent(g->dpy, req->requestor, False, 0, &reply);
    g->lib.XFlush(g->dpy);
}

static void handle_event(TuiBackend *backend, GpuImpl *g, XEvent *ev, TuiEmitFn emit, void *ctx) {
    Lib *L = &g->lib;
    if (L->XFilterEvent(ev, None)) return;   /* consumed by the input method */
    switch (ev->type) {
    case KeyPress: {
        XKeyEvent *k = &ev->xkey;
        uint32_t mods = 0;
        if (k->state & ShiftMask) mods |= TUI_MOD_SHIFT;
        if (k->state & ControlMask) mods |= TUI_MOD_CTRL;
        if (k->state & Mod1Mask) mods |= TUI_MOD_ALT;
        KeySym sym = 0;
        char text[64] = "";
        int n = 0;
        if (g->ic) {
            Status status = 0;
            n = L->Xutf8LookupString(g->ic, k, text, sizeof(text) - 1, &sym, &status);
            if (status == XBufferOverflow) n = 0;
        } else {
            n = L->XLookupString(k, text, sizeof(text) - 1, &sym, NULL);
        }
        if (n < 0) n = 0;
        text[n] = '\0';
        if ((mods & TUI_MOD_CTRL) && (mods & TUI_MOD_SHIFT) && (sym == XK_V || sym == XK_v)) {
            request_paste(g, g->win);
            return;
        }
        uint32_t special = map_keysym(sym);
        if (special) {
            if (special == TUI_KEY_BACKTAB) mods &= ~(uint32_t)TUI_MOD_SHIFT;
            emit_key(emit, ctx, special, special == TUI_KEY_ENTER || special == TUI_KEY_TAB ? mods : mods);
            return;
        }
        if (mods & (TUI_MOD_CTRL | TUI_MOD_ALT)) {
            KeySym base = L->XLookupKeysym(k, 0);
            if (base >= 0x20 && base < 0x7f) {
                emit_key(emit, ctx, (uint32_t)base, mods & ~(uint32_t)TUI_MOD_SHIFT);
                return;
            }
        }
        /* text (one or more code points: IME commit) */
        size_t i = 0;
        while (text[i]) {
            uint32_t cp;
            size_t used = tui_utf8_decode(text + i, strlen(text + i), &cp);
            if (!used) break;
            if (cp >= 0x20 && cp != 0x7f) emit_key(emit, ctx, cp, 0);
            i += used;
        }
        return;
    }
    case ButtonPress:
    case ButtonRelease: {
        XButtonEvent *b = &ev->xbutton;
        TuiEvent e = {.type = TUI_EV_MOUSE, .x = b->x / g->cell_w, .y = b->y / g->cell_h, .time_ns = tui_now_ns()};
        if (b->state & ShiftMask) e.mods |= TUI_MOD_SHIFT;
        if (b->state & ControlMask) e.mods |= TUI_MOD_CTRL;
        if (b->button >= 4 && b->button <= 7) {
            if (ev->type == ButtonRelease) return;
            static const TuiMouseAction wheel[4] = {TUI_MOUSE_WHEEL_UP, TUI_MOUSE_WHEEL_DOWN, TUI_MOUSE_WHEEL_LEFT,
                                                    TUI_MOUSE_WHEEL_RIGHT};
            e.action = wheel[b->button - 4];
        } else {
            if (b->button == 2 && ev->type == ButtonPress) {
                L->XConvertSelection(g->dpy, XA_PRIMARY, g->utf8, g->selection_prop, g->win, CurrentTime);
                L->XFlush(g->dpy);
            }
            e.action = ev->type == ButtonPress ? TUI_MOUSE_PRESS : TUI_MOUSE_RELEASE;
            e.button = b->button == 1 ? 0 : b->button == 2 ? 1 : 2;
        }
        emit(ctx, &e);
        return;
    }
    case MotionNotify: {
        XMotionEvent *m = &ev->xmotion;
        TuiEvent e = {.type = TUI_EV_MOUSE, .x = m->x / g->cell_w, .y = m->y / g->cell_h, .time_ns = tui_now_ns()};
        e.action = (m->state & (Button1Mask | Button2Mask | Button3Mask)) ? TUI_MOUSE_DRAG : TUI_MOUSE_MOVE;
        emit(ctx, &e);
        return;
    }
    case ConfigureNotify: {
        pthread_mutex_lock(&g->lock);
        bool changed = ev->xconfigure.width != g->px_w || ev->xconfigure.height != g->px_h;
        g->px_w = ev->xconfigure.width;
        g->px_h = ev->xconfigure.height;
        update_grid(g);
        TuiEvent e = {.type = TUI_EV_RESIZE, .cols = g->cols, .rows = g->rows, .time_ns = tui_now_ns()};
        pthread_mutex_unlock(&g->lock);
        if (changed) emit(ctx, &e);
        return;
    }
    case Expose: {
        if (ev->xexpose.count == 0) {
            TuiEvent e = {.type = TUI_EV_RESIZE, .time_ns = tui_now_ns()};
            gpu_size(backend, &e.cols, &e.rows);
            emit(ctx, &e);   /* forces a full redraw */
        }
        return;
    }
    case FocusIn:
    case FocusOut: {
        TuiEvent e = {.type = TUI_EV_FOCUS, .focused = ev->type == FocusIn, .time_ns = tui_now_ns()};
        if (g->ic && ev->type == FocusIn) L->XSetICFocus(g->ic);
        emit(ctx, &e);
        return;
    }
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == g->wm_delete) {
            TuiEvent e = {.type = TUI_EV_QUIT, .time_ns = tui_now_ns()};
            emit(ctx, &e);
        }
        return;
    case SelectionRequest:
        handle_selection_request(g, &ev->xselectionrequest);
        return;
    case SelectionNotify: {
        if (ev->xselection.property == None) return;
        Atom type;
        int format;
        unsigned long items = 0, after = 0;
        unsigned char *data = NULL;
        if (L->XGetWindowProperty(g->dpy, g->win, g->selection_prop, 0, 1 << 22, True, AnyPropertyType, &type,
                                  &format, &items, &after, &data) == Success && data) {
            TuiEvent e = {.type = TUI_EV_PASTE, .time_ns = tui_now_ns()};
            e.text = malloc(items + 1);
            if (e.text) {
                memcpy(e.text, data, items);
                e.text[items] = '\0';
                emit(ctx, &e);
            }
            L->XFree(data);
        }
        return;
    }
    default:
        return;
    }
}

static int gpu_pump(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx) {
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    bool resized = g->resize_pending;
    g->resize_pending = false;
    pthread_mutex_unlock(&g->lock);
    if (resized) {
        TuiEvent e = {.type = TUI_EV_RESIZE, .time_ns = tui_now_ns()};
        gpu_size(backend, &e.cols, &e.rows);
        emit(ctx, &e);
    }
    struct pollfd fds[2] = {{.fd = g->wake[0], .events = POLLIN}, {.fd = -1, .events = POLLIN}};
    int nfds = 1;
    if (g->dpy) {
        while (g->lib.XPending(g->dpy) > 0) {
            XEvent ev;
            g->lib.XNextEvent(g->dpy, &ev);
            handle_event(backend, g, &ev, emit, ctx);
            timeout_ms = 0;
        }
        fds[1].fd = g->lib.XConnectionNumber(g->dpy);
        nfds = 2;
    }
    int rc = poll(fds, (nfds_t)nfds, timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    if (fds[0].revents & POLLIN) {
        char drain[64];
        while (read(g->wake[0], drain, sizeof(drain)) > 0) {}
    }
    if (g->dpy) {
        while (g->lib.XPending(g->dpy) > 0) {
            XEvent ev;
            g->lib.XNextEvent(g->dpy, &ev);
            handle_event(backend, g, &ev, emit, ctx);
        }
    }
    return 0;
}

static void gpu_wake(TuiBackend *backend) {
    GpuImpl *g = backend->impl;
    char c = 'w';
    ssize_t r = write(g->wake[1], &c, 1);
    (void)r;
}

static int gpu_image(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells) {
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    size_t slot = g->placement_count;
    for (size_t i = 0; i < g->placement_count; ++i)
        if (g->placements[i].id == id) slot = i;
    int rc = 0;
    GLuint old_tex = slot < g->placement_count ? g->placement_tex[slot] : 0;
    if (old_tex && make_current(g)) {
        g->gl.DeleteTextures(1, &old_tex);
        release_current(g);
    }
    if (!image) {
        if (slot < g->placement_count) {
            tui_image_free(g->placements[slot].image);
            --g->placement_count;
            g->placements[slot] = g->placements[g->placement_count];
            g->placement_tex[slot] = g->placement_tex[g->placement_count];
        }
    } else if (slot == g->placement_count && g->placement_count >= 16) {
        rc = -1;
    } else {
        TuiImage *copy = tui_image_new(image->width, image->height);
        if (!copy) rc = -1;
        else {
            memcpy(copy->rgba, image->rgba, (size_t)image->width * (size_t)image->height * 4);
            if (slot == g->placement_count) { ++g->placement_count; g->placements[slot].image = NULL; }
            tui_image_free(g->placements[slot].image);
            g->placements[slot] = (TuiPlacement){id, copy, cells};
            g->placement_tex[slot] = 0;
        }
    }
    g->placements_dirty = true;
    pthread_mutex_unlock(&g->lock);
    return rc;
}

static int gpu_clipboard(TuiBackend *backend, const char *text) {
    GpuImpl *g = backend->impl;
    if (!g->dpy) return -1;
    char *copy = strdup(text);
    if (!copy) return -1;
    free(g->clip_text);
    g->clip_text = copy;
    g->lib.XSetSelectionOwner(g->dpy, g->clipboard, g->win, CurrentTime);
    g->lib.XFlush(g->dpy);
    return 0;
}

static void gpu_title(TuiBackend *backend, const char *title) {
    GpuImpl *g = backend->impl;
    if (!g->dpy) return;
    g->lib.XStoreName(g->dpy, g->win, title);
    g->lib.XFlush(g->dpy);
}

static int gpu_scale(TuiBackend *backend, double scale) {
    GpuImpl *g = backend->impl;
    pthread_mutex_lock(&g->lock);
    double old = g->scale;
    g->scale = scale;
    char err[256];
    int rc = open_font(g, backend, err, sizeof(err));
    if (rc != 0) g->scale = old;
    else {
        if (g->headless) {   /* offscreen: keep the grid, grow the pixels */
            g->px_w = g->cols * g->cell_w;
            g->px_h = g->rows * g->cell_h;
        }
        update_grid(g);
        g->grid_cols = g->grid_rows = 0;   /* force a full re-upload */
        g->resize_pending = true;
    }
    pthread_mutex_unlock(&g->lock);
    gpu_wake(backend);
    return rc;
}

const TuiBackendOps TUI_GPU_OPS = {
    .name = "gpu", .open = gpu_open, .close = gpu_close, .size = gpu_size, .present = gpu_present,
    .pump = gpu_pump, .wake = gpu_wake, .snapshot = gpu_snapshot, .image = gpu_image,
    .clipboard = gpu_clipboard, .title = gpu_title, .scale = gpu_scale,
};
