// SPDX-License-Identifier: MIT
/*
 * GA102 kernel-side RM layer. For a GPU run by GSP-RM, NVIDIA's kernel side owns client video
 * memory, page tables and CPU mappings; GSP-RM owns the engines. This file is that memory side for the RTX 3090:
 *
 *  - facts from GSP-RM (GET_GSP_STATIC_INFO): the FB region table, the BAR1 / BAR2 root page directories GSP-RM made,
 *    the handles of its internal client / device / subdevice (NVIDIA: gpu_gspclient.c, gsp_static_config.h);
 *  - video memory reached through the BAR0 window (NV_PBUS_BAR0_WINDOW 0x1700, 1 MiB at BAR0 0x700000; NVIDIA's
 *    kbusSetBAR0WindowVidOffset_GM107 is still the GA102 path);
 *  - an allocator for kernel-side objects at the top of the client heap (NVIDIA puts its BAR2 tables there:
 *    0x5efac3000 on this card in the reference run): 4 KiB pages, first fit in a bitmap, freed with their objects;
 *  - the BAR1 window: VRAM mapped 1:1 under GSP-RM's BAR1 root page directory, 2 MiB pages, MMU format version 2
 *    (nouveau r535_bar_bar1_init uses the same root; PDE / PTE layouts from NVIDIA's dev_mmu.h: PDE = address >> 4 |
 *    aperture << 1, a 2 MiB PTE in the first half of a 16-byte PDE0 entry = address >> 4 | valid);
 *  - TLB invalidate through NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE (BAR0 0xb80000 + 0x30a0 / 0x30a4 / 0x30b0,
 *    kgmmuCommitTlbInvalidate_TU102).
 */
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/hex.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "ga102_gsp.h"
#include "ga102_rm.h"

#define PBUS_BAR0_WINDOW	0x001700
#define PRAMIN			0x700000
#define VF_MMU_INVALIDATE_PDB	(0xb80000 + 0x30a0)
#define VF_MMU_INVALIDATE_UPDB	(0xb80000 + 0x30a4)
#define VF_MMU_INVALIDATE	(0xb80000 + 0x30b0)

/* GspStaticConfigInfo, 580.178.04 (0x700 bytes; offsets by rm_offsets.c from NVIDIA's headers) */
#define SCI_SIZE		0x700
#define SCI_GID			0x18
#define SCI_FB_REGIONS		0x158
#define SCI_ENGINE_CAPS		0x534
#define SCI_FB_LENGTH		0x548
#define SCI_GPU_NAME		0x56c
#define SCI_BAR1_PDE		0x680
#define SCI_BAR2_PDE		0x688
#define SCI_SPLIT_VAS		0x69d
#define SCI_INTERNAL_CLIENT	0x6c0
#define SCI_INTERNAL_DEVICE	0x6c4
#define SCI_INTERNAL_SUBDEV	0x6c8
#define FBR_SIZE		0x38

void ga102_rm_init(struct ga102_rm *rm, struct ga102_gsp *g)
{
	memset(rm, 0, sizeof(*rm));
	rm->g = g;
	rm->bar0 = g->bar0;
	mutex_init(&rm->pramin);
	mutex_init(&rm->alloc);
	rm->bar1_phys = pci_resource_start(g->pdev, 1);
	rm->bar1_size = pci_resource_len(g->pdev, 1);
}

int ga102_rm_static_info(struct ga102_rm *rm)
{
	struct device *dev = &rm->g->pdev->dev;
	u32 rx_len = 0, res = 0, n, i;
	u64 best = 0;
	u8 *b = kvzalloc(SCI_SIZE, GFP_KERNEL);
	int r;

	if (!b)
		return -ENOMEM;
	r = ga102_gsp_rpc_ex(rm->g, 65 /* GET_GSP_STATIC_INFO */, b, SCI_SIZE, b, SCI_SIZE, &rx_len, &res);
	if (!r && (res || rx_len < SCI_SIZE))
		r = -EIO;
	if (r) {
		dev_err(dev, "ga102-rm: GET_GSP_STATIC_INFO %d res %#x len %#x\n", r, res, rx_len);
		kvfree(b);
		return r;
	}
	rm->fb_length = get_unaligned_le64(b + SCI_FB_LENGTH);
	for (i = 0; i < 3; i++)
		rm->engine_caps[i] = get_unaligned_le32(b + SCI_ENGINE_CAPS + 4 * i);
	dev_info(dev, "ga102-rm: engineCaps %08x %08x %08x\n", rm->engine_caps[0], rm->engine_caps[1],
		 rm->engine_caps[2]);
	rm->bar1_pde = get_unaligned_le64(b + SCI_BAR1_PDE);
	rm->bar2_pde = get_unaligned_le64(b + SCI_BAR2_PDE);
	rm->split_vas = b[SCI_SPLIT_VAS];
	rm->h_client = get_unaligned_le32(b + SCI_INTERNAL_CLIENT);
	rm->h_device = get_unaligned_le32(b + SCI_INTERNAL_DEVICE);
	rm->h_subdevice = get_unaligned_le32(b + SCI_INTERNAL_SUBDEV);
	/* gidInfo (NV2080_CTRL_GPU_GET_GID_INFO_PARAMS at +0x18: index, flags, length, data[256]): binary (16 bytes)
	 * or the ASCII "GPU-xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" */
	{
		u32 glen = get_unaligned_le32(b + SCI_GID + 8);
		const u8 *d = b + SCI_GID + 12;

		if (glen == 16) {
			memcpy(rm->uuid, d, 16);
			rm->uuid_valid = true;
		} else if (glen >= 40 && glen <= 256 && !memcmp(d, "GPU-", 4)) {
			u32 i, n = 0;

			for (i = 4; i < glen && n < 32; i++) {
				int v = hex_to_bin(d[i]);

				if (v < 0)
					continue;
				rm->uuid[n / 2] |= v << ((n & 1) ? 0 : 4);
				n++;
			}
			rm->uuid_valid = n == 32;
		}
		dev_info(dev, "ga102-rm: GID length %u: %16phN%s\n", glen, rm->uuid, rm->uuid_valid ? "" : " (not used)");
	}
	n = min_t(u32, get_unaligned_le32(b + SCI_FB_REGIONS), 16);
	for (i = 0; i < n; i++) {
		u8 *e = b + SCI_FB_REGIONS + 8 + i * FBR_SIZE;
		u64 base = get_unaligned_le64(e), limit = get_unaligned_le64(e + 8), rsvd = get_unaligned_le64(e + 16);

		dev_info(dev, "ga102-rm: FB region %u: %#llx..%#llx reserved %#llx perf %u compr %u iso %u protected %u\n",
			 i, base, limit, rsvd, get_unaligned_le32(e + 0x18), e[0x1c], e[0x1d], e[0x1e]);
		if (!e[0x1e] && limit > base && limit - base + 1 > rsvd && limit - base + 1 - rsvd > best) {
			best = limit - base + 1 - rsvd;
			rm->heap_base = base;
			rm->heap_limit = limit - rsvd;
		}
	}
	kvfree(b);
	if (best < 2 * GA102_RM_INTERNAL_SIZE)
		return -ENOSPC;
	rm->int_top = (rm->heap_limit + 1) & ~0x1fffffull;
	rm->int_floor = rm->int_top - GA102_RM_INTERNAL_SIZE;
	rm->int_pages = GA102_RM_INTERNAL_SIZE >> 12;
	rm->int_map = bitmap_zalloc(rm->int_pages, GFP_KERNEL);
	if (!rm->int_map)
		return -ENOMEM;
	rm->client_last = rm->int_floor - 1;
	dev_info(dev, "ga102-rm: FB %#llx; heap %#llx..%#llx: user video memory %#llx..%#llx, kernel-side %#llx..%#llx; "
		 "BAR1 root %#llx (BAR1 %#llx, %llu MiB), BAR2 root %#llx; split VAS %u; internal client %08x device %08x "
		 "subdevice %08x\n", rm->fb_length, rm->heap_base, rm->heap_limit, rm->heap_base, rm->client_last,
		 rm->int_floor, rm->int_top - 1, rm->bar1_pde, rm->bar1_phys, rm->bar1_size >> 20, rm->bar2_pde,
		 rm->split_vas, rm->h_client, rm->h_device, rm->h_subdevice);
	return 0;
}

/* ---- video memory through the BAR0 window ---- */

static void __iomem *pramin_at(struct ga102_rm *rm, u64 fb, u32 *old)
{
	u32 want = (u32)(fb >> 16);	/* TARGET (25:24) 0 = video memory */

	*old = ioread32(rm->bar0 + PBUS_BAR0_WINDOW);
	if (*old != want) {
		iowrite32(want, rm->bar0 + PBUS_BAR0_WINDOW);
		(void)ioread32(rm->bar0 + PBUS_BAR0_WINDOW);
	}
	return rm->bar0 + PRAMIN + (fb & 0xffff);
}

static void pramin_restore(struct ga102_rm *rm, u32 old)
{
	if (ioread32(rm->bar0 + PBUS_BAR0_WINDOW) != old)
		iowrite32(old, rm->bar0 + PBUS_BAR0_WINDOW);
}

u32 ga102_rm_rd32(struct ga102_rm *rm, u64 fb)
{
	u32 old, v;

	mutex_lock(&rm->pramin);
	v = ioread32(pramin_at(rm, fb, &old));
	pramin_restore(rm, old);
	mutex_unlock(&rm->pramin);
	return v;
}

void ga102_rm_wr32(struct ga102_rm *rm, u64 fb, u32 v)
{
	u32 old;

	mutex_lock(&rm->pramin);
	iowrite32(v, pramin_at(rm, fb, &old));
	pramin_restore(rm, old);
	mutex_unlock(&rm->pramin);
}

void ga102_rm_wr64(struct ga102_rm *rm, u64 fb, u64 v)
{
	u32 old;
	void __iomem *p;

	mutex_lock(&rm->pramin);
	p = pramin_at(rm, fb, &old);
	iowrite32(lower_32_bits(v), p);
	iowrite32(upper_32_bits(v), p + 4);
	pramin_restore(rm, old);
	mutex_unlock(&rm->pramin);
}

/* fb and bytes 4-byte aligned; the window moves in 64 KiB steps, 1 MiB visible at a time */
void ga102_rm_fill(struct ga102_rm *rm, u64 fb, u32 v, u64 bytes)
{
	u32 old, saved;
	bool first = true;

	mutex_lock(&rm->pramin);
	while (bytes) {
		void __iomem *p = pramin_at(rm, fb, &old);
		u64 n = min_t(u64, bytes, 0x100000 - (fb & 0xffff));
		u64 i;

		if (first) {
			saved = old;
			first = false;
		}
		for (i = 0; i < n; i += 4)
			iowrite32(v, p + i);
		fb += n;
		bytes -= n;
	}
	if (!first)
		pramin_restore(rm, saved);
	mutex_unlock(&rm->pramin);
}

/* kernel-side objects: 4 KiB pages of [int_floor, int_top), first fit in a bitmap; the alignment is of the address
 * (int_floor is 2 MiB aligned, the offset covers more); zeroed */
u64 ga102_rm_vram_alloc(struct ga102_rm *rm, u64 size, u64 align)
{
	unsigned long n, start, mask;
	u64 a;

	if (!align)
		align = 0x1000;
	size = ALIGN(size, 0x1000);
	n = size >> 12;
	mask = align > 0x1000 ? (unsigned long)(roundup_pow_of_two(align) >> 12) - 1 : 0;
	mutex_lock(&rm->alloc);
	if (!rm->int_map || !n) {
		mutex_unlock(&rm->alloc);
		return 0;
	}
	start = bitmap_find_next_zero_area_off(rm->int_map, rm->int_pages, 0, n, mask, (rm->int_floor >> 12) & mask);
	if (start >= rm->int_pages || start + n > rm->int_pages) {
		mutex_unlock(&rm->alloc);
		dev_err(&rm->g->pdev->dev, "ga102-rm: kernel-side video memory full (%#llx in use, %#llx wanted)\n",
			rm->int_used, size);
		return 0;
	}
	bitmap_set(rm->int_map, start, n);
	rm->int_used += size;
	rm->int_peak = max(rm->int_peak, rm->int_used);
	mutex_unlock(&rm->alloc);
	a = rm->int_floor + ((u64)start << 12);
	ga102_rm_fill(rm, a, 0, size);
	return a;
}

/* the pages go back; a range outside the area or with free pages in it is refused (logged) */
void ga102_rm_vram_free(struct ga102_rm *rm, u64 pa, u64 size)
{
	unsigned long start, n;

	if (!pa || !size)
		return;
	size = ALIGN(size, 0x1000);
	mutex_lock(&rm->alloc);
	if (!rm->int_map || pa < rm->int_floor || pa + size > rm->int_top || (pa & 0xfff)) {
		mutex_unlock(&rm->alloc);
		dev_err(&rm->g->pdev->dev, "ga102-rm: free of %#llx + %#llx outside the kernel-side area\n", pa, size);
		return;
	}
	start = (pa - rm->int_floor) >> 12;
	n = size >> 12;
	if (find_next_zero_bit(rm->int_map, start + n, start) < start + n) {
		mutex_unlock(&rm->alloc);
		dev_err(&rm->g->pdev->dev, "ga102-rm: free of %#llx + %#llx: pages not allocated (double free?)\n", pa,
			size);
		return;
	}
	bitmap_clear(rm->int_map, start, n);
	rm->int_used -= size;
	mutex_unlock(&rm->alloc);
}

void ga102_rm_fini(struct ga102_rm *rm)
{
	mutex_lock(&rm->alloc);
	bitmap_free(rm->int_map);
	rm->int_map = NULL;
	mutex_unlock(&rm->alloc);
}

/* ---- TLB ---- */

static int invalidate_wait(struct ga102_rm *rm)
{
	int i;

	for (i = 0; i < 200000; i++) {
		if (!(ioread32(rm->bar0 + VF_MMU_INVALIDATE) & BIT(31)))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

int ga102_rm_tlb_invalidate(struct ga102_rm *rm, u64 pdb)
{
	u32 v = BIT(31) | BIT(0);	/* TRIGGER, ALL_VA */
	int r = invalidate_wait(rm);

	if (r)
		return r;
	if (pdb) {	/* PDB ADDR 31:4 = address >> 12, aperture 1:1 = video memory; upper bits 19:0 */
		iowrite32((u32)(pdb >> 12) << 4, rm->bar0 + VF_MMU_INVALIDATE_PDB);
		iowrite32((u32)(pdb >> 40) & 0xfffff, rm->bar0 + VF_MMU_INVALIDATE_UPDB);
	} else {
		v |= BIT(1);	/* ALL_PDB */
	}
	iowrite32(v, rm->bar0 + VF_MMU_INVALIDATE);
	return invalidate_wait(rm);
}

/* ---- BAR1 ---- */

#define PDE_VID(pa)	(((pa) >> 4) | 0x2)	/* MMU v2 PDE: address 53:8 = pa >> 12, aperture 2:1 = 1 video memory */
#define PTE_VID(pa)	(((pa) >> 4) | 0x1)	/* MMU v2 PTE: valid, aperture 0 video memory, kind 0 (pitch) */

int ga102_rm_bar1_identity(struct ga102_rm *rm)
{
	struct device *dev = &rm->g->pdev->dev;
	u64 len = min(rm->bar1_size, ALIGN(rm->fb_length, 512ull << 20));
	u64 pd2, pd1, pd0, va, old[4];
	u32 i, n_pd0 = len >> 29;	/* one PD0 (256 x 2 MiB) per 512 MiB */
	void __iomem *cpu;
	int r;

	for (i = 0; i < 4; i++)
		old[i] = (u64)ga102_rm_rd32(rm, rm->bar1_pde + 8 * i + 4) << 32 | ga102_rm_rd32(rm, rm->bar1_pde + 8 * i);
	dev_info(dev, "ga102-rm: BAR1 root %#llx before: %016llx %016llx %016llx %016llx\n", rm->bar1_pde, old[0],
		 old[1], old[2], old[3]);
	if (!n_pd0 || len > (512ull << 30))
		return -EINVAL;

	pd2 = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	pd1 = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	pd0 = ga102_rm_vram_alloc(rm, (u64)n_pd0 << 12, 0x1000);
	if (!pd2 || !pd1 || !pd0)
		return -ENOMEM;
	mutex_lock(&rm->pramin);
	{
		u32 saved, w;

		for (va = 0; va < len; va += 2ull << 20) {
			void __iomem *p = pramin_at(rm, pd0 + (va >> 21) * 16, &w);

			if (va == 0)
				saved = w;
			iowrite32(lower_32_bits(PTE_VID(va)), p);
			iowrite32(upper_32_bits(PTE_VID(va)), p + 4);
		}
		pramin_restore(rm, saved);
	}
	mutex_unlock(&rm->pramin);
	for (i = 0; i < n_pd0; i++)
		ga102_rm_wr64(rm, pd1 + 8 * i, PDE_VID(pd0 + ((u64)i << 12)));
	ga102_rm_wr64(rm, pd2, PDE_VID(pd1));
	ga102_rm_wr64(rm, rm->bar1_pde, PDE_VID(pd2));
	(void)ga102_rm_rd32(rm, rm->bar1_pde);
	r = ga102_rm_tlb_invalidate(rm, 0);
	rm->bar1_mapped = len;
	dev_info(dev, "ga102-rm: BAR1 window: VRAM 0..%#llx 1:1 (PD2 %#llx, PD1 %#llx, %u PD0 at %#llx), invalidate %d\n",
		 len, pd2, pd1, n_pd0, pd0, r);

	/* check: a word written through the BAR0 window reads back through BAR1, and the other way round */
	va = rm->heap_base + 0x1000;
	cpu = ioremap(rm->bar1_phys + va, 0x1000);
	if (!cpu)
		return -ENOMEM;
	ga102_rm_wr32(rm, va, 0x6a102b1a);
	{
		u32 got = ioread32(cpu), back;

		iowrite32(0x51de0ba1, cpu + 4);
		(void)ioread32(cpu + 4);
		back = ga102_rm_rd32(rm, va + 4);
		dev_info(dev, "ga102-rm: BAR1 check at %#llx: window->BAR1 %08x (want 6a102b1a), BAR1->window %08x "
			 "(want 51de0ba1)\n", va, got, back);
		r = (got == 0x6a102b1a && back == 0x51de0ba1) ? r : -EIO;
	}
	ga102_rm_wr32(rm, va, 0);
	ga102_rm_wr32(rm, va + 4, 0);
	iounmap(cpu);
	return r;
}

/* ---- VA spaces ----
 * Split VAS management (NVIDIA: gvaspaceCopyServerReservedPdes; nouveau r535_mmu_vaspace_new): the kernel side owns
 * the page tables of a VA space it manages; GSP-RM keeps the range [SPLIT_VAS_SERVER_RM_MANAGED_VA_START, +SIZE)
 * (4 GiB + 512 MiB) for its own mappings (context buffers). The kernel side builds the directories on the path to that
 * range and hands them over; GSP-RM writes its entries below them. Levels as NVIDIA's kernel side sent them on this
 * card: PD3 0x20 bytes (shift 47), PD2 / PD1 / PD0 0x1000 bytes each (shifts 38 / 29 / 21), video memory, page size
 * 2 MiB. NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS: hSubDevice, subDeviceId, pageSize @8, virtAddrLo @0x10,
 * virtAddrHi @0x18, numLevelsToCopy @0x20, levels[6] @0x28 of { physAddress, size, aperture (u32), pageShift (u32) }. */
int ga102_rm_vas_server_pdes(struct ga102_rm *rm, u8 *params, u32 len, u64 pd[4])
{
	static const u32 shift[4] = { 47, 38, 29, 21 };
	static const u64 size[4] = { 0x20, 0x1000, 0x1000, 0x1000 };
	u64 va = GA102_SPLIT_VAS_START;
	int i;

	if (len < 0xb8)
		return -EINVAL;
	for (i = 0; i < 4; i++) {
		pd[i] = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
		if (!pd[i]) {
			while (i--)
				ga102_rm_vram_free(rm, pd[i], 0x1000);
			return -ENOMEM;
		}
	}
	/* PD3[va 48:47] -> PD2, PD2[46:38] -> PD1, PD1[37:29] -> PD0 (8-byte PDEs; PD0 entries are GSP-RM's) */
	for (i = 0; i < 3; i++)
		ga102_rm_wr64(rm, pd[i] + 8 * ((va >> shift[i]) & (i ? 0x1ff : 0x3)), PDE_VID(pd[i + 1]));
	memset(params, 0, 0xb8);
	put_unaligned_le64(0x200000, params + 0x08);
	put_unaligned_le64(va, params + 0x10);
	put_unaligned_le64(va + GA102_SPLIT_VAS_SIZE - 1, params + 0x18);
	put_unaligned_le32(4, params + 0x20);
	for (i = 0; i < 4; i++) {
		u8 *l = params + 0x28 + 24 * i;

		put_unaligned_le64(pd[i], l);
		put_unaligned_le64(size[i], l + 8);
		put_unaligned_le32(1, l + 16);
		put_unaligned_le32(shift[i], l + 20);
	}
	return 0;
}

/* GspStaticConfigInfo.engineCaps is a bitmask by NV2080_ENGINE_TYPE (on this card: GR0 1, COPY0..4 9..0xd, NVDEC0 0x13,
 * NVENC0 0x1b, SW 0x22, SEC2 0x26, OFA 0x33). NVIDIA's kernel side exposes all but SEC2 and COPY4 (the reference's
 * GET_ENGINES_V2 and CE_GET_ALL_CAPS on this card; CE4 work faults with RC 71 when a client uses it). */
bool ga102_rm_engine_exposed(struct ga102_rm *rm, u32 t)
{
	if (t == 0x26 || t == 0xd)
		return false;
	return t < 96 && (rm->engine_caps[t / 32] & BIT(t % 32));
}

/* MMU v2 walk for a kernel-managed space: PD3 (4 x 8 B, VA 48:47), PD2 (512 x 8 B, 46:38), PD1 (512 x 8 B, 37:29),
 * PD0 (256 x 16 B, 28:21; the small-page table pointer in the upper 8 bytes), PT (512 x 8 B, 20:12) */
static u64 pde_child(struct ga102_rm *rm, u64 table, u64 off)
{
	u64 e = (u64)ga102_rm_rd32(rm, table + off + 4) << 32 | ga102_rm_rd32(rm, table + off);
	u64 child;

	if ((e >> 1) & 3)
		return ((e >> 8) & ((1ull << 46) - 1)) << 12;
	child = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	if (child)
		ga102_rm_wr64(rm, table + off, PDE_VID(child));
	return child;
}

int ga102_rm_map4k(struct ga102_rm *rm, u64 root, u64 va, u64 pa, bool sys)
{
	u64 pd2 = pde_child(rm, root, ((va >> 47) & 3) * 8);
	u64 pd1 = pd2 ? pde_child(rm, pd2, ((va >> 38) & 0x1ff) * 8) : 0;
	u64 pd0 = pd1 ? pde_child(rm, pd1, ((va >> 29) & 0x1ff) * 8) : 0;
	u64 pt = pd0 ? pde_child(rm, pd0, ((va >> 21) & 0xff) * 16 + 8) : 0;

	if (!pt)
		return -ENOMEM;
	/* PTE: valid, aperture 0 video / 2 coherent system (+ VOL), address 53:8, kind 0 */
	ga102_rm_wr64(rm, pt + ((va >> 12) & 0x1ff) * 8, (pa >> 4) | 1 | (sys ? (2 << 1) | BIT(3) : 0));
	return 0;
}
