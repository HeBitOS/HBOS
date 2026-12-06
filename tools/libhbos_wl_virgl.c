#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <wayland-client.h>

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif
#ifndef GL_PACK_ROW_LENGTH
#define GL_PACK_ROW_LENGTH 0x0D02
#endif
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif

#define MAX_WINDOWS 16

typedef void *(*dlsym_fn_t)(void *, const char *);
typedef EGLDisplay (*eglGetDisplay_fn_t)(EGLNativeDisplayType);
typedef EGLDisplay (*eglGetPlatformDisplay_fn_t)(EGLenum, void *, const EGLAttrib *);
typedef EGLDisplay (*eglGetPlatformDisplayEXT_fn_t)(EGLenum, void *, const EGLint *);
typedef void *(*eglGetProcAddress_fn_t)(const char *);
typedef EGLBoolean (*eglInitialize_fn_t)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*eglChooseConfig_fn_t)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLBoolean (*eglGetConfigAttrib_fn_t)(EGLDisplay, EGLConfig, EGLint, EGLint *);
typedef EGLSurface (*eglCreateWindowSurface_fn_t)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
typedef EGLSurface (*eglCreatePbufferSurface_fn_t)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLBoolean (*eglDestroySurface_fn_t)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*eglMakeCurrent_fn_t)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLContext (*eglGetCurrentContext_fn_t)(void);
typedef EGLBoolean (*eglSwapBuffers_fn_t)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*eglSwapInterval_fn_t)(EGLDisplay, EGLint);
typedef const char *(*eglQueryString_fn_t)(EGLDisplay, EGLint);

typedef void (*glReadPixels_fn_t)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef const GLubyte *(*glGetString_fn_t)(GLenum);
typedef void (*glFlush_fn_t)(void);
typedef void (*glGetIntegerv_fn_t)(GLenum, GLint *);
typedef void (*glPixelStorei_fn_t)(GLenum, GLint);
typedef void (*glBindFramebuffer_fn_t)(GLenum, GLuint);

struct hbos_wl_egl_window {
    struct wl_surface *wl_surf;
    int w;
    int h;
    int surf_w;
    int surf_h;
    int pending_resize;
    EGLConfig cfg;
    EGLSurface egl_surf;
    uint64_t swap_count;

    int shm_w;
    int shm_h;
    int shm_fd;
    void *shm_map;
    size_t shm_size;
    uint8_t *read_tmp;
    size_t read_tmp_size;
    struct wl_shm_pool *shm_pool;
    struct wl_buffer *shm_buf;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static dlsym_fn_t g_real_dlsym = NULL;

static int g_libs_ready = 0;
static void *g_lib_egl = NULL;
static void *g_lib_gl = NULL;

static eglGetDisplay_fn_t r_eglGetDisplay;
static eglGetPlatformDisplay_fn_t r_eglGetPlatformDisplay;
static eglGetPlatformDisplayEXT_fn_t r_eglGetPlatformDisplayEXT;
static eglGetProcAddress_fn_t r_eglGetProcAddress;
static eglInitialize_fn_t r_eglInitialize;
static eglChooseConfig_fn_t r_eglChooseConfig;
static eglGetConfigAttrib_fn_t r_eglGetConfigAttrib;
static eglCreatePbufferSurface_fn_t r_eglCreatePbufferSurface;
static eglDestroySurface_fn_t r_eglDestroySurface;
static eglMakeCurrent_fn_t r_eglMakeCurrent;
static eglGetCurrentContext_fn_t r_eglGetCurrentContext;
static eglSwapBuffers_fn_t r_eglSwapBuffers;
static eglSwapInterval_fn_t r_eglSwapInterval;
static eglQueryString_fn_t r_eglQueryString;

static glReadPixels_fn_t r_glReadPixels;
static glGetString_fn_t r_glGetString;
static glFlush_fn_t r_glFlush;
static glGetIntegerv_fn_t r_glGetIntegerv;
static glPixelStorei_fn_t r_glPixelStorei;
static glBindFramebuffer_fn_t r_glBindFramebuffer;

static EGLDisplay g_virgl_dpy = EGL_NO_DISPLAY;
static int g_egl_inited = 0;
static EGLint g_egl_maj = 1, g_egl_min = 5;

static struct wl_display *g_wl_dpy = NULL;
static struct wl_shm *g_wl_shm = NULL;
static struct wl_event_queue *g_wl_q = NULL;

static struct hbos_wl_egl_window *g_wins[MAX_WINDOWS];

static dlsym_fn_t get_real_dlsym(void) {
    if (!g_real_dlsym) {
        g_real_dlsym = (dlsym_fn_t)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
        if (!g_real_dlsym) {
            g_real_dlsym = (dlsym_fn_t)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        }
    }
    return g_real_dlsym;
}

static void init_libs_locked(void) {
    if (g_libs_ready) return;
    dlsym_fn_t rd = get_real_dlsym();
    if (!rd) return;

    g_lib_egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    g_lib_gl  = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);

    if (g_lib_egl) {
        r_eglGetDisplay = rd(g_lib_egl, "eglGetDisplay");
        r_eglGetPlatformDisplay = rd(g_lib_egl, "eglGetPlatformDisplay");
        r_eglGetProcAddress = rd(g_lib_egl, "eglGetProcAddress");
        r_eglInitialize = rd(g_lib_egl, "eglInitialize");
        r_eglChooseConfig = rd(g_lib_egl, "eglChooseConfig");
        r_eglGetConfigAttrib = rd(g_lib_egl, "eglGetConfigAttrib");
        r_eglCreatePbufferSurface = rd(g_lib_egl, "eglCreatePbufferSurface");
        r_eglDestroySurface = rd(g_lib_egl, "eglDestroySurface");
        r_eglMakeCurrent = rd(g_lib_egl, "eglMakeCurrent");
        r_eglGetCurrentContext = rd(g_lib_egl, "eglGetCurrentContext");
        r_eglSwapBuffers = rd(g_lib_egl, "eglSwapBuffers");
        r_eglSwapInterval = rd(g_lib_egl, "eglSwapInterval");
        r_eglQueryString = rd(g_lib_egl, "eglQueryString");
        if (r_eglGetProcAddress) {
            r_eglGetPlatformDisplayEXT =
                (eglGetPlatformDisplayEXT_fn_t)r_eglGetProcAddress("eglGetPlatformDisplayEXT");
            r_glBindFramebuffer =
                (glBindFramebuffer_fn_t)r_eglGetProcAddress("glBindFramebuffer");
        }
    }
    if (g_lib_gl) {
        r_glReadPixels = rd(g_lib_gl, "glReadPixels");
        r_glGetString = rd(g_lib_gl, "glGetString");
        r_glFlush = rd(g_lib_gl, "glFlush");
        r_glGetIntegerv = rd(g_lib_gl, "glGetIntegerv");
        r_glPixelStorei = rd(g_lib_gl, "glPixelStorei");
        if (!r_glBindFramebuffer) {
            r_glBindFramebuffer = rd(g_lib_gl, "glBindFramebuffer");
        }
    }
    g_libs_ready = 1;
}

static EGLDisplay ensure_virgl_dpy_locked(void) {
    init_libs_locked();
    if (g_virgl_dpy != EGL_NO_DISPLAY) return g_virgl_dpy;
    if (r_eglGetPlatformDisplayEXT) {
        g_virgl_dpy = r_eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA,
                                                 EGL_DEFAULT_DISPLAY, NULL);
    } else if (r_eglGetPlatformDisplay) {
        g_virgl_dpy = r_eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                              EGL_DEFAULT_DISPLAY, NULL);
    } else if (r_eglGetDisplay) {
        g_virgl_dpy = r_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    fprintf(stderr, "[HBOS-VIRGL] surfaceless egl_dpy=%p\n", (void *)g_virgl_dpy);
    return g_virgl_dpy;
}

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
    (void)data; (void)ver;
    if (strcmp(iface, "wl_shm") == 0 && !g_wl_shm) {
        g_wl_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    }
}
static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener g_reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static void ensure_wl_shm_locked(void) {
    static int tried = 0;
    if (g_wl_shm || !g_wl_dpy || tried) return;
    tried = 1;
    g_wl_q = wl_display_create_queue(g_wl_dpy);
    if (!g_wl_q) return;
    struct wl_display *wrapped = wl_proxy_create_wrapper(g_wl_dpy);
    if (!wrapped) return;
    wl_proxy_set_queue((struct wl_proxy *)wrapped, g_wl_q);
    struct wl_registry *reg = wl_display_get_registry(wrapped);
    wl_registry_add_listener(reg, &g_reg_listener, NULL);
    wl_display_flush(g_wl_dpy);
    int fd = wl_display_get_fd(g_wl_dpy);
    for (int step = 0; step < 5 && !g_wl_shm; step++) {
        if (wl_display_prepare_read_queue(g_wl_dpy, g_wl_q) == 0) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            if (poll(&pfd, 1, 20) > 0) {
                wl_display_read_events(g_wl_dpy);
            } else {
                wl_display_cancel_read(g_wl_dpy);
            }
        }
        wl_display_dispatch_queue_pending(g_wl_dpy, g_wl_q);
    }
    fprintf(stderr, "[HBOS-VIRGL] ensure_wl_shm shm=%p\n", (void *)g_wl_shm);
    wl_registry_destroy(reg);
    wl_proxy_wrapper_destroy(wrapped);
}

static void destroy_win_shm(struct hbos_wl_egl_window *win) {
    if (win->shm_buf) { wl_buffer_destroy(win->shm_buf); win->shm_buf = NULL; }
    if (win->shm_pool) { wl_shm_pool_destroy(win->shm_pool); win->shm_pool = NULL; }
    if (win->shm_map && win->shm_map != MAP_FAILED) {
        munmap(win->shm_map, win->shm_size);
        win->shm_map = NULL;
    }
    if (win->shm_fd >= 0) { close(win->shm_fd); win->shm_fd = -1; }
    win->shm_size = 0;
    win->shm_w = 0;
    win->shm_h = 0;
}

static int ensure_win_shm(struct hbos_wl_egl_window *win, int w, int h) {
    if (win->shm_buf && win->shm_w == w && win->shm_h == h) return 0;
    destroy_win_shm(win);
    if (!g_wl_shm || w <= 0 || h <= 0) return -1;
    size_t stride = (size_t)w * 4u;
    size_t sz = stride * (size_t)h;
    int fd = memfd_create("hbos-virgl-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)sz) < 0) { close(fd); return -1; }
    void *map = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(g_wl_shm, fd, (int32_t)sz);
    struct wl_buffer *buf = pool ? wl_shm_pool_create_buffer(
        pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_XRGB8888) : NULL;
    if (!buf) {
        if (pool) wl_shm_pool_destroy(pool);
        munmap(map, sz);
        close(fd);
        return -1;
    }
    win->shm_fd = fd;
    win->shm_map = map;
    win->shm_size = sz;
    win->shm_pool = pool;
    win->shm_buf = buf;
    win->shm_w = w;
    win->shm_h = h;
    return 0;
}

static struct hbos_wl_egl_window *find_win_by_egl_surf(EGLSurface s) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i] && g_wins[i]->egl_surf == s) return g_wins[i];
    }
    return NULL;
}

/* ---- Hooked wl_egl_window API ---- */

struct hbos_wl_egl_window *wl_egl_window_create(struct wl_surface *surface, int width, int height) {
    struct hbos_wl_egl_window *win = calloc(1, sizeof(*win));
    if (!win) return NULL;
    win->wl_surf = surface;
    win->w = width > 0 ? width : 1;
    win->h = height > 0 ? height : 1;
    win->shm_fd = -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_wins[i]) { g_wins[i] = win; break; }
    }
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "[HBOS-VIRGL] wl_egl_window_create surf=%p %dx%d\n",
            (void *)surface, win->w, win->h);
    return win;
}

void wl_egl_window_destroy(struct hbos_wl_egl_window *win) {
    if (!win) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i] == win) { g_wins[i] = NULL; break; }
    }
    destroy_win_shm(win);
    free(win->read_tmp);
    pthread_mutex_unlock(&g_lock);
    free(win);
}

void wl_egl_window_resize(struct hbos_wl_egl_window *win, int width, int height, int dx, int dy) {
    (void)dx; (void)dy;
    if (!win) return;
    if (width > 0 && height > 0 && (win->w != width || win->h != height)) {
        win->w = width;
        win->h = height;
        win->pending_resize = (win->w != win->surf_w || win->h != win->surf_h);
        fprintf(stderr, "[HBOS-VIRGL] wl_egl_window_resize %dx%d\n", win->w, win->h);
    }
}

void wl_egl_window_get_attached_size(struct hbos_wl_egl_window *win, int *width, int *height) {
    if (width) *width = win ? win->w : 0;
    if (height) *height = win ? win->h : 0;
}

/* ---- Hooked EGL API ---- */

EGLDisplay eglGetDisplay(EGLNativeDisplayType native_display) {
    pthread_mutex_lock(&g_lock);
    if (native_display && native_display != EGL_DEFAULT_DISPLAY && getenv("WAYLAND_DISPLAY")) {
        g_wl_dpy = (struct wl_display *)native_display;
    }
    EGLDisplay dpy = ensure_virgl_dpy_locked();
    pthread_mutex_unlock(&g_lock);
    return dpy;
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    if (platform == EGL_PLATFORM_WAYLAND_KHR || platform == EGL_PLATFORM_GBM_KHR ||
        platform == EGL_PLATFORM_SURFACELESS_MESA || getenv("WAYLAND_DISPLAY")) {
        if (platform == EGL_PLATFORM_WAYLAND_KHR && native_display) {
            g_wl_dpy = (struct wl_display *)native_display;
        }
        EGLDisplay dpy = ensure_virgl_dpy_locked();
        pthread_mutex_unlock(&g_lock);
        return dpy;
    }
    EGLDisplay dpy = r_eglGetPlatformDisplay ? r_eglGetPlatformDisplay(platform, native_display, attrib_list) : EGL_NO_DISPLAY;
    pthread_mutex_unlock(&g_lock);
    return dpy;
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    if (platform == EGL_PLATFORM_WAYLAND_KHR || platform == EGL_PLATFORM_GBM_KHR ||
        platform == EGL_PLATFORM_SURFACELESS_MESA || getenv("WAYLAND_DISPLAY")) {
        if (platform == EGL_PLATFORM_WAYLAND_KHR && native_display) {
            g_wl_dpy = (struct wl_display *)native_display;
        }
        EGLDisplay dpy = ensure_virgl_dpy_locked();
        pthread_mutex_unlock(&g_lock);
        return dpy;
    }
    EGLDisplay dpy = r_eglGetPlatformDisplayEXT ? r_eglGetPlatformDisplayEXT(platform, native_display, attrib_list) : EGL_NO_DISPLAY;
    pthread_mutex_unlock(&g_lock);
    return dpy;
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    EGLBoolean ok = EGL_FALSE;
    if (dpy != EGL_NO_DISPLAY && dpy == g_virgl_dpy) {
        if (!g_egl_inited && r_eglInitialize) {
            g_egl_inited = r_eglInitialize(dpy, &g_egl_maj, &g_egl_min) ? 1 : 0;
            fprintf(stderr, "[HBOS-VIRGL] eglInitialize=%d (%d.%d)\n",
                    g_egl_inited, g_egl_maj, g_egl_min);
        }
        ok = g_egl_inited ? EGL_TRUE : EGL_FALSE;
        if (ok) {
            if (major) *major = g_egl_maj;
            if (minor) *minor = g_egl_min;
        }
    } else if (r_eglInitialize) {
        ok = r_eglInitialize(dpy, major, minor);
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    const char *res = r_eglQueryString ? r_eglQueryString(dpy, name) : NULL;
    pthread_mutex_unlock(&g_lock);
    return res;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size, EGLint *num_config) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    EGLint mod[64];
    const EGLint *use_attr = attrib_list;
    if (dpy == g_virgl_dpy && attrib_list) {
        int out = 0;
        for (int i = 0; attrib_list[i] != EGL_NONE && out < 60; i += 2) {
            EGLint k = attrib_list[i];
            EGLint v = attrib_list[i + 1];
            if (k == EGL_SURFACE_TYPE) {
                v = (v & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
            }
            mod[out++] = k;
            mod[out++] = v;
        }
        mod[out] = EGL_NONE;
        use_attr = mod;
    }
    EGLBoolean ok = r_eglChooseConfig
        ? r_eglChooseConfig(dpy, use_attr, configs, config_size, num_config)
        : EGL_FALSE;
    static int cc_logs = 0;
    if (dpy == g_virgl_dpy && (!ok || !num_config || *num_config == 0)) {
        if (cc_logs < 4 && attrib_list) {
            cc_logs++;
            fprintf(stderr, "[HBOS-VIRGL] eglChooseConfig strict ok=%d n=%d attrs:", ok, num_config ? *num_config : -1);
            for (int i = 0; attrib_list[i] != EGL_NONE && i < 32; i += 2)
                fprintf(stderr, " 0x%x=0x%x", attrib_list[i], attrib_list[i + 1]);
            fprintf(stderr, "\n");
        }
        if (r_eglChooseConfig) {
            const EGLint fb1[] = {
                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                EGL_DEPTH_SIZE, 16, EGL_NONE
            };
            ok = r_eglChooseConfig(dpy, fb1, configs, config_size, num_config);
            if (!ok || !num_config || *num_config == 0) {
                const EGLint fb2[] = {
                    EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                    EGL_NONE
                };
                ok = r_eglChooseConfig(dpy, fb2, configs, config_size, num_config);
            }
            if (!ok || !num_config || *num_config == 0) {
                const EGLint fb3[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
                ok = r_eglChooseConfig(dpy, fb3, configs, config_size, num_config);
            }
        }
    }
    if (dpy == g_virgl_dpy && cc_logs < 4) {
        cc_logs++;
        fprintf(stderr, "[HBOS-VIRGL] eglChooseConfig -> ok=%d n=%d\n", ok, num_config ? *num_config : -1);
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    EGLBoolean ok = r_eglGetConfigAttrib ? r_eglGetConfigAttrib(dpy, config, attribute, value) : EGL_FALSE;
    if (ok && dpy == g_virgl_dpy && attribute == EGL_SURFACE_TYPE && value) {
        *value |= EGL_WINDOW_BIT;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                    EGLNativeWindowType win_handle, const EGLint *attrib_list) {
    (void)attrib_list;
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    struct hbos_wl_egl_window *win = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i] == (struct hbos_wl_egl_window *)(uintptr_t)win_handle) {
            win = g_wins[i];
            break;
        }
    }
    if (!win || !r_eglCreatePbufferSurface) {
        pthread_mutex_unlock(&g_lock);
        return EGL_NO_SURFACE;
    }
    win->cfg = config;
    win->surf_w = win->w;
    win->surf_h = win->h;
    win->pending_resize = 0;
    EGLint pbuf_attr[] = {
        EGL_WIDTH, win->surf_w,
        EGL_HEIGHT, win->surf_h,
        EGL_NONE
    };
    win->egl_surf = r_eglCreatePbufferSurface(dpy, config, pbuf_attr);
    fprintf(stderr, "[HBOS-VIRGL] eglCreateWindowSurface(pbuf) %dx%d egl_surf=%p\n",
            win->surf_w, win->surf_h, (void *)win->egl_surf);
    pthread_mutex_unlock(&g_lock);
    return win->egl_surf;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    struct hbos_wl_egl_window *win = find_win_by_egl_surf(surface);
    if (win) win->egl_surf = EGL_NO_SURFACE;
    EGLBoolean r = r_eglDestroySurface ? r_eglDestroySurface(dpy, surface) : EGL_TRUE;
    pthread_mutex_unlock(&g_lock);
    return r;
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    EGLBoolean ok = r_eglMakeCurrent ? r_eglMakeCurrent(dpy, draw, read, ctx) : EGL_FALSE;
    static int logged = 0;
    if (ok && !logged && ctx != EGL_NO_CONTEXT && r_glGetString) {
        logged = 1;
        fprintf(stderr, "[HBOS-VIRGL] GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",
                (const char *)r_glGetString(GL_VENDOR),
                (const char *)r_glGetString(GL_RENDERER),
                (const char *)r_glGetString(GL_VERSION));
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    (void)interval;
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    EGLBoolean r = r_eglSwapInterval ? r_eglSwapInterval(dpy, 0) : EGL_TRUE;
    pthread_mutex_unlock(&g_lock);
    return r;
}

static void present_pbuf_to_wayland(struct hbos_wl_egl_window *win) {
    if (!g_wl_dpy || !win->wl_surf || !r_glReadPixels) return;
    ensure_wl_shm_locked();
    if (ensure_win_shm(win, win->surf_w, win->surf_h) != 0) return;

    int w = win->surf_w;
    int h = win->surf_h;
    size_t row_bytes = (size_t)w * 4u;
    size_t total = row_bytes * (size_t)h;
    if (total > win->read_tmp_size) {
        uint8_t *p = realloc(win->read_tmp, total);
        if (!p) return;
        win->read_tmp = p;
        win->read_tmp_size = total;
    }

    GLint prev_fbo = 0, prev_pack_align = 4, prev_pack_row = 0;
    if (r_glGetIntegerv) {
        r_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_fbo);
        r_glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack_align);
        r_glGetIntegerv(GL_PACK_ROW_LENGTH, &prev_pack_row);
    }
    if (prev_fbo != 0 && r_glBindFramebuffer) {
        r_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }
    if (r_glPixelStorei) {
        r_glPixelStorei(GL_PACK_ALIGNMENT, 4);
        r_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    }

    r_glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, win->read_tmp);

    if (r_glPixelStorei) {
        r_glPixelStorei(GL_PACK_ALIGNMENT, prev_pack_align);
        r_glPixelStorei(GL_PACK_ROW_LENGTH, prev_pack_row);
    }
    if (prev_fbo != 0 && r_glBindFramebuffer) {
        r_glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_fbo);
    }

    uint8_t *dst = (uint8_t *)win->shm_map;
    for (int y = 0; y < h; y++) {
        memcpy(dst + (size_t)y * row_bytes,
               win->read_tmp + (size_t)(h - 1 - y) * row_bytes,
               row_bytes);
    }

    wl_surface_attach(win->wl_surf, win->shm_buf, 0, 0);
    wl_surface_damage(win->wl_surf, 0, 0, w, h);
    wl_surface_commit(win->wl_surf);
    wl_display_flush(g_wl_dpy);
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    struct hbos_wl_egl_window *win = find_win_by_egl_surf(surface);
    if (!win) {
        EGLBoolean ok = r_eglSwapBuffers ? r_eglSwapBuffers(dpy, surface) : EGL_FALSE;
        pthread_mutex_unlock(&g_lock);
        return ok;
    }

    if (r_glFlush) r_glFlush();
    present_pbuf_to_wayland(win);
    EGLBoolean ok = r_eglSwapBuffers ? r_eglSwapBuffers(dpy, surface) : EGL_TRUE;
    win->swap_count++;
    if (win->swap_count == 1) {
        fprintf(stderr, "[HBOS-VIRGL] swap #1 pbuf->wl_shm %dx%d ok=%d\n",
                win->surf_w, win->surf_h, (int)ok);
    }

    if (win->pending_resize && r_eglCreatePbufferSurface) {
        win->pending_resize = 0;
        if (win->w != win->surf_w || win->h != win->surf_h) {
            EGLContext ctx = r_eglGetCurrentContext ? r_eglGetCurrentContext() : EGL_NO_CONTEXT;
            if (ctx != EGL_NO_CONTEXT && r_eglMakeCurrent) {
                r_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            if (win->egl_surf && r_eglDestroySurface) r_eglDestroySurface(dpy, win->egl_surf);
            win->surf_w = win->w;
            win->surf_h = win->h;
            EGLint pbuf_attr[] = {
                EGL_WIDTH, win->surf_w,
                EGL_HEIGHT, win->surf_h,
                EGL_NONE
            };
            win->egl_surf = r_eglCreatePbufferSurface(dpy, win->cfg, pbuf_attr);
            if (ctx != EGL_NO_CONTEXT && win->egl_surf != EGL_NO_SURFACE && r_eglMakeCurrent) {
                r_eglMakeCurrent(dpy, win->egl_surf, win->egl_surf, ctx);
            }
            fprintf(stderr, "[HBOS-VIRGL] resized pbuf %dx%d egl_surf=%p\n",
                    win->surf_w, win->surf_h, (void *)win->egl_surf);
        }
    }

    pthread_mutex_unlock(&g_lock);
    return EGL_TRUE;
}

static void *lookup_hook(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "eglGetDisplay") == 0) return (void *)eglGetDisplay;
    if (strcmp(name, "eglGetPlatformDisplay") == 0) return (void *)eglGetPlatformDisplay;
    if (strcmp(name, "eglGetPlatformDisplayEXT") == 0) return (void *)eglGetPlatformDisplayEXT;
    if (strcmp(name, "eglGetProcAddress") == 0) return (void *)eglGetProcAddress;
    if (strcmp(name, "eglInitialize") == 0) return (void *)eglInitialize;
    if (strcmp(name, "eglQueryString") == 0) return (void *)eglQueryString;
    if (strcmp(name, "eglChooseConfig") == 0) return (void *)eglChooseConfig;
    if (strcmp(name, "eglGetConfigAttrib") == 0) return (void *)eglGetConfigAttrib;
    if (strcmp(name, "eglCreateWindowSurface") == 0) return (void *)eglCreateWindowSurface;
    if (strcmp(name, "eglDestroySurface") == 0) return (void *)eglDestroySurface;
    if (strcmp(name, "eglMakeCurrent") == 0) return (void *)eglMakeCurrent;
    if (strcmp(name, "eglSwapBuffers") == 0) return (void *)eglSwapBuffers;
    if (strcmp(name, "eglSwapInterval") == 0) return (void *)eglSwapInterval;
    if (strcmp(name, "wl_egl_window_create") == 0) return (void *)wl_egl_window_create;
    if (strcmp(name, "wl_egl_window_destroy") == 0) return (void *)wl_egl_window_destroy;
    if (strcmp(name, "wl_egl_window_resize") == 0) return (void *)wl_egl_window_resize;
    if (strcmp(name, "wl_egl_window_get_attached_size") == 0) return (void *)wl_egl_window_get_attached_size;
    return NULL;
}

void (*eglGetProcAddress(const char *procname))(void) {
    void *h = lookup_hook(procname);
    if (h) return (void (*)(void))h;
    pthread_mutex_lock(&g_lock);
    init_libs_locked();
    void *res = r_eglGetProcAddress ? r_eglGetProcAddress(procname) : NULL;
    pthread_mutex_unlock(&g_lock);
    return (void (*)(void))res;
}

void *dlsym(void *handle, const char *name) {
    const char *sym = name;
    void *h = lookup_hook(sym);
    if (h) return h;
    dlsym_fn_t rd = get_real_dlsym();
    if (!rd) {
        void *libc = dlopen("libc.so.6", RTLD_LAZY | RTLD_NOLOAD);
        if (libc) {
            rd = (dlsym_fn_t)dlvsym(libc, "dlsym", "GLIBC_2.34");
            if (!rd) rd = (dlsym_fn_t)dlvsym(libc, "dlsym", "GLIBC_2.2.5");
        }
        if (rd) __atomic_store_n(&g_real_dlsym, rd, __ATOMIC_RELEASE);
        static int fatal_logged = 0;
        if (!rd && !fatal_logged) {
            fatal_logged = 1;
            fprintf(stderr, "[HBOS-VIRGL] FATAL: real dlsym not found (name=%s)\n", sym ? sym : "(null)");
        }
    }
    if (!rd) return NULL;
    void *res = rd(handle, sym);
    if (!res && sym && strncmp(sym, "egl", 3) == 0) {
        pthread_mutex_lock(&g_lock);
        init_libs_locked();
        void *lib_egl = g_lib_egl;
        eglGetProcAddress_fn_t gpa = r_eglGetProcAddress;
        pthread_mutex_unlock(&g_lock);
        if (lib_egl) res = rd(lib_egl, sym);
        if (!res && gpa) res = gpa(sym);
    }
    return res;
}
