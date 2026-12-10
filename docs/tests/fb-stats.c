// Reads NV2080_CTRL_CMD_FB_STATS_GET (0x2080132f), the only userspace view of the per-owner FB
// reservation table. memmgrCalcReservedFbSpaceHal_GM107 books each reserved term with
// NV_FB_RSVD_BLOCK_LOG_ENTRY_ADD (g_mem_mgr_nvoc.h), and subdeviceCtrlCmdFbStatsGet_IMPL copies that
// log into the reply, so this shows which terms make up the reserved heap the model has to match.
//
// The handles come from NVML: the direct alloc shape (docs/tests/fb-region-info.c) answers
// NV_ERR_INSUFFICIENT_PERMISSIONS on the device alloc, so no subdevice object exists to control.
// NVML's own allocs succeed in the same guest, so this program runs NVML, interposes ioctl to learn
// the handles NVML created, and issues the control on them. It prints its own alloc attempt first,
// so the two shapes are visible side by side.
//
// Build and run:
//   gcc -O1 -o tmp/fb-stats docs/tests/fb-stats.c -ldl
//   /repo/tmp/fb-stats                 (in a guest, through the harness --cmd)
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>

#define ESC_ALLOC   0x2B
#define ESC_CONTROL 0x2A
#define CMD_FB_REGION_INFO 0x20801320U
#define CMD_FB_STATS_GET 0x2080132fU

#define CLASS_ROOT_CLIENT 0x00000041U
#define CLASS_DEVICE      0x0080U
#define CLASS_SUBDEVICE   0x2080U

/* NVOS54_PARAMETERS and NVOS54_PARAMETERS (the control struct), as the headers lay them out. */
struct Alloc {
    uint32_t client, parent, new, cls;
    void *params;
    uint32_t size, status;
};

struct Control {
    uint32_t client, object, cmd, flags;
    void *params;
    uint32_t params_size, status;
};

_Static_assert(sizeof(struct Alloc) == 32, "NVOS54 alloc layout");
_Static_assert(sizeof(struct Control) == 32, "NVOS54 control layout");

/* NV2080_CTRL_CMD_FB_STATS_OWNER_INFO: allocSize, numBlocks, then rsvdSize aligned to 8. */
struct OwnerInfo {
    uint64_t allocSize;
    uint32_t numBlocks;
    uint64_t rsvdSize;
};

/* NV2080_CTRL_CMD_RM_FB_STATS_ENTRY. */
struct Entry {
    uint64_t reservedHeap;
    uint64_t reservedHeapFree;
    uint64_t reserved;
    struct OwnerInfo owner[201];
};

struct StatsParams {
    uint64_t total;
    uint64_t os;
    uint64_t gspCarveout;
    uint64_t miscReserved;
    struct Entry cpu;
    struct Entry gsp;
};

_Static_assert(sizeof(struct OwnerInfo) == 24, "owner info layout");
_Static_assert(sizeof(struct Entry) == 4848, "entry layout");
_Static_assert(sizeof(struct StatsParams) == 9728, "params layout matches the 620 control table");

/* NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO (0x20801320): the region table the heap rule consumes. */
#define MEM_TYPES 18
#define MAX_ENTRIES 16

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

_Static_assert(sizeof(struct Region) == 56, "region layout");
_Static_assert(sizeof(struct RegionParams) == 904, "region params layout");

/* NV_FB_ALLOC_RM_INTERNAL_OWNER values; the reply index is owner - MIN - 1 = owner - 11. */
static const struct { int owner; const char *name; } owners[] = {
    { 11, "COMPBIT_STORE" },      { 12, "CONTEXT_BUFFER" },   { 13, "ATTR_BUFFER" },
    { 14, "PMU_SURFACE" },        { 15, "CIRCULAR_BUFFER" },  { 16, "PAGE_POOL" },
    { 17, "ACCESS_MAP" },          { 18, "WPR_METADATA" },    { 19, "LIBOS_ARGS" },
    { 20, "BOOTLOADER_ARGS" },     { 21, "SR_METADATA" },     { 22, "ACR_SETUP" },
    { 23, "ACR_SHADOW" },          { 24, "ACR_BACKUP" },      { 25, "ACR_BINARY" },
    { 26, "VBIOS_FRTS" },          { 27, "USERD_BUFFER" },    { 28, "RUNLIST_ENTRIES" },
    { 29, "PAGE_PTE" },            { 30, "MMU_FAULT_BUFFER" }, { 31, "FAULT_METHOD" },
    { 32, "WAR_PT" },              { 33, "WAR_PD" },
};

static int fd;
static int records;

struct Record { uint32_t size, word[12]; int fd; };
static struct Record seen[64];

/* Interposed ioctl: the main executable's symbol wins over libc's, so NVML's calls come here.
 * Our own calls go through syscall() so they do not recurse. */
int ioctl(int f, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    long rc = syscall(SYS_ioctl, f, req, arg);

    printf("ioctl fd %d nr 0x%lx size %lu\n", f, _IOC_NR(req), _IOC_SIZE(req));
    if (_IOC_NR(req) == ESC_ALLOC && records < (int)(sizeof seen / sizeof seen[0])) {
        const uint32_t *p = (const uint32_t *)arg;
        struct Record r;
        r.size = _IOC_SIZE(req);
        r.fd = f;
        for (int i = 0; i < 12; i++)
            r.word[i] = p[i];
        seen[records++] = r;
        printf("  stored record %d class 0x%x status %u\n", records - 1, r.word[3],
               r.size == 32 ? r.word[7] : r.word[10]);
    }
    return (int)rc;
}

/* NVOS54 (32 bytes) and NVOS64 (48 bytes) both start with client, parent, new, class; the status
 * word sits at a different offset, so the record size decides it. */
static uint32_t status_of(const struct Record *r) {
    return r->size == 32 ? r->word[7] : r->word[10];
}

static uint32_t control(int f, uint32_t client, uint32_t obj, uint32_t cmd, void *params, uint32_t size)
{
    struct Control c;
    memset(&c, 0, sizeof c);
    c.client = client; c.object = obj; c.cmd = cmd;
    c.params = params; c.params_size = size;
    if (syscall(SYS_ioctl, f, _IOC(_IOC_READ | _IOC_WRITE, 'F', ESC_CONTROL, sizeof c), &c) < 0) {
        perror("control");
        return 0xffffffffU;
    }
    return c.status;
}

static void print_stats(struct StatsParams *p)
{
    printf("FB_STATS_GET: total %lu KiB, os %lu KiB, gspCarveout %lu KiB, miscReserved %lu KiB\n",
           p->total >> 10, p->os >> 10, p->gspCarveout >> 10, p->miscReserved >> 10);
    for (int side = 0; side < 2; side++) {
        struct Entry *e = side ? &p->gsp : &p->cpu;
        printf("  %s entry: reservedHeap %lu KiB, reservedHeapFree %lu KiB, reserved %lu KiB\n",
               side ? "gsp" : "cpu", e->reservedHeap >> 10, e->reservedHeapFree >> 10, e->reserved >> 10);
        for (unsigned i = 0; i < 201; i++) {
            if (e->owner[i].rsvdSize == 0 && e->owner[i].allocSize == 0)
                continue;
            const char *name = "?";
            for (unsigned k = 0; k < sizeof owners / sizeof owners[0]; k++)
                if (owners[k].owner == (int)i + 11)
                    name = owners[k].name;
            printf("    idx %u owner %s rsvd %lu KiB alloc %lu KiB blocks %u\n",
                   i, name, e->owner[i].rsvdSize >> 10, e->owner[i].allocSize >> 10, e->owner[i].numBlocks);
        }
    }
}

int main(void)
{
    struct StatsParams p;
    struct Alloc a;

    fd = open("/dev/nvidiactl", O_RDWR);
    if (fd < 0) { perror("open /dev/nvidiactl"); return 1; }

    /* The dumper's own shape, for the side-by-side: NV01_ROOT_CLIENT, own handle as parent. */
    memset(&a, 0, sizeof a);
    a.client = 1; a.parent = 1; a.new = 1; a.cls = CLASS_ROOT_CLIENT;
    if (syscall(SYS_ioctl, fd, _IOC(_IOC_READ | _IOC_WRITE, 'F', ESC_ALLOC, sizeof a), &a) < 0)
        perror("own client");
    printf("own client status %u\n", a.status);

    /* NVML's shape, through the interposed ioctl so its handles are recorded. */
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW);
    if (!lib) { printf("no NVML: %s\n", dlerror()); return 1; }
    int (*init)(void) = dlsym(lib, "nvmlInit_v2");
    int (*byIndex)(unsigned, void **) = dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
    int (*meminfo)(void *, uint64_t *) = dlsym(lib, "nvmlDeviceGetMemoryInfo");
    if (!init || !byIndex || !meminfo) { printf("NVML symbols missing\n"); return 1; }

    printf("nvmlInit ret %d\n", init());
    void *dev = 0;
    uint64_t mem[3] = {0, 0, 0};
    if (byIndex(0, &dev) == 0) {
        meminfo(dev, mem);
        printf("NVML memory: total %lu MiB, free %lu MiB, used %lu MiB\n",
               mem[0] >> 20, mem[1] >> 20, mem[2] >> 20);
    }

    printf("alloc records seen: %d\n", records);
    for (int i = 0; i < records; i++) {
        const struct Record *r = &seen[i];
        printf("  [%d] fd %d size %u class 0x%x client %u parent %u new %u status %u\n",
               i, r->fd, r->size, r->word[3], r->word[0], r->word[1], r->word[2], status_of(r));
    }

    uint32_t client = 0, subdevice = 0;
    int cfd = -1;
    for (int i = 0; i < records; i++) {
        const struct Record *r = &seen[i];
        if (status_of(r) != 0) continue;
        if (r->word[3] == CLASS_ROOT_CLIENT) client = r->word[2];
        if (r->word[3] == CLASS_SUBDEVICE) { subdevice = r->word[2]; cfd = r->fd; }
    }
    if (!client || !subdevice) { printf("no client/subdevice handle from NVML\n"); return 1; }

    struct RegionParams rp;
    memset(&rp, 0, sizeof rp);
    uint32_t st = control(cfd, client, subdevice, CMD_FB_REGION_INFO, &rp, (uint32_t)sizeof rp);
    printf("control 0x20801320 on fd %d status %u params_size %zu\n", cfd, st, sizeof rp);
    for (uint32_t i = 0; i < rp.count && i < MAX_ENTRIES; i++) {
        const struct Region *r = &rp.region[i];
        printf("  region %u base 0x%lx limit 0x%lx reserved %lu KiB perf %u tag %u iso %d protected %d\n",
               i, (unsigned long)r->base, (unsigned long)r->limit, (unsigned long)(r->reserved >> 10),
               r->performance, r->tag, r->support_iso, r->is_protected);
    }

    memset(&p, 0, sizeof p);
    st = control(cfd, client, subdevice, CMD_FB_STATS_GET, &p, (uint32_t)sizeof p);
    printf("control 0x2080132f on fd %d status %u params_size %zu\n", cfd, st, sizeof p);
    if (st != 0) return 1;
    print_stats(&p);
    return 0;
}
