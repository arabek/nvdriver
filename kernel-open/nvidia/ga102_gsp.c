// SPDX-License-Identifier: MIT
/*
 * GA102 (Ampere) GSP-RM boot for nvdriver's nvidia_rs. See ga102_gsp.h for what it does and where it comes from:
 * nouveau's GSP / falcon code (MIT, Red Hat Inc. and NVIDIA) rewritten for this module, with the structure layouts
 * of NVIDIA's open-gpu-kernel-modules 580.178.04 (MIT).
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "ga102_gsp.h"

#define GSP_FLCN   0x110000
#define SEC2_FLCN  0x840000
#define RV         0x1000      /* falcon2 / RISC-V registers: falcon base + 0x1000 */
#define GSP_PAGE   0x1000

#define GLOG(g, fmt, ...) dev_info((g)->dev, "ga102-gsp: " fmt "\n", ##__VA_ARGS__)
#define GERR(g, fmt, ...) dev_err((g)->dev, "ga102-gsp: " fmt "\n", ##__VA_ARGS__)

static inline u32 rd32(struct ga102_gsp *g, u32 a) { return ioread32(g->bar0 + a); }
static inline void wr32(struct ga102_gsp *g, u32 a, u32 v) { iowrite32(v, g->bar0 + a); }
static inline u32 mask32(struct ga102_gsp *g, u32 a, u32 m, u32 v)
{
	u32 o = rd32(g, a);
	wr32(g, a, (o & ~m) | v);
	return o;
}
#define frd(g, b, o)        rd32(g, (b) + (o))
#define fwr(g, b, o, v)     wr32(g, (b) + (o), v)
#define fmask(g, b, o, m, v) mask32(g, (b) + (o), m, v)

/* busy poll (short waits, any context) */
#define POLL_US(cond, us) ({                                         \
	ktime_t __end = ktime_add_us(ktime_get(), (us));             \
	bool __ok;                                                    \
	for (;;) {                                                    \
		if (cond) { __ok = true; break; }                     \
		if (ktime_after(ktime_get(), __end)) { __ok = !!(cond); break; } \
		udelay(1);                                            \
	}                                                             \
	__ok; })
/* sleeping poll (long waits, process context) */
#define POLL_SLEEP(cond, us) ({                                      \
	ktime_t __end = ktime_add_us(ktime_get(), (us));             \
	bool __ok;                                                    \
	for (;;) {                                                    \
		if (cond) { __ok = true; break; }                     \
		if (ktime_after(ktime_get(), __end)) { __ok = !!(cond); break; } \
		usleep_range(10, 20);                                 \
	}                                                             \
	__ok; })

static int gdma_get(struct ga102_gsp *g, size_t size, struct ga102_dma *m)
{
	m->size = size;
	m->cpu = dma_alloc_coherent(g->dev, PAGE_ALIGN(size), &m->addr, GFP_KERNEL);
	if (!m->cpu)
		return -ENOMEM;
	memset(m->cpu, 0, PAGE_ALIGN(size));
	return 0;
}

static void gdma_put(struct ga102_gsp *g, struct ga102_dma *m)
{
	if (m->cpu)
		dma_free_coherent(g->dev, PAGE_ALIGN(m->size), m->cpu, m->addr);
	memset(m, 0, sizeof(*m));
}

/* ------------------------------------------------------------------ falcon (nouveau nvkm/falcon/{ga102,gm200}.c) */

static int flcn_select(struct ga102_gsp *g, u32 b)
{
	if (frd(g, b, RV + 0x668) & 0x10) {
		fwr(g, b, RV + 0x668, 0);
		if (!POLL_US(frd(g, b, RV + 0x668) & 1, 10000))
			return -ETIMEDOUT;
	}
	return 0;
}

static int flcn_wait_scrub(struct ga102_gsp *g, u32 b)
{
	(void)frd(g, b, 0x040);
	if (!POLL_US(!(frd(g, b, 0x0f4) & 0x1000), 20000))
		return -ETIMEDOUT;
	return 0;
}

static int flcn_reset_eng(struct ga102_gsp *g, u32 b)
{
	(void)frd(g, b, 0x0f4);
	(void)POLL_US(frd(g, b, 0x0f4) & 0x80000000, 150);   /* reset_prep, no error */
	fmask(g, b, 0x3c0, 1, 1);
	udelay(10);
	fmask(g, b, 0x3c0, 1, 0);
	return flcn_wait_scrub(g, b);
}

static int flcn_reset(struct ga102_gsp *g, u32 b)
{
	int r;
	/* disable */
	r = flcn_select(g, b);
	if (r)
		return r;
	fmask(g, b, 0x048, 3, 0);
	fwr(g, b, 0x014, 0xffffffff);
	r = flcn_reset_eng(g, b);
	if (r)
		return r;
	/* enable */
	r = flcn_reset_eng(g, b);
	if (r)
		return r;
	r = flcn_select(g, b);
	if (r)
		return r;
	r = flcn_wait_scrub(g, b);
	if (r)
		return r;
	fwr(g, b, 0x084, rd32(g, 0x000000));
	return 0;
}

static int flcn_dma_wr(struct ga102_gsp *g, u32 b, u64 dma_addr, u32 dma_base, bool imem, u32 mem_base,
		       u32 len, bool sec)
{
	u32 cmd = (ilog2(256) - 2) << 8, dst = mem_base, src = dma_base, start = 0;

	if (!len || (len & 255))
		return -EINVAL;
	if (!imem) {
		start = dma_base;
		dma_addr += dma_base;
	}
	if (imem)
		cmd |= 0x10;
	if (sec)
		cmd |= 0x04;
	fwr(g, b, 0x110, lower_32_bits(dma_addr >> 8));
	fwr(g, b, 0x128, upper_32_bits(dma_addr >> 8) & 0x1ff);
	while (len >= 256) {
		fwr(g, b, 0x114, dst);
		fwr(g, b, 0x11c, src - start);
		fwr(g, b, 0x118, cmd);
		if (!POLL_US(frd(g, b, 0x118) & 2, 10000))     /* a 256-byte block takes microseconds */
			return -ETIMEDOUT;
		src += 256;
		dst += 256;
		len -= 256;
	}
	return 0;
}

static int hsfw_sig_idx(struct ga102_gsp *g, struct ga102_hsfw *fw)
{
	u32 reg;

	if (fw->engine_id & 0x400) {         /* GSP: FWSEC (nouveau ga102_gsp_fwsec_signature) */
		u32 sigv = fw->fuse_ver, regv;
		int idx = 0;

		reg = rd32(g, 0x8241c0 + (fw->ucode_id - 1) * 4);
		regv = BIT(fls(reg));
		GLOG(g, "%s: brom %08x %08x sig_fuse_version %08x reg_fuse_version %08x -> %08x", fw->name,
		     fw->engine_id, fw->ucode_id, fw->fuse_ver, reg, regv);
		if (!(regv & fw->fuse_ver))
			return -EINVAL;
		while (!(regv & sigv & 1)) {
			idx += sigv & 1;
			regv >>= 1;
			sigv >>= 1;
		}
		return idx;
	}
	if (fw->engine_id & 0x1)             /* SEC2 (nouveau ga100_flcn_fw_signature) */
		reg = rd32(g, 0x824140 + (fw->ucode_id - 1) * 4);
	else if (fw->engine_id & 0x4)
		reg = rd32(g, 0x824100 + (fw->ucode_id - 1) * 4);
	else
		return -ENOSYS;
	GLOG(g, "%s: brom %08x %08x fuse_version %d reg_fuse_version %08x", fw->name, fw->engine_id,
	     fw->ucode_id, fw->fuse_ver, reg);
	if (reg) {
		int v = fls(reg);

		if (fw->fuse_ver < v)
			return -EINVAL;
		return fw->fuse_ver - v;
	}
	return fw->sig_nr - 1;
}

static int hsfw_patch(struct ga102_gsp *g, struct ga102_hsfw *fw)
{
	int idx = hsfw_sig_idx(g, fw);

	if (idx < 0)
		return idx;
	if (idx >= fw->sig_nr)
		return -EINVAL;
	GLOG(g, "%s: patching signature %d of %d (%u B) at image +%#x", fw->name, idx, fw->sig_nr, fw->sig_size,
	     fw->sig_base_img);
	memcpy((u8 *)fw->img.cpu + fw->sig_base_img, fw->sigs + idx * fw->sig_size, fw->sig_size);
	fw->patched = true;
	return 0;
}

/* load and run a heavy-secure ucode on falcon b; nouveau nvkm_falcon_fw_boot + ga102_flcn_fw_{load,boot} */
static int hsfw_boot(struct ga102_gsp *g, u32 b, struct ga102_hsfw *fw, u32 *mbox0, u32 *mbox1, u32 mbox0_ok)
{
	u32 m0, m1;
	bool halted;
	int r;

	if (!fw->patched) {
		r = hsfw_patch(g, fw);
		if (r)
			return r;
	}
	r = flcn_reset(g, b);
	if (r) {
		GERR(g, "%s: falcon reset %d", fw->name, r);
		return r;
	}
	fmask(g, b, 0x624, 0x80, 0x80);
	fwr(g, b, 0x10c, 0);
	fmask(g, b, 0x600, 0x10007, (0 << 16) | (1 << 2) | 1);
	r = flcn_dma_wr(g, b, fw->img.addr, fw->imem_base_img, true, fw->imem_base, fw->imem_size, true);
	if (!r)
		r = flcn_dma_wr(g, b, fw->img.addr, fw->dmem_base_img, false, fw->dmem_base, fw->dmem_size, false);
	if (r) {
		GERR(g, "%s: DMA load %d", fw->name, r);
		return r;
	}
	GLOG(g, "%s: imem %#x <- %#x B at +%#x, dmem %#x <- %#x B at +%#x (dma %pad)", fw->name, fw->imem_base,
	     fw->imem_size, fw->imem_base_img, fw->dmem_base, fw->dmem_size, fw->dmem_base_img, &fw->img.addr);
	fwr(g, b, RV + 0x210, fw->dmem_sign);
	fwr(g, b, RV + 0x19c, fw->engine_id);
	fwr(g, b, RV + 0x198, fw->ucode_id);
	fwr(g, b, RV + 0x180, 1);
	fwr(g, b, 0x040, mbox0 ? *mbox0 : 0xcafebeef);
	if (mbox1)
		fwr(g, b, 0x044, *mbox1);
	fwr(g, b, 0x104, fw->boot_addr);
	fwr(g, b, 0x100, 2);
	halted = POLL_SLEEP(frd(g, b, 0x100) & 0x10, 2000000);
	m0 = frd(g, b, 0x040);
	m1 = frd(g, b, 0x044);
	GLOG(g, "%s: %s, mbox %08x %08x", fw->name, halted ? "halted" : "TIMEOUT (not halted)", m0, m1);
	if (mbox0)
		*mbox0 = m0;
	if (mbox1)
		*mbox1 = m1;
	if (!halted)
		return -ETIMEDOUT;
	if (m0 != mbox0_ok)
		return -EIO;
	return 0;
}

static void hsfw_free(struct ga102_gsp *g, struct ga102_hsfw *fw)
{
	gdma_put(g, &fw->img);
	kfree(fw->sigs);
	memset(fw, 0, sizeof(*fw));
}

/* ------------------------------------------------------------------ VBIOS and FWSEC (nouveau gsp/fwsec.c) */

static u32 vb_tr(struct ga102_gsp *g, u32 a)
{
	if (a >= g->image0_size && g->imaged_addr)
		return a - g->image0_size + g->imaged_addr;
	return a;
}
static u8 vb8(struct ga102_gsp *g, u32 a) { a = vb_tr(g, a); return a < g->vbios_size ? g->vbios[a] : 0; }
static u16 vb16(struct ga102_gsp *g, u32 a) { return vb8(g, a) | vb8(g, a + 1) << 8; }
static u32 vb32(struct ga102_gsp *g, u32 a) { return vb16(g, a) | (u32)vb16(g, a + 2) << 16; }
static u16 raw16(struct ga102_gsp *g, u32 a) { return a + 1 < g->vbios_size ? g->vbios[a] | g->vbios[a + 1] << 8 : 0; }
static u32 raw32(struct ga102_gsp *g, u32 a) { return raw16(g, a) | (u32)raw16(g, a + 2) << 16; }

static int vbios_load(struct ga102_gsp *g)
{
	u32 i, b = 0, bit = 0, tbl, cnt, hdr, len, data = 0;
	u32 c50;
	u8 ent_len, ents;

	g->vbios_size = 0x100000;
	g->vbios = vmalloc(g->vbios_size);
	if (!g->vbios)
		return -ENOMEM;
	pci_read_config_dword(g->pdev, 0x50, &c50);
	if (c50 & 1)
		pci_write_config_dword(g->pdev, 0x50, c50 & ~1);    /* PROM readable (ROM shadow off) */
	for (i = 0; i < g->vbios_size; i += 4)
		*(u32 *)(g->vbios + i) = rd32(g, 0x300000 + i);
	if (c50 & 1)
		pci_write_config_dword(g->pdev, 0x50, c50);
	if (raw16(g, 0) != 0xaa55) {
		GERR(g, "VBIOS: no ROM signature (%04x)", raw16(g, 0));
		return -ENODEV;
	}
	/* PCI images: image0's size and the first type-0xe0 image */
	for (i = 0; i < 16; i++) {
		u32 p, sz, typ, last, n;
		u16 sig = raw16(g, b);

		if (sig != 0xaa55 && sig != 0xbb77 && sig != 0x4e56)
			break;
		p = b + raw16(g, b + 0x18);
		sz = raw16(g, p + 0x10) * 512;
		typ = g->vbios[p + 0x14];
		last = g->vbios[p + 0x15] & 0x80;
		n = (p + raw16(g, p + 0xa) + 0xf) & ~0xf;
		if (typ != 0x70 && raw32(g, n) == 0x4544504e) {    /* NPDE */
			sz = raw16(g, n + 8) * 512;
			last = g->vbios[n + 0xa] & 0x80;
		}
		if (i == 0)
			g->image0_size = sz;
		else if (typ == 0xe0 && !g->imaged_addr)
			g->imaged_addr = b;
		if (last || !sz)
			break;
		b += sz;
	}
	for (i = 0; i + 5 < g->vbios_size; i++)
		if (g->vbios[i] == 0xff && g->vbios[i + 1] == 0xb8 && !memcmp(g->vbios + i + 2, "BIT", 3)) {
			bit = i;
			break;
		}
	if (!bit) {
		GERR(g, "VBIOS: no BIT table");
		return -ENODEV;
	}
	ent_len = g->vbios[bit + 9];
	ents = g->vbios[bit + 10];
	tbl = 0;
	for (i = 0; i < ents; i++) {
		u32 e = bit + 12 + i * ent_len;

		if (g->vbios[e] == 'p' && g->vbios[e + 1] == 2 && raw16(g, e + 2) >= 4)
			tbl = vb32(g, raw16(g, e + 4));
	}
	if (!tbl) {
		GERR(g, "VBIOS: no falcon ucode table (BIT 'p')");
		return -ENODEV;
	}
	hdr = vb8(g, tbl + 1);
	len = vb8(g, tbl + 2);
	cnt = vb8(g, tbl + 3);
	for (i = 0; i < cnt; i++) {
		u32 e = tbl + hdr + i * len;

		if (vb8(g, e) == 0x85) {
			data = vb32(g, e + 2);
			break;
		}
	}
	if (!data) {
		GERR(g, "VBIOS: no FWSEC (app 0x85)");
		return -ENODEV;
	}
	g->fwsec_desc = vb_tr(g, data);
	GLOG(g, "VBIOS: image0 %#x, image 0xe0 at %#x, BIT at %#x, falcon table %#x, FWSEC desc at %#x", g->image0_size,
	     g->imaged_addr, bit, vb_tr(g, tbl), g->fwsec_desc);
	return 0;
}

#define FWSEC_CMD_FRTS 0x15
#define FWSEC_CMD_SB   0x19

static int fwsec_build(struct ga102_gsp *g, struct ga102_hsfw *fw, u32 init_cmd)
{
	u32 d = g->fwsec_desc, hdr = raw32(g, d), size, vers, i;
	u32 pkc, iface, imem_pb, imem_ls, dmem_pb, dmem_ls, img;
	u8 *dmem, *ih;
	int r;

	size = hdr >> 16;
	vers = (hdr >> 8) & 0xff;
	if (!(hdr & 1) || vers != 3) {
		GERR(g, "FWSEC: descriptor version %u not supported (hdr %08x)", vers, hdr);
		return -EINVAL;
	}
	pkc = raw32(g, d + 8);
	iface = raw32(g, d + 12);
	imem_pb = raw32(g, d + 16);
	imem_ls = raw32(g, d + 20);
	dmem_pb = raw32(g, d + 28);
	dmem_ls = raw32(g, d + 32);
	img = d + size;
	if (img + imem_ls + dmem_ls > g->vbios_size)
		return -EINVAL;
	fw->name = init_cmd == FWSEC_CMD_FRTS ? "fwsec-frts" : "fwsec-sb";
	r = gdma_get(g, imem_ls + ALIGN(dmem_ls, 256), &fw->img);
	if (r)
		return r;
	memcpy(fw->img.cpu, g->vbios + img, imem_ls + dmem_ls);
	fw->imem_base_img = 0;
	fw->imem_base = imem_pb;
	fw->imem_size = imem_ls;
	fw->dmem_base_img = imem_ls;
	fw->dmem_base = dmem_pb;
	fw->dmem_size = ALIGN(dmem_ls, 256);
	fw->dmem_sign = pkc;
	fw->boot_addr = 0;
	fw->engine_id = raw16(g, d + 36);
	fw->ucode_id = g->vbios[d + 38];
	fw->sig_nr = g->vbios[d + 39];
	fw->fuse_ver = raw16(g, d + 40);
	fw->sig_size = 96 * 4;
	fw->sig_base_img = fw->dmem_base_img + pkc;
	fw->sigs = kmemdup(g->vbios + d + 0x2c, fw->sig_nr * fw->sig_size, GFP_KERNEL);
	if (!fw->sigs)
		return -ENOMEM;

	/* the DMEM mapper: init command and FRTS region (nouveau nvkm_gsp_fwsec_patch) */
	dmem = (u8 *)fw->img.cpu + fw->dmem_base_img;
	ih = dmem + iface;
	if (ih[0] != 1)
		return -EINVAL;
	for (i = 0; i < ih[3]; i++) {
		u8 *app = ih + ih[1] + i * ih[2];
		u32 id = get_unaligned_le32(app), base = get_unaligned_le32(app + 4);
		u8 *map, *cmd;
		u32 cmd_off;

		if (id != 4)
			continue;
		map = dmem + base;
		if (get_unaligned_le32(map) != 0x50414d44) {   /* "DMAP" */
			GERR(g, "FWSEC: DMEM mapper signature %08x", get_unaligned_le32(map));
			return -EINVAL;
		}
		put_unaligned_le32(init_cmd, map + 44);
		cmd_off = get_unaligned_le32(map + 8);
		cmd = dmem + cmd_off;
		put_unaligned_le32(1, cmd + 0);              /* read_vbios.ver */
		put_unaligned_le32(24, cmd + 4);             /* read_vbios.hdr */
		put_unaligned_le64(0, cmd + 8);              /* read_vbios.addr */
		put_unaligned_le32(0, cmd + 16);             /* read_vbios.size */
		put_unaligned_le32(2, cmd + 20);             /* read_vbios.flags */
		if (init_cmd == FWSEC_CMD_FRTS) {
			put_unaligned_le32(1, cmd + 24);                         /* frts_region.ver */
			put_unaligned_le32(20, cmd + 28);                        /* frts_region.hdr */
			put_unaligned_le32(g->frts_addr >> 12, cmd + 32);        /* addr (4K) */
			put_unaligned_le32(g->frts_size >> 12, cmd + 36);        /* size (4K) */
			put_unaligned_le32(2, cmd + 40);                         /* type FB */
		}
		GLOG(g, "%s: v3 ucode %u engine %#x, %u sigs (versions %#x), IMEM %#x + DMEM %#x, cmd %#x at DMEM+%#x",
		     fw->name, fw->ucode_id, fw->engine_id, fw->sig_nr, fw->fuse_ver, imem_ls, dmem_ls, init_cmd,
		     cmd_off);
		return 0;
	}
	return -EINVAL;
}

/* ------------------------------------------------------------------ FB layout (nouveau tu102_gsp_oneinit) */

static int fb_layout(struct ga102_gsp *g)
{
	u32 mb = rd32(g, 0x1183a4), v;
	u64 base;

	if (!mb || mb == 0xffffffff || (mb & 0xbad00000) == 0xbad00000) {
		GERR(g, "usable FB size register 0x1183a4 = %08x", mb);
		return -EIO;
	}
	g->fb_size = (u64)mb << 20;
	base = g->fb_size - 0x100000;
	v = rd32(g, 0x625f04);
	if (!(v & 8)) {
		g->vga_ws_addr = base;
	} else {
		u64 a = (u64)(v & 0xffffff00) << 8;

		g->vga_ws_addr = a < base ? g->fb_size - 0x20000 : a;
	}
	g->vga_ws_size = g->fb_size - g->vga_ws_addr;
	g->frts_size = 0x100000;
	g->frts_addr = ALIGN_DOWN(g->vga_ws_addr, 0x20000) - g->frts_size;
	GLOG(g, "FB %llu MiB, VGA workspace %#llx (+%#llx, reg %08x), FRTS %#llx + %#llx", g->fb_size >> 20,
	     g->vga_ws_addr, g->vga_ws_size, v, g->frts_addr, g->frts_size);
	return 0;
}

static void fb_layout_wpr(struct ga102_gsp *g)
{
	u32 gb = DIV_ROUND_UP_ULL(g->fb_size, 1ULL << 30);
	u64 heap = (22ULL << 20) + (8ULL << 20) + ALIGN((96ULL << 10) * gb, 1 << 20) +
		   ALIGN((48ULL << 10) * 2048, 1 << 20);           /* LIBOS3 bare metal, TU10x base (r570 ga102) */

	heap = max_t(u64, heap, 88ULL << 20);
	g->boot_size = g->boot_fw.size;
	g->boot_addr = ALIGN_DOWN(g->frts_addr - g->boot_size, 0x1000);
	g->elf_size = g->fw_len;
	g->elf_addr = ALIGN_DOWN(g->boot_addr - g->elf_size, 0x10000);
	g->heap_size = heap;
	g->heap_addr = ALIGN_DOWN(g->elf_addr - g->heap_size, 0x100000);
	g->heap_size = ALIGN_DOWN(g->elf_addr - g->heap_addr, 0x100000);
	g->wpr2_addr = ALIGN_DOWN(g->heap_addr - sizeof(GspFwWprMeta580), 0x100000);
	g->wpr2_size = g->frts_addr + g->frts_size - g->wpr2_addr;
	g->nonwpr_size = 0x100000;
	g->nonwpr_addr = g->wpr2_addr - g->nonwpr_size;
	GLOG(g, "WPR2 %#llx..%#llx: heap %#llx + %#llx, ELF %#llx + %#llx, boot %#llx + %#llx, FRTS %#llx; non-WPR heap %#llx",
	     g->wpr2_addr, g->wpr2_addr + g->wpr2_size, g->heap_addr, g->heap_size, g->elf_addr, g->elf_size,
	     g->boot_addr, g->boot_size, g->frts_addr, g->nonwpr_addr);
}

/* ------------------------------------------------------------------ firmware files */

static int booter_build(struct ga102_gsp *g, const char *file, struct ga102_hsfw *fw)
{
	const struct firmware *blob;
	char path[96];
	const u8 *d;
	u32 data_off, data_size, hs, sig_prod_off, sig_prod_size, loc, sig, cnt, meta_off, lh;
	int r;

	snprintf(path, sizeof(path), "%s/%s", g->fw_dir, file);
	r = request_firmware(&blob, path, g->dev);
	if (r) {
		GERR(g, "%s: %d", path, r);
		return r;
	}
	d = blob->data;
	r = -EINVAL;
	if (blob->size < 64 || get_unaligned_le32(d) != 0x10de)
		goto out;
	hs = get_unaligned_le32(d + 12);
	data_off = get_unaligned_le32(d + 16);
	data_size = get_unaligned_le32(d + 20);
	sig_prod_off = get_unaligned_le32(d + hs + 0);
	sig_prod_size = get_unaligned_le32(d + hs + 4);
	loc = get_unaligned_le32(d + get_unaligned_le32(d + hs + 8));
	sig = get_unaligned_le32(d + get_unaligned_le32(d + hs + 12));
	meta_off = get_unaligned_le32(d + hs + 16);
	cnt = get_unaligned_le32(d + get_unaligned_le32(d + hs + 24));
	lh = get_unaligned_le32(d + hs + 28);
	if (!cnt || data_off + data_size > blob->size)
		goto out;
	fw->name = strstr(file, "unload") ? "booter-unload" : "booter-load";
	r = gdma_get(g, data_size, &fw->img);
	if (r)
		goto out;
	memcpy(fw->img.cpu, d + data_off, data_size);
	fw->sig_nr = cnt;
	fw->sig_size = sig_prod_size / cnt;
	fw->sigs = kmemdup(d + sig_prod_off + sig, sig_prod_size, GFP_KERNEL);
	if (!fw->sigs) {
		r = -ENOMEM;
		goto out;
	}
	fw->sig_base_img = loc;
	/* nvfw_hs_load_header_v2: os_code_offset, os_code_size, os_data_offset, os_data_size, num_apps, app[] */
	fw->imem_base_img = get_unaligned_le32(d + lh + 20);
	fw->imem_base = 0;
	fw->imem_size = get_unaligned_le32(d + lh + 24);
	fw->dmem_base_img = get_unaligned_le32(d + lh + 8);
	fw->dmem_base = 0;
	fw->dmem_size = get_unaligned_le32(d + lh + 12);
	fw->dmem_sign = loc - fw->dmem_base_img;
	fw->boot_addr = fw->imem_base_img;
	fw->fuse_ver = get_unaligned_le32(d + meta_off + 0);
	fw->engine_id = get_unaligned_le32(d + meta_off + 4);
	fw->ucode_id = get_unaligned_le32(d + meta_off + 8);
	GLOG(g, "%s: %zu B, image %u B, %u sigs of %u B, patch at %#x, fuse %u engine %#x ucode %u, imem +%#x/%#x dmem +%#x/%#x",
	     path, blob->size, data_size, cnt, fw->sig_size, loc, fw->fuse_ver, fw->engine_id, fw->ucode_id,
	     fw->imem_base_img, fw->imem_size, fw->dmem_base_img, fw->dmem_size);
	r = 0;
out:
	release_firmware(blob);
	return r;
}

static int bootloader_load(struct ga102_gsp *g)
{
	const struct firmware *blob;
	char path[96];
	const u8 *d;
	const RM_RISCV_UCODE_DESC580 *desc;
	u32 data_off, data_size, hs;
	int r;

	snprintf(path, sizeof(path), "%s/bootloader.bin", g->fw_dir);
	r = request_firmware(&blob, path, g->dev);
	if (r) {
		GERR(g, "%s: %d", path, r);
		return r;
	}
	d = blob->data;
	hs = get_unaligned_le32(d + 12);
	data_off = get_unaligned_le32(d + 16);
	data_size = get_unaligned_le32(d + 20);
	r = -EINVAL;
	if (get_unaligned_le32(d) != 0x10de || data_off + data_size > blob->size ||
	    hs + sizeof(*desc) > blob->size)
		goto out;
	desc = (const void *)(d + hs);
	r = gdma_get(g, data_size, &g->boot_fw);
	if (r)
		goto out;
	memcpy(g->boot_fw.cpu, d + data_off, data_size);
	g->boot_code_offset = desc->monitorCodeOffset;
	g->boot_data_offset = desc->monitorDataOffset;
	g->boot_manifest_offset = desc->manifestOffset;
	g->app_version = desc->appVersion;
	GLOG(g, "%s: %u B, code %#x data %#x manifest %#x, appVersion %u", path, data_size, g->boot_code_offset,
	     g->boot_data_offset, g->boot_manifest_offset, g->app_version);
	r = 0;
out:
	release_firmware(blob);
	return r;
}

static int elf_section(const struct firmware *f, const char *name, const u8 **data, u64 *size)
{
	const struct elf64_hdr *eh = (const void *)f->data;
	const struct elf64_shdr *sh;
	const char *names;
	int i;

	if (f->size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64)
		return -EINVAL;
	if (eh->e_shoff + (u64)eh->e_shnum * sizeof(*sh) > f->size)
		return -EINVAL;
	sh = (const void *)(f->data + eh->e_shoff);
	names = (const char *)f->data + sh[eh->e_shstrndx].sh_offset;
	for (i = 0; i < eh->e_shnum; i++) {
		if (!strcmp(names + sh[i].sh_name, name)) {
			if (sh[i].sh_offset + sh[i].sh_size > f->size)
				return -EINVAL;
			*data = f->data + sh[i].sh_offset;
			*size = sh[i].sh_size;
			return 0;
		}
	}
	return -ENOENT;
}

static void fw_sg_free(struct ga102_gsp *g)
{
	struct scatterlist *sg;
	int i;

	if (!g->fw_sgt.sgl)
		return;
	if (g->fw_sgt.nents)
		dma_unmap_sgtable(g->dev, &g->fw_sgt, DMA_BIDIRECTIONAL, 0);
	for_each_sgtable_sg(&g->fw_sgt, sg, i)
		if (sg_page(sg))
			__free_page(sg_page(sg));
	sg_free_table(&g->fw_sgt);
	memset(&g->fw_sgt, 0, sizeof(g->fw_sgt));
}

static int gsprm_load(struct ga102_gsp *g)
{
	const struct firmware *f;
	struct scatterlist *sg;
	struct sg_dma_page_iter it;
	const u8 *img, *sig;
	u64 img_size, sig_size, l2_entries;
	u64 *pte;
	u32 pages, i;
	int r;

	r = request_firmware(&f, g->rm_fw, g->dev);
	if (r) {
		GERR(g, "%s: %d", g->rm_fw, r);
		return r;
	}
	r = elf_section(f, ".fwimage", &img, &img_size);
	if (!r)
		r = elf_section(f, ".fwsignature_ga10x", &sig, &sig_size);
	if (r) {
		GERR(g, "%s: ELF sections %d", g->rm_fw, r);
		goto out;
	}
	g->fw_len = img_size;
	pages = DIV_ROUND_UP(img_size, PAGE_SIZE);
	r = sg_alloc_table(&g->fw_sgt, pages, GFP_KERNEL);
	if (r)
		goto out;
	i = 0;
	for_each_sgtable_sg(&g->fw_sgt, sg, i) {
		struct page *p = alloc_page(GFP_KERNEL | (g->dma32 ? GFP_DMA32 : 0));
		size_t off = (size_t)i * PAGE_SIZE, n = min_t(size_t, PAGE_SIZE, img_size - off);

		if (!p) {
			r = -ENOMEM;
			goto out;
		}
		memcpy(page_address(p), img + off, n);
		if (n < PAGE_SIZE)
			memset(page_address(p) + n, 0, PAGE_SIZE - n);
		sg_set_page(sg, p, PAGE_SIZE, 0);
	}
	r = dma_map_sgtable(g->dev, &g->fw_sgt, DMA_BIDIRECTIONAL, 0);
	if (r)
		goto out;
	r = gdma_get(g, ALIGN(sig_size, 256), &g->sig);
	if (r)
		goto out;
	memcpy(g->sig.cpu, sig, sig_size);
	/* radix3: level 0 -> level 1 page -> level 2 pages -> image pages (nouveau nvkm_gsp_radix3_sg) */
	l2_entries = DIV_ROUND_UP(img_size, GSP_PAGE);
	r = gdma_get(g, GSP_PAGE, &g->rx3_l0);
	if (!r)
		r = gdma_get(g, GSP_PAGE, &g->rx3_l1);
	if (!r)
		r = gdma_get(g, ALIGN(l2_entries * 8, GSP_PAGE), &g->rx3_l2);
	if (r)
		goto out;
	if (g->rx3_l2.size / GSP_PAGE > GSP_PAGE / 8) {
		r = -E2BIG;
		goto out;
	}
	*(u64 *)g->rx3_l0.cpu = g->rx3_l1.addr;
	pte = g->rx3_l1.cpu;
	for (i = 0; i < g->rx3_l2.size / GSP_PAGE; i++)
		pte[i] = g->rx3_l2.addr + (u64)i * GSP_PAGE;
	pte = g->rx3_l2.cpu;
	i = 0;
	for_each_sgtable_dma_page(&g->fw_sgt, &it, 0)
		pte[i++] = sg_page_iter_dma_address(&it);
	GLOG(g, "%s: .fwimage %llu B in %u pages (%u mapped), radix3 l0 %pad l1 %pad l2 %pad (%zu B); .fwsignature_ga10x %llu B",
	     g->rm_fw, img_size, pages, i, &g->rx3_l0.addr, &g->rx3_l1.addr, &g->rx3_l2.addr, g->rx3_l2.size,
	     sig_size);
	r = 0;
out:
	release_firmware(f);
	return r;
}

/* ------------------------------------------------------------------ LibOS args and queues (nouveau r535/gsp.c) */

static u64 libos_id8(const char *name)
{
	u64 id = 0;
	int i;

	for (i = 0; i < 8 && *name; i++, name++)
		id = (id << 8) | *name;
	return id;
}

static int libos_log(struct ga102_gsp *g, struct ga102_dma *m, LibosMemoryRegionInitArgument580 *a, const char *n)
{
	u64 *ptes;
	u32 i;
	int r = gdma_get(g, 0x10000, m);

	if (r)
		return r;
	a->id8 = libos_id8(n);
	a->pa = m->addr;
	a->size = m->size;
	a->kind = LIBOS_MEMORY_REGION_CONTIGUOUS;
	a->loc = LIBOS_MEMORY_REGION_LOC_SYSMEM;
	ptes = (u64 *)m->cpu + 1;
	for (i = 0; i < m->size / GSP_PAGE; i++)
		ptes[i] = m->addr + (u64)i * GSP_PAGE;
	return 0;
}

static int libos_init(struct ga102_gsp *g)
{
	LibosMemoryRegionInitArgument580 *args;
	GSP_ARGUMENTS_CACHED_580 *rm;
	msgqTxHeader580 *tx;
	u32 cmdq_size = 0x40000, msgq_size = 0x40000, i;
	int r;

	r = gdma_get(g, GSP_PAGE, &g->libos);
	if (r)
		return r;
	args = g->libos.cpu;
	r = libos_log(g, &g->loginit, &args[0], "LOGINIT");
	if (!r)
		r = libos_log(g, &g->logintr, &args[1], "LOGINTR");
	if (!r)
		r = libos_log(g, &g->logrm, &args[2], "LOGRM");
	if (r)
		return r;

	/* shared memory: PTE array, command queue, status queue */
	g->ptes_nr = (cmdq_size + msgq_size) >> 12;
	g->ptes_nr += DIV_ROUND_UP(g->ptes_nr * sizeof(u64), GSP_PAGE);
	g->ptes_size = ALIGN(g->ptes_nr * sizeof(u64), GSP_PAGE);
	r = gdma_get(g, g->ptes_size + cmdq_size + msgq_size, &g->shm);
	if (r)
		return r;
	for (i = 0; i < g->ptes_nr; i++)
		((u64 *)g->shm.cpu)[i] = g->shm.addr + (u64)i * GSP_PAGE;
	g->cmdq_ptr = (u8 *)g->shm.cpu + g->ptes_size;
	g->msgq_ptr = g->cmdq_ptr + cmdq_size;
	tx = (void *)g->cmdq_ptr;
	tx->version = 0;
	tx->size = cmdq_size;
	tx->entryOff = GSP_PAGE;
	tx->msgSize = GSP_PAGE;
	tx->msgCount = (tx->size - tx->entryOff) / tx->msgSize;
	tx->writePtr = 0;
	tx->flags = 1;
	tx->rxHdrOff = sizeof(msgqTxHeader580);
	g->cmdq_cnt = tx->msgCount;
	g->msgq_cnt = tx->msgCount;
	g->cmdq_wptr = &tx->writePtr;
	g->cmdq_rptr = (u32 *)(g->msgq_ptr + sizeof(msgqTxHeader580));    /* msgq rx.readPtr: GSP's cmdq read */
	g->msgq_wptr = &((msgqTxHeader580 *)g->msgq_ptr)->writePtr;
	g->msgq_rptr = (u32 *)(g->cmdq_ptr + sizeof(msgqTxHeader580));    /* cmdq rx.readPtr: our msgq read */

	r = gdma_get(g, GSP_PAGE, &g->rmargs);
	if (r)
		return r;
	rm = g->rmargs.cpu;
	rm->messageQueueInitArguments.sharedMemPhysAddr = g->shm.addr;
	rm->messageQueueInitArguments.pageTableEntryCount = g->ptes_nr;
	rm->messageQueueInitArguments.cmdQueueOffset = g->cmdq_ptr - (u8 *)g->shm.cpu;
	rm->messageQueueInitArguments.statQueueOffset = g->msgq_ptr - (u8 *)g->shm.cpu;
	rm->bDmemStack = 1;
	args[3].id8 = libos_id8("RMARGS");
	args[3].pa = g->rmargs.addr;
	args[3].size = g->rmargs.size;
	args[3].kind = LIBOS_MEMORY_REGION_CONTIGUOUS;
	args[3].loc = LIBOS_MEMORY_REGION_LOC_SYSMEM;
	GLOG(g, "LibOS args %pad (LOGINIT %pad, LOGINTR %pad, LOGRM %pad, RMARGS %pad); queues %pad: %u PTEs, cmdq +%#x, msgq +%#x, %u entries",
	     &g->libos.addr, &g->loginit.addr, &g->logintr.addr, &g->logrm.addr, &g->rmargs.addr, &g->shm.addr,
	     g->ptes_nr, (u32)(g->cmdq_ptr - (u8 *)g->shm.cpu), (u32)(g->msgq_ptr - (u8 *)g->shm.cpu), g->cmdq_cnt);
	return 0;
}

/* ------------------------------------------------------------------ RPC transport (nouveau r535/rpc.c) */

#define MSG_HDR 48       /* GSP_MSG_QUEUE_ELEMENT up to rpc */
#define RPC_HDR 32       /* rpc_message_header_v */
#define MSG_MAX (16 * GSP_PAGE)

static int cmdq_push_raw(struct ga102_gsp *g, u32 fn, const void *payload, u32 plen, u32 seq)
{
	u32 rpc_len = RPC_HDR + plen, len = ALIGN(MSG_HDR + rpc_len, GSP_PAGE), wptr, off = 0;
	u64 *p, csum = 0;
	u8 *buf;

	if (len > MSG_MAX)
		return -E2BIG;
	buf = kvzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	/* rpc header */
	put_unaligned_le32(0x03000000, buf + MSG_HDR + 0);
	put_unaligned_le32(('C' << 24) | ('P' << 16) | ('R' << 8) | 'V', buf + MSG_HDR + 4);
	put_unaligned_le32(rpc_len, buf + MSG_HDR + 8);
	put_unaligned_le32(fn, buf + MSG_HDR + 12);
	put_unaligned_le32(0xffffffff, buf + MSG_HDR + 16);
	put_unaligned_le32(0xffffffff, buf + MSG_HDR + 20);
	put_unaligned_le32(seq, buf + MSG_HDR + 24);
	if (plen)
		memcpy(buf + MSG_HDR + RPC_HDR, payload, plen);
	/* element header */
	put_unaligned_le32(g->cmdq_seq++, buf + 36);
	put_unaligned_le32(len / GSP_PAGE, buf + 40);
	for (p = (u64 *)buf; (u8 *)p < buf + len; p++)
		csum ^= *p;
	put_unaligned_le32(upper_32_bits(csum) ^ lower_32_bits(csum), buf + 32);

	wptr = *g->cmdq_wptr;
	while (len) {
		ktime_t end = ktime_add_us(ktime_get(), 1000000);
		u32 free, step, size;

		for (;;) {
			free = READ_ONCE(*g->cmdq_rptr) + g->cmdq_cnt - wptr - 1;
			if (free >= g->cmdq_cnt)
				free -= g->cmdq_cnt;
			if (free >= 1)
				break;
			if (ktime_after(ktime_get(), end)) {
				kvfree(buf);
				return -ETIMEDOUT;
			}
			usleep_range(10, 20);
		}
		step = min_t(u32, free, g->cmdq_cnt - wptr);
		size = min_t(u32, len, step * GSP_PAGE);
		memcpy(g->cmdq_ptr + GSP_PAGE + wptr * GSP_PAGE, buf + off, size);
		wptr += DIV_ROUND_UP(size, GSP_PAGE);
		if (wptr == g->cmdq_cnt)
			wptr = 0;
		off += size;
		len -= size;
	}
	wmb();
	WRITE_ONCE(*g->cmdq_wptr, wptr);
	mb();
	wr32(g, GSP_FLCN + 0xc00, 0);
	kvfree(buf);
	return 0;
}

static u32 msgq_used(struct ga102_gsp *g)
{
	u32 w = READ_ONCE(*g->msgq_wptr), r = READ_ONCE(*g->msgq_rptr);
	u32 used = w + g->msgq_cnt - r;

	if (used >= g->msgq_cnt)
		used -= g->msgq_cnt;
	return used;
}

/* receive one element into a fresh buffer (rpc header + payload); NULL if none within timeout_us */
static u8 *msgq_recv(struct ga102_gsp *g, u32 timeout_us, int *err)
{
	u32 rptr, len, first, pages, total;
	u8 *mqe, *buf;

	*err = 0;
	if (!POLL_SLEEP(msgq_used(g) >= 1, timeout_us))
		return NULL;
	rmb();
	rptr = READ_ONCE(*g->msgq_rptr);
	mqe = g->msgq_ptr + GSP_PAGE + rptr * GSP_PAGE;
	len = get_unaligned_le32(mqe + MSG_HDR + 8);                  /* rpc->length */
	if (len < RPC_HDR || len > MSG_MAX - MSG_HDR) {
		GERR(g, "msgq: bad rpc length %#x at rptr %u (elem_count %u)", len, rptr,
		     get_unaligned_le32(mqe + 40));
		*err = -EIO;
		return NULL;
	}
	pages = DIV_ROUND_UP(MSG_HDR + len, GSP_PAGE);
	if (!POLL_SLEEP(msgq_used(g) >= pages, 1000000)) {
		*err = -ETIMEDOUT;
		return NULL;
	}
	rmb();
	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf) {
		*err = -ENOMEM;
		return NULL;
	}
	total = (g->msgq_cnt - rptr) * GSP_PAGE - MSG_HDR;
	first = min(len, total);
	memcpy(buf, mqe + MSG_HDR, first);
	if (first < len)
		memcpy(buf + first, g->msgq_ptr + GSP_PAGE, len - first);
	rptr = (rptr + pages) % g->msgq_cnt;
	mb();
	WRITE_ONCE(*g->msgq_rptr, rptr);
	return buf;
}

static int run_sequencer(struct ga102_gsp *g, u8 *pl, u32 plen);

/* wait for message fn (0 = drain); handles events; copies up to reply_len payload bytes.
 * out_len / out_result (optional): the reply's payload length and rpc_result; then a non-zero result is not an error. */
static int msg_wait_ex(struct ga102_gsp *g, u32 fn, void *reply, u32 reply_len, u32 timeout_ms, u32 *out_len,
		       u32 *out_result)
{
	ktime_t end = ktime_add_ms(ktime_get(), timeout_ms);

	for (;;) {
		s64 left = ktime_us_delta(end, ktime_get());
		u32 f, len, res;
		u8 *m;
		int err;

		if (left <= 0)
			return fn ? -ETIMEDOUT : 0;
		m = msgq_recv(g, fn ? (u32)left : 1000, &err);
		if (!m) {
			if (err)
				return err;
			if (!fn)
				return 0;
			continue;
		}
		len = get_unaligned_le32(m + 8);
		f = get_unaligned_le32(m + 12);
		res = get_unaligned_le32(m + 16);
		if (f == fn) {
			if (res && !out_result)
				GERR(g, "rpc fn %u: result %#x private %#x", f, res, get_unaligned_le32(m + 20));
			if (reply && reply_len)
				memcpy(reply, m + RPC_HDR, min(reply_len, len - RPC_HDR));
			if (out_len)
				*out_len = len - RPC_HDR;
			kvfree(m);
			if (out_result) {
				*out_result = res;
				return 0;
			}
			return res ? -EREMOTEIO : 0;
		}
		switch (f) {
		case NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER:
			err = run_sequencer(g, m + RPC_HDR, len - RPC_HDR);
			if (err)
				GERR(g, "sequencer: %d", err);
			break;
		case NV_VGPU_MSG_EVENT_OS_ERROR_LOG:	/* rpc_os_error_log_v17_00: exceptType, prevXid, runlistId, chid, errString */
			g->last_os_error = get_unaligned_le32(m + RPC_HDR);
			GERR(g, "GSP-RM error log: Xid %u runlist %u chid %u: %.*s", g->last_os_error,
			     len >= RPC_HDR + 16 ? get_unaligned_le32(m + RPC_HDR + 8) : 0,
			     len >= RPC_HDR + 16 ? get_unaligned_le32(m + RPC_HDR + 12) : 0,
			     (int)(len > RPC_HDR + 16 ? min_t(u32, 256, len - RPC_HDR - 16) : 0), (char *)m + RPC_HDR + 16);
			break;
		case 0x1004:	/* RC_TRIGGERED, rpc_rc_triggered_v17_02: engine, chid, gfid, exceptLevel, exceptType, scope,
				 * partitionAttributionId (u16), mmuFaultAddrLo / Hi, mmuFaultType */
			if (len >= RPC_HDR + 0x2c) {
				const u8 *q = m + RPC_HDR;

				GERR(g, "GSP-RM: RC triggered: engine %#x chid %u level %u type %u scope %u fault addr %#llx type %u",
				     get_unaligned_le32(q), get_unaligned_le32(q + 4), get_unaligned_le32(q + 12),
				     get_unaligned_le32(q + 16), get_unaligned_le32(q + 20),
				     (u64)get_unaligned_le32(q + 32) << 32 | get_unaligned_le32(q + 28), get_unaligned_le32(q + 36));
			}
			break;
		case NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED:
			GERR(g, "GSP-RM: MMU fault queued");
			break;
		case NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD:
		case NV_VGPU_MSG_EVENT_GSP_LOCKDOWN_NOTICE:
		case NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT:
		case NV_VGPU_MSG_EVENT_PERF_BRIDGELESS_INFO_UPDATE:
		case NV_VGPU_MSG_EVENT_POST_EVENT:
			GLOG(g, "msg fn %#x len %#x (ignored)", f, len);
			break;
		default:
			GLOG(g, "msg fn %#x len %#x res %#x (unhandled)", f, len, res);
			break;
		}
		kvfree(m);
	}
}

static int msg_wait(struct ga102_gsp *g, u32 fn, void *reply, u32 reply_len, u32 timeout_ms)
{
	return msg_wait_ex(g, fn, reply, reply_len, timeout_ms, NULL, NULL);
}

int ga102_gsp_rpc(struct ga102_gsp *g, u32 fn, const void *payload, u32 len, void *reply, u32 reply_len,
		  bool wait_reply)
{
	int r = cmdq_push_raw(g, fn, payload, len, g->rpc_seq++);

	if (r || !wait_reply)
		return r;
	return msg_wait(g, fn, reply, reply_len, 10000);
}

int ga102_gsp_rpc_ex(struct ga102_gsp *g, u32 fn, const void *payload, u32 len, void *reply, u32 reply_cap,
		     u32 *reply_len, u32 *rpc_result)
{
	int r = cmdq_push_raw(g, fn, payload, len, g->rpc_seq++);

	if (r)
		return r;
	return msg_wait_ex(g, fn, reply, reply_cap, 10000, reply_len, rpc_result);
}

/* GSP_RUN_CPU_SEQUENCER (nouveau r535_gsp_msg_run_cpu_sequencer) */
static int gsp_reset_riscv(struct ga102_gsp *g)
{
	int r = flcn_reset_eng(g, GSP_FLCN);

	if (r)
		return r;
	fmask(g, GSP_FLCN, 0x1668, 0x111, 0x111);
	return 0;
}

static int run_sequencer(struct ga102_gsp *g, u8 *pl, u32 plen)
{
	u32 size = get_unaligned_le32(pl), n = get_unaligned_le32(pl + 4), ptr = 0, *cmd = (u32 *)(pl + 40);
	u32 nwr = 0, nmod = 0, npoll = 0, nother = 0;

	GLOG(g, "sequencer: buffer %u dwords, %u used", size, n);
	if (40 + (u64)n * 4 > plen)
		return -EINVAL;
	while (ptr < n) {
		u32 op = cmd[ptr++], *a = &cmd[ptr];

		switch (op) {
		case 0:  /* REG_WRITE */
			wr32(g, a[0], a[1]);
			ptr += 2; nwr++;
			break;
		case 1:  /* REG_MODIFY */
			mask32(g, a[0], a[1], a[2]);
			ptr += 3; nmod++;
			break;
		case 2: { /* REG_POLL */
			u32 us = a[3] ? a[3] : 4000000;

			(void)rd32(g, a[0]);
			if (!POLL_SLEEP((rd32(g, a[0]) & a[1]) == a[2], us))
				GERR(g, "sequencer: poll %06x & %08x == %08x timed out (%08x)", a[0], a[1], a[2], rd32(g, a[0]));
			ptr += 5; npoll++;
			break;
		}
		case 3:  /* DELAY_US */
			udelay(a[0]);
			ptr += 1; nother++;
			break;
		case 4:  /* REG_STORE */
			if (a[1] < 8)
				g->seq_reg_save[a[1]] = rd32(g, a[0]);
			ptr += 2; nother++;
			break;
		case 5:  /* CORE_RESET */
			flcn_reset(g, GSP_FLCN);
			fmask(g, GSP_FLCN, 0x624, 0x80, 0x80);
			fwr(g, GSP_FLCN, 0x10c, 0);
			nother++;
			break;
		case 6:  /* CORE_START */
			if (frd(g, GSP_FLCN, 0x100) & 0x40)
				fwr(g, GSP_FLCN, 0x130, 2);
			else
				fwr(g, GSP_FLCN, 0x100, 2);
			nother++;
			break;
		case 7:  /* CORE_WAIT_FOR_HALT */
			(void)POLL_SLEEP(frd(g, GSP_FLCN, 0x100) & 0x10, 2000000);
			nother++;
			break;
		case 8: { /* CORE_RESUME */
			int r = gsp_reset_riscv(g);

			if (r)
				return r;
			fwr(g, GSP_FLCN, 0x040, lower_32_bits(g->libos.addr));
			fwr(g, GSP_FLCN, 0x044, upper_32_bits(g->libos.addr));
			if (frd(g, SEC2_FLCN, 0x100) & 0x40)
				fwr(g, SEC2_FLCN, 0x130, 2);
			else
				fwr(g, SEC2_FLCN, 0x100, 2);
			if (!POLL_SLEEP(rd32(g, 0x1180f8) & 0x04000000, 2000000))
				return -ETIMEDOUT;
			if (frd(g, SEC2_FLCN, 0x040)) {
				GERR(g, "sequencer: core resume sec2 %#x", frd(g, SEC2_FLCN, 0x040));
				return -EIO;
			}
			fwr(g, GSP_FLCN, 0x080, g->app_version);
			if (!(frd(g, GSP_FLCN, RV + 0x388) & 0x80))
				return -EIO;
			nother++;
			break;
		}
		default:
			GERR(g, "sequencer: unknown opcode %u at %u", op, ptr - 1);
			return -EINVAL;
		}
	}
	GLOG(g, "sequencer: %u writes, %u modifies, %u polls, %u other", nwr, nmod, npoll, nother);
	return 0;
}

/* ------------------------------------------------------------------ boot RPCs */

static int rpc_set_system_info(struct ga102_gsp *g)
{
	GspSystemInfo580 *si = kzalloc(sizeof(*si), GFP_KERNEL);
	struct pci_dev *pdev = g->pdev;
	int r;

	if (!si)
		return -ENOMEM;
	si->gpuPhysAddr = pci_resource_start(pdev, 0);
	si->gpuPhysFbAddr = pci_resource_start(pdev, 1);
	si->gpuPhysInstAddr = pci_resource_start(pdev, 3);
	if (pci_resource_flags(pdev, 5) & IORESOURCE_IO)
		si->gpuPhysIoAddr = pci_resource_start(pdev, 5);
	si->nvDomainBusDeviceFunc = pci_dev_id(pdev);
	si->maxUserVa = TASK_SIZE;
	si->pciConfigMirrorBase = 0x088000;
	si->pciConfigMirrorSize = 0x001000;
	si->PCIDeviceID = (pdev->device << 16) | pdev->vendor;
	si->PCISubDeviceID = (pdev->subsystem_device << 16) | pdev->subsystem_vendor;
	si->PCIRevisionID = pdev->revision;
	si->hostPageSize = PAGE_SIZE;
	GLOG(g, "GSP_SET_SYSTEM_INFO: %zu B, BAR0 %#llx BAR1 %#llx BAR3 %#llx, id %08x/%08x rev %u",
	     sizeof(*si), si->gpuPhysAddr, si->gpuPhysFbAddr, si->gpuPhysInstAddr, si->PCIDeviceID,
	     si->PCISubDeviceID, si->PCIRevisionID);
	r = cmdq_push_raw(g, NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, si, sizeof(*si), 0);
	kfree(si);
	return r;
}

static int rpc_set_registry(struct ga102_gsp *g)
{
	static const struct { const char *name; u32 value; } keys[] = {
		{ "RMSecBusResetEnable", 1 },
		{ "RMForcePcieConfigSave", 1 },
		{ "RMDevidCheckIgnore", 1 },
	};
	u32 n = ARRAY_SIZE(keys), size = 8 + n * 16, i, str;
	u8 *t;
	int r;

	for (i = 0; i < n; i++)
		size += strlen(keys[i].name) + 1;
	t = kzalloc(size, GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	put_unaligned_le32(size, t);
	put_unaligned_le32(n, t + 4);
	str = 8 + n * 16;
	for (i = 0; i < n; i++) {
		u8 *e = t + 8 + i * 16;
		u32 kl = strlen(keys[i].name) + 1;

		put_unaligned_le32(str, e);                /* nameOffset */
		e[4] = 1;                                  /* type DWORD */
		put_unaligned_le32(keys[i].value, e + 8);  /* data */
		put_unaligned_le32(4, e + 12);             /* length */
		memcpy(t + str, keys[i].name, kl);
		str += kl;
	}
	r = cmdq_push_raw(g, NV_VGPU_MSG_FUNCTION_SET_REGISTRY, t, size, 0);
	kfree(t);
	return r;
}

static void wpr_meta_init(struct ga102_gsp *g)
{
	GspFwWprMeta580 *m = g->wpr_meta.cpu;

	m->magic = GSP_FW_WPR_META_MAGIC_580;
	m->revision = GSP_FW_WPR_META_REVISION_580;
	m->sysmemAddrOfRadix3Elf = g->rx3_l0.addr;
	m->sizeOfRadix3Elf = g->fw_len;
	m->sysmemAddrOfBootloader = g->boot_fw.addr;
	m->sizeOfBootloader = g->boot_fw.size;
	m->bootloaderCodeOffset = g->boot_code_offset;
	m->bootloaderDataOffset = g->boot_data_offset;
	m->bootloaderManifestOffset = g->boot_manifest_offset;
	m->sysmemAddrOfSignature = g->sig.addr;
	m->sizeOfSignature = g->sig.size;
	m->gspFwRsvdStart = g->nonwpr_addr;
	m->nonWprHeapOffset = g->nonwpr_addr;
	m->nonWprHeapSize = g->nonwpr_size;
	m->gspFwWprStart = g->wpr2_addr;
	m->gspFwHeapOffset = g->heap_addr;
	m->gspFwHeapSize = g->heap_size;
	m->gspFwOffset = g->elf_addr;
	m->bootBinOffset = g->boot_addr;
	m->frtsOffset = g->frts_addr;
	m->frtsSize = g->frts_size;
	m->gspFwWprEnd = ALIGN_DOWN(g->vga_ws_addr, 0x20000);
	m->fbSize = g->fb_size;
	m->vgaWorkspaceOffset = g->vga_ws_addr;
	m->vgaWorkspaceSize = g->vga_ws_size;
}

/* ------------------------------------------------------------------ public */

void ga102_gsp_dump_state(struct ga102_gsp *g, const char *when)
{
	GLOG(g, "[%s] GSP riscv %08x retcode %08x bcr %08x mbox %08x %08x os %08x cpuctl %08x hwcfg2 %08x; SEC2 mbox %08x %08x cpuctl %08x; WPR2 %08x %08x; FRTS err %08x; 0x1180f8 %08x",
	     when, rd32(g, GSP_FLCN + RV + 0x388), rd32(g, GSP_FLCN + RV + 0x400), rd32(g, GSP_FLCN + RV + 0x668),
	     rd32(g, GSP_FLCN + 0x040), rd32(g, GSP_FLCN + 0x044), rd32(g, GSP_FLCN + 0x080),
	     rd32(g, GSP_FLCN + 0x100), rd32(g, GSP_FLCN + 0x0f4), rd32(g, SEC2_FLCN + 0x040),
	     rd32(g, SEC2_FLCN + 0x044), rd32(g, SEC2_FLCN + 0x100), rd32(g, 0x1fa824), rd32(g, 0x1fa828),
	     rd32(g, 0x1438), rd32(g, 0x1180f8));
	if (g->msgq_ptr) {
		msgqTxHeader580 *m = (void *)g->msgq_ptr;

		GLOG(g, "[%s] msgq tx: version %u size %#x msgSize %#x count %u wptr %u flags %u; our rptr %u; GSP cmdq rptr %u, cmdq wptr %u",
		     when, m->version, m->size, m->msgSize, m->msgCount, m->writePtr, m->flags, *g->msgq_rptr,
		     *g->cmdq_rptr, *g->cmdq_wptr);
	}
	if (g->loginit.cpu)
		GLOG(g, "[%s] LOGINIT put %llu, LOGINTR put %llu, LOGRM put %llu", when, *(u64 *)g->loginit.cpu,
		     *(u64 *)g->logintr.cpu, *(u64 *)g->logrm.cpu);
}

int ga102_gsp_init(struct ga102_gsp *g, struct pci_dev *pdev, void __iomem *bar0)
{
	u32 boot0;
	int r;

	g->pdev = pdev;
	g->dev = &pdev->dev;
	g->bar0 = bar0;
	if (!g->fw_dir)
		g->fw_dir = "nvidia-rs/580.178.04/ga102";
	if (!g->rm_fw)
		g->rm_fw = "nvidia/580.178.04/gsp_ga10x.bin";
	boot0 = rd32(g, 0);
	if (((boot0 >> 20) & 0x1ff) != 0x172) {          /* GA10x (GA102 = 0x172) */
		GERR(g, "PMC_BOOT_0 %08x: not a GA102", boot0);
		return -ENODEV;
	}
	GLOG(g, "PMC_BOOT_0 %08x, GFW boot %08x, WPR2 hi %08x", boot0, rd32(g, 0x118234), rd32(g, 0x1fa828));
	r = vbios_load(g);
	if (r)
		return r;
	r = fb_layout(g);
	if (r)
		return r;
	r = booter_build(g, "booter_load.bin", &g->booter_load);
	if (!r)
		r = booter_build(g, "booter_unload.bin", &g->booter_unload);
	if (!r)
		r = fwsec_build(g, &g->fwsec_sb, FWSEC_CMD_SB);
	return r;
}

static int fwsec_frts(struct ga102_gsp *g)
{
	struct ga102_hsfw fw = {};
	u32 mbox0 = 0, err;
	int r;

	if (rd32(g, 0x1fa828)) {
		GERR(g, "WPR2 already up (%08x %08x): not running FWSEC-FRTS", rd32(g, 0x1fa824), rd32(g, 0x1fa828));
		return -EBUSY;
	}
	r = fwsec_build(g, &fw, FWSEC_CMD_FRTS);
	if (!r)
		r = hsfw_boot(g, GSP_FLCN, &fw, &mbox0, NULL, 0);
	hsfw_free(g, &fw);
	err = rd32(g, 0x001438) >> 16;
	GLOG(g, "fwsec-frts: %d, error %04x, WPR2 %08x - %08x", r, err, rd32(g, 0x1fa824), rd32(g, 0x1fa828));
	if (!r && err)
		r = -EIO;
	if (!r)
		g->wpr2_up = true;
	return r;
}

int ga102_gsp_fwsec_frts_only(struct ga102_gsp *g)
{
	return fwsec_frts(g);
}

int ga102_gsp_boot(struct ga102_gsp *g)
{
	u32 mbox0, mbox1;
	ktime_t t0;
	int r;

	r = bootloader_load(g);
	if (!r)
		r = gsprm_load(g);
	if (!r)
		r = libos_init(g);
	if (!r)
		r = rpc_set_system_info(g);
	if (!r)
		r = rpc_set_registry(g);
	if (r)
		return r;
	fb_layout_wpr(g);
	r = gdma_get(g, sizeof(GspFwWprMeta580), &g->wpr_meta);
	if (r)
		return r;
	wpr_meta_init(g);

	r = fwsec_frts(g);
	if (r)
		return r;
	r = gsp_reset_riscv(g);
	if (r) {
		GERR(g, "GSP reset into RISC-V: %d", r);
		return r;
	}
	fwr(g, GSP_FLCN, 0x040, lower_32_bits(g->libos.addr));
	fwr(g, GSP_FLCN, 0x044, upper_32_bits(g->libos.addr));

	mbox0 = lower_32_bits(g->wpr_meta.addr);
	mbox1 = upper_32_bits(g->wpr_meta.addr);
	t0 = ktime_get();
	r = hsfw_boot(g, SEC2_FLCN, &g->booter_load, &mbox0, &mbox1, 0);
	if (r) {
		GERR(g, "booter-load: %d (mbox %08x %08x)", r, mbox0, mbox1);
		ga102_gsp_dump_state(g, "booter-load failed");
		return r;
	}
	fwr(g, GSP_FLCN, 0x080, g->app_version);
	if (!(frd(g, GSP_FLCN, RV + 0x388) & 0x80)) {
		GERR(g, "GSP RISC-V not active after booter-load");
		ga102_gsp_dump_state(g, "riscv inactive");
		return -EIO;
	}
	GLOG(g, "GSP RISC-V running; waiting for GSP_INIT_DONE");
	r = msg_wait(g, NV_VGPU_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 15000);
	if (r) {
		GERR(g, "GSP_INIT_DONE: %d", r);
		ga102_gsp_dump_state(g, "no init done");
		return r;
	}
	g->running = true;
	GLOG(g, "GSP-RM up: GSP_INIT_DONE %lld ms after booter-load", ktime_ms_delta(ktime_get(), t0));
	ga102_gsp_dump_state(g, "running");
	return 0;
}

void ga102_gsp_fini(struct ga102_gsp *g)
{
	int r;

	if (g->bar0 && rd32(g, 0) == 0xffffffff) {
		GERR(g, "fini: BAR0 reads all-ones (device gone), skipping the hardware unload");
		g->running = false;
		goto free;
	}
	if (g->running) {
		u8 un[8] = { 0 };     /* rpc_unloading_guest_driver_v1F_07: bInPMTransition 0, bGc6Entering 0, newLevel 0 */

		r = ga102_gsp_rpc(g, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, un, sizeof(un), NULL, 0, true);
		GLOG(g, "UNLOADING_GUEST_DRIVER: %d", r);
		if (!POLL_SLEEP(frd(g, GSP_FLCN, 0x040) == 0x80000000, 2000000))
			GERR(g, "GSP mailbox0 %08x after unload (want 80000000)", frd(g, GSP_FLCN, 0x040));
		g->running = false;
	}
	if (rd32(g, 0x1fa828) && g->booter_unload.img.cpu) {
		u32 mbox0 = 0, mbox1 = 0xff;

		flcn_reset(g, GSP_FLCN);
		if (g->fwsec_sb.img.cpu) {
			r = hsfw_boot(g, GSP_FLCN, &g->fwsec_sb, &mbox0, NULL, 0);
			GLOG(g, "fwsec-sb: %d, status %04x", r, rd32(g, 0x001400 + 0x15 * 4) & 0xffff);
		}
		mbox0 = 0xff;
		r = hsfw_boot(g, SEC2_FLCN, &g->booter_unload, &mbox0, &mbox1, 0);
		GLOG(g, "booter-unload: %d, WPR2 now %08x %08x", r, rd32(g, 0x1fa824), rd32(g, 0x1fa828));
	}
free:
	hsfw_free(g, &g->booter_load);
	hsfw_free(g, &g->booter_unload);
	hsfw_free(g, &g->fwsec_sb);
	gdma_put(g, &g->wpr_meta);
	gdma_put(g, &g->libos);
	gdma_put(g, &g->loginit);
	gdma_put(g, &g->logintr);
	gdma_put(g, &g->logrm);
	gdma_put(g, &g->rmargs);
	gdma_put(g, &g->shm);
	gdma_put(g, &g->rx3_l0);
	gdma_put(g, &g->rx3_l1);
	gdma_put(g, &g->rx3_l2);
	gdma_put(g, &g->sig);
	gdma_put(g, &g->boot_fw);
	fw_sg_free(g);
	vfree(g->vbios);
	g->vbios = NULL;
	g->msgq_ptr = g->cmdq_ptr = NULL;
}
