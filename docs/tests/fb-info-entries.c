// Prints the inline entry list of FB_GET_INFO_V2 (0x20801303) before and after the ioctl. The params
// block is { fbInfoListSize, fbInfoList[128] } with each entry { index, data } (ctrl2080fb.h), so the
// capture shim's top-struct-only record shows neither which indices the client asked for nor what the
// driver wrote. Build and run with:
//   gcc -shared -fPIC -O1 -o tmp/dump_fb_entries.so docs/tests/fb-info-entries.c -ldl
//   LD_PRELOAD=$(pwd)/tmp/dump_fb_entries.so timeout 60 nvidia-smi -q
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int (*real_ioctl)(int, unsigned long, void *);
__attribute__((constructor)) static void init(void) { real_ioctl = dlsym(RTLD_NEXT, "ioctl"); }

int ioctl(int fd, unsigned long req, void *arg) {
    unsigned type = (req >> 8) & 0xff, nr = req & 0xff;
    uint32_t cmd = 0, psz = 0; uint64_t pptr = 0;
    if (type == 'F' && nr == 0x2a && arg) {
        unsigned char *t = arg;
        memcpy(&cmd, t + 8, 4); memcpy(&pptr, t + 16, 8); memcpy(&psz, t + 24, 4);
    }
    if (cmd != 0x20801303) {
        int rc = real_ioctl(fd, req, arg);
        if (cmd) {
            printf("control 0x%x size %u status %u\n", cmd, psz, *(unsigned *)((char *)arg + 28));
            if (cmd == 0x3d0f) {
                unsigned v = 0;
                memcpy(&v, (char *)(uintptr_t)pptr, 4);
                printf("  memacct impl %u\n", v);
            }
            fflush(stdout);
        }
        return rc;
    }
    unsigned char *p = (unsigned char *)(uintptr_t)pptr;
    if (!p) return real_ioctl(fd, req, arg);
    uint32_t n = 0; memcpy(&n, p, 4);
    if (n > 128) n = 128;
    uint32_t idx[128];
    for (uint32_t i = 0; i < n; i++) memcpy(&idx[i], p + 4 + 8 * i, 4);
    int rc = real_ioctl(fd, req, arg);
    uint32_t st = 0; memcpy(&st, (char *)arg + 28, 4);
    printf("FB_GET_INFO_V2 count %u status %u\n", n, st);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t d = 0; memcpy(&d, p + 4 + 8 * i + 4, 4);
        printf("  [%u] index 0x%x data 0x%x\n", i, idx[i], d);
    }
    fflush(stdout);
    return rc;
}