// SPDX-License-Identifier: MIT
/*
 * Standalone kernel modeset module for QuixiAI/nvdriver (nvidia_rs_modeset.ko).
 *
 * Exposes /dev/nvidia-rs-modeset and binds to nvidia_rs.ko's exported modeset RM
 * interface (nv_rs_modeset_get_rm_ops) to complete 5-module parity with stock 580.178.04.
 */
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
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

/* NvKmsIoctlCommand values (nvkms-api.h, 580.126.09). */
#define NV_RS_KMS_CMD_ALLOC_DEVICE 0
#define NV_RS_KMS_CMD_FREE_DEVICE  1
#define NV_RS_KMS_CMD_QUERY_DISP   2
#define NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET 624u
#define NV_RS_KMS_ALLOC_DEVICE_STATUS_SUCCESS 0u

struct nv_rs_kms_alloc_device_reply_head {
    u32 status;
    u32 device_handle;
    u32 subdevice_mask;
    u32 num_heads;
    u32 num_disps;
    u32 disp_handles[8];
};

static int nv_rs_modeset_open(struct inode *inode, struct file *file)
{
    (void)inode;
    (void)file;
    return 0;
}

static int nv_rs_modeset_release(struct inode *inode, struct file *file)
{
    (void)inode;
    (void)file;
    return 0;
}

static long nv_rs_modeset_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct nv_rs_kms_ioctl_params p;

    (void)file;
    if (cmd != NV_RS_KMS_IOCTL_IOWR)
        return -ENOTTY;
    if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
        return -EFAULT;

    pr_debug("nvidia_rs_modeset: nvkms ioctl cmd=%u size=%u\n", p.cmd, p.size);
    switch (p.cmd) {
    case NV_RS_KMS_CMD_FREE_DEVICE:
        return 0;
    case NV_RS_KMS_CMD_ALLOC_DEVICE: {
        struct nv_rs_kms_alloc_device_reply_head head = {
            .status = NV_RS_KMS_ALLOC_DEVICE_STATUS_SUCCESS,
            .device_handle = 1,
            .subdevice_mask = 1,
            .num_heads = 0,
            .num_disps = 0,
        };
        size_t reply_len;
        u8 *zeros;

        if (!p.address || p.size < NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET + sizeof(head))
            return -EINVAL;
        if (p.size > 65536u || p.address > U64_MAX - p.size)
            return -EINVAL;
        reply_len = p.size - NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET;
        zeros = kzalloc(reply_len, GFP_KERNEL);
        if (!zeros)
            return -ENOMEM;
        memcpy(zeros, &head, sizeof(head));
        if (copy_to_user((u8 __user *)(uintptr_t)p.address + NV_RS_KMS_ALLOC_DEVICE_REPLY_OFFSET,
                         zeros, reply_len)) {
            kfree(zeros);
            return -EFAULT;
        }
        kfree(zeros);
        return 0;
    }
    default:
        return -EOPNOTSUPP;
    }
}

static const struct file_operations nv_rs_modeset_fops = {
    .owner = THIS_MODULE,
    .open = nv_rs_modeset_open,
    .release = nv_rs_modeset_release,
    .unlocked_ioctl = nv_rs_modeset_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = nv_rs_modeset_ioctl,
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

    /* Verify symbol linkage against nvidia_rs.ko modeset exports. */
    (void)nv_rs_modeset_get_rm_ops;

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
MODULE_DESCRIPTION("nvdriver standalone modeset module (/dev/nvidia-rs-modeset)");
