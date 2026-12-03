// SPDX-License-Identifier: MIT
/*
 * Clean-room Rust-backed nvidia_rs_modeset.ko kernel module.
 * Exposes /dev/nvidia-rs-modeset (and /dev/nvidia-modeset when available) and
 * queries nvidia_rs.ko's exported modeset RM ops interface
 * (nv_rs_modeset_get_rm_ops) to complete 5-module parity with stock 580.178.04.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

extern u32 nv_rs_modeset_get_rm_ops(void *rm_ops);

/* Exact NvKmsIoctlParams UAPI from 580.178.04 nvkms-ioctl.h. */
struct nv_rs_kms_ioctl_params {
    u32 cmd;
    u32 size;
    u64 address;
};

#define NV_RS_KMS_IOCTL_MAGIC 'm'
#define NV_RS_KMS_IOCTL_CMD   0
#define NV_RS_KMS_IOCTL_IOWR \
    _IOWR(NV_RS_KMS_IOCTL_MAGIC, NV_RS_KMS_IOCTL_CMD, struct nv_rs_kms_ioctl_params)

/*
 * Exact NvKmsIoctlCommand values verified directly from stock 580.178.04
 * nvidia-modeset.ko nvKmsIoctl dispatch table (.rodata+0x25ee0, 66 entries,
 * which retains NVKMS_IOCTL_CHECK_LUT_NOTIFIER at index 13).
 */
#define NV_RS_KMS_CMD_ALLOC_DEVICE                 0u
#define NV_RS_KMS_CMD_FREE_DEVICE                  1u
#define NV_RS_KMS_CMD_QUERY_DISP                   2u
#define NV_RS_KMS_CMD_CHECK_LUT_NOTIFIER           13u
#define NV_RS_KMS_CMD_REGISTER_SURFACE             17u
#define NV_RS_KMS_CMD_UNREGISTER_SURFACE           18u
#define NV_RS_KMS_CMD_GET_NEXT_EVENT               32u
#define NV_RS_KMS_CMD_DECLARE_EVENT_INTEREST       33u
#define NV_RS_KMS_CMD_CLEAR_UNICAST_EVENT          34u
#define NV_RS_KMS_CMD_GRAB_OWNERSHIP               38u
#define NV_RS_KMS_CMD_RELEASE_OWNERSHIP            39u
#define NV_RS_KMS_CMD_ALLOC_SWAP_GROUP             46u
#define NV_RS_KMS_CMD_FREE_SWAP_GROUP              47u
#define NV_RS_KMS_CMD_FRAMEBUFFER_CONSOLE_DISABLED 65u
#define NV_RS_KMS_CMD_MAX                          66u
#define NV_RS_KMS_VERSION_LEN                      32u
#define NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET        624u
#define NV_RS_KMS_ALLOC_DEVICE_STATUS_SUCCESS      0u
#define NV_RS_KMS_MAX_DEVICES_PER_FILE             16u
#define NV_RS_KMS_MAX_GLOBAL_OWNERS                64u
#define NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE         16u
#define NV_RS_KMS_REGISTER_SURFACE_SIZE            152u
#define NV_RS_KMS_GET_NEXT_EVENT_SIZE              48u
#define NV_RS_KMS_GET_NEXT_EVENT_REPLY_OFFSET      8u
#define NV_RS_KMS_GET_NEXT_EVENT_REPLY_SIZE        40u
#define NV_RS_KMS_SIMPLE_8B_SIZE                   8u
#define NV_RS_KMS_ALLOC_SWAP_GROUP_SIZE            40u
#define NV_RS_KMS_ALLOC_SWAP_GROUP_REPLY_OFFSET    36u
#define NV_RS_KMS_FREE_SWAP_GROUP_SIZE             12u
#define NV_RS_KMS_FREE_SWAP_GROUP_REPLY_OFFSET     8u

/*
 * Exact 580.178.04 sizeof(struct NvKms*Params) table dumped from stock
 * nvidia-modeset.ko (.rodata+0x25ee0, stride 72, paramsSize at +0x18).
 */
static const u32 nv_rs_kms_param_sizes[NV_RS_KMS_CMD_MAX] = {
    [0]  = 1512,   /* NVKMS_IOCTL_ALLOC_DEVICE */
    [1]  = 8,      /* NVKMS_IOCTL_FREE_DEVICE */
    [2]  = 172,    /* NVKMS_IOCTL_QUERY_DISP */
    [3]  = 44,     /* NVKMS_IOCTL_QUERY_CONNECTOR_STATIC_DATA */
    [4]  = 20,     /* NVKMS_IOCTL_QUERY_CONNECTOR_DYNAMIC_DATA */
    [5]  = 92,     /* NVKMS_IOCTL_QUERY_DPY_STATIC_DATA */
    [6]  = 37160,  /* NVKMS_IOCTL_QUERY_DPY_DYNAMIC_DATA */
    [7]  = 720,    /* NVKMS_IOCTL_VALIDATE_MODE_INDEX */
    [8]  = 640,    /* NVKMS_IOCTL_VALIDATE_MODE */
    [9]  = 171936, /* NVKMS_IOCTL_SET_MODE */
    [10] = 52,     /* NVKMS_IOCTL_SET_CURSOR_IMAGE */
    [11] = 20,     /* NVKMS_IOCTL_MOVE_CURSOR */
    [12] = 72,     /* NVKMS_IOCTL_SET_LUT */
    [13] = 20,     /* NVKMS_IOCTL_CHECK_LUT_NOTIFIER */
    [14] = 36,     /* NVKMS_IOCTL_IDLE_BASE_CHANNEL */
    [15] = 3112,   /* NVKMS_IOCTL_FLIP */
    [16] = 20,     /* NVKMS_IOCTL_DECLARE_DYNAMIC_DPY_INTEREST */
    [17] = 152,    /* NVKMS_IOCTL_REGISTER_SURFACE */
    [18] = 16,     /* NVKMS_IOCTL_UNREGISTER_SURFACE */
    [19] = 16,     /* NVKMS_IOCTL_GRANT_SURFACE */
    [20] = 12,     /* NVKMS_IOCTL_ACQUIRE_SURFACE */
    [21] = 12,     /* NVKMS_IOCTL_RELEASE_SURFACE */
    [22] = 32,     /* NVKMS_IOCTL_SET_DPY_ATTRIBUTE */
    [23] = 24,     /* NVKMS_IOCTL_GET_DPY_ATTRIBUTE */
    [24] = 40,     /* NVKMS_IOCTL_GET_DPY_ATTRIBUTE_VALID_VALUES */
    [25] = 32,     /* NVKMS_IOCTL_SET_DISP_ATTRIBUTE */
    [26] = 24,     /* NVKMS_IOCTL_GET_DISP_ATTRIBUTE */
    [27] = 40,     /* NVKMS_IOCTL_GET_DISP_ATTRIBUTE_VALID_VALUES */
    [28] = 20,     /* NVKMS_IOCTL_QUERY_FRAMELOCK */
    [29] = 24,     /* NVKMS_IOCTL_SET_FRAMELOCK_ATTRIBUTE */
    [30] = 16,     /* NVKMS_IOCTL_GET_FRAMELOCK_ATTRIBUTE */
    [31] = 32,     /* NVKMS_IOCTL_GET_FRAMELOCK_ATTRIBUTE_VALID_VALUES */
    [32] = 48,     /* NVKMS_IOCTL_GET_NEXT_EVENT */
    [33] = 8,      /* NVKMS_IOCTL_DECLARE_EVENT_INTEREST */
    [34] = 8,      /* NVKMS_IOCTL_CLEAR_UNICAST_EVENT */
    [35] = 32,     /* NVKMS_IOCTL_GET_3DVISION_DONGLE_PARAM_BYTES */
    [36] = 24,     /* NVKMS_IOCTL_SET_3DVISION_AEGIS_PARAMS */
    [37] = 1196,   /* NVKMS_IOCTL_SET_LAYER_POSITION */
    [38] = 8,      /* NVKMS_IOCTL_GRAB_OWNERSHIP */
    [39] = 8,      /* NVKMS_IOCTL_RELEASE_OWNERSHIP */
    [40] = 144,    /* NVKMS_IOCTL_GRANT_PERMISSIONS */
    [41] = 140,    /* NVKMS_IOCTL_ACQUIRE_PERMISSIONS */
    [42] = 144,    /* NVKMS_IOCTL_REVOKE_PERMISSIONS */
    [43] = 36,     /* NVKMS_IOCTL_QUERY_DPY_CRC32 */
    [44] = 12,     /* NVKMS_IOCTL_REGISTER_DEFERRED_REQUEST_FIFO */
    [45] = 12,     /* NVKMS_IOCTL_UNREGISTER_DEFERRED_REQUEST_FIFO */
    [46] = 40,     /* NVKMS_IOCTL_ALLOC_SWAP_GROUP */
    [47] = 12,     /* NVKMS_IOCTL_FREE_SWAP_GROUP */
    [48] = 2568,   /* NVKMS_IOCTL_JOIN_SWAP_GROUP */
    [49] = 1032,   /* NVKMS_IOCTL_LEAVE_SWAP_GROUP */
    [50] = 32,     /* NVKMS_IOCTL_SET_SWAP_GROUP_CLIP_LIST */
    [51] = 16,     /* NVKMS_IOCTL_GRANT_SWAP_GROUP */
    [52] = 12,     /* NVKMS_IOCTL_ACQUIRE_SWAP_GROUP */
    [53] = 12,     /* NVKMS_IOCTL_RELEASE_SWAP_GROUP */
    [54] = 24,     /* NVKMS_IOCTL_SWITCH_MUX */
    [55] = 16,     /* NVKMS_IOCTL_GET_MUX_STATE */
    [56] = 12,     /* NVKMS_IOCTL_ENABLE_VBLANK_SYNC_OBJECT */
    [57] = 20,     /* NVKMS_IOCTL_DISABLE_VBLANK_SYNC_OBJECT */
    [58] = 20,     /* NVKMS_IOCTL_NOTIFY_VBLANK */
    [59] = 20,     /* NVKMS_IOCTL_SET_FLIPLOCK_GROUP */
    [60] = 328,    /* NVKMS_IOCTL_ENABLE_VBLANK_SEM_CONTROL */
    [61] = 32,     /* NVKMS_IOCTL_DISABLE_VBLANK_SEM_CONTROL */
    [62] = 16,     /* NVKMS_IOCTL_ACCEL_VBLANK_SEM_CONTROLS */
    [63] = 16,     /* stock 580.178.04 cmd 63 */
    [64] = 12,     /* stock 580.178.04 cmd 64 */
    [65] = 8,      /* NVKMS_IOCTL_FRAMEBUFFER_CONSOLE_DISABLED */
};

struct nv_rs_kms_alloc_device_req_head {
    char version_string[NV_RS_KMS_VERSION_LEN];
    u32 rm_device_id;
    u32 mig_device;
};

struct nv_rs_kms_alloc_device_reply_head {
    u32 status;
    u32 device_handle;
    u32 subdevice_mask;
    u32 num_heads;
    u32 num_disps;
    u32 disp_handles[8];
};

struct nv_rs_kms_free_device_req {
    u32 device_handle;
};

struct nv_rs_kms_device_slot {
    bool in_use;
    bool has_ownership;
    u32 handle;
    u32 rm_device_id;
    u32 mig_device;
};

struct nv_rs_kms_swap_group_slot {
    bool in_use;
    u32 device_handle;
    u32 swap_group_handle;
};

struct nv_rs_modeset_file {
    struct mutex lock;
    u32 next_handle;
    u32 next_swap_group_handle;
    u32 event_interest_mask;
    bool unicast_event_pending;
    struct nv_rs_kms_device_slot devices[NV_RS_KMS_MAX_DEVICES_PER_FILE];
    struct nv_rs_kms_swap_group_slot swap_groups[NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE];
};

struct nv_rs_kms_owner_entry {
    bool in_use;
    u32 rm_device_id;
    u32 mig_device;
    struct nv_rs_modeset_file *owner_file;
    u32 owner_device_handle;
};

/*
 * Module-wide exclusive display-ownership table per (rm_device_id, mig_device).
 * Lock ordering: always acquire nv_rs_modeset_owner_lock before f->lock.
 */
static DEFINE_MUTEX(nv_rs_modeset_owner_lock);
static struct nv_rs_kms_owner_entry nv_rs_modeset_owners[NV_RS_KMS_MAX_GLOBAL_OWNERS];

static const struct file_operations nv_rs_modeset_fops;

static void nv_rs_modeset_release_owner_locked(struct nv_rs_modeset_file *f,
                                               u32 device_handle,
                                               bool all_for_file)
{
    u32 i;

    for (i = 0; i < NV_RS_KMS_MAX_GLOBAL_OWNERS; i++) {
        if (!nv_rs_modeset_owners[i].in_use)
            continue;
        if (nv_rs_modeset_owners[i].owner_file != f)
            continue;
        if (all_for_file || nv_rs_modeset_owners[i].owner_device_handle == device_handle) {
            nv_rs_modeset_owners[i].in_use = false;
            nv_rs_modeset_owners[i].owner_file = NULL;
            nv_rs_modeset_owners[i].owner_device_handle = 0;
            nv_rs_modeset_owners[i].rm_device_id = 0;
            nv_rs_modeset_owners[i].mig_device = 0;
        }
    }
}

static void nv_rs_modeset_clear_swap_groups_locked(struct nv_rs_modeset_file *f,
                                                   u32 device_handle)
{
    u32 j;

    for (j = 0; j < NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE; j++) {
        if (f->swap_groups[j].in_use &&
            f->swap_groups[j].device_handle == device_handle) {
            f->swap_groups[j].in_use = false;
            f->swap_groups[j].device_handle = 0;
            f->swap_groups[j].swap_group_handle = 0;
        }
    }
}

static int nv_rs_modeset_open(struct inode *inode, struct file *file)
{
    struct nv_rs_modeset_file *f;

    (void)inode;
    f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        return -ENOMEM;
    mutex_init(&f->lock);
    f->next_handle = 1;
    f->next_swap_group_handle = 1;
    file->private_data = f;
    return 0;
}

static int nv_rs_modeset_release(struct inode *inode, struct file *file)
{
    struct nv_rs_modeset_file *f = file->private_data;

    (void)inode;
    if (f) {
        mutex_lock(&nv_rs_modeset_owner_lock);
        nv_rs_modeset_release_owner_locked(f, 0, true);
        mutex_unlock(&nv_rs_modeset_owner_lock);
    }
    file->private_data = NULL;
    kfree(f);
    return 0;
}

static long nv_rs_modeset_alloc_device(struct nv_rs_modeset_file *f,
                                       const struct nv_rs_kms_ioctl_params *p)
{
    struct nv_rs_kms_alloc_device_req_head req;
    struct nv_rs_kms_alloc_device_reply_head head;
    struct nv_rs_kms_device_slot *slot = NULL;
    size_t reply_len;
    u8 *zeros;
    u32 i;
    u32 handle = 0;

    if (!p->address || p->size < NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET + sizeof(head))
        return -EINVAL;
    if (p->size > 65536u || p->address > U64_MAX - p->size)
        return -EINVAL;
    if (copy_from_user(&req, (const void __user *)(uintptr_t)p->address, sizeof(req)))
        return -EFAULT;

    mutex_lock(&f->lock);
    for (i = 0; i < NV_RS_KMS_MAX_DEVICES_PER_FILE; i++) {
        if (!f->devices[i].in_use) {
            slot = &f->devices[i];
            break;
        }
    }
    if (!slot) {
        mutex_unlock(&f->lock);
        return -ENOSPC;
    }

    handle = f->next_handle++;
    if (handle == 0)
        handle = f->next_handle++;
    slot->in_use = true;
    slot->handle = handle;
    slot->rm_device_id = req.rm_device_id;
    slot->mig_device = req.mig_device;
    mutex_unlock(&f->lock);

    memset(&head, 0, sizeof(head));
    head.status = NV_RS_KMS_ALLOC_DEVICE_STATUS_SUCCESS;
    head.device_handle = handle;
    head.subdevice_mask = 1;
    head.num_heads = 0;
    head.num_disps = 0;

    reply_len = p->size - NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET;
    zeros = kzalloc(reply_len, GFP_KERNEL);
    if (!zeros) {
        mutex_lock(&f->lock);
        if (slot->in_use && slot->handle == handle)
            slot->in_use = false;
        mutex_unlock(&f->lock);
        return -ENOMEM;
    }
    memcpy(zeros, &head, sizeof(head));
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET,
                     zeros, reply_len)) {
        kfree(zeros);
        mutex_lock(&f->lock);
        if (slot->in_use && slot->handle == handle)
            slot->in_use = false;
        mutex_unlock(&f->lock);
        return -EFAULT;
    }
    kfree(zeros);
    return 0;
}

static long nv_rs_modeset_free_device(struct nv_rs_modeset_file *f,
                                      const struct nv_rs_kms_ioctl_params *p)
{
    struct nv_rs_kms_free_device_req req;
    u32 i;
    bool found = false;

    if (!p->address || p->size < sizeof(req))
        return -EINVAL;
    if (copy_from_user(&req, (const void __user *)(uintptr_t)p->address, sizeof(req)))
        return -EFAULT;
    if (req.device_handle == 0)
        return -EINVAL;

    mutex_lock(&nv_rs_modeset_owner_lock);
    mutex_lock(&f->lock);
    for (i = 0; i < NV_RS_KMS_MAX_DEVICES_PER_FILE; i++) {
        if (f->devices[i].in_use && f->devices[i].handle == req.device_handle) {
            f->devices[i].in_use = false;
            f->devices[i].has_ownership = false;
            f->devices[i].handle = 0;
            f->devices[i].rm_device_id = 0;
            f->devices[i].mig_device = 0;
            nv_rs_modeset_release_owner_locked(f, req.device_handle, false);
            nv_rs_modeset_clear_swap_groups_locked(f, req.device_handle);
            found = true;
            break;
        }
    }
    mutex_unlock(&f->lock);
    mutex_unlock(&nv_rs_modeset_owner_lock);
    return found ? 0 : -EINVAL;
}

static struct nv_rs_kms_device_slot *
nv_rs_modeset_find_device_locked(struct nv_rs_modeset_file *f, u32 handle)
{
    u32 i;

    if (handle == 0)
        return NULL;
    for (i = 0; i < NV_RS_KMS_MAX_DEVICES_PER_FILE; i++) {
        if (f->devices[i].in_use && f->devices[i].handle == handle)
            return &f->devices[i];
    }
    return NULL;
}

static long nv_rs_modeset_register_surface(struct nv_rs_modeset_file *f,
                                           const struct nv_rs_kms_ioctl_params *p)
{
    u32 device_handle = 0;

    if (!p->address || p->size != NV_RS_KMS_REGISTER_SURFACE_SIZE)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;

    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, device_handle)) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    mutex_unlock(&f->lock);

    /*
     * Stock nvKmsRegisterSurface requires useFd == TRUE for userspace and
     * imports/retains the backing RM memory object. Return -EOPNOTSUPP until
     * the backing surface fd import path is implemented rather than fabricating
     * an unbacked handle.
     */
    return -EOPNOTSUPP;
}

static long nv_rs_modeset_get_next_event(const struct nv_rs_kms_ioctl_params *p)
{
    u8 zeros[NV_RS_KMS_GET_NEXT_EVENT_REPLY_SIZE];

    if (!p->address || p->size != NV_RS_KMS_GET_NEXT_EVENT_SIZE)
        return -EINVAL;
    memset(zeros, 0, sizeof(zeros));
    /* valid = 0 (FALSE): no pending NVKMS events. */
    if (copy_to_user((u8 __user *)(uintptr_t)p->address +
                         NV_RS_KMS_GET_NEXT_EVENT_REPLY_OFFSET,
                     zeros, sizeof(zeros)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_declare_event_interest(struct nv_rs_modeset_file *f,
                                                 const struct nv_rs_kms_ioctl_params *p)
{
    u32 mask = 0;
    u32 zero = 0;

    if (!p->address || p->size != NV_RS_KMS_SIMPLE_8B_SIZE)
        return -EINVAL;
    if (copy_from_user(&mask, (const void __user *)(uintptr_t)p->address, sizeof(mask)))
        return -EFAULT;
    mutex_lock(&f->lock);
    f->event_interest_mask = mask;
    mutex_unlock(&f->lock);
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 4u, &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_clear_unicast_event(const struct nv_rs_kms_ioctl_params *p)
{
    s32 event_fd = -1;
    u32 zero = 0;
    struct file *filp;
    struct nv_rs_modeset_file *target_f;

    if (!p->address || p->size != NV_RS_KMS_SIMPLE_8B_SIZE)
        return -EINVAL;
    if (copy_from_user(&event_fd, (const void __user *)(uintptr_t)p->address,
                       sizeof(event_fd)))
        return -EFAULT;
    if (event_fd < 0)
        return -EBADF;
    filp = fget(event_fd);
    if (!filp)
        return -EBADF;
    if (filp->f_op != &nv_rs_modeset_fops || !filp->private_data) {
        fput(filp);
        return -EINVAL;
    }
    target_f = filp->private_data;
    mutex_lock(&target_f->lock);
    target_f->unicast_event_pending = false;
    mutex_unlock(&target_f->lock);
    fput(filp);
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 4u, &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_fbcon_disabled(struct nv_rs_modeset_file *f,
                                         const struct nv_rs_kms_ioctl_params *p)
{
    u32 device_handle = 0;
    u32 zero = 0;

    if (!p->address || p->size != NV_RS_KMS_SIMPLE_8B_SIZE)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;
    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, device_handle)) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    mutex_unlock(&f->lock);
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 4u, &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_ownership(struct nv_rs_modeset_file *f,
                                    const struct nv_rs_kms_ioctl_params *p,
                                    bool grab)
{
    u32 device_handle = 0;
    u32 zero = 0;
    u32 i;
    struct nv_rs_kms_device_slot *dev;
    struct nv_rs_kms_owner_entry *free_slot = NULL;
    struct nv_rs_kms_owner_entry *existing = NULL;

    if (!p->address || p->size != NV_RS_KMS_SIMPLE_8B_SIZE)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;

    mutex_lock(&nv_rs_modeset_owner_lock);
    mutex_lock(&f->lock);
    dev = nv_rs_modeset_find_device_locked(f, device_handle);
    if (!dev) {
        mutex_unlock(&f->lock);
        mutex_unlock(&nv_rs_modeset_owner_lock);
        return -EINVAL;
    }

    for (i = 0; i < NV_RS_KMS_MAX_GLOBAL_OWNERS; i++) {
        if (nv_rs_modeset_owners[i].in_use) {
            if (nv_rs_modeset_owners[i].rm_device_id == dev->rm_device_id &&
                nv_rs_modeset_owners[i].mig_device == dev->mig_device) {
                existing = &nv_rs_modeset_owners[i];
                break;
            }
        } else if (!free_slot) {
            free_slot = &nv_rs_modeset_owners[i];
        }
    }

    if (grab) {
        if (existing) {
            if (existing->owner_file != f ||
                existing->owner_device_handle != device_handle) {
                mutex_unlock(&f->lock);
                mutex_unlock(&nv_rs_modeset_owner_lock);
                return -EBUSY;
            }
            /* Repeated grab by the current owner succeeds idempotently. */
            dev->has_ownership = true;
        } else {
            if (!free_slot) {
                mutex_unlock(&f->lock);
                mutex_unlock(&nv_rs_modeset_owner_lock);
                return -ENOSPC;
            }
            free_slot->in_use = true;
            free_slot->rm_device_id = dev->rm_device_id;
            free_slot->mig_device = dev->mig_device;
            free_slot->owner_file = f;
            free_slot->owner_device_handle = device_handle;
            dev->has_ownership = true;
        }
    } else {
        if (existing &&
            existing->owner_file == f &&
            existing->owner_device_handle == device_handle) {
            existing->in_use = false;
            existing->owner_file = NULL;
            existing->owner_device_handle = 0;
            existing->rm_device_id = 0;
            existing->mig_device = 0;
        }
        /* Stock ownership release frees swap groups allocated on this device. */
        nv_rs_modeset_clear_swap_groups_locked(f, device_handle);
        dev->has_ownership = false;
    }
    mutex_unlock(&f->lock);
    mutex_unlock(&nv_rs_modeset_owner_lock);

    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 4u, &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_alloc_swap_group(struct nv_rs_modeset_file *f,
                                           const struct nv_rs_kms_ioctl_params *p)
{
    u32 device_handle = 0;
    u32 sg_handle = 0;
    u32 i;
    struct nv_rs_kms_swap_group_slot *slot = NULL;

    /* 580.178.04 NvKmsAllocSwapGroupParams: 40 bytes (deviceHandle + headMask[8] + reply). */
    if (!p->address || p->size != NV_RS_KMS_ALLOC_SWAP_GROUP_SIZE)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;

    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, device_handle)) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    for (i = 0; i < NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE; i++) {
        if (!f->swap_groups[i].in_use) {
            slot = &f->swap_groups[i];
            break;
        }
    }
    if (!slot) {
        mutex_unlock(&f->lock);
        return -ENOSPC;
    }
    sg_handle = f->next_swap_group_handle++;
    if (f->next_swap_group_handle == 0)
        f->next_swap_group_handle = 1;
    slot->in_use = true;
    slot->device_handle = device_handle;
    slot->swap_group_handle = sg_handle;
    mutex_unlock(&f->lock);

    if (copy_to_user((u8 __user *)(uintptr_t)p->address +
                         NV_RS_KMS_ALLOC_SWAP_GROUP_REPLY_OFFSET,
                     &sg_handle, sizeof(sg_handle))) {
        mutex_lock(&f->lock);
        if (slot->in_use && slot->swap_group_handle == sg_handle)
            slot->in_use = false;
        mutex_unlock(&f->lock);
        return -EFAULT;
    }
    return 0;
}

static long nv_rs_modeset_free_swap_group(struct nv_rs_modeset_file *f,
                                          const struct nv_rs_kms_ioctl_params *p)
{
    u32 req[2] = { 0, 0 };
    u32 zero = 0;
    u32 i;
    bool found = false;

    if (!p->address || p->size != NV_RS_KMS_FREE_SWAP_GROUP_SIZE)
        return -EINVAL;
    if (copy_from_user(req, (const void __user *)(uintptr_t)p->address, sizeof(req)))
        return -EFAULT;

    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, req[0])) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    for (i = 0; i < NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE; i++) {
        if (f->swap_groups[i].in_use &&
            f->swap_groups[i].device_handle == req[0] &&
            f->swap_groups[i].swap_group_handle == req[1]) {
            f->swap_groups[i].in_use = false;
            f->swap_groups[i].device_handle = 0;
            f->swap_groups[i].swap_group_handle = 0;
            found = true;
            break;
        }
    }
    mutex_unlock(&f->lock);
    if (!found)
        return -EINVAL;
    if (copy_to_user((u8 __user *)(uintptr_t)p->address +
                         NV_RS_KMS_FREE_SWAP_GROUP_REPLY_OFFSET,
                     &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
}

static long nv_rs_modeset_headless_disp_cmd(struct nv_rs_modeset_file *f,
                                            const struct nv_rs_kms_ioctl_params *p)
{
    u32 expected;
    u32 device_handle = 0;

    if (p->cmd >= NV_RS_KMS_CMD_MAX)
        return -EINVAL;
    expected = nv_rs_kms_param_sizes[p->cmd];
    if (expected == 0 || !p->address || p->size != expected)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;
    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, device_handle)) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    mutex_unlock(&f->lock);
    /* Headless device (numDisps == 0): no physical disp/connector/dpy handles exist. */
    return -EOPNOTSUPP;
}

static long nv_rs_modeset_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct nv_rs_modeset_file *f = file->private_data;
    struct nv_rs_kms_ioctl_params p;

    if (!f)
        return -EINVAL;
    if (cmd != NV_RS_KMS_IOCTL_IOWR)
        return -ENOTTY;
    if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
        return -EFAULT;

    pr_debug("nvidia_rs_modeset: nvkms ioctl cmd=%u size=%u\n", p.cmd, p.size);
    switch (p.cmd) {
    case NV_RS_KMS_CMD_ALLOC_DEVICE:
        return nv_rs_modeset_alloc_device(f, &p);
    case NV_RS_KMS_CMD_FREE_DEVICE:
        return nv_rs_modeset_free_device(f, &p);
    case NV_RS_KMS_CMD_REGISTER_SURFACE:
        return nv_rs_modeset_register_surface(f, &p);
    case NV_RS_KMS_CMD_GET_NEXT_EVENT:
        return nv_rs_modeset_get_next_event(&p);
    case NV_RS_KMS_CMD_DECLARE_EVENT_INTEREST:
        return nv_rs_modeset_declare_event_interest(f, &p);
    case NV_RS_KMS_CMD_CLEAR_UNICAST_EVENT:
        return nv_rs_modeset_clear_unicast_event(&p);
    case NV_RS_KMS_CMD_FRAMEBUFFER_CONSOLE_DISABLED:
        return nv_rs_modeset_fbcon_disabled(f, &p);
    case NV_RS_KMS_CMD_GRAB_OWNERSHIP:
        return nv_rs_modeset_ownership(f, &p, true);
    case NV_RS_KMS_CMD_RELEASE_OWNERSHIP:
        return nv_rs_modeset_ownership(f, &p, false);
    case NV_RS_KMS_CMD_ALLOC_SWAP_GROUP:
        return nv_rs_modeset_alloc_swap_group(f, &p);
    case NV_RS_KMS_CMD_FREE_SWAP_GROUP:
        return nv_rs_modeset_free_swap_group(f, &p);
    default:
        return nv_rs_modeset_headless_disp_cmd(f, &p);
    }
}

static const struct file_operations nv_rs_modeset_fops = {
    .owner = THIS_MODULE,
    .open = nv_rs_modeset_open,
    .release = nv_rs_modeset_release,
    .unlocked_ioctl = nv_rs_modeset_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = compat_ptr_ioctl,
#endif
};

static struct miscdevice nv_rs_modeset_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "nvidia-rs-modeset",
    .fops = &nv_rs_modeset_fops,
    .mode = 0666,
};

static struct miscdevice nv_rs_modeset_compat_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "nvidia-modeset",
    .fops = &nv_rs_modeset_fops,
    .mode = 0666,
};

static bool nv_rs_modeset_compat_registered;

static int __init nv_rs_modeset_init(void)
{
    int ret;
    u8 ops_buf[256] = { 0 };
    u32 st = nv_rs_modeset_get_rm_ops(ops_buf);

    if (st != 0)
        pr_warn("nvidia_rs_modeset: nv_rs_modeset_get_rm_ops returned 0x%x\n", st);
    ret = misc_register(&nv_rs_modeset_misc);
    if (ret)
        return ret;
    if (misc_register(&nv_rs_modeset_compat_misc) == 0)
        nv_rs_modeset_compat_registered = true;
    pr_info("nvidia_rs_modeset: registered /dev/nvidia-rs-modeset%s\n",
            nv_rs_modeset_compat_registered ? " and /dev/nvidia-modeset" : "");
    return 0;
}

static void __exit nv_rs_modeset_exit(void)
{
    if (nv_rs_modeset_compat_registered) {
        misc_deregister(&nv_rs_modeset_compat_misc);
        nv_rs_modeset_compat_registered = false;
    }
    misc_deregister(&nv_rs_modeset_misc);
    pr_info("nvidia_rs_modeset: unloaded\n");
}

module_init(nv_rs_modeset_init);
module_exit(nv_rs_modeset_exit);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("nvdriver clean-room Rust modeset bridge module");
MODULE_VERSION("0.1");
