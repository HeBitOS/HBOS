#include "string.h"
#include "syscall.h"

void *memset(void *s, int c, size_t n) {
    unsigned char *p = (unsigned char *)s;
#if defined(__x86_64__)
    if (n >= 64) {
        unsigned char *d = p;
        size_t cnt = n;
        __asm__ volatile("rep stosb"
                         : "+D"(d), "+c"(cnt)
                         : "a"((unsigned char)c)
                         : "memory");
        return s;
    }
#endif
    if (n >= 16) {
        uint64_t word = (uint64_t)(unsigned char)c * 0x0101010101010101ULL;
        while (n && ((uintptr_t)p & 7u)) { *p++ = (unsigned char)c; n--; }
        uint64_t *w = (uint64_t *)p;
        while (n >= 8) { *w++ = word; n -= 8; }
        p = (unsigned char *)w;
    }
    while (n--) *p++ = (unsigned char)c;
    return s;
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
#if defined(__x86_64__)
    if (n >= 64) {
        unsigned char *d8 = d;
        const unsigned char *s8 = s;
        size_t cnt = n;
        __asm__ volatile("rep movsb"
                         : "+D"(d8), "+S"(s8), "+c"(cnt)
                         :
                         : "memory");
        return dst;
    }
#endif
    if (n >= 16 && (((uintptr_t)d ^ (uintptr_t)s) & 7u) == 0) {
        while (n && ((uintptr_t)d & 7u)) { *d++ = *s++; n--; }
        uint64_t *dw = (uint64_t *)d;
        const uint64_t *sw = (const uint64_t *)s;
        while (n >= 8) { *dw++ = *sw++; n -= 8; }
        d = (unsigned char *)dw;
        s = (const unsigned char *)sw;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void *s1, const void *s2, size_t n) {
    const unsigned char *a = (const unsigned char *)s1;
    const unsigned char *b = (const unsigned char *)s2;
    while (n--) {
        if (*a != *b) return (int)*a - (int)*b;
        a++; b++;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (*s++) n++;
    return n;
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return (unsigned char)*s1 - (unsigned char)*s2;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    while (n && *s1 && *s1 == *s2) { s1++; s2++; n--; }
    if (n == 0) return 0;
    return (unsigned char)*s1 - (unsigned char)*s2;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++));
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n) {
    size_t i;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

char *strcat(char *dst, const char *src) {
    char *d = dst;
    while (*d) d++;
    while ((*d++ = *src++));
    return dst;
}

char *strchr(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    /* Standard strchr treats the string as strlen(s)+1 chars including the
     * terminator, so strchr(s, 0) must return a pointer to that terminating
     * NUL rather than NULL. TinyCC's tcc_basename() relies on exactly this
     * (walks backward from strchr(name, 0) to find the last path separator). */
    if ((char)c == 0) return (char *)s;
    return 0;
}

char *strrchr(const char *s, int c) {
    const char *last = 0;
    while (*s) {
        if (*s == (char)c) last = s;
        s++;
    }
    /* Same NUL-terminator case as strchr() above. */
    if ((char)c == 0) return (char *)s;
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle) {
    if (!*needle) return (char *)haystack;
    for (; *haystack; haystack++) {
        const char *h = haystack, *n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char *)haystack;
    }
    return 0;
}

char *strpbrk(const char *s, const char *accept) {
    for (; *s; s++) {
        for (const char *a = accept; *a; a++) {
            if (*s == *a) return (char *)s;
        }
    }
    return 0;
}

char *strerror(int errnum) {
    switch (errnum) {
        case 0:  return "Success";
        case 1:  return "Operation not permitted";
        case 2:  return "No such file or directory";
        case 4:  return "Interrupted system call";
        case 5:  return "Input/output error";
        case 9:  return "Bad file descriptor";
        case 11: return "Resource temporarily unavailable";
        case 12: return "Cannot allocate memory";
        case 13: return "Permission denied";
        case 14: return "Bad address";
        case 17: return "File exists";
        case 20: return "Not a directory";
        case 21: return "Is a directory";
        case 22: return "Invalid argument";
        case 28: return "No space left on device";
        default: return "Unknown error";
    }
}

char *strdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *d = (char *)__syscall1(HBOS_SYS_SBRK, (long)((len + 4095) & ~4095));
    if (!d || d == (char *)-1) return 0;
    memcpy(d, s, len);
    return d;
}
void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n; i++)
        if (p[i] == (unsigned char)c) return (void *)(p + i);
    return NULL;
}
