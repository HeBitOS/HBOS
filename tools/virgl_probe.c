#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void *(*gbm_create_device_fn)(int);
typedef void *(*eglGetPlatformDisplayEXT_fn)(unsigned int, void *, const int *);
typedef int (*eglInitialize_fn)(void *, int *, int *);
typedef int (*eglBindAPI_fn)(unsigned int);
typedef int (*eglChooseConfig_fn)(void *, const int *, void **, int, int *);
typedef void *(*eglCreateContext_fn)(void *, void *, void *, const int *);
typedef int (*eglMakeCurrent_fn)(void *, void *, void *, void *);
typedef const unsigned char *(*glGetString_fn)(unsigned int);
typedef void *(*eglGetProcAddress_fn)(const char *);
typedef void *(*XOpenDisplay_fn)(const char *);

static void check_path(const char *p) {
    struct stat ss = {0}, ls = {0};
    char rl[128] = {0};
    int a = access(p, F_OK);
    int e_a = errno;
    int s = stat(p, &ss);
    int e_s = errno;
    int l = lstat(p, &ls);
    int e_l = errno;
    ssize_t r = readlink(p, rl, sizeof(rl) - 1);
    int e_r = errno;
    printf("PROBE path %s: F_OK=%d(%d) stat=%d(%d m=%o) lstat=%d(%d m=%o) rl=%zd(%d '%s')\n",
           p, a, e_a, s, e_s, (unsigned)ss.st_mode,
           l, e_l, (unsigned)ls.st_mode, r, e_r, r >= 0 ? rl : "");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    dup2(1, 2);

    if (argc > 1 && strcmp(argv[1], "--x11") == 0) {
        alarm(5);
        void *libx11 = dlopen("libX11.so.6", RTLD_NOW);
        XOpenDisplay_fn xopen = libx11 ? dlsym(libx11, "XOpenDisplay") : NULL;
        printf("PROBE_X11 trying XOpenDisplay(%s) sock=%d...\n",
               getenv("DISPLAY") ?: "(null)", access("/tmp/.X11-unix/X0", F_OK));
        void *xdpy = xopen ? xopen(NULL) : NULL;
        printf("PROBE_X11 XOpenDisplay=%p errno=%d\n", xdpy, errno);
        return xdpy ? 0 : 1;
    }

    check_path("/bin");
    check_path("/lib");
    check_path("/usr/bin/sh");
    check_path("/bin/sh");
    check_path("/usr/bin/bash");
    check_path("/bin/bash");

    DIR *sd = opendir("/sys/dev/char/226:128/device/drm");
    printf("PROBE opendir(226:128/device/drm)=%p errno=%d\n", sd, sd ? 0 : errno);
    if (sd) {
        struct dirent *de;
        while ((de = readdir(sd)) != NULL)
            printf("PROBE sysdrm entry=%s type=%d\n", de->d_name, de->d_type);
        closedir(sd);
    }

    setenv("LIBGL_DRIVERS_PATH", "/usr/lib/x86_64-linux-gnu/dri", 1);
    setenv("GALLIUM_DRIVER", "virgl", 1);
    unsetenv("LIBGL_ALWAYS_SOFTWARE");

    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    printf("PROBE open renderD128 fd=%d errno=%d\n", fd, errno);

    void *libgbm = dlopen("libgbm.so.1", RTLD_NOW);
    void *libegl = dlopen("libEGL.so.1", RTLD_NOW);
    void *libgl  = dlopen("libGL.so.1", RTLD_NOW);
    if (fd >= 0 && libgbm && libegl && libgl) {
        gbm_create_device_fn gbm_create = dlsym(libgbm, "gbm_create_device");
        errno = 0;
        void *gbm = gbm_create ? gbm_create(fd) : NULL;
        printf("PROBE gbm=%p errno=%d (%s) dlerr=%s\n", gbm, errno, strerror(errno), dlerror() ?: "none");
        if (!gbm) {
            setenv("MESA_LOADER_DRIVER_OVERRIDE", "virtio_gpu", 1);
            errno = 0;
            gbm = gbm_create ? gbm_create(fd) : NULL;
            printf("PROBE gbm(override virtio_gpu)=%p errno=%d\n", gbm, errno);
        }
        eglGetProcAddress_fn get_proc = dlsym(libegl, "eglGetProcAddress");
        eglGetPlatformDisplayEXT_fn get_plat = get_proc ? (eglGetPlatformDisplayEXT_fn)get_proc("eglGetPlatformDisplayEXT") : NULL;
        eglInitialize_fn init = dlsym(libegl, "eglInitialize");
        eglBindAPI_fn bind_api = dlsym(libegl, "eglBindAPI");
        eglChooseConfig_fn choose_cfg = dlsym(libegl, "eglChooseConfig");
        eglCreateContext_fn create_ctx = dlsym(libegl, "eglCreateContext");
        eglMakeCurrent_fn make_cur = dlsym(libegl, "eglMakeCurrent");
        glGetString_fn glGetStr = dlsym(libgl, "glGetString");
        if (gbm && get_plat) {
            void *dpy = get_plat(0x31D7, gbm, NULL);
            int maj = 0, min = 0;
            int ok = dpy && init && init(dpy, &maj, &min);
            printf("PROBE egl_dpy=%p init=%d (%d.%d)\n", dpy, ok, maj, min);
            if (ok && bind_api(0x30A2)) {
                static const int cfg_attr[] = { 0x3040, 8, 0x3033, 4, 0x3038 };
                void *cfg = NULL; int ncfg = 0;
                choose_cfg(dpy, cfg_attr, &cfg, 1, &ncfg);
                static const int compat[] = { 0x3038 };
                void *ctx = cfg ? create_ctx(dpy, cfg, NULL, compat) : NULL;
                int mc = ctx && make_cur(dpy, NULL, NULL, ctx);
                printf("PROBE gl_ctx=%p make_cur=%d\n", ctx, mc);
                if (mc && glGetStr) {
                    printf("PROBE GL_VENDOR=%s\n", (const char *)glGetStr(0x1F00));
                    printf("PROBE GL_RENDERER=%s\n", (const char *)glGetStr(0x1F01));
                    printf("PROBE GL_VERSION=%s\n", (const char *)glGetStr(0x1F02));
                }
            }
        }
    }

    int sx = system("/usr/bin/xkbcomp -help >/dev/null 2>&1");
    printf("PROBE system(xkbcomp)=%d errno=%d\n", sx, errno);
    printf("PROBE X11_sock access=%d\n", access("/tmp/.X11-unix/X0", F_OK));
    if (access("/tmp/.X11-unix/X0", F_OK) == 0) {
        void *libx11 = dlopen("libX11.so.6", RTLD_NOW);
        if (libx11) {
            XOpenDisplay_fn xopen = dlsym(libx11, "XOpenDisplay");
            void *xdpy = xopen ? xopen(NULL) : NULL;
            printf("PROBE XOpenDisplay=%p (DISPLAY=%s)\n", xdpy, getenv("DISPLAY") ?: "(null)");
        }
    }
    printf("PROBE DONE\n");
    return 0;
}
