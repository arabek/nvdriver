/* Reads NV_ESC_CARD_INFO (200) from /dev/nvidiactl and prints what the loaded driver
 * reports per GPU, field by field.  The runtime API's cudaMemGetInfo() total comes from
 * this escape's fb_size, so a zero here is visible to CUDA apps even when the FB control
 * answers a plausible heap size.
 *
 *   gcc -O1 docs/tests/card-info-escape.c -o tmp/card-info-escape && ./tmp/card-info-escape
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>

#define NV_ESC_CARD_INFO 200
#define ENTRY_SIZE 72          /* nv_ioctl_card_info_t wire size */
#define ENTRIES 32

static uint32_t u32(const unsigned char *p, size_t off) {
    uint32_t v; memcpy(&v, p + off, 4); return v;
}
static uint64_t u64(const unsigned char *p, size_t off) {
    uint64_t v; memcpy(&v, p + off, 8); return v;
}

int main(void) {
    unsigned char buf[ENTRIES * ENTRY_SIZE];
    memset(buf, 0, sizeof buf);

    int fd = open("/dev/nvidiactl", O_RDWR);
    if (fd < 0) { perror("open /dev/nvidiactl"); return 1; }

    /* _IOC(dir, type, nr, size): the driver's plan requires dir read|write and type 'F'. */
    unsigned long req = _IOC(_IOC_READ | _IOC_WRITE, 'F', NV_ESC_CARD_INFO, sizeof buf);
    if (ioctl(fd, req, buf) < 0) { perror("NV_ESC_CARD_INFO"); close(fd); return 1; }

    for (int i = 0; i < ENTRIES; i++) {
        const unsigned char *e = buf + i * ENTRY_SIZE;
        if (!e[0]) continue;
        printf("entry %d valid gpu_id 0x%x pci %u:%u:%u:%u id %04x:%04x minor %u\n", i,
               u32(e, 16), u32(e, 4), e[8], e[9], e[10],
               (unsigned)e[12] | ((unsigned)e[13] << 8), (unsigned)e[14] | ((unsigned)e[15] << 8), u32(e, 56));
        printf("  reg 0x%llx size 0x%llx  fb 0x%llx size 0x%llx (%llu MiB)\n",
               (unsigned long long)u64(e, 24), (unsigned long long)u64(e, 32),
               (unsigned long long)u64(e, 40), (unsigned long long)u64(e, 48),
               (unsigned long long)(u64(e, 48) / 1048576));
    }
    close(fd);
    return 0;
}
