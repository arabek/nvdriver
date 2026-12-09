// Kernel-privilege reader for the GR context-buffer table (stock side of the A/B gate).
//
// NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_INFO (0x20801219) is kernel-privileged:
// rmControlValidateClientPrivilegeAccess (control.c:699/711) needs RS_PRIV_LEVEL_KERNEL, so a root
// user process only reaches RS_PRIV_LEVEL_USER_ROOT and both drivers answer 0x1b. The kernel RM
// entry point sets the privilege itself: XlateUserModeArgsToSecInfo (entry_points.c:190) gives
// RS_PRIV_LEVEL_KERNEL when bUserModeArgs is NV_FALSE, which is what rm_kernel_rmapi_op
// (osapi.c:4692) uses. So a module that calls that entry point through nvidia_get_rm_ops() can read
// the table stock builds for a channel.
//
// The objects themselves come from a user-space process (docs/tests/gr-ctx-buffers.py): a raw RM
// channel alloc needs a mapped GP FIFO VA, so the channel is made by libcuda and its handles are
// passed to this module as parameters while that process stays alive.
//
// Build and run: docs/tests/gr-ctx-kernel-measure.md (tools/gr_ctx_measure.sh does the whole leg).

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/string.h>
#include <linux/slab.h>

typedef unsigned int NvHandle;

/* NVOS54_PARAMETERS (nvos.h), 32 bytes. The word between cmd and pParams is the flags field;
 * skipping it puts paramsSize where pParams belongs and every control answers 0x1f. */
struct os54 {
    NvHandle hClient;
    NvHandle hObject;
    unsigned int cmd;
    unsigned int flags;
    void *pParams;
    unsigned int paramsSize;
    int status;
};

/* nvidia_kernel_rmapi_ops_t (nv-kernel-rmapi-ops.h), control member used */
struct rmapi_op {
    unsigned int op;
    union {
        struct os54 control;
    } params;
};

/* nvidia_modeset_rm_ops_t (nv-modeset-interface.h) */
struct rm_ops {
    const char *version_string;
    struct {
        unsigned char allow_write_combining;
    } system_info;
    int (*alloc_stack)(void **sp);
    void (*free_stack)(void *sp);
    unsigned int (*enumerate_gpus)(void *info);
    int (*open_gpu)(unsigned int gpu_id, void *sp, unsigned char reset_aware);
    void (*close_gpu)(unsigned int gpu_id, void *sp, unsigned char reset_aware);
    void (*op)(void *sp, void *ops_cmd);
    int (*set_callbacks)(const void *cb);
};

/* NV2080_CTRL_GR_CTX_BUFFER_INFO (ctrl2080gr.h), 80 bytes */
struct ctx_entry {
    unsigned long long alignment;
    unsigned long long size;
    unsigned long long bufferHandle;
    unsigned long long pageCount;
    unsigned long long physAddr;
    unsigned int bufferType;
    unsigned int aperture;
    unsigned int kind;
    unsigned int pageSize;
    unsigned char contig;
    unsigned char global;
    unsigned char local;
    unsigned char devdesc;
    unsigned char uuid[16];
};

struct info_params {
    NvHandle hUserClient;
    NvHandle hChannel;
    NvHandle bufferCount;
    unsigned int pad;
    struct ctx_entry entries[64];
};

struct size_params {
    NvHandle hChannel;
    unsigned long long total;
};

_Static_assert(sizeof(struct os54) == 32, "NVOS54_PARAMETERS size");
_Static_assert(sizeof(struct ctx_entry) == 80, "NV2080_CTRL_GR_CTX_BUFFER_INFO size");
_Static_assert(sizeof(struct info_params) == 5136, "GET_CTX_BUFFER_INFO params size");
_Static_assert(offsetof(struct rmapi_op, params) == 8, "rmapi op union offset");

#define NV04_CONTROL        0x00000036
#define CMD_GET_CTX_BUFFER_INFO  0x20801219
#define CMD_GET_CTX_BUFFER_SIZE  0x20801218

static unsigned long long ops_addr;
module_param(ops_addr, ullong, 0);   // address of nvidia_get_rm_ops from /proc/kallsyms

static unsigned int client, subdevice, channel;
module_param(client, uint, 0);
module_param(subdevice, uint, 0);
module_param(channel, uint, 0);     // handles of the user-space process that made them

static char *version = "620.85.02";
module_param(version, charp, 0);    // nvidia_get_rm_ops compares version_string with NV_VERSION_STRING

static const char *aperture_name(unsigned int ap)
{
    switch (ap) {
    case 0:  return "UNKNOWN";
    case 1:  return "SYSMEM";
    case 2:  return "VIDMEM";
    default: return "?";
    }
}

static int control(struct rm_ops *ops, void *sp, unsigned int cmd, void *params, unsigned int size)
{
    struct rmapi_op op;

    memset(&op, 0, sizeof(op));
    op.op = NV04_CONTROL;
    op.params.control.hClient = client;
    op.params.control.hObject = subdevice;
    op.params.control.cmd = cmd;
    op.params.control.pParams = params;
    op.params.control.paramsSize = size;
    ops->op(sp, &op);
    return op.params.control.status;
}

static int start(void)
{
    struct rm_ops ops;
    struct size_params size;
    struct info_params *info;
    int (*get_ops)(struct rm_ops *) = (int (*)(struct rm_ops *))ops_addr;
    void *sp = NULL;
    int status;

    info = kmalloc(sizeof(*info), GFP_KERNEL);
    if (info == NULL)
        return -ENOMEM;

    ops.version_string = version;
    if (get_ops(&ops) != 0) {
        pr_err("nvidia_get_rm_ops failed (version_string must match NV_VERSION_STRING, got %s)\n", version);
        kfree(info);
        return -EIO;
    }
    if (ops.alloc_stack(&sp) != 0) {
        pr_err("alloc_stack failed\n");
        kfree(info);
        return -EIO;
    }

    memset(info, 0, sizeof(*info));
    info->hUserClient = client;
    info->hChannel = channel;
    info->bufferCount = 64;
    status = control(&ops, sp, CMD_GET_CTX_BUFFER_INFO, info, sizeof(*info));
    pr_info("kernel client: 0x20801219 status=0x%x count=%d\n", status, info->bufferCount);
    for (int i = 0; i < info->bufferCount; i++) {
        struct ctx_entry *e = &info->entries[i];

        pr_info("ENTRY %2d type=%2d align=0x%llx size=0x%llx page=0x%x pagecount=%llu ap=%s kind=0x%x contig=%d global=%d local=%d devdesc=%d pa=0x%llx\n",
                i, e->bufferType, e->alignment, e->size, e->pageSize, e->pageCount,
                aperture_name(e->aperture), e->kind, e->contig, e->global, e->local,
                e->devdesc, e->physAddr);
    }

    memset(&size, 0, sizeof(size));
    size.hChannel = channel;
    status = control(&ops, sp, CMD_GET_CTX_BUFFER_SIZE, &size, sizeof(size));
    pr_info("kernel client: 0x20801218 status=0x%x total=0x%llx\n", status, size.total);

    ops.free_stack(sp);
    kfree(info);
    return 0;
}

static void stop(void)
{
}

module_init(start);
module_exit(stop);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Reads stock's per-channel GR ctx-buffer table through the kernel RM entry point");
