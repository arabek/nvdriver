/* SPDX-License-Identifier: MIT */
/*
 * GA102 kernel-side RM layer for a GPU run by GSP-RM 580.178.04: what NVIDIA's kernel side
 * ("GSP client") does itself for client objects: video memory below GSP-RM's regions, page tables written through the
 * BAR0 window, the BAR1 window for CPU mappings. Layouts and registers from NVIDIA's open-gpu-kernel-modules
 * 580.178.04 (MIT) and nouveau's r535 GSP code (MIT); see ga102_rm.c.
 */
#ifndef GA102_RM_H
#define GA102_RM_H

#include <linux/types.h>
#include <linux/mutex.h>

struct ga102_gsp;

struct ga102_rm {
	struct ga102_gsp *g;
	void __iomem *bar0;
	struct mutex pramin;		/* the BAR0 window (NV_PBUS_BAR0_WINDOW) */
	u64 bar1_phys, bar1_size;

	/* from GET_GSP_STATIC_INFO */
	u64 fb_length, bar1_pde, bar2_pde;
	u32 h_client, h_device, h_subdevice;
	u64 heap_base, heap_limit;	/* the client heap region (largest unreserved, unprotected FB region) */
	bool split_vas;
	u8 uuid[16];			/* the GPU's UUID (GID), as libcuda reads it through GSP-RM */
	u32 engine_caps[3];		/* engines the kernel side exposes, by RM_ENGINE_TYPE bit (engineCaps) */
	bool uuid_valid;

	/* our split of the heap: [heap_base, client_last] for nvdriver's allocator (user video memory),
	 * [int_floor, int_top) for kernel-side objects (page tables, instance blocks, context buffers): 4 KiB pages
	 * in a bitmap (first fit), returned by ga102_rm_vram_free */
	u64 client_last, int_floor, int_top;
	struct mutex alloc;
	unsigned long *int_map, int_pages;
	u64 int_used, int_peak;

	u64 bar1_mapped;		/* VRAM [0, bar1_mapped) at BAR1 [0, bar1_mapped), 2 MiB pages */

	/* GR0 context buffers: size and alignment per NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID
	 * (GRAPHICS 0, GRAPHICS_PM 9, PATCH 0x10, BUNDLE_CB 0x11, PAGEPOOL_GLOBAL 0x12, ATTRIBUTE_CB 0x13,
	 * RTV_CB_GLOBAL 0x14, FECS_EVENT 0x17, PRIV_ACCESS_MAP 0x18), from GSP-RM */
	u32 gr_size[0x1a], gr_align[0x1a];

	/* the GPU's global GR context buffers (one set, shared by every channel; NVIDIA's kernel side allocates them
	 * on a GSP client), by PROMOTE_CTX buffer id: BUNDLE_CB 3, PAGEPOOL 4, ATTRIBUTE_CB 5, RTV_CB 6 (video
	 * memory), FECS_EVENT 9 (system memory), PRIV_ACCESS_MAP 10, UNRESTRICTED_PRIV_ACCESS_MAP 11 (video memory) */
	u64 gr_global_pa[12], gr_global_size[12];
	struct page *fecs_event;
	bool gr_global_init;
	bool golden_done;		/* the golden context exists in GSP-RM (ga102_glue.c golden channel) */

	/* runlist of each RM engine type (NV2080_ENGINE_TYPE: GR0 1, COPY0.. 9..), from GSP-RM's device info table */
	u8 runlist[0x40];
	bool runlist_valid[0x40];
};

#define GA102_RM_INTERNAL_SIZE	(512ull << 20)

void ga102_rm_init(struct ga102_rm *rm, struct ga102_gsp *g);
int ga102_rm_static_info(struct ga102_rm *rm);			/* GET_GSP_STATIC_INFO, the heap split */

u32 ga102_rm_rd32(struct ga102_rm *rm, u64 fb);
void ga102_rm_wr32(struct ga102_rm *rm, u64 fb, u32 v);
void ga102_rm_wr64(struct ga102_rm *rm, u64 fb, u64 v);
void ga102_rm_fill(struct ga102_rm *rm, u64 fb, u32 v, u64 bytes);

u64 ga102_rm_vram_alloc(struct ga102_rm *rm, u64 size, u64 align);	/* zeroed; 0 = none left */
void ga102_rm_vram_free(struct ga102_rm *rm, u64 pa, u64 size);		/* pa 0: nothing */
void ga102_rm_fini(struct ga102_rm *rm);

int ga102_rm_tlb_invalidate(struct ga102_rm *rm, u64 pdb);		/* pdb 0 = all PDBs */
int ga102_rm_bar1_identity(struct ga102_rm *rm);			/* VRAM 1:1 in BAR1, then a check */

/* A VA space whose page tables the kernel side owns: its page directories down to the PD0 that covers GSP-RM's
 * reserved range, as NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS (0xb8 bytes) into params. */
#define GA102_SPLIT_VAS_START	0x100000000ull	/* SPLIT_VAS_SERVER_RM_MANAGED_VA_START */
#define GA102_SPLIT_VAS_SIZE	0x20000000ull	/* SPLIT_VAS_SERVER_RM_MANAGED_VA_SIZE */
int ga102_rm_vas_server_pdes(struct ga102_rm *rm, u8 *params, u32 len, u64 pd[4]);	/* pd[0]: the root */
/* map one 4 KiB page at va in a kernel-managed VA space with the given root (PD3), creating directories and page tables
 * from the kernel-side area; sys = system memory (coherent) */
int ga102_rm_map4k(struct ga102_rm *rm, u64 root, u64 va, u64 pa, bool sys);

/* the kernel side's view of engines (NVIDIA builds it from GspStaticConfigInfo.engineCaps): an NV2080 engine type
 * is exposed when its RM engine type's bit is set */
bool ga102_rm_engine_exposed(struct ga102_rm *rm, u32 nv2080_type);

#endif
