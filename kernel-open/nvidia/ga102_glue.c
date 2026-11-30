// SPDX-License-Identifier: GPL-2.0
/*
 * nvidia_rs glue for ga102_gsp.c: one GA102 GSP-RM context per PCI lease, the boot called from
 * nvdriver's Rust boot_gsp_rm (GA10x), the RPC transport used by its GspRpcEngine (SequencerHost::external_rpc),
 * and the unload from its session teardown.
 */
#include <linux/module.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/gfp.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/interrupt.h>
#include <linux/atomic.h>
#include <linux/slab.h>

#include <linux/unaligned.h>

#include "pci_adapter.h"
#include "ga102_gsp.h"
#include "ga102_rm.h"

static bool ga102_gsp = true;
module_param(ga102_gsp, bool, 0444);
MODULE_PARM_DESC(ga102_gsp, "Boot GA10x GSP-RM with ga102_gsp.c: FWSEC-FRTS, Booter, RISC-V bootloader (default: 1)");
static bool ga102_bar1 = true;
module_param(ga102_bar1, bool, 0444);
MODULE_PARM_DESC(ga102_bar1, "GA10x: map video memory 1:1 into BAR1 under GSP-RM's BAR1 root (default: 1)");

void *nv_rs_pci_pdev(struct nv_rs_pci *p);
void __iomem *nv_rs_pci_bar0_iomem(struct nv_rs_pci *p);
int nv_rs_pci_dma_acquire(struct nv_rs_pci *p, unsigned int bits);
void nv_rs_pci_dma_release(struct nv_rs_pci *p);
int nv_rs_pci_bus_master(struct nv_rs_pci *p, bool enable);

bool nv_rs_ga102_enabled(void);
bool nv_rs_ga102_active(struct nv_rs_pci *pci);
int nv_rs_ga102_boot(struct nv_rs_pci *pci);
int nv_rs_ga102_rpc(struct nv_rs_pci *pci, u32 fn, const u8 *tx, u32 tx_len, u8 *rx, u32 rx_cap, u32 *rx_len,
		    u32 *rpc_result);
void nv_rs_ga102_fini(struct nv_rs_pci *pci);

#define NV_RS_GA102_MAX 8

/* RM events of the GPU: the engines' non-stall interrupts in the CPU interrupt tree, by event slot:
 * 0 = GR0 (MC_ENGINE_IDX_GR0 84, subdevice notifier NV2080_NOTIFIERS_GR0 12), 1..10 = CE0..9 (MC_ENGINE_IDX_CE0 15..,
 * NV2080_NOTIFIERS_CE0 23..) */
#define GA102_EV_SLOTS 11
struct ga102_events {
	u32 vec[GA102_EV_SLOTS];	/* non-stall vector, ~0 = none */
	u32 leaf[GA102_EV_SLOTS], nleaf;	/* the distinct LEAF registers they are in */
	struct delayed_work work;
	bool on, init;
	int irq;			/* our MSI's Linux IRQ, 0 = polling */
	u32 top;			/* TOP_EN bits of the subtrees with our leaves */
	u32 gpu;			/* nvdriver's GPU id (PCI domain / bus / slot) */
	atomic_t apending;		/* event slots seen, not yet posted */
	u32 idle;			/* poller: ticks since the last post */
	u64 seen[GA102_EV_SLOTS], posts, irqs, busy;
};

static struct nv_rs_ga102_slot {
	struct nv_rs_pci *pci;
	struct ga102_gsp *g;
	struct mutex rpc;
	struct ga102_rm rm;
	struct ga102_events ev;
} slots[NV_RS_GA102_MAX];
static DEFINE_MUTEX(slots_lock);

static struct nv_rs_ga102_slot *find_slot(struct nv_rs_pci *pci)
{
	int i;

	for (i = 0; i < NV_RS_GA102_MAX; i++)
		if (slots[i].g && slots[i].pci == pci)
			return &slots[i];
	return NULL;
}

bool nv_rs_ga102_enabled(void)
{
	return ga102_gsp;
}

bool nv_rs_ga102_active(struct nv_rs_pci *pci)
{
	struct nv_rs_ga102_slot *s;
	bool a;

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	a = s && s->g->running;
	mutex_unlock(&slots_lock);
	return a;
}

/* NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE (0x20801112) on GSP-RM's internal subdevice, as the reference's kernel side
 * at init: baseIndex, numEntries, bMore, then 32 entries of { engineData[16] (ENGINE_INFO_TYPE: ENG_DESC 0,
 * FIFO_TAG 1, RM_ENGINE_TYPE 2, RUNLIST 3, ...), pbdmaIds[2], pbdmaFaultIds[2], numPbdmas, engineName[16] } (100 B) */
static void device_info(struct nv_rs_ga102_slot *s)
{
	struct ga102_rm *rm = &s->rm;
	const u32 len = 0xc + 32 * 100;
	u32 rx_len = 0, res = 0, base = 0, n, i;
	u8 *b = kzalloc(40 + len, GFP_KERNEL);
	int r, round;

	if (!b)
		return;
	for (round = 0; round < 4; round++) {
		memset(b, 0, 40 + len);
		put_unaligned_le32(rm->h_client, b + 0);
		put_unaligned_le32(rm->h_subdevice, b + 4);
		put_unaligned_le32(0x20801112, b + 8);
		put_unaligned_le32(len, b + 16);
		put_unaligned_le32(base, b + 40);
		r = ga102_gsp_rpc_ex(s->g, 76, b, 40 + len, b, 40 + len, &rx_len, &res);
		if (r || res || get_unaligned_le32(b + 12)) {
			dev_err(&s->g->pdev->dev, "ga102-rm: device info rc %d res %#x status %#x\n", r, res,
				get_unaligned_le32(b + 12));
			break;
		}
		n = min_t(u32, get_unaligned_le32(b + 44), 32);
		for (i = 0; i < n; i++) {
			u8 *e = b + 40 + 0xc + 100 * i;
			u32 type = get_unaligned_le32(e + 4 * 2), rl = get_unaligned_le32(e + 4 * 3);

			dev_info(&s->g->pdev->dev, "ga102-rm: engine %-8.16s type %#x runlist %u\n", e + 84, type, rl);
			if (type < ARRAY_SIZE(rm->runlist)) {
				rm->runlist[type] = rl;
				rm->runlist_valid[type] = true;
			}
		}
		if (!b[48])
			break;
		base += n;
	}
	kfree(b);
}

/* NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO (0x20800a32) on GSP-RM's internal subdevice:
 * engineContextBuffersInfo[8 GR engines][0x1a] of { size, alignment } (0x680 bytes); GR0's kept */
static void gr_buffer_info(struct nv_rs_ga102_slot *s)
{
	struct ga102_rm *rm = &s->rm;
	u32 rx_len = 0, res = 0, i;
	u8 *b = kzalloc(40 + 0x680, GFP_KERNEL);
	int r;

	if (!b)
		return;
	put_unaligned_le32(rm->h_client, b + 0);
	put_unaligned_le32(rm->h_subdevice, b + 4);
	put_unaligned_le32(0x20800a32, b + 8);
	put_unaligned_le32(0x680, b + 16);
	r = ga102_gsp_rpc_ex(s->g, 76, b, 40 + 0x680, b, 40 + 0x680, &rx_len, &res);
	if (r || res || get_unaligned_le32(b + 12) || rx_len < 40 + 0x680) {
		dev_err(&s->g->pdev->dev, "ga102-rm: GR context buffer info rc %d res %#x status %#x\n", r, res,
			get_unaligned_le32(b + 12));
		kfree(b);
		return;
	}
	for (i = 0; i < 0x1a; i++) {
		rm->gr_size[i] = get_unaligned_le32(b + 40 + 8 * i);
		rm->gr_align[i] = get_unaligned_le32(b + 40 + 8 * i + 4);
	}
	dev_info(&s->g->pdev->dev, "ga102-rm: GR0 context buffers: main %#x/%#x PM %#x patch %#x bundle CB %#x/%#x "
		 "pagepool %#x/%#x attribute CB %#x/%#x RTV %#x/%#x FECS event %#x priv access map %#x/%#x\n",
		 rm->gr_size[0], rm->gr_align[0], rm->gr_size[9], rm->gr_size[0x10], rm->gr_size[0x11],
		 rm->gr_align[0x11], rm->gr_size[0x12], rm->gr_align[0x12], rm->gr_size[0x13], rm->gr_align[0x13],
		 rm->gr_size[0x14], rm->gr_align[0x14], rm->gr_size[0x17], rm->gr_size[0x18], rm->gr_align[0x18]);
	kfree(b);

	/* the global buffers: promote ids 3..6 and 10, 11 in video memory, 9 (FECS event) in system memory */
	{
		static const u8 id[6] = { 3, 4, 5, 6, 10, 11 }, eng[6] = { 0x11, 0x12, 0x13, 0x14, 0x18, 0x18 };

		for (i = 0; i < 6; i++) {
			u64 sz = ALIGN(rm->gr_size[eng[i]], 0x1000);

			rm->gr_global_size[id[i]] = sz;
			rm->gr_global_pa[id[i]] = sz ? ga102_rm_vram_alloc(rm, sz, max_t(u64, rm->gr_align[eng[i]], 0x1000)) : 0;
		}
		rm->gr_global_size[9] = ALIGN(rm->gr_size[0x17], 0x1000);
		if (rm->gr_global_size[9]) {
			rm->fecs_event = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(rm->gr_global_size[9]));
			rm->gr_global_pa[9] = rm->fecs_event ? page_to_phys(rm->fecs_event) : 0;
		}
		dev_info(&s->g->pdev->dev, "ga102-rm: GR global buffers: bundle CB %#llx pagepool %#llx attribute CB %#llx "
			 "RTV %#llx FECS event %#llx (system) priv access maps %#llx %#llx\n", rm->gr_global_pa[3],
			 rm->gr_global_pa[4], rm->gr_global_pa[5], rm->gr_global_pa[6], rm->gr_global_pa[9],
			 rm->gr_global_pa[10], rm->gr_global_pa[11]);
	}
}

/* NV2080_CTRL_CMD_INTERNAL_INTR_GET_KERNEL_TABLE (0x20800a5c) on GSP-RM's internal subdevice, as the reference's kernel
 * side at init (0x840 bytes): tableLen, table[128] of { u16 engineIdx; u32 pmcIntrMask, vectorStall, vectorNonStall }
 * (16 bytes, from offset 4), subtreeMap[7] of { u64 subtreeMask } at 0x808. The interrupts NVIDIA's kernel side
 * services itself on a GSP GPU; the engines' non-stall ones become RM events (kgraphicsServiceNotificationInterrupt,
 * kceNonstallIntrService: engineNonStallIntrNotify). */
static void intr_table(struct nv_rs_ga102_slot *s)
{
	struct ga102_rm *rm = &s->rm;
	struct ga102_events *ev = &s->ev;
	const u32 len = 0x840;
	u32 rx_len = 0, res = 0, n, i, j;
	u8 *b = kzalloc(40 + len, GFP_KERNEL);
	int r;

	for (i = 0; i < GA102_EV_SLOTS; i++)
		ev->vec[i] = ~0u;
	ev->nleaf = 0;
	if (!b)
		return;
	put_unaligned_le32(rm->h_client, b + 0);
	put_unaligned_le32(rm->h_subdevice, b + 4);
	put_unaligned_le32(0x20800a5c, b + 8);
	put_unaligned_le32(len, b + 16);
	r = ga102_gsp_rpc_ex(s->g, 76, b, 40 + len, b, 40 + len, &rx_len, &res);
	if (r || res || get_unaligned_le32(b + 12) || rx_len < 40 + len) {
		dev_err(&s->g->pdev->dev, "ga102-rm: kernel interrupt table rc %d res %#x status %#x\n", r, res,
			get_unaligned_le32(b + 12));
		kfree(b);
		return;
	}
	n = min_t(u32, get_unaligned_le32(b + 40), 128);
	for (i = 0; i < n; i++) {
		u8 *e = b + 40 + 4 + 16 * i;
		u32 idx = get_unaligned_le16(e), stall = get_unaligned_le32(e + 8), nonstall = get_unaligned_le32(e + 12);
		int slot = idx == 84 ? 0 : (idx >= 15 && idx <= 24) ? 1 + idx - 15 : -1;

		dev_info(&s->g->pdev->dev, "ga102-rm: interrupt engine %u pmc %#x stall %#x non-stall %#x\n", idx,
			 get_unaligned_le32(e + 4), stall, nonstall);
		if (slot >= 0 && nonstall != ~0u && nonstall < 32 * 64)
			ev->vec[slot] = nonstall;
	}
	for (i = 0; i < 7; i++)
		dev_info(&s->g->pdev->dev, "ga102-rm: interrupt category %u subtrees %#llx\n", i,
			 get_unaligned_le64(b + 40 + 0x808 + 8 * i));
	for (i = 0; i < GA102_EV_SLOTS; i++) {
		if (ev->vec[i] == ~0u)
			continue;
		for (j = 0; j < ev->nleaf && ev->leaf[j] != ev->vec[i] / 32; j++)
			;
		if (j == ev->nleaf)
			ev->leaf[ev->nleaf++] = ev->vec[i] / 32;
	}
	dev_info(&s->g->pdev->dev, "ga102-rm: events: GR0 non-stall vector %#x, CE0..9 %#x %#x %#x %#x %#x %#x %#x %#x %#x "
		 "%#x, %u leaf registers\n", ev->vec[0], ev->vec[1], ev->vec[2], ev->vec[3], ev->vec[4], ev->vec[5],
		 ev->vec[6], ev->vec[7], ev->vec[8], ev->vec[9], ev->vec[10], ev->nleaf);
	kfree(b);
}

/* The non-stall interrupts. NVIDIA's kernel side takes the GPU's MSI, clears the engine's LEAF bit (intrClearLeafVector:
 * NV_VIRTUAL_FUNCTION_PRIV_CPU_INTR_LEAF(v / 32) = BIT(v % 32), BAR0 0xb80000 + 0x1000 + 4i, write 1 to clear), re-arms
 * the top level (intrRetriggerTopLevel: the subtree's TOP_EN cleared and set again, so whatever is still pending sends
 * a new MSI) and posts the engine's events to their OS-event files (nv_post_event: dataless; poll reports POLLPRI |
 * POLLIN). Here the same with one MSI vector of our own (nvidia_rs has no interrupt on a GA10x GPU) and only the
 * GR0 / CE non-stall bits enabled (LEAF_EN_SET 0x1200 + 4i, TOP_EN_SET 0x1608: subtree i / 2); the posting runs from a
 * work item, since it takes the RM API node's lock. Without MSI, a poller reads the LEAF registers every jiffy (they
 * latch with the enables off) while the GPU has non-stall events registered. Armed by gsp_route.rs at an event
 * allocation. */
static int ga102_events = 1;
module_param(ga102_events, int, 0444);
MODULE_PARM_DESC(ga102_events, "GA10x: RM events from engine non-stall interrupts: 0 off, 1 MSI (default; polls when "
		 "MSI is not available), 2 poll every jiffy");

int nv_rs_rmapi_engine_events(u32 gpu, u32 mask);	/* rmapi_node.c (integrate.py): -EBUSY, or events registered */

/* Posts the event slots in *pending (GR0 bit 0, CE0..9 bits 1..10) of nvdriver's GPU `gpu`. The RM API node's lock is
 * only tried (whoever stops the work may hold it), `tries` times about 50-100 us apart; false: still busy, the slots
 * are kept for the next run. */
static bool ev_post(u32 gpu, atomic_t *pending, const bool *on, int tries, u64 *posts, u64 *busy)
{
	u32 p = atomic_xchg(pending, 0);
	int n = -1, t;

	if (!p)
		return true;
	for (t = 0; t < tries && READ_ONCE(*on); t++) {
		n = nv_rs_rmapi_engine_events(gpu, p);
		if (n >= 0)
			break;
		usleep_range(50, 100);
	}
	if (n >= 0) {
		(*posts)++;
		return true;
	}
	atomic_or(p, pending);
	(*busy)++;
	return false;
}

/* read and clear the LEAF bits of our vectors; returns the event slots found */
static u32 ga102_ev_collect(struct ga102_events *ev, void __iomem *intr)
{
	u32 i, j, got = 0;

	for (j = 0; j < ev->nleaf; j++) {
		u32 leaf = ev->leaf[j], v = ioread32(intr + 0x1000 + 4 * leaf), clr = 0;

		if (!v || v == ~0u)
			continue;
		for (i = 0; i < GA102_EV_SLOTS; i++)
			if (ev->vec[i] != ~0u && ev->vec[i] / 32 == leaf && (v & BIT(ev->vec[i] % 32))) {
				clr |= BIT(ev->vec[i] % 32);
				got |= BIT(i);
				ev->seen[i]++;
			}
		if (clr)
			iowrite32(clr, intr + 0x1000 + 4 * leaf);
	}
	return got;
}

static irqreturn_t ga102_ev_irq(int irq, void *data)
{
	struct nv_rs_ga102_slot *s = data;
	struct ga102_events *ev = &s->ev;
	void __iomem *intr = s->rm.bar0 + 0xb80000;
	u32 got = ga102_ev_collect(ev, intr);

	ev->irqs++;
	if (!got)
		return IRQ_NONE;
	atomic_or(got, &ev->apending);
	iowrite32(ev->top, intr + 0x1610);	/* TOP_EN_CLEAR, then TOP_EN_SET: re-arm */
	iowrite32(ev->top, intr + 0x1608);
	if (READ_ONCE(ev->on))
		mod_delayed_work(system_highpri_wq, &ev->work, 0);
	return IRQ_HANDLED;
}

static void ga102_ev_fn(struct work_struct *w)
{
	struct ga102_events *ev = container_of(to_delayed_work(w), struct ga102_events, work);
	struct nv_rs_ga102_slot *s = container_of(ev, struct nv_rs_ga102_slot, ev);
	bool had, done;

	if (!ev->irq)
		atomic_or(ga102_ev_collect(ev, s->rm.bar0 + 0xb80000), &ev->apending);
	had = atomic_read(&ev->apending) != 0;
	done = ev_post(ev->gpu, &ev->apending, &ev->on, ev->irq ? 40 : 1, &ev->posts, &ev->busy);
	if (had) {
		ev->idle = 0;
	} else if (!ev->irq && ++ev->idle % 1024 == 0 && nv_rs_rmapi_engine_events(ev->gpu, 0) == 0) {
		pr_info("nvidia_rs: ga102 events: poller stops (none registered); seen GR0 %llu CE2 %llu CE3 %llu, %llu "
			"posts\n", ev->seen[0], ev->seen[3], ev->seen[4], ev->posts);
		WRITE_ONCE(ev->on, false);
	}
	if (READ_ONCE(ev->on) && (!ev->irq || !done))
		queue_delayed_work(system_highpri_wq, &ev->work, 1);
}

/* at boot: one MSI vector of our own, the handler installed, nothing enabled yet */
static void ga102_events_setup(struct nv_rs_ga102_slot *s)
{
	struct pci_dev *pdev = s->g->pdev;
	struct ga102_events *ev = &s->ev;
	u32 j;
	int r;

	INIT_DELAYED_WORK(&ev->work, ga102_ev_fn);
	atomic_set(&ev->apending, 0);
	ev->irq = 0;
	ev->top = 0;
	for (j = 0; j < ev->nleaf; j++)
		ev->top |= BIT(ev->leaf[j] / 2);
	ev->init = true;
	if (ga102_events != 1 || !ev->nleaf)
		return;
	if (pdev->msi_enabled || pdev->msix_enabled) {
		dev_info(&pdev->dev, "ga102-rm: events: MSI already in use, polling\n");
		return;
	}
	r = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
	if (r < 0) {
		dev_info(&pdev->dev, "ga102-rm: events: no MSI (%d), polling\n", r);
		return;
	}
	r = request_irq(pci_irq_vector(pdev, 0), ga102_ev_irq, 0, "nvidia_rs-ga102", s);
	if (r) {
		pci_free_irq_vectors(pdev);
		dev_info(&pdev->dev, "ga102-rm: events: request_irq %d, polling\n", r);
		return;
	}
	ev->irq = pci_irq_vector(pdev, 0);
	dev_info(&pdev->dev, "ga102-rm: events: MSI, IRQ %d\n", ev->irq);
}

/* gsp_route.rs: a non-stall event was registered on a subdevice of this GPU */
void nv_rs_ga102_events_arm(struct nv_rs_pci *pci, u32 gpu);
void nv_rs_ga102_events_arm(struct nv_rs_pci *pci, u32 gpu)
{
	struct nv_rs_ga102_slot *s;
	struct ga102_events *ev;
	void __iomem *intr;
	u32 i, j;

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	ev = s ? &s->ev : NULL;
	if (!ev || !ga102_events || !ev->nleaf || !ev->init || READ_ONCE(ev->on)) {
		mutex_unlock(&slots_lock);
		return;
	}
	ev->gpu = gpu;
	ev->idle = 0;
	WRITE_ONCE(ev->on, true);
	intr = s->rm.bar0 + 0xb80000;
	if (ev->irq) {
		for (j = 0; j < ev->nleaf; j++) {
			u32 en = 0;

			for (i = 0; i < GA102_EV_SLOTS; i++)
				if (ev->vec[i] != ~0u && ev->vec[i] / 32 == ev->leaf[j])
					en |= BIT(ev->vec[i] % 32);
			iowrite32(en, intr + 0x1000 + 4 * ev->leaf[j]);	/* stale ones cleared */
			iowrite32(en, intr + 0x1200 + 4 * ev->leaf[j]);	/* LEAF_EN_SET */
		}
		iowrite32(ev->top, intr + 0x1608);			/* TOP_EN_SET */
	} else {
		queue_delayed_work(system_highpri_wq, &ev->work, 1);
	}
	pr_info("nvidia_rs: ga102 events: on for GPU %#x (%s, %u leaf registers, TOP_EN %#x)\n", gpu,
		ev->irq ? "MSI" : "poller", ev->nleaf, ioread32(intr + 0x1608));
	mutex_unlock(&slots_lock);
}

/* at GSP-RM teardown: enables off, the handler and vector freed, the work stopped */
static void ga102_events_stop(struct nv_rs_ga102_slot *s)
{
	struct ga102_events *ev = &s->ev;
	void __iomem *intr = s->rm.bar0 + 0xb80000;
	u32 j;

	if (!ev->init)
		return;
	WRITE_ONCE(ev->on, false);
	if (ev->irq) {
		iowrite32(ev->top, intr + 0x1610);
		for (j = 0; j < ev->nleaf; j++)
			iowrite32(~0u, intr + 0x1400 + 4 * ev->leaf[j]);
		free_irq(ev->irq, s);
		pci_free_irq_vectors(s->g->pdev);
		ev->irq = 0;
	}
	cancel_delayed_work_sync(&ev->work);
	pr_info("nvidia_rs: ga102 events: stopped; %llu interrupts, seen GR0 %llu CE2 %llu CE3 %llu, %llu posts, %llu "
		"busy retries\n", ev->irqs, ev->seen[0], ev->seen[3], ev->seen[4], ev->posts, ev->busy);
	ev->init = false;
}

int nv_rs_ga102_boot(struct nv_rs_pci *pci)
{
	struct pci_dev *pdev = nv_rs_pci_pdev(pci);
	struct ga102_gsp *g;
	bool dma32 = false;
	int i, r;

	if (!pdev)
		return -ENODEV;
	mutex_lock(&slots_lock);
	if (find_slot(pci)) {
		mutex_unlock(&slots_lock);
		return 0;
	}
	for (i = 0; i < NV_RS_GA102_MAX && slots[i].g; i++)
		;
	if (i == NV_RS_GA102_MAX) {
		mutex_unlock(&slots_lock);
		return -ENOSPC;
	}

	r = nv_rs_pci_dma_acquire(pci, 47);
	if (r == -EBUSY) {            /* nvdriver's own probe holds the device at 32 bits: share it */
		r = nv_rs_pci_dma_acquire(pci, 32);
		dma32 = true;
	}
	if (r) {
		dev_err(&pdev->dev, "ga102-gsp: DMA mask: %d\n", r);
		mutex_unlock(&slots_lock);
		return r;
	}
	g = kzalloc(sizeof(*g), GFP_KERNEL);
	if (!g) {
		nv_rs_pci_dma_release(pci);
		mutex_unlock(&slots_lock);
		return -ENOMEM;
	}
	g->dma32 = dma32;
	nv_rs_pci_bus_master(pci, true);   /* GSP / SEC2 falcons and GSP-RM DMA from system memory */
	r = ga102_gsp_init(g, pdev, nv_rs_pci_bar0_iomem(pci));
	if (!r)
		r = ga102_gsp_boot(g);
	if (r) {
		dev_err(&pdev->dev, "ga102-gsp: boot %d\n", r);
		ga102_gsp_fini(g);
		kfree(g);
		nv_rs_pci_bus_master(pci, false);
		nv_rs_pci_dma_release(pci);
		mutex_unlock(&slots_lock);
		return r;
	}
	slots[i].pci = pci;
	slots[i].g = g;
	mutex_init(&slots[i].rpc);
	/* the kernel-side RM layer: facts from GSP-RM, our heap split, the BAR1 window (ga102_rm.c) */
	ga102_rm_init(&slots[i].rm, g);
	r = ga102_rm_static_info(&slots[i].rm);
	if (!r && ga102_bar1)
		r = ga102_rm_bar1_identity(&slots[i].rm);
	if (r)
		dev_err(&pdev->dev, "ga102-rm: setup %d\n", r);
	else {
		gr_buffer_info(&slots[i]);
		device_info(&slots[i]);
		intr_table(&slots[i]);
		ga102_events_setup(&slots[i]);
	}
	mutex_unlock(&slots_lock);
	return 0;
}

/* the user video-memory range nvdriver's allocator may hand out on this GPU (ga102_rm.c's split of the heap) */
int nv_rs_ga102_video_region(struct nv_rs_pci *pci, u64 *base, u64 *last);
int nv_rs_ga102_video_region(struct nv_rs_pci *pci, u64 *base, u64 *last)
{
	struct nv_rs_ga102_slot *s;
	int r = -ENODEV;

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	if (s && s->rm.client_last > s->rm.heap_base) {
		*base = s->rm.heap_base;
		*last = s->rm.client_last;
		r = 0;
	}
	mutex_unlock(&slots_lock);
	return r;
}

/* returns 0 with the reply's payload length and rpc_result, or a negative transport error */
int nv_rs_ga102_rpc(struct nv_rs_pci *pci, u32 fn, const u8 *tx, u32 tx_len, u8 *rx, u32 rx_cap, u32 *rx_len,
		    u32 *rpc_result)
{
	struct nv_rs_ga102_slot *s;
	int r;

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	mutex_unlock(&slots_lock);
	if (!s || !s->g->running)
		return -ENODEV;
	mutex_lock(&s->rpc);
	r = ga102_gsp_rpc_ex(s->g, fn, tx, tx_len, rx, rx_cap, rx_len, rpc_result);
	mutex_unlock(&s->rpc);
	return r;
}

static void objs_release(struct nv_rs_pci *pci);

void nv_rs_ga102_fini(struct nv_rs_pci *pci)
{
	struct nv_rs_ga102_slot *s;

	objs_release(pci);

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	if (s) {
		ga102_events_stop(s);	/* the watcher takes no slots_lock and only tries the RM API node's lock */
		ga102_rm_fini(&s->rm);
		nv_rs_pci_bus_master(pci, true);
		if (s->rm.fecs_event)
			__free_pages(s->rm.fecs_event, get_order(s->rm.gr_global_size[9]));
		s->rm.fecs_event = NULL;
		mutex_lock(&s->rpc);
		ga102_gsp_fini(s->g);
		mutex_unlock(&s->rpc);
		kfree(s->g);
		s->g = NULL;
		s->pci = NULL;
		nv_rs_pci_bus_master(pci, false);
		nv_rs_pci_dma_release(pci);
	}
	mutex_unlock(&slots_lock);
}

/* ---- RM events of a V100 run by nvdriver's own GV100 code (no GSP-RM). nvdriver registers the OS
 * events but nothing posts them, and its own interrupt service (live_pci_irq) handles only the GR stall interrupt
 * (NV_PMC_INTR(0)) and keeps the non-stall tree masked. On a GV100 the engines' non-stall interrupts are the PMC non-stall tree: NV_PMC_INTR(1) 0x104, enables
 * set 0x164 / clear 0x184, one bit per engine as NV_PTOP_DEVICE_INFO (0x22700) gives it (nouveau gk104_top_parse; on
 * a V100-PCIE-32GB: GR 12, LCE0..8 5 6 7 10 11 2 14 0 3). The sources (measured on that card): GR 0x400120 bit 1
 * (enable 0x400124 = 2, which nvdriver's GR load writes), each copy engine's CE_INTR_STATUS 0x104410 + 0x80 i bit 1
 * (NONBLOCKPIPE; nouveau gp100_ce_intr), write 1 to clear. NVIDIA's driver enables the whole non-stall tree
 * (0x144 = 0xffffffff); here only those bits. The MSI re-arms by NV_XVE 0x88704 = 0 (nouveau gp100_pci_msi_rearm).
 * The handler is bound to nvdriver's own IRQ owner of the GPU (irq_adapter.c), from LiveEngine::arm_pgraph_irq: alone
 * when live_pci_irq is off, around nvdriver's callbacks when it is on (one MSI, one bound set of callbacks);
 * nvdriver's disarm (quiesce) calls our mask. ---- */
#include "irq_adapter.h"

struct gv100_ev {
	struct nv_rs_pci *pci;
	struct nv_rs_irq *owner;
	struct nv_rs_irq_ops inner;	/* live_pci_irq on: nvdriver's callbacks, and their context */
	void *inner_ctx;
	void __iomem *bar0;
	u32 gpu, mask, gr_bit, ce_bit[9];	/* PMC non-stall bits; ~0 = none */
	struct delayed_work work;
	atomic_t apending;
	bool on, init;
	u64 irqs, seen[GA102_EV_SLOTS], posts, busy, stuck, reported;
	u64 woke, idle, stall_masked;	/* chained: nvdriver's thread woken; MSIs nobody handled; stall bits we masked */
};
static struct gv100_ev gv100_evs[NV_RS_GA102_MAX];
static DEFINE_MUTEX(gv100_lock);

static void gv100_ptop(struct gv100_ev *e)
{
	u32 i, type = ~0u, inst = 0, intr = ~0u;

	e->gr_bit = ~0u;
	for (i = 0; i < 9; i++)
		e->ce_bit[i] = ~0u;
	for (i = 0; i < 64; i++) {
		u32 d = ioread32(e->bar0 + 0x22700 + 4 * i);

		switch (d & 3) {
		case 0:			/* NOT_VALID */
			continue;
		case 1:			/* DATA */
			inst = (d >> 26) & 0xf;
			break;
		case 2:			/* ENUM */
			if (d & 8)
				intr = (d >> 15) & 0x1f;
			break;
		case 3:			/* ENGINE_TYPE */
			type = (d >> 2) & 0x1fffffff;
			break;
		}
		if (d & 0x80000000)	/* chained: the record goes on */
			continue;
		if (type == 0 && intr < 32)
			e->gr_bit = intr;
		else if (type == 0x13 && inst < 9 && intr < 32)	/* LCE */
			e->ce_bit[inst] = intr;
		type = ~0u;
		inst = 0;
		intr = ~0u;
	}
	e->mask = e->gr_bit < 32 ? BIT(e->gr_bit) : 0;
	for (i = 0; i < 9; i++)
		if (e->ce_bit[i] < 32)
			e->mask |= BIT(e->ce_bit[i]);
}

static unsigned int gv100_ev_top(void *ctx, unsigned int vector)
{
	struct gv100_ev *e = ctx;
	u32 raw = ioread32(e->bar0 + 0x104), p = raw & e->mask, got = 0, stuck = 0, s, i;

	e->irqs++;
	if (!p || raw == ~0u)		/* nothing of ours, or the GPU is gone */
		return NV_RS_IRQ_NONE;
	if (e->gr_bit < 32 && (p & BIT(e->gr_bit))) {
		s = ioread32(e->bar0 + 0x400120);
		if (s != ~0u && (s & 2)) {
			iowrite32(2, e->bar0 + 0x400120);
			got |= BIT(0);
			e->seen[0]++;
		} else {
			stuck |= BIT(e->gr_bit);
		}
	}
	for (i = 0; i < 9; i++) {
		if (e->ce_bit[i] >= 32 || !(p & BIT(e->ce_bit[i])))
			continue;
		s = ioread32(e->bar0 + 0x104410 + 0x80 * i);
		if (s != ~0u && (s & 2)) {
			iowrite32(2, e->bar0 + 0x104410 + 0x80 * i);
			got |= BIT(1 + i);
			e->seen[1 + i]++;
		} else {
			stuck |= BIT(e->ce_bit[i]);
		}
	}
	/* a pending bit without the source we clear would send the MSI again at once: that engine's events stay off */
	if (stuck) {
		iowrite32(stuck, e->bar0 + 0x184);
		e->mask &= ~stuck;
		e->stuck |= stuck;
	}
	if (got) {
		atomic_or(got, &e->apending);
		if (READ_ONCE(e->on))
			mod_delayed_work(system_highpri_wq, &e->work, 0);
	}
	iowrite32(0, e->bar0 + 0x88704);	/* MSI re-arm: what is still pending sends a new one */
	return NV_RS_IRQ_HANDLED;
}

static void gv100_ev_thread(void *ctx, unsigned int vector)
{
}

static void gv100_ev_fn(struct work_struct *w)
{
	struct gv100_ev *e = container_of(to_delayed_work(w), struct gv100_ev, work);

	if (!ev_post(e->gpu, &e->apending, &e->on, 40, &e->posts, &e->busy) && READ_ONCE(e->on))
		queue_delayed_work(system_highpri_wq, &e->work, 1);
}

static int gv100_ev_mask(void *ctx)
{
	struct gv100_ev *e = ctx;

	WRITE_ONCE(e->on, false);
	iowrite32(e->mask | e->stuck, e->bar0 + 0x184);
	cancel_delayed_work_sync(&e->work);
	return 0;
}

static int gv100_ev_unmask(void *ctx)
{
	struct gv100_ev *e = ctx;

	if (!e->mask)
		return -ENODEV;
	WRITE_ONCE(e->on, true);
	iowrite32(0, e->bar0 + 0x88704);
	iowrite32(e->mask, e->bar0 + 0x164);
	return 0;
}

static const struct nv_rs_irq_ops gv100_ev_ops = {
	.mask = gv100_ev_mask, .unmask = gv100_ev_unmask, .top = gv100_ev_top, .thread = gv100_ev_thread,
};

/* live_pci_irq on: nvdriver's callbacks (the stall tree) and ours (the non-stall tree) on the one MSI. nvdriver's top
 * half goes first: it masks its pending stall bits before ours re-arms the MSI. The GPU sends no MSI until the last
 * one is re-armed (0x88704 = 0), and nvdriver's callbacks do not always re-arm it: an MSI for a stall interrupt its top
 * half leaves alone ended with no re-arm, and every later RM event of the GPU waited for libcuda's poll. So the MSI is
 * re-armed after nvdriver's thread, and at the end of each top half that does not wake it. There, an enabled stall
 * interrupt still pending gets a second look from nvdriver's top half (it may have come after the first) and is masked
 * if nvdriver leaves it again: it would send the MSI again at once (nvdriver's storm breaker masks such bits too; its
 * next unmask enables them again). */
static u32 gv100_stall_left(struct gv100_ev *e)
{
	u32 left = ioread32(e->bar0 + 0x100) & ioread32(e->bar0 + 0x140);

	return left == ~0u ? 0 : left;	/* ~0: the GPU is gone */
}

static int gv100_chain_mask(void *ctx)
{
	struct gv100_ev *e = ctx;
	int r = e->inner.mask(e->inner_ctx);

	gv100_ev_mask(e);
	return r;
}

static int gv100_chain_unmask(void *ctx)
{
	struct gv100_ev *e = ctx;
	int r = e->inner.unmask(e->inner_ctx);

	if (!r && e->mask)
		gv100_ev_unmask(e);
	return r;
}

static unsigned int gv100_chain_top(void *ctx, unsigned int vector)
{
	struct gv100_ev *e = ctx;
	unsigned int a = e->inner.top(e->inner_ctx, vector), b = gv100_ev_top(e, vector);
	u32 left = 0;

	if (a != NV_RS_IRQ_WAKE_THREAD && gv100_stall_left(e))
		a = e->inner.top(e->inner_ctx, vector);
	if (a == NV_RS_IRQ_WAKE_THREAD) {
		e->woke++;
		return a;		/* re-armed after the thread */
	}
	left = gv100_stall_left(e);
	if (left) {
		iowrite32(left, e->bar0 + 0x180);
		e->stall_masked |= left;
	}
	iowrite32(0, e->bar0 + 0x88704);
	if (a == NV_RS_IRQ_HANDLED || b == NV_RS_IRQ_HANDLED || left)
		return NV_RS_IRQ_HANDLED;
	e->idle++;
	return NV_RS_IRQ_NONE;
}

static void gv100_chain_thread(void *ctx, unsigned int vector)
{
	struct gv100_ev *e = ctx;

	e->inner.thread(e->inner_ctx, vector);
	iowrite32(0, e->bar0 + 0x88704);
}

static const struct nv_rs_irq_ops gv100_chain_ops = {
	.mask = gv100_chain_mask, .unmask = gv100_chain_unmask, .top = gv100_chain_top, .thread = gv100_chain_thread,
};

/* under gv100_lock: the GPU's slot with its BAR0 and its PMC non-stall bits, or NULL */
static struct gv100_ev *gv100_ev_get(struct nv_rs_pci *pci, u32 gpu)
{
	struct gv100_ev *e = NULL;
	int i;

	for (i = 0; i < NV_RS_GA102_MAX && !e; i++)
		if (gv100_evs[i].init && gv100_evs[i].pci == pci)
			e = &gv100_evs[i];
	for (i = 0; i < NV_RS_GA102_MAX && !e; i++)
		if (!gv100_evs[i].init) {
			e = &gv100_evs[i];
			memset(e, 0, sizeof(*e));
			e->pci = pci;
			INIT_DELAYED_WORK(&e->work, gv100_ev_fn);
			atomic_set(&e->apending, 0);
			e->init = true;
		}
	if (!e)
		return NULL;
	e->gpu = gpu;
	e->bar0 = nv_rs_pci_bar0_iomem(pci);
	if (!e->bar0)
		return NULL;
	gv100_ptop(e);
	e->mask &= ~e->stuck;
	return e;
}

static void gv100_ev_log(struct gv100_ev *e, const char *how, int r)
{
	pr_info("nvidia_rs: gv100 events: GPU %#x: %s (rc %d); PMC non-stall mask %#x: GR bit %d, CE0..8 bits %d %d %d %d "
		"%d %d %d %d %d\n", e->gpu, how, r, e->mask, (int)e->gr_bit, (int)e->ce_bit[0], (int)e->ce_bit[1],
		(int)e->ce_bit[2], (int)e->ce_bit[3], (int)e->ce_bit[4], (int)e->ce_bit[5], (int)e->ce_bit[6],
		(int)e->ce_bit[7], (int)e->ce_bit[8]);
}

/* LiveEngine::arm_pgraph_irq with live_pci_irq off (integrate.py): the GPU's IRQ owner (the cold registration; NULL
 * after the boot scope: the one bound before is used again), its PCI lease and nvdriver's GPU id. Returns the owner
 * armed, or NULL. */
void *nv_rs_gv100_events_bind(void *owner, struct nv_rs_pci *pci, u32 gpu);
void *nv_rs_gv100_events_bind(void *owner, struct nv_rs_pci *pci, u32 gpu)
{
	struct gv100_ev *e;
	int r;

	if (!ga102_events || !pci)
		return NULL;
	mutex_lock(&gv100_lock);
	e = gv100_ev_get(pci, gpu);
	if (!e || (!owner && !e->owner)) {
		mutex_unlock(&gv100_lock);
		return NULL;
	}
	if (owner)
		e->owner = owner;
	r = nv_rs_irq_bind(e->owner, &gv100_ev_ops, e);
	if (!r || r == -EBUSY)
		r = nv_rs_irq_arm(e->owner);
	gv100_ev_log(e, r ? "not armed" : "MSI armed", r);
	mutex_unlock(&gv100_lock);
	return r ? NULL : e->owner;
}

/* LiveEngine::arm_pgraph_irq with live_pci_irq on (integrate.py), in place of its nv_rs_irq_bind(owner, inner,
 * inner_ctx): binds our callbacks around nvdriver's. Returns what nv_rs_irq_bind does (0, or -EBUSY when bound
 * before); the caller arms. Without events (ga102_events=0, no slot) nvdriver's callbacks are bound alone. */
int nv_rs_gv100_events_chain(struct nv_rs_irq *owner, struct nv_rs_pci *pci, u32 gpu,
			     const struct nv_rs_irq_ops *inner, void *inner_ctx);
int nv_rs_gv100_events_chain(struct nv_rs_irq *owner, struct nv_rs_pci *pci, u32 gpu,
			     const struct nv_rs_irq_ops *inner, void *inner_ctx)
{
	struct gv100_ev *e;
	int r;

	if (!ga102_events || !pci || !owner || !inner)
		return nv_rs_irq_bind(owner, inner, inner_ctx);
	mutex_lock(&gv100_lock);
	e = gv100_ev_get(pci, gpu);
	if (!e) {
		mutex_unlock(&gv100_lock);
		return nv_rs_irq_bind(owner, inner, inner_ctx);
	}
	/* a second call finds the owner bound to e (-EBUSY) and quiesced by nvdriver's disarm: the new inner applies */
	e->owner = owner;
	e->inner = *inner;
	e->inner_ctx = inner_ctx;
	r = nv_rs_irq_bind(owner, &gv100_chain_ops, e);
	gv100_ev_log(e, "with nvdriver's interrupt service", r);
	mutex_unlock(&gv100_lock);
	return r;
}

/* debug (gv100_trace=1): nvdriver's V100 scheduling steps (integrate.py: preempt_group, runlist_submit, evict_ctx in
 * rmapi_engine.rs) */
static bool gv100_trace;
module_param(gv100_trace, bool, 0644);
void nv_rs_gv100_trace(u32 what, u32 a, u32 b, u32 c, u32 d);
void nv_rs_gv100_trace(u32 what, u32 a, u32 b, u32 c, u32 d)
{
	static const char *const name[] = { "?", "preempt", "runlist", "evict" };

	if (gv100_trace)
		pr_info("nvidia_rs: gv100 trace %s %08x %08x %08x %08x\n", name[what < ARRAY_SIZE(name) ? what : 0], a, b, c,
			d);
}

/* the counters, for the run logs, when they changed (rmapi_node.rs calls it at each RM API file close) */
void nv_rs_gv100_events_report(void);
void nv_rs_gv100_events_report(void)
{
	int i;

	for (i = 0; i < NV_RS_GA102_MAX; i++) {
		struct gv100_ev *e = &gv100_evs[i];

		if (!e->init || e->irqs == e->reported)
			continue;
		e->reported = e->irqs;
		{
			pr_debug("nvidia_rs: gv100 events: GPU %#x: %llu interrupts, seen GR0 %llu CE0..8 %llu %llu %llu %llu "
				"%llu %llu %llu %llu %llu, %llu posts, %llu busy retries, stuck bits %#llx; nvdriver's thread "
				"%llu, unhandled %llu, stall bits masked %#llx\n", e->gpu, e->irqs, e->seen[0], e->seen[1],
				e->seen[2], e->seen[3], e->seen[4], e->seen[5], e->seen[6], e->seen[7], e->seen[8], e->seen[9],
				e->posts, e->busy, e->stuck, e->woke, e->idle, e->stall_masked);
		}
	}
}

/* ---- RM objects in GSP-RM for nvdriver's routing (gsp_route.rs). Layouts: 580.178.04 g_rpc-structures.h
 * (rpc_gsp_rm_alloc_v03_00: 32-byte header; rpc_gsp_rm_control_v03_00: 40-byte header; rpc_free_v03_00). ---- */
int nv_rs_ga102_rm_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u32 cls, u8 *params,
			 u32 len, u32 *status);
int nv_rs_ga102_rm_control(struct nv_rs_pci *pci, u32 client, u32 object, u32 cmd, u8 *params, u32 len,
			   u32 *status);
int nv_rs_ga102_rm_free(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u32 *status);

int nv_rs_ga102_rm_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u32 cls, u8 *params,
			 u32 len, u32 *status)
{
	u32 tx_len = 32 + len, rx_len = 0, res = 0;
	u8 *b = kvzalloc(tx_len, GFP_KERNEL);
	int r;

	if (!b)
		return -ENOMEM;
	put_unaligned_le32(client, b + 0);
	put_unaligned_le32(parent, b + 4);
	put_unaligned_le32(object, b + 8);
	put_unaligned_le32(cls, b + 12);
	put_unaligned_le32(len, b + 20);
	if (len)
		memcpy(b + 32, params, len);
	r = nv_rs_ga102_rpc(pci, 103 /* GSP_RM_ALLOC */, b, tx_len, b, tx_len, &rx_len, &res);
	if (!r) {
		*status = res ? res : get_unaligned_le32(b + 16);
		if (len && rx_len >= 32 + len)
			memcpy(params, b + 32, len);
	}
	kvfree(b);
	return r;
}

int nv_rs_ga102_rm_control(struct nv_rs_pci *pci, u32 client, u32 object, u32 cmd, u8 *params, u32 len,
			   u32 *status)
{
	u32 tx_len = 40 + len, rx_len = 0, res = 0;
	u8 *b = kvzalloc(tx_len, GFP_KERNEL);
	int r;

	if (!b)
		return -ENOMEM;
	put_unaligned_le32(client, b + 0);
	put_unaligned_le32(object, b + 4);
	put_unaligned_le32(cmd, b + 8);
	put_unaligned_le32(len, b + 16);
	if (len)
		memcpy(b + 40, params, len);
	r = nv_rs_ga102_rpc(pci, 76 /* GSP_RM_CONTROL */, b, tx_len, b, tx_len, &rx_len, &res);
	if (!r) {
		*status = res ? res : get_unaligned_le32(b + 12);
		if (len && rx_len >= 40 + len && *status == 0)      /* on an error nvdriver answers from the original */
			memcpy(params, b + 40, len);
	}
	kvfree(b);
	return r;
}

int nv_rs_ga102_rm_free(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u32 *status)
{
	u32 b[4] = { client, parent, object, 0 }, rx_len = 0, res = 0;
	int r = nv_rs_ga102_rpc(pci, 10 /* FREE */, (u8 *)b, sizeof(b), (u8 *)b, sizeof(b), &rx_len, &res);

	if (!r)
		*status = res ? res : b[3];
	return r;
}

/* ---- kernel-side work for objects of a GA10x GPU (ga102_rm.c), called by gsp_route.rs ---- */
static struct ga102_rm *rm_of(struct nv_rs_pci *pci)
{
	struct nv_rs_ga102_slot *s;

	mutex_lock(&slots_lock);
	s = find_slot(pci);
	mutex_unlock(&slots_lock);
	return s ? &s->rm : NULL;
}


/* ---- channel groups, context shares, channels, GR objects of a GA10x GPU ----
 * What NVIDIA's kernel side does for these on a GSP client (open-gpu-kernel-modules 580: kernel_channel_group_api.c,
 * kernel_channel_group_gv100.c, kernel_ctxshare.c, kernel_channel.c, kernel_graphics_object.c), checked call by call
 * against the reference trace of the same CUDA program on this card. */
#define GA102_MAX_TSG	128
#define GA102_MAX_CHAN	512
#define GA102_CHID_MIN	8

static u64 ga102_ptimer(void __iomem *bar0);

#define GA102_MAX_VAS 64

struct ga102_tsg {
	u32 client, handle, engine;
	u32 mthd_size;
	struct page *mthd[2];		/* fault method buffers, one per runqueue (system memory) */
	u64 subctx;			/* bitmap of the 64 subcontext ids */
	bool ctx_promoted;
	u64 ctx_main, ctx_pm, ctx_patch;	/* GR context buffers (video memory), promoted once per TSG */
};

struct ga102_chan {
	u32 client, handle, tsg, chid, token;
	u64 inst, userd, err;			/* err: the error notifier (system memory), 0 = none */
};

static struct ga102_objs {
	struct nv_rs_pci *pci;
	struct ga102_tsg tsg[GA102_MAX_TSG];
	struct ga102_chan chan[GA102_MAX_CHAN];
	DECLARE_BITMAP(chids, 2048);
	struct ga102_vas {		/* VA spaces whose directories the kernel side made (ga102_rm_vas_server_pdes) */
		u32 client, handle;
		u64 pd[4];
	} vas[GA102_MAX_VAS];
} objs[NV_RS_GA102_MAX];

/* GR context buffers a channel group gets at its first GR object (PROMOTE_CTX: MAIN, PM, PATCH) */
static const u64 ga102_ctx_size[3] = { 0x196000, 0x11b00, 0x5000 };
static DEFINE_SPINLOCK(chan_lock);	/* channel entries vs the event / interrupt paths */

static struct ga102_objs *objs_find(struct nv_rs_pci *pci)
{
	int i;

	for (i = 0; pci && i < NV_RS_GA102_MAX; i++)
		if (objs[i].pci == pci)
			return &objs[i];
	return NULL;
}

static struct ga102_objs *objs_of(struct nv_rs_pci *pci)
{
	struct ga102_objs *o = objs_find(pci);
	int i;

	if (o || !pci)
		return o;
	for (i = 0; i < NV_RS_GA102_MAX; i++)
		if (!objs[i].pci) {
			memset(&objs[i], 0, sizeof(objs[i]));
			objs[i].pci = pci;
			return &objs[i];
		}
	return NULL;
}

/* FERMI_VASPACE_A the kernel side manages: page directories to GSP-RM's reserved range, then
 * NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES on the object */
int nv_rs_ga102_vas_kernel_side(struct nv_rs_pci *pci, u32 client, u32 object, u64 *root, u32 *status);
int nv_rs_ga102_vas_kernel_side(struct nv_rs_pci *pci, u32 client, u32 object, u64 *root, u32 *status)
{
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_of(pci);
	struct ga102_vas *v = NULL;
	u64 pd[4];
	u8 p[0xb8];
	int r, i;

	if (!rm || !o)
		return -ENODEV;
	for (i = 0; i < GA102_MAX_VAS && !v; i++)
		if (!o->vas[i].handle)
			v = &o->vas[i];
	if (!v)
		return -ENOSPC;
	r = ga102_rm_vas_server_pdes(rm, p, sizeof(p), pd);
	if (r)
		return r;
	*root = pd[0];
	r = nv_rs_ga102_rm_control(pci, client, object, 0x90f10106, p, sizeof(p), status);
	if (r || *status) {
		for (i = 0; i < 4; i++)
			ga102_rm_vram_free(rm, pd[i], 0x1000);
		return r;
	}
	v->client = client;
	v->handle = object;
	memcpy(v->pd, pd, sizeof(pd));
	return 0;
}

static struct ga102_tsg *tsg_find(struct ga102_objs *o, u32 client, u32 handle)
{
	int i;

	for (i = 0; i < GA102_MAX_TSG; i++)
		if (o->tsg[i].handle && o->tsg[i].client == client && o->tsg[i].handle == handle)
			return &o->tsg[i];
	return NULL;
}

static struct ga102_chan *chan_find(struct ga102_objs *o, u32 client, u32 handle)
{
	int i;

	for (i = 0; i < GA102_MAX_CHAN; i++)
		if (o->chan[i].handle && o->chan[i].client == client && o->chan[i].handle == handle)
			return &o->chan[i];
	return NULL;
}

/* The release of a channel / channel group / VA space follows GSP-RM's free of it (gsp_route.rs: the free RPC, then
 * the mirror goes), so its kernel-side video memory can be used again (NVIDIA's kernel side frees its memdescs
 * after the free RPC the same way). */
static struct ga102_rm *rm_of(struct nv_rs_pci *pci);

static void chan_release(struct ga102_objs *o, struct ga102_chan *c)
{
	struct ga102_rm *rm = rm_of(o->pci);
	unsigned long fl;
	u64 inst;

	spin_lock_irqsave(&chan_lock, fl);
	inst = c->inst;
	clear_bit(c->chid, o->chids);
	memset(c, 0, sizeof(*c));
	spin_unlock_irqrestore(&chan_lock, fl);
	if (rm)
		ga102_rm_vram_free(rm, inst, 0x1000);
}

static void tsg_release(struct ga102_objs *o, struct ga102_tsg *t)
{
	struct ga102_rm *rm = rm_of(o->pci);
	int i;

	for (i = 0; i < 2; i++)
		if (t->mthd[i])
			__free_pages(t->mthd[i], get_order(t->mthd_size));
	if (rm && t->ctx_promoted) {
		ga102_rm_vram_free(rm, t->ctx_main, ga102_ctx_size[0]);
		ga102_rm_vram_free(rm, t->ctx_pm, ga102_ctx_size[1]);
		ga102_rm_vram_free(rm, t->ctx_patch, ga102_ctx_size[2]);
	}
	memset(t, 0, sizeof(*t));
}

static void vas_release(struct ga102_objs *o, struct ga102_vas *v)
{
	struct ga102_rm *rm = rm_of(o->pci);
	int i;

	for (i = 0; rm && i < 4; i++)
		ga102_rm_vram_free(rm, v->pd[i], 0x1000);
	memset(v, 0, sizeof(*v));
}

/* KEPLER_CHANNEL_GROUP_A: NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE (0x20802a08) on GSP-RM's internal
 * subdevice, the alloc with the user's parameters, then the two method buffers (system memory, zeroed) through
 * NVA06C_CTRL_CMD_INTERNAL_PROMOTE_FAULT_METHOD_BUFFERS (0xa06c010a: methodBufferMemdesc[2] of { base, size,
 * alignment, addressSpace 1 = system, cpuCacheAttrib 0 }, bar2Addr[2] = 0, numValidEntries = 2; 0x58 bytes). */
int nv_rs_ga102_tsg_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *params, u32 len,
			  u32 *status);
int nv_rs_ga102_tsg_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *params, u32 len,
			  u32 *status)
{
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_of(pci);
	struct ga102_tsg *t = NULL;
	u8 p[0x58];
	u32 size = 0, st = 0;
	int i, r;

	if (!rm || !o)
		return -ENODEV;
	for (i = 0; i < GA102_MAX_TSG && !t; i++)
		if (!o->tsg[i].handle)
			t = &o->tsg[i];
	if (!t)
		return -ENOSPC;
	r = nv_rs_ga102_rm_control(pci, rm->h_client, rm->h_subdevice, 0x20802a08, (u8 *)&size, 4, &st);
	if (r || st || !size || size > 0x40000) {
		pr_debug("nvidia_rs: ga102 tsg: fault method buffer size %#x st %#x rc %d\n", size, st, r);
		*status = st ? st : 0x40;
		return r;
	}
	r = nv_rs_ga102_rm_alloc(pci, client, parent, object, 0xa06c, params, len, status);
	if (r || *status)
		return r;
	t->client = client;
	t->handle = object;
	t->engine = len >= 16 ? get_unaligned_le32(params + 12) : 0;
	t->mthd_size = size;
	memset(p, 0, sizeof(p));
	for (i = 0; i < 2; i++) {
		t->mthd[i] = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(size));
		if (!t->mthd[i]) {
			*status = 0x51;	/* NV_ERR_NO_MEMORY */
			goto undo;
		}
		put_unaligned_le64(page_to_phys(t->mthd[i]), p + 32 * i);
		put_unaligned_le64(size, p + 32 * i + 8);
		put_unaligned_le64(1, p + 32 * i + 16);
		put_unaligned_le32(1, p + 32 * i + 24);
	}
	put_unaligned_le32(2, p + 0x50);
	r = nv_rs_ga102_rm_control(pci, client, object, 0xa06c010a, p, sizeof(p), status);
	if (!r && !*status)
		return 0;
undo:
	nv_rs_ga102_rm_free(pci, client, parent, object, &st);
	tsg_release(o, t);
	if (r)
		*status = 0x40;
	return r;
}

/* FERMI_CONTEXT_SHARE_A: the kernel side picks the subcontext id (params: hVASpace, flags, subctxId): ASYNC (flags 1)
 * the highest free one, SYNC the lowest (kctxshareInitCommon), then the alloc goes to GSP-RM with it */
int nv_rs_ga102_ctxshare_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *params, u32 len,
			       u32 *status);
int nv_rs_ga102_ctxshare_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *params, u32 len,
			       u32 *status)
{
	struct ga102_objs *o = objs_of(pci);
	struct ga102_tsg *t = o ? tsg_find(o, client, parent) : NULL;
	int id;

	if (!t || len < 12)
		return -EINVAL;
	if (get_unaligned_le32(params + 4) & 1) {
		for (id = 63; id >= 0 && (t->subctx & BIT_ULL(id)); id--)
			;
	} else {
		for (id = 0; id < 64 && (t->subctx & BIT_ULL(id)); id++)
			;
	}
	if (id < 0 || id > 63) {
		*status = 0x1a;	/* NV_ERR_INSUFFICIENT_RESOURCES */
		return 0;
	}
	put_unaligned_le32(id, params + 8);
	return nv_rs_ga102_rm_alloc(pci, client, parent, object, 0x9067, params, len, status);
}

/* AMPERE_CHANNEL_GPFIFO_A (NV_CHANNEL_ALLOC_PARAMS, 0x170 bytes; offsets by rm_offsets.c): the user's part up to
 * hObjectEccError (0x90) as given; the ChID ours, pinned through flags USERD_INDEX_PAGE_FIXED (21) with page (20:12)
 * = ChID / 8 and index (10:8) = ChID % 8; instance block 4 KiB in video memory with RAMFC its first 0x200 bytes;
 * USERD and the error notifier as physical addresses (from nvdriver's memory objects); the TSG's method buffer of the
 * channel's runqueue (flags 4:4); internalFlags PRIVILEGE (1:0) ADMIN or USER, ERROR_NOTIFIER_TYPE (3:2) MEMORY 3 or
 * NONE 1, ECC_ERROR_NOTIFIER_TYPE (5:4) NONE 1; ProcessID. */
int nv_rs_ga102_channel_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *user, u32 len,
			      u64 userd_pa, u64 err_pa, u32 *chid_out, u32 *status);
int nv_rs_ga102_channel_alloc(struct nv_rs_pci *pci, u32 client, u32 parent, u32 object, u8 *user, u32 len,
			      u64 userd_pa, u64 err_pa, u32 *chid_out, u32 *status)
{
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_of(pci);
	struct ga102_tsg *t = o ? tsg_find(o, client, parent) : NULL;
	struct ga102_chan *c = NULL;
	u8 *p;
	u32 flags, chid, rq;
	u64 inst;
	int i, r;

	if (!rm || !t)
		return -EINVAL;	/* a channel without a channel group: not yet */
	for (i = 0; i < GA102_MAX_CHAN && !c; i++)
		if (!o->chan[i].handle)
			c = &o->chan[i];
	chid = find_next_zero_bit(o->chids, 2048, GA102_CHID_MIN);
	if (!c || chid >= 2048)
		return -ENOSPC;
	inst = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	if (!inst)
		return -ENOMEM;
	p = kzalloc(0x170, GFP_KERNEL);
	if (!p) {
		ga102_rm_vram_free(rm, inst, 0x1000);
		return -ENOMEM;
	}
	memcpy(p, user, min_t(u32, len, 0x90));
	flags = get_unaligned_le32(p + 0x14);
	rq = (flags >> 4) & 1;
	flags &= ~(GENMASK(21, 12) | GENMASK(11, 8));
	flags |= BIT(21) | (chid / 8) << 12 | (chid % 8) << 8;
	if (capable(CAP_SYS_ADMIN))
		flags |= BIT(5);	/* PRIVILEGED_CHANNEL, as the reference's kernel side set for a root process */
	put_unaligned_le32(flags, p + 0x14);
	put_unaligned_le32(0, p + 0x84);					/* cid */
#define MEMDESC(off, base, size, aperture, cache) do { put_unaligned_le64(base, p + (off)); \
	put_unaligned_le64(size, p + (off) + 8); put_unaligned_le32(aperture, p + (off) + 16); \
	put_unaligned_le32(cache, p + (off) + 20); } while (0)
	MEMDESC(0x90, inst, 0x1000, 2, 1);					/* instanceMem */
	MEMDESC(0xa8, userd_pa, 0x200, 2, 1);					/* userdMem */
	MEMDESC(0xc0, inst, 0x200, 2, 1);					/* ramfcMem */
	MEMDESC(0xd8, page_to_phys(t->mthd[rq]), t->mthd_size, 1, 0);		/* mthdbufMem */
	if (err_pa)
		MEMDESC(0xf8, err_pa, 0x1000, 1, 0);				/* errorNotifierMem */
#undef MEMDESC
	put_unaligned_le32((capable(CAP_SYS_ADMIN) ? 1 : 0) | (err_pa ? 3 : 1) << 2 | 1 << 4, p + 0xf4);
	put_unaligned_le32(task_tgid_nr(current), p + 0x128);
	r = nv_rs_ga102_rm_alloc(pci, client, parent, object, 0xc56f, p, 0x170, status);
	pr_debug("nvidia_rs: ga102 channel %08x/%08x: chid %u inst %#llx userd %#llx err %#llx mthd %#llx flags %08x "
		"gpfifo %#llx x %u -> rc %d status %#x; RAMFC +0x48 %08x %08x +0x08 %08x %08x\n", client, object, chid, inst,
		userd_pa, err_pa, (u64)page_to_phys(t->mthd[rq]), flags, get_unaligned_le64(p + 0x08),
		get_unaligned_le32(p + 0x10), r, *status, ga102_rm_rd32(rm, inst + 0x48), ga102_rm_rd32(rm, inst + 0x4c),
		ga102_rm_rd32(rm, inst + 0x08), ga102_rm_rd32(rm, inst + 0x0c));
	if (!r && !*status) {
		u32 type = t->engine ? t->engine : 1;
		unsigned long fl;

		spin_lock_irqsave(&chan_lock, fl);
		c->client = client;
		c->handle = object;
		c->tsg = parent;
		c->chid = chid;
		c->inst = inst;
		c->userd = userd_pa;
		c->err = err_pa;
		c->token = (type < ARRAY_SIZE(rm->runlist) ? (u32)rm->runlist[type] << 16 : 0) | (chid & 0xfff);
		spin_unlock_irqrestore(&chan_lock, fl);
		set_bit(chid, o->chids);
		*chid_out = chid;
		if (len >= 0x88)
			put_unaligned_le32(chid, user + 0x84);	/* cid back to the caller */
	} else {
		ga102_rm_vram_free(rm, inst, 0x1000);
	}
	kfree(p);
	return r;
}

/* The golden context. Before any client's GR context, NVIDIA's kernel side makes one GR channel of its own during init
 * (the reference, call 11): an internal client with device, subdevice and a kernel-managed VA space, a channel under
 * the device (engine GR0, no subcontexts, privileged, internalFlags 0x16, hPhysChannelGroup naming its internal TSG),
 * PROMOTE_CTX of the main, patch, global and FECS / priv-access buffers at VAs it mapped itself, and a 3D object
 * (AMPERE_B 0xc797, no parameters); GSP-RM captures the golden context image there. Then all of it is freed. Without
 * it, the first client context GSP-RM builds faults (INJECTED_BUNDLE_ERROR through subcontext 0's empty PDB). */
#define GOLD_CLIENT	0xc1e0f001
#define GOLD_DEVICE	0xcaf00000
#define GOLD_SUBDEV	0xcaf00001
#define GOLD_GROUP	0xcaf00002
#define GOLD_VAS	0xbaba0042
#define GOLD_CHAN	0xbaba0045
#define GOLD_GR		0xbaba0046

static int ga102_golden(struct nv_rs_pci *pci)
{
	/* VAs as the reference's kernel side used: main, patch, bundle CB, pagepool, attribute CB, RTV, FECS event,
	 * priv access map (not mapped), unrestricted priv access map */
	static const u8 gid[9] = { 0, 2, 3, 4, 5, 6, 9, 10, 11 };
	static const u64 gva[9] = { 0x120020000, 0x1201b6000, 0x1201bb000, 0x120240000, 0x121000000, 0x120260000,
				    0x120010000, 0, 0x1201c0000 };
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_of(pci);
	u64 root = 0, main_pa, patch_pa, inst, userd, pa, sz, va;
	u32 st = 0, chid, size = 0, i, n;
	struct page *mthd = NULL;
	u8 *p;
	int r;

	if (!rm || !o)
		return -ENODEV;
	if (rm->golden_done)
		return 0;
	p = kzalloc(0x230, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	main_pa = ga102_rm_vram_alloc(rm, 0x196000, 0x1000);
	patch_pa = ga102_rm_vram_alloc(rm, 0x5000, 0x1000);
	inst = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	userd = ga102_rm_vram_alloc(rm, 0x1000, 0x1000);
	chid = find_next_zero_bit(o->chids, 2048, 1);
	r = nv_rs_ga102_rm_control(pci, rm->h_client, rm->h_subdevice, 0x20802a08, (u8 *)&size, 4, &st);
	if (!main_pa || !patch_pa || !inst || !userd || chid >= 8 || r || st || !size) {
		pr_err("nvidia_rs: ga102 golden: setup (chid %u, method buffer %#x, rc %d st %#x)\n", chid, size, r, st);
		r = -ENOMEM;
		goto out;
	}
	mthd = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(size));
	if (!mthd) {
		r = -ENOMEM;
		goto out;
	}
	/* client (NV0000_ALLOC_PARAMETERS: hClient, processID), device, subdevice, VA space */
	put_unaligned_le32(GOLD_CLIENT, p);
	put_unaligned_le32(0xffffffff, p + 4);
	r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, 0, GOLD_CLIENT, 0, p, 120, &st);
	if (r || st)
		goto fail;
	memset(p, 0, 0x230);
	r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, GOLD_CLIENT, GOLD_DEVICE, 0x80, p, 0x38, &st);
	if (!r && !st)
		r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, GOLD_DEVICE, GOLD_SUBDEV, 0x2080, p, 4, &st);
	if (!r && !st)
		r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, GOLD_DEVICE, GOLD_VAS, 0x90f1, p, 0x38, &st);
	if (!r && !st)
		r = nv_rs_ga102_vas_kernel_side(pci, GOLD_CLIENT, GOLD_VAS, &root, &st);
	if (r || st)
		goto fail;
	/* the buffers at their VAs, 4 KiB pages in the space's video-memory tables */
	for (i = 0; i < 9; i++) {
		if (!gva[i])
			continue;
		pa = gid[i] == 0 ? main_pa : gid[i] == 2 ? patch_pa : rm->gr_global_pa[gid[i]];
		sz = gid[i] == 0 ? 0x196000 : gid[i] == 2 ? 0x5000 : rm->gr_global_size[gid[i]];
		for (va = 0; va < sz && pa; va += 0x1000)
			if (ga102_rm_map4k(rm, root, gva[i] + va, pa + va, gid[i] == 9)) {
				r = -ENOMEM;
				goto fail;
			}
	}
	ga102_rm_tlb_invalidate(rm, 0);
	/* the channel (NV_CHANNEL_ALLOC_PARAMS as the reference's: GPFIFO none, 0x20 entries, flags PAGE_FIXED + ChID,
	 * PRIVILEGED; engine GR0) */
	memset(p, 0, 0x230);
	put_unaligned_le32(0x20, p + 0x10);
	put_unaligned_le32(BIT(21) | (chid / 8) << 12 | (chid % 8) << 8 | BIT(5), p + 0x14);
	put_unaligned_le32(GOLD_VAS, p + 0x1c);
	put_unaligned_le32(1, p + 0x80);
#define GMEM(off, base, size, ap, cache) do { put_unaligned_le64(base, p + (off)); \
	put_unaligned_le64(size, p + (off) + 8); put_unaligned_le32(ap, p + (off) + 16); \
	put_unaligned_le32(cache, p + (off) + 20); } while (0)
	GMEM(0x90, inst, 0x1000, 2, 1);
	GMEM(0xa8, userd, 0x200, 2, 1);
	GMEM(0xc0, inst, 0x200, 2, 1);
	GMEM(0xd8, page_to_phys(mthd), size, 1, 0);
#undef GMEM
	put_unaligned_le32(GOLD_GROUP, p + 0xf0);
	put_unaligned_le32(0x16, p + 0xf4);		/* PRIVILEGE KERNEL, notifiers NONE */
	put_unaligned_le32(task_tgid_nr(current), p + 0x128);
	r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, GOLD_DEVICE, GOLD_CHAN, 0xc56f, p, 0x170, &st);
	pr_info("nvidia_rs: ga102 golden: channel chid %u inst %#llx root %#llx -> rc %d status %#x\n", chid, inst, root,
		r, st);
	if (r || st)
		goto fail;
	/* PROMOTE_CTX on the subdevice: hChanClient, hObject = the channel; entries with VAs */
	memset(p, 0, 0x230);
	put_unaligned_le32(1, p + 0x00);
	put_unaligned_le32(GOLD_CLIENT, p + 0x0c);
	put_unaligned_le32(GOLD_CHAN, p + 0x10);
	for (i = 0, n = 0; i < 9; i++) {
		u8 *e = p + 0x30 + 0x20 * n;
		bool init = gid[i] == 0 || gid[i] == 2 || gid[i] == 9 || gid[i] == 10 || gid[i] == 11;

		pa = gid[i] == 0 ? main_pa : gid[i] == 2 ? patch_pa : rm->gr_global_pa[gid[i]];
		if (!pa)
			continue;
		sz = gid[i] == 0 ? 0x196000 : gid[i] == 2 ? 0x5000 : rm->gr_global_size[gid[i]];
		if (init) {
			put_unaligned_le64(pa, e);
			put_unaligned_le64(sz, e + 0x10);
			put_unaligned_le32(gid[i] == 9 ? 5 : 4, e + 0x18);
			e[0x1e] = 1;
		}
		put_unaligned_le64(gva[i], e + 0x08);
		put_unaligned_le16(gid[i], e + 0x1c);
		e[0x1f] = gva[i] ? 0 : 1;
		n++;
	}
	put_unaligned_le32(n, p + 0x28);
	r = nv_rs_ga102_rm_control(pci, GOLD_CLIENT, GOLD_SUBDEV, 0x2080012b, p, 0x230, &st);
	pr_info("nvidia_rs: ga102 golden: promote %u buffers -> rc %d status %#x\n", n, r, st);
	if (r || st)
		goto fail;
	/* the 3D object: GSP-RM captures the golden context */
	r = nv_rs_ga102_rm_alloc(pci, GOLD_CLIENT, GOLD_CHAN, GOLD_GR, 0xc797, p, 0, &st);
	pr_info("nvidia_rs: ga102 golden: AMPERE_B -> rc %d status %#x\n", r, st);
	if (!r && !st) {
		rm->golden_done = true;
		rm->gr_global_init = true;
	}
fail:
	{
		u32 st2;

		nv_rs_ga102_rm_free(pci, GOLD_CLIENT, 0, GOLD_CLIENT, &st2);	/* the client and all below it */
	}
	if (!r && st)
		r = -EIO;
out:
	if (mthd)
		__free_pages(mthd, get_order(size));
	kfree(p);
	return r;
}

/* the GR context buffers of a TSG, allocated by the kernel side and promoted with bInitialize + bNonmapped (GSP-RM maps
 * them) before the TSG's first compute object: NV2080_CTRL_CMD_GPU_PROMOTE_CTX (0x2080012b) on the client's subdevice.
 * Sizes as NVIDIA's kernel side used on this card (GSP-RM 580.178.04): main 0x196000, PM 0x11b00, patch 0x5000. */
int nv_rs_ga102_gr_object_alloc(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 parent, u32 object, u32 cls,
				u8 *params, u32 len, u32 *status);
int nv_rs_ga102_gr_object_alloc(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 parent, u32 object, u32 cls,
				u8 *params, u32 len, u32 *status)
{
	const u64 *size = ga102_ctx_size;
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_of(pci);
	struct ga102_chan *c = o ? chan_find(o, client, parent) : NULL;
	struct ga102_tsg *t = c ? tsg_find(o, client, c->tsg) : NULL;
	u64 pa[3];
	u8 *p;
	int i, r;
	u32 n;

	if (!rm || !t)
		return -EINVAL;
	if (!rm->golden_done) {
		r = ga102_golden(pci);
		if (r)
			pr_err("nvidia_rs: ga102 golden context: %d\n", r);
	}
	if (!t->ctx_promoted) {
		for (i = 0; i < 3; i++) {
			pa[i] = ga102_rm_vram_alloc(rm, size[i], 0x1000);
			if (!pa[i]) {
				while (i--)
					ga102_rm_vram_free(rm, pa[i], size[i]);
				return -ENOMEM;
			}
		}
		p = kzalloc(0x230, GFP_KERNEL);
		if (!p) {
			for (i = 0; i < 3; i++)
				ga102_rm_vram_free(rm, pa[i], size[i]);
			return -ENOMEM;
		}
		put_unaligned_le32(1, p + 0x00);		/* engineType GR0 */
		put_unaligned_le32(client, p + 0x0c);		/* hChanClient */
		put_unaligned_le32(parent, p + 0x10);		/* hObject: the channel */
		n = 3;
		if (!rm->gr_global_init) {
			/* the GPU's first: GSP-RM initializes the FECS event buffer and the two priv access maps
			 * (NVIDIA's kernel side does it on its own first GR channel during init) */
			static const u16 gid[3] = { 9, 10, 11 };

			for (i = 0; i < 3; i++) {
				u8 *e = p + 0x30 + 0x20 * n;

				if (!rm->gr_global_pa[gid[i]])
					continue;
				put_unaligned_le64(rm->gr_global_pa[gid[i]], e);
				put_unaligned_le64(rm->gr_global_size[gid[i]], e + 0x10);
				put_unaligned_le32(gid[i] == 9 ? 5 : 4, e + 0x18);
				put_unaligned_le16(gid[i], e + 0x1c);
				e[0x1e] = 1;
				e[0x1f] = 1;
				n++;
			}
		}
		put_unaligned_le32(n, p + 0x28);
		for (i = 0; i < 3; i++) {
			u8 *e = p + 0x30 + 0x20 * i;

			put_unaligned_le64(pa[i], e);
			put_unaligned_le64(size[i], e + 0x10);
			put_unaligned_le32(4, e + 0x18);	/* physAttr as NVIDIA's kernel side sent it */
			put_unaligned_le16(i, e + 0x1c);	/* MAIN, PM, PATCH */
			e[0x1e] = 1;				/* bInitialize */
			e[0x1f] = 1;				/* bNonmapped */
		}
		r = nv_rs_ga102_rm_control(pci, client, subdevice, 0x2080012b, p, 0x230, status);
		pr_debug("nvidia_rs: ga102 promote ctx %08x/%08x: main %#llx pm %#llx patch %#llx (%u entries) -> rc %d "
			"status %#x\n", client, parent, pa[0], pa[1], pa[2], n, r, *status);
		kfree(p);
		if (r || *status) {
			for (i = 0; i < 3; i++)
				ga102_rm_vram_free(rm, pa[i], size[i]);
			return r;
		}
		rm->gr_global_init = true;
		t->ctx_promoted = true;
		t->ctx_main = pa[0];
		t->ctx_pm = pa[1];
		t->ctx_patch = pa[2];
	}
	return nv_rs_ga102_rm_alloc(pci, client, parent, object, cls, params, len, status);
}

/* NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: NV_CTRL_VF_DOORBELL RUNLIST_ID (22:16) | VECTOR (11:0) = ChID
 * (kfifoGenerateWorkSubmitTokenHal_GA100); runlist from GSP-RM's device info, or -1 when unknown */
int nv_rs_ga102_channel_chid(struct nv_rs_pci *pci, u32 client, u32 object, u32 *chid);
int nv_rs_ga102_channel_chid(struct nv_rs_pci *pci, u32 client, u32 object, u32 *chid)
{
	struct ga102_objs *o = objs_of(pci);
	struct ga102_chan *c = o ? chan_find(o, client, object) : NULL;

	if (!c)
		return -ENOENT;
	*chid = c->chid;
	return 0;
}

int nv_rs_ga102_work_submit_token(struct nv_rs_pci *pci, u32 client, u32 object, u32 *token);
int nv_rs_ga102_work_submit_token(struct nv_rs_pci *pci, u32 client, u32 object, u32 *token)
{
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_find(pci);
	struct ga102_chan *c = o ? chan_find(o, client, object) : NULL;
	struct ga102_tsg *t = c ? tsg_find(o, client, c->tsg) : NULL;
	u32 type;

	if (!rm || !t)
		return -ENOENT;
	type = t->engine ? t->engine : 1;	/* the group's engine; 0 = GR0 */
	if (type >= ARRAY_SIZE(rm->runlist) || !rm->runlist_valid[type])
		return -ENODEV;
	*token = (u32)rm->runlist[type] << 16 | (c->chid & 0xfff);
	/* kchannelNotifyWorkSubmitToken: the token also goes into the channel's error notifier, NvNotification slot
	 * NV_CHANNELGPFIFO_NOTIFICATION_TYPE_WORK_SUBMIT_TOKEN (1): timeStamp (PTIMER ns), info32 = token, info16 = 0,
	 * status = IN_PROGRESS | 0x7fff (0xffff), the status written last. libcuda reads the token there and rings the
	 * doorbell only once it has it (without this it never rang under nvidia_rs). */
	if (c->err) {
		u8 *n = (u8 *)phys_to_virt(c->err) + 16;
		u64 ns = ga102_ptimer(rm->bar0);

		WRITE_ONCE(*(u32 *)(n + 0), lower_32_bits(ns));
		WRITE_ONCE(*(u32 *)(n + 4), upper_32_bits(ns));
		WRITE_ONCE(*(u32 *)(n + 8), *token);
		WRITE_ONCE(*(u16 *)(n + 12), 0);
		wmb();
		WRITE_ONCE(*(u16 *)(n + 14), 0xffff);
		wmb();
	}
	return 0;
}

/* the GPU's UUID as GSP-RM reports it (nvdriver's UVM node finds GPUs by UUID) */
/* UVM stops a channel before it unmaps the channel's context buffers (uvm_va_space_destroy -> remove_gpu_va_space:
 * stop every channel, then detach and unmap). NVIDIA's UVM (nvGpuOpsStopChannel) sends
 * NVA06F_CTRL_CMD_STOP_CHANNEL (0xa06f0112, bImmediate = 1) on the channel, then for a GR channel
 * NV2080_CTRL_CMD_GPU_EVICT_CTX (0x2080012c: engineType GR0, hClient, ChID 0, hChanClient, hObject; 20 bytes) on its
 * session's subdevice, so the engine saves the context while the buffers are still mapped and holds none of it after.
 * Without that (nvdriver's stop only knows its own channels) the save came after the unmap: an MMU fault on the main
 * context buffer and RC (type 44, GR fault during ctxsw) at every process exit. nvdriver's UVM has no client of its own
 * in GSP-RM, so the eviction goes on the channel's client and subdevice. */
int nv_rs_ga102_stop_channel(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 handle);
int nv_rs_ga102_stop_channel(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 handle)
{
	struct ga102_objs *o = objs_find(pci);
	struct ga102_chan *c = o ? chan_find(o, client, handle) : NULL;
	struct ga102_tsg *t = c ? tsg_find(o, client, c->tsg) : NULL;
	u32 st = 0, st2 = 0, type;
	u8 p[20];
	int r, r2 = 0;

	if (!c)
		return -ENOENT;
	memset(p, 0, sizeof(p));
	p[0] = 1;
	r = nv_rs_ga102_rm_control(pci, client, handle, 0xa06f0112, p, 1, &st);
	type = t && t->engine ? t->engine : 1;
	if (type == 1 && subdevice) {
		memset(p, 0, sizeof(p));
		put_unaligned_le32(1, p + 0);
		put_unaligned_le32(client, p + 4);
		put_unaligned_le32(client, p + 12);
		put_unaligned_le32(handle, p + 16);
		r2 = nv_rs_ga102_rm_control(pci, client, subdevice, 0x2080012c, p, sizeof(p), &st2);
	}
	pr_debug("nvidia_rs: ga102 stop channel %08x/%08x chid %u engine %#x: STOP_CHANNEL rc %d status %#x, EVICT_CTX "
		"%s rc %d status %#x\n", client, handle, c->chid, type, r, st, type == 1 && subdevice ? "sent" : "-", r2,
		st2);
	return r ? r : (int)st;
}

int nv_rs_ga102_uuid(struct nv_rs_pci *pci, u8 *uuid);
int nv_rs_ga102_uuid(struct nv_rs_pci *pci, u8 *uuid)
{
	struct ga102_rm *rm = rm_of(pci);

	if (!rm || !rm->uuid_valid)
		return -ENOENT;
	memcpy(uuid, rm->uuid, 16);
	return 0;
}

/* UVM_REGISTER_CHANNEL on a GA10x channel: runlist, TSG, and the context buffers UVM maps into the VA space, by
 * PROMOTE_CTX buffer id (as NVIDIA's UVM bound them on this card: MAIN 0, PM 1, PATCH 2 of the TSG; BUNDLE_CB 3,
 * PAGEPOOL 4, ATTRIBUTE_CB 5, RTV_CB 6, FECS_EVENT 9 (system memory: bit 63 of the address), PRIV_ACCESS_MAP 10,
 * UNRESTRICTED_PRIV_ACCESS_MAP 11 of the GPU) */
int nv_rs_ga102_channel_info(struct nv_rs_pci *pci, u32 client, u32 handle, u32 *runlist, u32 *tsg_id, u32 *ids,
			     u64 *pa, u64 *size, u32 *n);
int nv_rs_ga102_channel_info(struct nv_rs_pci *pci, u32 client, u32 handle, u32 *runlist, u32 *tsg_id, u32 *ids,
			     u64 *pa, u64 *size, u32 *n)
{
	static const u8 gid[7] = { 3, 4, 5, 6, 9, 10, 11 };
	struct ga102_rm *rm = rm_of(pci);
	struct ga102_objs *o = objs_find(pci);
	struct ga102_chan *c = o ? chan_find(o, client, handle) : NULL;
	struct ga102_tsg *t = c ? tsg_find(o, client, c->tsg) : NULL;
	u32 type, k = 0, i;

	if (!rm || !t)
		return -ENOENT;
	type = t->engine ? t->engine : 1;
	*runlist = type < ARRAY_SIZE(rm->runlist) ? rm->runlist[type] : 0;
	*tsg_id = t - o->tsg;
	if (t->ctx_promoted) {
		ids[k] = 0; pa[k] = t->ctx_main; size[k++] = 0x196000;
		ids[k] = 1; pa[k] = t->ctx_pm; size[k++] = ALIGN(0x11b00, 0x1000);
		ids[k] = 2; pa[k] = t->ctx_patch; size[k++] = 0x5000;
		for (i = 0; i < ARRAY_SIZE(gid); i++) {
			if (!rm->gr_global_pa[gid[i]])
				continue;
			ids[k] = gid[i];
			pa[k] = rm->gr_global_pa[gid[i]] | (gid[i] == 9 ? BIT_ULL(63) : 0);
			size[k++] = rm->gr_global_size[gid[i]];
		}
	}
	*n = k;
	return 0;
}

/* the binding: PROMOTE_CTX with each buffer's GPU VA (bInitialize 0, bNonmapped 0), on the client's subdevice, as
 * NVIDIA's UVM BindChannelResources did (hChanClient = the channel's client, hObject = the channel) */
int nv_rs_ga102_bind_channel(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 handle, const u32 *ids,
			     const u64 *vas, u32 n, u32 *status);
int nv_rs_ga102_bind_channel(struct nv_rs_pci *pci, u32 client, u32 subdevice, u32 handle, const u32 *ids,
			     const u64 *vas, u32 n, u32 *status)
{
	u8 *p;
	u32 i;
	int r;

	if (n > 16)
		return -EINVAL;
	p = kzalloc(0x230, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	put_unaligned_le32(1, p + 0x00);
	put_unaligned_le32(client, p + 0x0c);
	put_unaligned_le32(handle, p + 0x10);
	put_unaligned_le32(n, p + 0x28);
	for (i = 0; i < n; i++) {
		put_unaligned_le64(vas[i], p + 0x30 + 0x20 * i + 0x08);
		put_unaligned_le16(ids[i], p + 0x30 + 0x20 * i + 0x1c);
	}
	r = nv_rs_ga102_rm_control(pci, client, subdevice, 0x2080012b, p, 0x230, status);
	pr_debug("nvidia_rs: ga102 bind channel %08x/%08x: %u buffers (main at %#llx) -> rc %d status %#x\n", client,
		handle, n, n ? vas[0] : 0, r, *status);
	kfree(p);
	return r;
}

/* Controls whose answer NVIDIA's kernel side shapes itself from GSP-RM's data (the reference's outputs on this card):
 * - NV2080_CTRL_CMD_GPU_GET_ENGINES_V2 (0x20800170: engineCount, engineList[]): only the engines the kernel side
 *   exposes (GspStaticConfigInfo.engineCaps; the reference lists 9: no COPY4, no SEC2);
 * - NV2080_CTRL_CMD_CE_GET_ALL_CAPS (0x20802a0a: capsTbl[64][2], present u64 at 0x80): the exposed CEs present, the
 *   first two non-GR CEs given SYSMEM_READ and SYSMEM_WRITE (the reference: CE2 0x03e6, CE3 0x03ea, present 0xf). */
int nv_rs_ga102_kernel_view(struct nv_rs_pci *pci, u32 cmd, u8 *p, u32 len);
int nv_rs_ga102_kernel_view(struct nv_rs_pci *pci, u32 cmd, u8 *p, u32 len)
{
	struct ga102_rm *rm = rm_of(pci);
	u32 n, k = 0, i;

	if (!rm || !rm->engine_caps[0])
		return -ENODEV;
	if (cmd == 0x20800170 && len >= 4) {
		n = min_t(u32, get_unaligned_le32(p), (len - 4) / 4);
		for (i = 0; i < n; i++) {
			u32 t = get_unaligned_le32(p + 4 + 4 * i);

			if (ga102_rm_engine_exposed(rm, t))
				put_unaligned_le32(t, p + 4 + 4 * k++);
		}
		for (i = k; i < n; i++)
			put_unaligned_le32(0, p + 4 + 4 * i);
		put_unaligned_le32(k, p);
		return 0;
	}
	if (cmd == 0x20802a0a && len >= 0x88) {
		u64 present = 0;
		int rd = -1, wr = -1;

		for (i = 0; i < 64; i++) {
			if (i >= 10 || !ga102_rm_engine_exposed(rm, 9 + i)) {
				p[2 * i] = 0;
				p[2 * i + 1] = 0;
				continue;
			}
			if (!p[2 * i] && !p[2 * i + 1])
				continue;
			present |= BIT_ULL(i);
			if (!(p[2 * i] & 0x01)) {	/* not a GRCE */
				if (rd < 0)
					rd = i;
				else if (wr < 0)
					wr = i;
			}
		}
		if (rd >= 0)
			p[2 * rd] |= 0x04;	/* SYSMEM_READ */
		if (wr >= 0)
			p[2 * wr] |= 0x08;	/* SYSMEM_WRITE */
		put_unaligned_le64(present, p + 0x80);
		return 0;
	}
	return -EINVAL;
}

/* P2P to a GA10x GPU's video memory: its BAR1 bus base (VRAM is 1:1 there) and how much of VRAM the window covers */
int nv_rs_ga102_bar1(struct nv_rs_pci *pci, u64 *phys, u64 *mapped);
int nv_rs_ga102_bar1(struct nv_rs_pci *pci, u64 *phys, u64 *mapped)
{
	struct ga102_rm *rm = rm_of(pci);

	if (!rm || !rm->bar1_mapped)
		return -ENODEV;
	*phys = rm->bar1_phys;
	*mapped = rm->bar1_mapped;
	return 0;
}

/* an object of a GA10x GPU went away in GSP-RM: drop our kernel-side state (instance blocks and context buffers stay
 * in the bump allocator for now) */
void nv_rs_ga102_obj_free(struct nv_rs_pci *pci, u32 client, u32 object);
void nv_rs_ga102_obj_free(struct nv_rs_pci *pci, u32 client, u32 object)
{
	struct ga102_objs *o = objs_find(pci);
	struct ga102_tsg *t;
	struct ga102_chan *c;
	int i;

	if (!o)
		return;
	c = chan_find(o, client, object);
	if (c)
		chan_release(o, c);
	t = tsg_find(o, client, object);
	if (t)
		tsg_release(o, t);
	for (i = 0; i < GA102_MAX_VAS; i++)
		if (o->vas[i].handle == object && o->vas[i].client == client)
			vas_release(o, &o->vas[i]);
}

void nv_rs_ga102_client_free(struct nv_rs_pci *pci, u32 client);
void nv_rs_ga102_client_free(struct nv_rs_pci *pci, u32 client)
{
	struct ga102_objs *o = objs_find(pci);
	int i;

	if (!o)
		return;
	for (i = 0; i < GA102_MAX_CHAN; i++)
		if (o->chan[i].handle && o->chan[i].client == client)
			chan_release(o, &o->chan[i]);
	for (i = 0; i < GA102_MAX_TSG; i++)
		if (o->tsg[i].handle && o->tsg[i].client == client)
			tsg_release(o, &o->tsg[i]);
	for (i = 0; i < GA102_MAX_VAS; i++)
		if (o->vas[i].handle && o->vas[i].client == client)
			vas_release(o, &o->vas[i]);
	{
		struct ga102_rm *rm = rm_of(pci);

		if (rm)
			pr_debug("nvidia_rs: ga102 client %08x freed: kernel-side video memory %llu KiB in use (peak %llu "
				"KiB of %llu)\n", client, rm->int_used >> 10, rm->int_peak >> 10,
				(u64)GA102_RM_INTERNAL_SIZE >> 10);
	}
}

/* the GPU's GSP-RM session ends: all kernel-side object state goes */
static void objs_release(struct nv_rs_pci *pci)
{
	struct ga102_objs *o = objs_find(pci);
	int i;

	if (!o)
		return;
	for (i = 0; i < GA102_MAX_CHAN; i++)
		if (o->chan[i].handle)
			chan_release(o, &o->chan[i]);
	for (i = 0; i < GA102_MAX_TSG; i++)
		if (o->tsg[i].handle)
			tsg_release(o, &o->tsg[i]);
	memset(o, 0, sizeof(*o));
}

/* ---- for UVM on a GA10x GPU: page tables UVM owns live in video memory we hand out and write
 * through the BAR0 window; GSP-RM learns a VA space's root through NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY
 * (0x00801813, on the device: physAddress u64, numEntries, flags (APERTURE 1:0 0 = video memory, ALL_CHANNELS 3),
 * hVASpace, chId, subDeviceId (instance + 1), pasid; 0x20 bytes; the reference: root 0x06201000, 4 entries, flags 8,
 * subDeviceId 1, pasid 0xffffffff) and forgets it through UNSET_PAGE_DIRECTORY (0x00801814: hVASpace, subDeviceId). */
int nv_rs_ga102_set_page_directory(struct nv_rs_pci *pci, u32 client, u32 device, u32 vas, u64 root, u32 entries,
				   u32 sysmem, u32 *status);
int nv_rs_ga102_set_page_directory(struct nv_rs_pci *pci, u32 client, u32 device, u32 vas, u64 root, u32 entries,
				   u32 sysmem, u32 *status)
{
	u8 p[0x20];

	memset(p, 0, sizeof(p));
	put_unaligned_le64(root, p);
	put_unaligned_le32(entries, p + 0x08);
	put_unaligned_le32(BIT(3) | (sysmem ? 1 : 0), p + 0x0c);	/* ALL_CHANNELS, aperture coherent sysmem */
	put_unaligned_le32(vas, p + 0x10);
	put_unaligned_le32(1, p + 0x18);
	put_unaligned_le32(0xffffffff, p + 0x1c);
	return nv_rs_ga102_rm_control(pci, client, device, 0x00801813, p, sizeof(p), status);
}

int nv_rs_ga102_unset_page_directory(struct nv_rs_pci *pci, u32 client, u32 device, u32 vas, u32 *status);
int nv_rs_ga102_unset_page_directory(struct nv_rs_pci *pci, u32 client, u32 device, u32 vas, u32 *status)
{
	u32 p[2] = { vas, 1 };

	return nv_rs_ga102_rm_control(pci, client, device, 0x00801814, (u8 *)p, sizeof(p), status);
}

u64 nv_rs_ga102_vram_alloc(struct nv_rs_pci *pci, u64 size, u64 align);
u64 nv_rs_ga102_vram_alloc(struct nv_rs_pci *pci, u64 size, u64 align)
{
	struct ga102_rm *rm = rm_of(pci);

	return rm ? ga102_rm_vram_alloc(rm, size, align) : 0;
}

void nv_rs_ga102_vram_wr64(struct nv_rs_pci *pci, u64 pa, u64 v);
void nv_rs_ga102_vram_wr64(struct nv_rs_pci *pci, u64 pa, u64 v)
{
	struct ga102_rm *rm = rm_of(pci);

	if (rm)
		ga102_rm_wr64(rm, pa, v);
}

u64 nv_rs_ga102_vram_rd64(struct nv_rs_pci *pci, u64 pa);
u64 nv_rs_ga102_vram_rd64(struct nv_rs_pci *pci, u64 pa)
{
	struct ga102_rm *rm = rm_of(pci);

	return rm ? (u64)ga102_rm_rd32(rm, pa + 4) << 32 | ga102_rm_rd32(rm, pa) : 0;
}

int nv_rs_ga102_tlb_invalidate(struct nv_rs_pci *pci, u64 pdb);
int nv_rs_ga102_tlb_invalidate(struct nv_rs_pci *pci, u64 pdb)
{
	struct ga102_rm *rm = rm_of(pci);

	return rm ? ga102_rm_tlb_invalidate(rm, pdb) : -ENODEV;
}

static bool gsp_route_trace;
module_param(gsp_route_trace, bool, 0644);
MODULE_PARM_DESC(gsp_route_trace, "Log GA10x GSP-RM routing (controls, mirrored allocs and frees) (default: 0)");

void nv_rs_gsp_route_log(u32 kind, u32 a, u32 b, u32 c, u32 d);
void nv_rs_gsp_route_log(u32 kind, u32 a, u32 b, u32 c, u32 d)
{
	static const char *const what[] = { "?", "ctrl->gsp", "ctrl->native", "alloc", "free", "error", "ctrl->kernel",
					    "video-region", "kernel-side", "rpc" };

	if (!gsp_route_trace && kind != 5)
		return;
	pr_info("nvidia_rs: gsp-route %s %08x %08x %08x status %08x\n", what[kind < ARRAY_SIZE(what) ? kind : 0], a, b, c, d);
}

/* NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO for the CPU clock sources, as NVIDIA's kernel-side RM
 * (subdevice_ctrl_timer_kernel.c, 580.178.04): GSP-RM cannot read the CPU's clocks. Params (264 B): cpuClkId u8,
 * sampleCount u8, samples[16] {u64 cpuTime, u64 gpuTime} at +8. Returns -EAGAIN when GSP-RM should answer
 * (processor = GSP). */
int nv_rs_ga102_time_correlation(struct nv_rs_pci *pci, u8 *p, u32 len, u32 *status);

static u64 ga102_ptimer(void __iomem *bar0)
{
	u32 hi, lo, hi2;

	do {
		hi = ioread32(bar0 + 0x9410);
		lo = ioread32(bar0 + 0x9400);
		hi2 = ioread32(bar0 + 0x9410);
	} while (hi != hi2);
	return ((u64)hi << 32) | lo;
}

int nv_rs_ga102_time_correlation(struct nv_rs_pci *pci, u8 *p, u32 len, u32 *status)
{
	void __iomem *bar0 = nv_rs_pci_bar0_iomem(pci);
	u8 id, n, i;

	if (!bar0 || len < 264)
		return -EINVAL;
	id = p[0];
	n = p[1];
	if ((id >> 4) == 1)
		return -EAGAIN;                 /* the GSP's own clock: GSP-RM answers */
	if ((id >> 4) != 0 || n > 16) {
		*status = 0x1f;                 /* NV_ERR_INVALID_ARGUMENT */
		return 0;
	}
	*status = 0;
	switch (id & 0xf) {
	case 1:                                 /* OSTIME: microseconds since the epoch */
		for (i = 0; i < n; i++) {
			struct timespec64 ts;

			ktime_get_real_ts64(&ts);
			put_unaligned_le64((u64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000, p + 8 + i * 16);
			put_unaligned_le64(ga102_ptimer(bar0), p + 8 + i * 16 + 8);
		}
		break;
	case 3: {                               /* PLATFORM_API: CLOCK_MONOTONIC_RAW ns, best of three */
		u64 cpu[4], best;
		u32 lo[3], hi_old, hi_new, k, pick = 0;

		hi_new = ioread32(bar0 + 0x9410);
		do {
			hi_old = hi_new;
			for (k = 0; k < 3; k++) {
				cpu[k] = ktime_get_raw_ns();
				lo[k] = ioread32(bar0 + 0x9400);
			}
			cpu[3] = ktime_get_raw_ns();
			hi_new = ioread32(bar0 + 0x9410);
		} while (hi_new != hi_old);
		best = cpu[1] - cpu[0];
		for (k = 0; k < 3; k++)
			if (cpu[k + 1] - cpu[k] < best) {
				best = cpu[k + 1] - cpu[k];
				pick = k;
			}
		put_unaligned_le64(((u64)hi_new << 32) | lo[pick], p + 8 + 8);
		put_unaligned_le64((cpu[pick] + cpu[pick + 1]) / 2, p + 8);
		break;
	}
	case 2:                                 /* TSC */
		for (i = 0; i < n; i++) {
			put_unaligned_le64(ga102_ptimer(bar0), p + 8 + i * 16 + 8);
			put_unaligned_le64(rdtsc_ordered(), p + 8 + i * 16);
		}
		break;
	default:
		*status = 0x56;                 /* NV_ERR_NOT_SUPPORTED */
		break;
	}
	return 0;
}

static bool rmapi_trace;
module_param(rmapi_trace, bool, 0644);
MODULE_PARM_DESC(rmapi_trace, "Log every RM escape with its class / command and status (default: 0)");
bool nv_rs_rmapi_trace_on(void);
bool nv_rs_rmapi_trace_on(void)
{
	return rmapi_trace;
}
