// Reads NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO (0x20801320) after allocating a client, device and
// subdevice, and prints every FB region the loaded driver reports. Stock's FB heap size comes from
// the region table (pmaGetTotalMemory minus the CPU-RM internal heap), so the per-region reserved
// size and the region tag are what decide the reported heap; this shows them for both arms.
//
// Build and run:
//   gcc -O1 -static docs/tests/fb-region-info.c -o tmp/fb-region-info
//   ./tmp/fb-region-info                 (host)
//   /repo/tmp/fb-region-info             (in a guest, through the harness --cmd)
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>

#define ESC_ALLOC 0x2B
#define ESC_CONTROL 0x2A
#define CLASS_ROOT_CLIENT 0x00000041U
#define CLASS_DEVICE 0x0080U
#define CLASS_SUBDEVICE 0x2080U
#define CMD_FB_REGION_INFO 0x20801320U
#define MEM_TYPES 18
#define MAX_ENTRIES 16

/* NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO, as the header lays it out. */
struct Region {
    uint64_t base;
    uint64_t limit;
    uint64_t reserved;
    uint32_t performance;
    unsigned char support_compressed;
    unsigned char support_iso;
    unsigned char is_protected;
    unsigned char blacklist[MEM_TYPES];
    uint32_t tag;
};

struct RegionParams {
    uint32_t count;
    struct Region region[MAX_ENTRIES];
};

/* NVOS64_PARAMETERS (the alloc struct NVML uses) and NVOS54_PARAMETERS. */
struct Alloc {
    uint32_t root, parent, new, cls;
    void *parms;
    void *rights;
    uint32_t size, flags, status;
};

struct Control {
    uint32_t client, object, cmd, flags;
    void *params;
    uint32_t params_size, status;
};

static int fd;
static uint32_t mask = 0xffffffffU; /* every access right, as NVML requests */

static int call(unsigned long nr, size_t size, void *buf) {
    return ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, 'F', nr, size), buf);
}

/* Allocates one object and prints its NV_STATUS. NVML passes paramsSize 0 for all three, so a
 * zero `size` reproduces the NVML path; a nonzero one passes the class params. */
static int alloc_obj(uint32_t parent, uint32_t new, uint32_t cls, void *parms, uint32_t size,
                     const char *what) {
    struct Alloc a;
    memset(&a, 0, sizeof a);
    a.root = 1; a.parent = parent; a.new = new; a.cls = cls;
    a.parms = parms; a.rights = 0; /* NVML passes NULL here: the default rights */
    a.size = size;
    if (call(ESC_ALLOC, sizeof a, &a) < 0) { perror(what); return -1; }
    printf("%s status %u (paramsSize %u)\n", what, a.status, size);
    return (int)a.status;
}

int main(void) {
    struct Control c;
    struct RegionParams p;

    /* NV0000_ALLOC_PARAMETERS, NV0080_ALLOC_PARAMETERS, NV2080_ALLOC_PARAMETERS. */
    struct ClientParams {
        uint32_t client, process_id;
        char name[100];
        void *os_pid_info;
    } cl = {1, 0, {0}, 0};
    struct DeviceParams {
        uint32_t device_id, client_share, target_client, target_device, flags;
        uint64_t va_space_size, va_start_internal, va_limit_internal;
        uint32_t va_mode;
    } d = {0, 0, 0, 0, 0, 0, 0, 0, 0};
    struct SubdeviceParams { uint32_t subdevice_id; } s = {0};

    fd = open("/dev/nvidiactl", O_RDWR);
    if (fd < 0) { perror("open /dev/nvidiactl"); return 1; }

    if (alloc_obj(1, 1, CLASS_ROOT_CLIENT, &cl, (uint32_t)sizeof cl, "client") != 0) return 1;
    if (alloc_obj(1, 2, CLASS_DEVICE, &d, (uint32_t)sizeof d, "device params") == 0) {
        alloc_obj(2, 3, CLASS_SUBDEVICE, &s, (uint32_t)sizeof s, "subdevice params");
    }
    /* The NVML path: no alloc params at all. */
    if (alloc_obj(1, 4, CLASS_DEVICE, 0, 0, "device size 0") == 0) {
        alloc_obj(4, 5, CLASS_SUBDEVICE, 0, 0, "subdevice size 0");
    }

    /* Same client, same params, with the GPU's device node open: device.c:141-148 asks
     * osIsGpuAccessible, which is nv_is_gpu_accessible (nv.c:6118) walking the process's
     * descriptors for the GPU's device file. Without it the device alloc is refused.
     * NVML holds /dev/nvidia0, so its device allocs succeed in the same guest. */
    int gpu_fd = open("/dev/nvidia0", O_RDWR);
    printf("open /dev/nvidia0 -> fd %d\n", gpu_fd);
    uint32_t sub = 0;
    if (gpu_fd >= 0 && alloc_obj(1, 6, CLASS_DEVICE, &d, (uint32_t)sizeof d,
                               "device with device node open") == 0) {
        alloc_obj(6, 7, CLASS_SUBDEVICE, &s, (uint32_t)sizeof s,
                  "subdevice with device node open");
        sub = 7;
    }

    memset(&p, 0, sizeof p);
    memset(&c, 0, sizeof c);
    c.client = 1; c.object = sub ? sub : 3; c.cmd = CMD_FB_REGION_INFO;
    c.params = &p; c.params_size = (uint32_t)sizeof p;
    if (call(ESC_CONTROL, sizeof c, &c) < 0) { perror("control 0x20801320"); return 1; }
    printf("control 0x20801320 status %u params_size %zu\n", c.status, sizeof p);

    for (uint32_t i = 0; i < p.count && i < MAX_ENTRIES; i++) {
        const struct Region *r = &p.region[i];
        printf("  region %u base 0x%llx limit 0x%llx reserved 0x%llx (%llu KiB) perf %u tag %u"
               " iso %d protected %d\n",
               i, (unsigned long long)r->base, (unsigned long long)r->limit,
               (unsigned long long)r->reserved,
               (unsigned long long)(r->reserved >> 10), r->performance, r->tag,
               r->support_iso, r->is_protected);
    }
    close(fd);
    return 0;
}
