/* SPDX-License-Identifier: MIT */
/*
 * GA102 (Ampere) GSP-RM boot for nvdriver's nvidia_rs: FWSEC-FRTS from the VBIOS, Booter Load/Unload on SEC2,
 * the GSP RISC-V bootloader and GSP-RM 580.178.04, LibOS arguments, the command / status queues and the boot RPCs.
 *
 * Where it comes from:
 *  - the boot order, the falcon / HS-ucode loader, FWSEC and Booter handling, the radix3 page table, the LibOS
 *    arguments, the queue protocol and the CPU sequencer follow nouveau (Linux 7.0 drivers/gpu/drm/nouveau/nvkm/
 *    subdev/gsp/{fwsec,tu102,ga102}.c, rm/r535/{gsp,rpc}.c, rm/r570/gsp.c, nvkm/falcon/{fw,ga102,gm200,base}.c;
 *    MIT licence, Red Hat Inc. and NVIDIA), rewritten for this module;
 *  - the structure layouts are those of NVIDIA's open-gpu-kernel-modules at tag 580.178.04 (MIT): gsp_fw_wpr_meta.h,
 *    libos_init_args.h, gsp_init_args.h, msgq_priv.h, message_queue_priv.h, gsp_static_config.h, gpu_acpi_data.h,
 *    rmRiscvUcode.h, rmgspseq.h, rpc_global_enums.h, g_rpc-structures.h.
 */
#ifndef NV_RS_GA102_GSP_H
#define NV_RS_GA102_GSP_H

#include <linux/types.h>
#include <linux/scatterlist.h>

struct pci_dev;
struct firmware;

/* ---- NVIDIA 580.178.04 structures ---- */

typedef struct {
	u64 magic, revision;
	u64 sysmemAddrOfRadix3Elf, sizeOfRadix3Elf;
	u64 sysmemAddrOfBootloader, sizeOfBootloader;
	u64 bootloaderCodeOffset, bootloaderDataOffset, bootloaderManifestOffset;
	u64 sysmemAddrOfSignature, sizeOfSignature;
	u64 gspFwRsvdStart;
	u64 nonWprHeapOffset, nonWprHeapSize;
	u64 gspFwWprStart;
	u64 gspFwHeapOffset, gspFwHeapSize;
	u64 gspFwOffset;
	u64 bootBinOffset;
	u64 frtsOffset, frtsSize;
	u64 gspFwWprEnd;
	u64 fbSize;
	u64 vgaWorkspaceOffset, vgaWorkspaceSize;
	u64 bootCount;
	u64 partitionRpcAddr;
	u16 partitionRpcRequestOffset, partitionRpcReplyOffset;
	u32 elfCodeOffset, elfDataOffset, elfCodeSize, elfDataSize, lsUcodeVersion;
	u8 gspFwHeapVfPartitionCount;
	u8 flags;
	u8 padding[2];
	u32 pmuReservedSize;
	u64 verified;
} GspFwWprMeta580;
#define GSP_FW_WPR_META_MAGIC_580    0xdc3aae21371a60b3ULL
#define GSP_FW_WPR_META_REVISION_580 1

typedef struct {
	u64 id8, pa, size;
	u8 kind, loc;
} LibosMemoryRegionInitArgument580;
#define LIBOS_MEMORY_REGION_CONTIGUOUS 1
#define LIBOS_MEMORY_REGION_LOC_SYSMEM 1

typedef struct {
	struct {
		u64 sharedMemPhysAddr;
		u32 pageTableEntryCount;
		u64 cmdQueueOffset;   /* NvLength */
		u64 statQueueOffset;
	} messageQueueInitArguments;
	struct {
		u32 oldLevel, flags;
		u8 bInPMTransition;
	} srInitArguments;
	u32 gpuInstance;
	u8 bDmemStack;
	struct { u64 pa, size; } profilerArgs;
	struct { u64 pa, size; } sysmemHeapArgs;
} GSP_ARGUMENTS_CACHED_580;

typedef struct {
	u32 version, size, msgSize, msgCount, writePtr, flags, rxHdrOff, entryOff;
} msgqTxHeader580;
typedef struct { u32 readPtr; } msgqRxHeader580;

typedef struct {
	u32 version, bootloaderOffset, bootloaderSize, bootloaderParamOffset, bootloaderParamSize;
	u32 riscvElfOffset, riscvElfSize, appVersion, manifestOffset, manifestSize;
	u32 monitorDataOffset, monitorDataSize, monitorCodeOffset, monitorCodeSize, bIsMonitorEnabled;
	u32 swbromCodeOffset, swbromCodeSize, swbromDataOffset, swbromDataSize, fbReservedSize, bSignedAsCode;
} RM_RISCV_UCODE_DESC580;

/* GspSystemInfo and its nested types (gsp_static_config.h, gpu_acpi_data.h, g_chipset_nvoc.h) */
typedef struct { u16 deviceID, vendorID, subdeviceID, subvendorID; u8 revisionID; } BUSINFO580;
typedef struct { u32 status, acpiIdListLen, acpiIdList[16]; } DOD_METHOD_DATA580;
typedef struct { u32 status, jtCaps; u16 jtRevId; u8 bSBIOSCaps; } JT_METHOD_DATA580;
typedef struct { u32 acpiId, mode, status; } MUX_METHOD_DATA_ELEMENT580;
typedef struct {
	u32 tableLen;
	MUX_METHOD_DATA_ELEMENT580 acpiIdMuxModeTable[16], acpiIdMuxPartTable[16], acpiIdMuxStateTable[16];
} MUX_METHOD_DATA580;
typedef struct { u32 status, optimusCaps; } CAPS_METHOD_DATA580;
typedef struct {
	u8 bValid;
	DOD_METHOD_DATA580 dodMethodData;
	JT_METHOD_DATA580 jtMethodData;
	MUX_METHOD_DATA580 muxMethodData;
	CAPS_METHOD_DATA580 capsMethodData;
} ACPI_METHOD_DATA580;
typedef struct {
	u32 totalVFs, firstVFOffset;
	u64 FirstVFBar0Address, FirstVFBar1Address, FirstVFBar2Address;
	u8 b64bitBar0, b64bitBar1, b64bitBar2;
} GSP_VF_INFO580;
typedef struct {
	u64 gpuPhysAddr, gpuPhysFbAddr, gpuPhysInstAddr, gpuPhysIoAddr;
	u64 nvDomainBusDeviceFunc, simAccessBufPhysAddr, notifyOpSharedSurfacePhysAddr, pcieAtomicsOpMask;
	u64 consoleMemSize, maxUserVa;
	u32 pciConfigMirrorBase, pciConfigMirrorSize, PCIDeviceID, PCISubDeviceID, PCIRevisionID;
	u32 pcieAtomicsCplDeviceCapMask;
	u8 oorArch;
	u64 clPdbProperties;
	u32 Chipset;
	u8 bGpuBehindBridge, bFlrSupported, b64bBar0Supported, bMnocAvailable;
	u32 chipsetL1ssEnable;
	u8 bUpstreamL0sUnsupported, bUpstreamL1Unsupported, bUpstreamL1PorSupported, bUpstreamL1PorMobileOnly;
	u8 bSystemHasMux, upstreamAddressValid;
	BUSINFO580 FHBBusInfo;
	BUSINFO580 chipsetIDInfo;
	ACPI_METHOD_DATA580 acpiMethodData;
	u32 hypervisorType;
	u16 virtualConfigBits;
	u8 bIsPassthru;
	u64 sysTimerOffsetNs;
	GSP_VF_INFO580 gspVFInfo;
	u8 bIsPrimary, bIsUnixHdmiFrlComplianceEnabled, isGridBuild;
	struct { u32 linkCap; } pcieConfigReg;
	u32 gridBuildCsp;
	u8 bPreserveVideoMemoryAllocations, bTdrEventSupported, bFeatureStretchVblankCapable;
	u8 bEnableDynamicGranularityPageArrays, bClockBoostSupported;
	u64 hostPageSize;
	u8 bIsCmcBasedHws, bGspNocatEnabled, bS0ixSupport, bWindowChannelAlwaysMapped;
} GspSystemInfo580;

/* RPC function / event numbers (rpc_global_enums.h, 580.178.04) */
#define NV_VGPU_MSG_FUNCTION_FREE                    10
#define NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER  47
#define NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO     65
#define NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD     71
#define NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO     72
#define NV_VGPU_MSG_FUNCTION_SET_REGISTRY            73
#define NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL          76
#define NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC            103
#define NV_VGPU_MSG_EVENT_GSP_INIT_DONE              0x1001
#define NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER      0x1002
#define NV_VGPU_MSG_EVENT_POST_EVENT                 0x1003
#define NV_VGPU_MSG_EVENT_RC_TRIGGERED               0x1004
#define NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED           0x1005
#define NV_VGPU_MSG_EVENT_OS_ERROR_LOG               0x1006
#define NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT          0x100c
#define NV_VGPU_MSG_EVENT_PERF_BRIDGELESS_INFO_UPDATE 0x100f
#define NV_VGPU_MSG_EVENT_GSP_LOCKDOWN_NOTICE        0x101c
#define NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD      0x1020

/* ---- the boot state ---- */

struct ga102_dma {
	void *cpu;
	dma_addr_t addr;
	size_t size;
};

struct ga102_hsfw {            /* a heavy-secure falcon ucode, as nouveau's nvkm_falcon_fw */
	const char *name;
	struct ga102_dma img;
	u32 imem_base_img, imem_base, imem_size;
	u32 dmem_base_img, dmem_base, dmem_size;
	u32 dmem_sign, boot_addr;
	u32 fuse_ver, engine_id, ucode_id;
	u8 *sigs;
	u32 sig_nr, sig_size, sig_base_img;
	bool patched;
};

struct ga102_gsp {
	struct pci_dev *pdev;
	struct device *dev;
	void __iomem *bar0;
	const char *fw_dir;          /* "nvidia-rs/580.178.04/ga102" (booter_load.bin, booter_unload.bin, bootloader.bin) */
	const char *rm_fw;           /* "nvidia/580.178.04/gsp_ga10x.bin" */

	/* VBIOS */
	u8 *vbios;
	u32 vbios_size, image0_size, imaged_addr, fwsec_desc;

	/* FB layout */
	u64 fb_size, vga_ws_addr, vga_ws_size;
	u64 frts_addr, frts_size, boot_addr, boot_size, elf_addr, elf_size;
	u64 heap_addr, heap_size, wpr2_addr, wpr2_size, nonwpr_addr, nonwpr_size;

	struct ga102_hsfw booter_load, booter_unload, fwsec_sb;

	/* GSP-RM image and boot */
	struct sg_table fw_sgt;
	size_t fw_len;
	struct ga102_dma sig, boot_fw, wpr_meta;
	struct ga102_dma rx3_l0, rx3_l1, rx3_l2;
	u32 boot_code_offset, boot_data_offset, boot_manifest_offset, app_version;

	/* LibOS and queues */
	struct ga102_dma libos, loginit, logintr, logrm, rmargs, shm;
	u32 ptes_nr, ptes_size;
	u8 *cmdq_ptr, *msgq_ptr;
	u32 cmdq_cnt, msgq_cnt;
	u32 *cmdq_wptr, *cmdq_rptr, *msgq_wptr, *msgq_rptr;
	u32 cmdq_seq, rpc_seq;
	u32 seq_reg_save[8];

	bool wpr2_up, running;
	bool dma32;                  /* device DMA mask is 32-bit: image pages from ZONE_DMA32 */
	u32 last_os_error;
};

int ga102_gsp_init(struct ga102_gsp *g, struct pci_dev *pdev, void __iomem *bar0);
int ga102_gsp_fwsec_frts_only(struct ga102_gsp *g);    /* milestone 1: FWSEC-FRTS, WPR2 carved */
int ga102_gsp_boot(struct ga102_gsp *g);               /* milestone 2: GSP-RM up, GSP_INIT_DONE received */
void ga102_gsp_fini(struct ga102_gsp *g);              /* GSP-RM unload, FWSEC-SB, Booter Unload, free all */
void ga102_gsp_dump_state(struct ga102_gsp *g, const char *when);

/* RPC for the RM side: payload in, reply payload out (reply_len 0 = no reply wanted) */
int ga102_gsp_rpc(struct ga102_gsp *g, u32 fn, const void *payload, u32 len, void *reply, u32 reply_len,
		  bool wait_reply);

int ga102_gsp_rpc_ex(struct ga102_gsp *g, u32 fn, const void *payload, u32 len, void *reply, u32 reply_cap,
		     u32 *reply_len, u32 *rpc_result);

#endif
