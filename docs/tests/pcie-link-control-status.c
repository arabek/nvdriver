// Prints the out-of-line entry list of a pointer-style control (BUS_GET_INFO 0x20801802) before and
// after the ioctl: the params block is `{ count, pad, NvP64 list }`, so the capture shim records only
// the pointer and never the entries the driver writes. Build and run with:
//   gcc -shared -fPIC -O1 -o tmp/dump_bus_info.so docs/tests/pcie-link-control-status.c -ldl
//   LD_PRELOAD=$(pwd)/tmp/dump_bus_info.so python3 tmp/nvml_width_only.py
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int (*real_ioctl)(int, unsigned long, void *);
__attribute__((constructor)) static void init(void) { real_ioctl = dlsym(RTLD_NEXT, "ioctl"); }

static void hex(const char *tag, const unsigned char *p, int n) {
    fprintf(stderr, "%s:", tag);
    for (int i = 0; i < n; i++) fprintf(stderr, " %02x", p[i]);
    fprintf(stderr, "\n");
}

int ioctl(int fd, unsigned long req, void *arg) {
    unsigned type = (req >> 8) & 0xff, nr = req & 0xff;
    uint32_t cmd = 0, psz = 0; uint64_t pptr = 0;
    if (type == 'F' && nr == 0x2a && arg) {
        unsigned char *t = arg;
        memcpy(&cmd, t + 8, 4); memcpy(&pptr, t + 16, 8); memcpy(&psz, t + 24, 4);
    }
    if (!(cmd == 0x20801802 && pptr)) return real_ioctl(fd, req, arg);
    unsigned char params[64], before[64];
    if (psz > 64) psz = 64;
    memcpy(params, (void *)(uintptr_t)pptr, psz);
    uint64_t list = 0; memcpy(&list, params + 8, 8);
    uint32_t count = 0; memcpy(&count, params, 4);
    memcpy(before, (void *)(uintptr_t)list, 8 * count);
    hex("params", params, (int)psz);
    hex("list before", before, 8 * (int)count);
    int rc = real_ioctl(fd, req, arg);
    unsigned char after[64];
    memcpy(after, (void *)(uintptr_t)list, 8 * (int)count);
    uint32_t st = 0; memcpy(&st, (char *)arg + 28, 4);
    fprintf(stderr, "status %u\n", st);
    hex("list after", after, 8 * (int)count);
    return rc;
}