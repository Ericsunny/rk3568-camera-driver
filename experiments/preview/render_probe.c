/* ffplay on Linux, SDL2 software renderer. Record actual presents without changing rendering. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <dlfcn.h>
#include <string.h>
typedef unsigned char byte;
extern int SDL_QueryTexture(void *, uint32_t *, int *, int *, int *);
extern int SDL_GetRendererOutputSize(void *, int *, int *);
extern int SDL_RenderReadPixels(void *, const void *, uint32_t, void *, int);
extern void *av_md5_alloc(void);
extern void av_md5_init(void *);
extern void av_md5_update(void *, const byte *, int);
extern void av_md5_final(void *, byte *);
static long now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        abort();
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}
static int tw, th, serial;
static void update(void *texture) {
    if (SDL_QueryTexture(texture, NULL, NULL, &tw, &th))
        abort();
    serial++;
}
int SDL_UpdateTexture(void *texture, const void *rect, const void *pixels, int pitch) {
    static __typeof__(&SDL_UpdateTexture) next;
    if (!next)
        next = dlsym(RTLD_NEXT, "SDL_UpdateTexture");
    if (!next)
        abort();
    update(texture);
    return next(texture, rect, pixels, pitch);
}
int SDL_LockTexture(void *texture, const void *rect, void **pixels, int *pitch) {
    static __typeof__(&SDL_LockTexture) next;
    if (!next)
        next = dlsym(RTLD_NEXT, "SDL_LockTexture");
    if (!next)
        abort();
    update(texture);
    return next(texture, rect, pixels, pitch);
}
void SDL_RenderPresent(void *renderer) {
    static __typeof__(&SDL_RenderPresent) next;
    static uint32_t pixels[1920 * 1080];
    static FILE *log;
    if (!next)
        next = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    if (!log)
        log = fopen("render.csv", "wx");
    long begin = now();
    int w, h;
    if (!log || !next || SDL_GetRendererOutputSize(renderer, &w, &h) || w <= 0 || h <= 0 ||
        w > 1920 || h > 1080 || SDL_RenderReadPixels(renderer, NULL, 0x16362004, pixels, 4 * w))
        abort();
    next(renderer);
    long shown = now();
    static void *hash;
    if (!hash)
        hash = av_md5_alloc();
    if (!hash)
        abort();
    byte digest[16];
    av_md5_init(hash);
    av_md5_update(hash, (byte *)pixels, w * h * 4);
    av_md5_final(hash, digest);
    int visible = 0;
    for (int i = 0; i < w * h; i++) {
        uint32_t c = pixels[i];
        if ((c & 255) > 16 || ((c >> 8) & 255) > 16 || ((c >> 16) & 255) > 16)
            visible++;
    }
    fprintf(log, "%ld,%d,%d,%d,%d,%d,%d,%ld,", shown, serial, tw, th, w, h, visible, shown - begin);
    for (int i = 0; i < 16; i++)
        fprintf(log, "%02x", digest[i]);
    fputc('\n', log);
    fflush(log);
}
