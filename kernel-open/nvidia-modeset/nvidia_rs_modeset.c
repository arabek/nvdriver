// SPDX-License-Identifier: MIT
/*
 * Clean-room Rust-backed nvidia_rs_modeset.ko kernel module.
 * Exposes /dev/nvidia-rs-modeset (and /dev/nvidia-modeset when available) and
 * queries nvidia_rs.ko's exported modeset RM ops interface
 * (nv_rs_modeset_get_rm_ops) to complete 5-module parity with stock 580.178.04.
 */
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

extern u32 nv_rs_modeset_get_rm_ops(void *rm_ops);

/* Exact NvKmsIoctlParams UAPI from 580.126.09 nvkms-ioctl.h. */
struct nv_rs_kms_ioctl_params {
    u32 cmd;
    u32 size;
    u64 address;
};

#define NV_RS_KMS_IOCTL_MAGIC 'm'
#define NV_RS_KMS_IOCTL_CMD   0
#define NV_RS_KMS_IOCTL_IOWR \
    _IOWR(NV_RS_KMS_IOCTL_MAGIC, NV_RS_KMS_IOCTL_CMD, struct nv_rs_kms_ioctl_params)

/* NvKmsIoctlCommand values (nvkms-api.h, 580.178.04). */
#define NV_RS_KMS_CMD_ALLOC_DEVICE                 0
#define NV_RS_KMS_CMD_FREE_DEVICE                  1
#define NV_RS_KMS_CMD_QUERY_DISP                   2
#define NV_RS_KMS_CMD_REGISTER_SURFACE             16
#define NV_RS_KMS_CMD_UNREGISTER_SURFACE           17
#define NV_RS_KMS_CMD_GET_NEXT_EVENT               31
#define NV_RS_KMS_CMD_DECLARE_EVENT_INTEREST       32
#define NV_RS_KMS_CMD_CLEAR_UNICAST_EVENT          33
#define NV_RS_KMS_CMD_GRAB_OWNERSHIP               37
#define NV_RS_KMS_CMD_RELEASE_OWNERSHIP            38
#define NV_RS_KMS_CMD_ALLOC_SWAP_GROUP             45
#define NV_RS_KMS_CMD_FREE_SWAP_GROUP              46
#define NV_RS_KMS_CMD_FRAMEBUFFER_CONSOLE_DISABLED 62
#define NV_RS_KMS_CMD_MAX                          65u
#define NV_RS_KMS_VERSION_LEN      32u
#define NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET 624u
#define NV_RS_KMS_ALLOC_DEVICE_STATUS_SUCCESS 0u
#define NV_RS_KMS_MAX_DEVICES_PER_FILE 16u
#define NV_RS_KMS_MAX_SURFACES_PER_FILE 64u
#define NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE 16u
#define NV_RS_KMS_REGISTER_SURFACE_SIZE 152u
#define NV_RS_KMS_REGISTER_SURFACE_REPLY_OFFSET 144u
#define NV_RS_KMS_UNREGISTER_SURFACE_SIZE 16u
#define NV_RS_KMS_GET_NEXT_EVENT_SIZE 48u
#define NV_RS_KMS_GET_NEXT_EVENT_REPLY_OFFSET 8u
#define NV_RS_KMS_GET_NEXT_EVENT_REPLY_SIZE 40u
#define NV_RS_KMS_SIMPLE_8B_SIZE 8u
#define NV_RS_KMS_SWAP_GROUP_SIZE 12u

/* Exact 580.178.04 sizeof(struct NvKms*Params) table (0 = removed in stock nvkms.c). */
static const u32 nv_rs_kms_param_sizes[NV_RS_KMS_CMD_MAX] = {
    [0]  = 1440,   /* NVKMS_IOCTL_ALLOC_DEVICE */
    [1]  = 8,      /* NVKMS_IOCTL_FREE_DEVICE */
    [2]  = 172,    /* NVKMS_IOCTL_QUERY_DISP */
    [3]  = 44,     /* NVKMS_IOCTL_QUERY_CONNECTOR_STATIC_DATA */
    [4]  = 20,     /* NVKMS_IOCTL_QUERY_CONNECTOR_DYNAMIC_DATA */
    [5]  = 96,     /* NVKMS_IOCTL_QUERY_DPY_STATIC_DATA */
    [6]  = 37168,  /* NVKMS_IOCTL_QUERY_DPY_DYNAMIC_DATA */
    [7]  = 736,    /* NVKMS_IOCTL_VALIDATE_MODE_INDEX */
    [8]  = 664,    /* NVKMS_IOCTL_VALIDATE_MODE */
    [9]  = 190880, /* NVKMS_IOCTL_SET_MODE */
    [10] = 52,     /* NVKMS_IOCTL_SET_CURSOR_IMAGE */
    [11] = 20,     /* NVKMS_IOCTL_MOVE_CURSOR */
    [12] = 72,     /* NVKMS_IOCTL_SET_LUT */
    [13] = 36,     /* NVKMS_IOCTL_IDLE_BASE_CHANNEL */
    [14] = 3104,   /* NVKMS_IOCTL_FLIP */
    [15] = 20,     /* NVKMS_IOCTL_DECLARE_DYNAMIC_DPY_INTEREST */
    [16] = 152,    /* NVKMS_IOCTL_REGISTER_SURFACE */
    [17] = 16,     /* NVKMS_IOCTL_UNREGISTER_SURFACE */
    [18] = 16,     /* NVKMS_IOCTL_GRANT_SURFACE */
    [19] = 12,     /* NVKMS_IOCTL_ACQUIRE_SURFACE */
    [20] = 12,     /* NVKMS_IOCTL_RELEASE_SURFACE */
    [21] = 32,     /* NVKMS_IOCTL_SET_DPY_ATTRIBUTE */
    [22] = 24,     /* NVKMS_IOCTL_GET_DPY_ATTRIBUTE */
    [23] = 40,     /* NVKMS_IOCTL_GET_DPY_ATTRIBUTE_VALID_VALUES */
    [24] = 32,     /* NVKMS_IOCTL_SET_DISP_ATTRIBUTE */
    [25] = 24,     /* NVKMS_IOCTL_GET_DISP_ATTRIBUTE */
    [26] = 40,     /* NVKMS_IOCTL_GET_DISP_ATTRIBUTE_VALID_VALUES */
    [27] = 20,     /* NVKMS_IOCTL_QUERY_FRAMELOCK */
    [28] = 24,     /* NVKMS_IOCTL_SET_FRAMELOCK_ATTRIBUTE */
    [29] = 16,     /* NVKMS_IOCTL_GET_FRAMELOCK_ATTRIBUTE */
    [30] = 32,     /* NVKMS_IOCTL_GET_FRAMELOCK_ATTRIBUTE_VALID_VALUES */
    [31] = 48,     /* NVKMS_IOCTL_GET_NEXT_EVENT */
    [32] = 8,      /* NVKMS_IOCTL_DECLARE_EVENT_INTEREST */
    [33] = 8,      /* NVKMS_IOCTL_CLEAR_UNICAST_EVENT */
    [34] = 0,      /* removed 3DVision */
    [35] = 0,      /* removed 3DVision */
    [36] = 1196,   /* NVKMS_IOCTL_SET_LAYER_POSITION */
    [37] = 8,      /* NVKMS_IOCTL_GRAB_OWNERSHIP */
    [38] = 8,      /* NVKMS_IOCTL_RELEASE_OWNERSHIP */
    [39] = 32,     /* NVKMS_IOCTL_GRANT_PERMISSIONS */
    [40] = 28,     /* NVKMS_IOCTL_ACQUIRE_PERMISSIONS */
    [41] = 32,     /* NVKMS_IOCTL_REVOKE_PERMISSIONS */
    [42] = 36,     /* NVKMS_IOCTL_QUERY_DPY_CRC32 */
    [43] = 12,     /* NVKMS_IOCTL_REGISTER_DEFERRED_REQUEST_FIFO */
    [44] = 12,     /* NVKMS_IOCTL_UNREGISTER_DEFERRED_REQUEST_FIFO */
    [45] = 12,     /* NVKMS_IOCTL_ALLOC_SWAP_GROUP */
    [46] = 12,     /* NVKMS_IOCTL_FREE_SWAP_GROUP */
    [47] = 2568,   /* NVKMS_IOCTL_JOIN_SWAP_GROUP */
    [48] = 1032,   /* NVKMS_IOCTL_LEAVE_SWAP_GROUP */
    [49] = 32,     /* NVKMS_IOCTL_SET_SWAP_GROUP_CLIP_LIST */
    [50] = 16,     /* NVKMS_IOCTL_GRANT_SWAP_GROUP */
    [51] = 12,     /* NVKMS_IOCTL_ACQUIRE_SWAP_GROUP */
    [52] = 12,     /* NVKMS_IOCTL_RELEASE_SWAP_GROUP */
    [53] = 24,     /* NVKMS_IOCTL_SWITCH_MUX */
    [54] = 16,     /* NVKMS_IOCTL_GET_MUX_STATE */
    [55] = 20,     /* NVKMS_IOCTL_ENABLE_VBLANK_SYNC_OBJECT */
    [56] = 20,     /* NVKMS_IOCTL_DISABLE_VBLANK_SYNC_OBJECT */
    [57] = 20,     /* NVKMS_IOCTL_NOTIFY_VBLANK */
    [58] = 72,     /* NVKMS_IOCTL_SET_FLIPLOCK_GROUP */
    [59] = 32,     /* NVKMS_IOCTL_ENABLE_VBLANK_SEM_CONTROL */
    [60] = 16,     /* NVKMS_IOCTL_DISABLE_VBLANK_SEM_CONTROL */
    [61] = 16,     /* NVKMS_IOCTL_ACCEL_VBLANK_SEM_CONTROLS */
    [62] = 8,      /* NVKMS_IOCTL_FRAMEBUFFER_CONSOLE_DISABLED */
    [63] = 40,     /* NVKMS_IOCTL_REGISTER_VBLANK_INTR_CALLBACK */
    [64] = 20,     /* NVKMS_IOCTL_UNREGISTER_VBLANK_INTR_CALLBACK */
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

struct nv_rs_kms_surface_slot {
    bool in_use;
    u32 device_handle;
    u32 surface_handle;
};

struct nv_rs_kms_swap_group_slot {
    bool in_use;
    u32 device_handle;
    u32 swap_group_handle;
};

struct nv_rs_modeset_file {
    struct mutex lock;
    u32 next_handle;
    u32 next_surface_handle;
    u32 next_swap_group_handle;
    u32 event_interest_mask;
    struct nv_rs_kms_device_slot devices[NV_RS_KMS_MAX_DEVICES_PER_FILE];
    struct nv_rs_kms_surface_slot surfaces[NV_RS_KMS_MAX_SURFACES_PER_FILE];
    struct nv_rs_kms_swap_group_slot swap_groups[NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE];
};

static int nv_rs_modeset_open(struct inode *inode, struct file *file)
{
    struct nv_rs_modeset_file *f;

    (void)inode;
    f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        return -ENOMEM;
    mutex_init(&f->lock);
    f->next_handle = 1;
    f->next_surface_handle = 1;
    f->next_swap_group_handle = 1;
    file->private_data = f;
    return 0;
}

static int nv_rs_modeset_release(struct inode *inode, struct file *file)
{
    struct nv_rs_modeset_file *f = file->private_data;

    (void)inode;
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

    mutex_lock(&f->lock);
    for (i = 0; i < NV_RS_KMS_MAX_DEVICES_PER_FILE; i++) {
        if (f->devices[i].in_use && f->devices[i].handle == req.device_handle) {
            u32 j;
            f->devices[i].in_use = false;
            f->devices[i].has_ownership = false;
            f->devices[i].handle = 0;
            f->devices[i].rm_device_id = 0;
            f->devices[i].mig_device = 0;
            for (j = 0; j < NV_RS_KMS_MAX_SURFACES_PER_FILE; j++) {
                if (f->surfaces[j].in_use &&
                    f->surfaces[j].device_handle == req.device_handle) {
                    f->surfaces[j].in_use = false;
                    f->surfaces[j].device_handle = 0;
                    f->surfaces[j].surface_handle = 0;
                }
            }
            for (j = 0; j < NV_RS_KMS_MAX_SWAP_GROUPS_PER_FILE; j++) {
                if (f->swap_groups[j].in_use &&
                    f->swap_groups[j].device_handle == req.device_handle) {
                    f->swap_groups[j].in_use = false;
                    f->swap_groups[j].device_handle = 0;
                    f->swap_groups[j].swap_group_handle = 0;
                }
            }
            found = true;
            break;
        }
    }
    mutex_unlock(&f->lock);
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
    u32 surf_handle = 0;
    u32 i;
    struct nv_rs_kms_surface_slot *slot = NULL;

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
    for (i = 0; i < NV_RS_KMS_MAX_SURFACES_PER_FILE; i++) {
        if (!f->surfaces[i].in_use) {
            slot = &f->surfaces[i];
            break;
        }
    }
    if (!slot) {
        mutex_unlock(&f->lock);
        return -ENOSPC;
    }
    surf_handle = f->next_surface_handle++;
    if (f->next_surface_handle == 0)
        f->next_surface_handle = 1;
    slot->in_use = true;
    slot->device_handle = device_handle;
    slot->surface_handle = surf_handle;
    mutex_unlock(&f->lock);

    if (copy_to_user((u8 __user *)(uintptr_t)p->address +
                         NV_RS_KMS_REGISTER_SURFACE_REPLY_OFFSET,
                     &surf_handle, sizeof(surf_handle))) {
        mutex_lock(&f->lock);
        if (slot->in_use && slot->surface_handle == surf_handle)
            slot->in_use = false;
        mutex_unlock(&f->lock);
        return -EFAULT;
    }
    return 0;
}

static long nv_rs_modeset_unregister_surface(struct nv_rs_modeset_file *f,
                                             const struct nv_rs_kms_ioctl_params *p)
{
    u32 req[2] = { 0, 0 };
    u32 zero = 0;
    u32 i;
    bool found = false;

    if (!p->address || p->size != NV_RS_KMS_UNREGISTER_SURFACE_SIZE)
        return -EINVAL;
    if (copy_from_user(req, (const void __user *)(uintptr_t)p->address, sizeof(req)))
        return -EFAULT;

    mutex_lock(&f->lock);
    if (!nv_rs_modeset_find_device_locked(f, req[0])) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    for (i = 0; i < NV_RS_KMS_MAX_SURFACES_PER_FILE; i++) {
        if (f->surfaces[i].in_use &&
            f->surfaces[i].device_handle == req[0] &&
            f->surfaces[i].surface_handle == req[1]) {
            f->surfaces[i].in_use = false;
            f->surfaces[i].device_handle = 0;
            f->surfaces[i].surface_handle = 0;
            found = true;
            break;
        }
    }
    mutex_unlock(&f->lock);
    if (!found)
        return -EINVAL;
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 12u, &zero, sizeof(zero)))
        return -EFAULT;
    return 0;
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

static long nv_rs_modeset_device_simple_8b(struct nv_rs_modeset_file *f,
                                           const struct nv_rs_kms_ioctl_params *p,
                                           int ownership_delta)
{
    u32 device_handle = 0;
    u32 zero = 0;
    struct nv_rs_kms_device_slot *dev;

    if (!p->address || p->size != NV_RS_KMS_SIMPLE_8B_SIZE)
        return -EINVAL;
    if (copy_from_user(&device_handle, (const void __user *)(uintptr_t)p->address,
                       sizeof(device_handle)))
        return -EFAULT;
    mutex_lock(&f->lock);
    dev = nv_rs_modeset_find_device_locked(f, device_handle);
    if (!dev) {
        mutex_unlock(&f->lock);
        return -EINVAL;
    }
    if (ownership_delta > 0)
        dev->has_ownership = true;
    else if (ownership_delta < 0)
        dev->has_ownership = false;
    mutex_unlock(&f->lock);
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

    if (!p->address || p->size != NV_RS_KMS_SWAP_GROUP_SIZE)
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

    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 8u, &sg_handle, sizeof(sg_handle))) {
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

    if (!p->address || p->size != NV_RS_KMS_SWAP_GROUP_SIZE)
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
    if (copy_to_user((u8 __user *)(uintptr_t)p->address + 8u, &zero, sizeof(zero)))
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
    case NV_RS_KMS_CMD_UNREGISTER_SURFACE:
        return nv_rs_modeset_unregister_surface(f, &p);
    case NV_RS_KMS_CMD_GET_NEXT_EVENT:
        return nv_rs_modeset_get_next_event(&p);
    case NV_RS_KMS_CMD_DECLARE_EVENT_INTEREST:
        return nv_rs_modeset_declare_event_interest(f, &p);
    case NV_RS_KMS_CMD_CLEAR_UNICAST_EVENT:
    case NV_RS_KMS_CMD_FRAMEBUFFER_CONSOLE_DISABLED:
        return nv_rs_modeset_device_simple_8b(f, &p, 0);
    case NV_RS_KMS_CMD_GRAB_OWNERSHIP:
        return nv_rs_modeset_device_simple_8b(f, &p, 1);
    case NV_RS_KMS_CMD_RELEASE_OWNERSHIP:
        return nv_rs_modeset_device_simple_8b(f, &p, -1);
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
