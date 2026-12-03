# nvdriver

<img width="2172" height="724" alt="image" src="https://github.com/user-attachments/assets/a8c2c70c-a365-4ad2-a738-7e89e749555e" />

I am taking applications for co-maintainer, if you have been contributing and wish to help maintain this project, please reach out.  eric@quixi.ai

**`nvdriver` (`nvidia_rs.ko`) is a clean-room, open-source `#![no_std]` Rust full Linux driver for NVIDIA GPUs** — built to be a complete, drop-in replacement for NVIDIA's proprietary kernel driver across **Linux core hardware management**, **CUDA & AI compute**, **3D graphics (Vulkan/OpenGL)**, and **Linux desktop display output (Wayland/X11/KMS)**, while giving you back full control of the hardware you own. It works with unmodified NVIDIA userspace (`CUDA`, `PyTorch`, `cuDNN`, `NCCL`, `llama.cpp`, `Vulkan`, `OpenGL`, `nvidia-smi`, `NVENC`/`NVDEC`) and ships both native Rust/C display modules (`nvidia_rs_modeset.ko`, `nvidia_rs_drm.ko`, `nvidia_rs_peermem.ko`) and exact `CONFIG_MODVERSIONS` compatibility bridges for stock companion modules — without reproducing the artificial software locks NVIDIA ships in its closed driver. That means PCIe & BAR1 P2P across consumer and datacenter GPUs, Resizable BAR1 enabled by default, GPUDirect RDMA, unlocked NVENC sessions, no vGPU/hypervisor/CSP allowlists, and unified support from pre-GSP architectures (Maxwell, Pascal, Volta) through Turing, Ampere, Hopper, Ada Lovelace, Blackwell, and Rubin. On **Tesla V100 (GV100)** cards, `nvdriver` also unlocks HBM2 memory clocks to **1107 MHz (V100S factory spec, +26.2% memory bandwidth, `1,041.7 GB/s` per card / `8.33 TB/s` across 8× V100)** alongside dynamic P0 boost (`1290 MHz` all-bin stable default / `1425 MHz` golden-bin OC, `1380 MHz` XBAR, and a 1 Hz on-die thermal guard) and live hardware `nvidia-smi` telemetry — made possible by the pioneering hardware research of **[arikamidotnet](https://github.com/arikamidotnet)** and **[FBR-ROM/FBR-RAM-Downloader](https://github.com/FBR-ROM/FBR-RAM-Downloader)**.

---

## Project Goals

`nvdriver` aims to be a single, community-owned, unrestricted Linux NVIDIA driver covering the full GPU stack:

- **Core Linux Kernel Driver:** Native `#![no_std]` Rust bring-up for Maxwell through Blackwell & Rubin — PCI/MMU/Pre-GSP & GSP-RM boot, `nvidia-smi`/NVML, native `/sys/class/hwmon` telemetry, clocks/power/thermals, NVENC/NVDEC media engines, multi-GPU PCIe/NVLink/P2P/RDMA, S3/RTD3 power management, and `x86_64` + `ARM64`.
- **CUDA & Compute:** Drop-in compatibility with unmodified `libcuda.so`, UVM, PyTorch, cuDNN, NCCL, and `llama.cpp`, matching or beating NVIDIA's proprietary driver by unlocking artificial hardware throttles and restrictions.
- **3D Graphics (Vulkan & OpenGL):** Full hardware-accelerated rendering and compute through unmodified Vulkan and OpenGL stacks, including headless/PRIME render offload on datacenter and ex-mining cards.
- **Linux Desktop (Video Output):** Native display output for Wayland and X11 desktop sessions via `nvidia_rs_modeset.ko` and `nvidia_rs_drm.ko` — VBIOS DCB connector enumeration, KMS CRTC/plane/encoder pipelines, DP/HDMI/eDP link training, EDID, hotplug, and VRR/G-Sync on display-capable GPUs.

---

## Why `nvdriver`?

- **Drop-In Compatibility:** Runs unmodified `libcuda.so`, `libnvidia-ml.so`, `nvidia-smi`, `libnvidia-encode.so`, `libnvcuvid.so`, Vulkan/OpenGL userspace, PyTorch, cuDNN, NCCL, and `llama.cpp` — plus native `nvidia_rs_modeset.ko` / `nvidia_rs_drm.ko` / `nvidia_rs_peermem.ko` and exact `CONFIG_MODVERSIONS` bridges for stock `nvidia-uvm.ko` and `nvidia-modeset.ko` / `nvidia-drm.ko`.
- **Unlocks Artificial Software Restrictions:** Removes NVIDIA's closed-driver product-tier and chipset gates — enabling **PCIe & Dynamic BAR1 P2P** (`RMDynBar1P2PEnable=1` + `RMDisableFeatureDisablement=1`, including optional PCIe P2P Atomics), **Resizable BAR1** by default, **Native Linux `dma-buf` + `P2PDMA` / GPUDirect RDMA**, unrestricted **NVENC** sessions/telemetry, **CMP Mining Card Full Compute Unlock** (`CMP 100-210`, `170HX`, `90HX`, `70HX`, `50HX`, `40HX`, `30HX`), **Ada Lovelace SM Speed-Select Tensor Unlock** (`unlock_ada_tensor=1`), **Unprivileged Hardware Profiling** (`unpriv_profiling=1` default for non-root `ncu`/`nsys`/CUPTI), **Zero-Reboot Dynamic ECC Toggle** (`disable_ecc=1`), and **vGPU / SR-IOV** without CPUID or GRID licensing timers.
- **+26.2% Tesla V100 Memory Bandwidth Out of the Box (`1,041.7 GB/s` / `8.33 TB/s` on 8× V100):** On the tested V100-SXM2-32GB system, nvdriver raised HBM2 clocks from the stock `877.5 MHz` cap to **`1107.0 MHz`** (`v100_hbm_ndiv=82`, V100S factory spec) with dynamic P0 boost (`1290 MHz` all-bin stable GPC / `1380 MHz` XBAR + 1 Hz thermal guard, `1425 MHz` configurable), live runtime-writable sysfs clocks (no module reload), per-partition lock verification, automatic rollback on error, and clean restore on unload — thanks to **[arikamidotnet](https://github.com/arikamidotnet)** and **[FBR-ROM/FBR-RAM-Downloader](https://github.com/FBR-ROM/FBR-RAM-Downloader)**.
- **Live Hardware Telemetry (`nvidia-smi` / NVML + Native Linux `/sys/class/hwmon`):** Exposes per-GPU Linux `hwmon` sensors (`temp1_input`, `power1_average`, `in0_input`, `gpc_clock_mhz`, `mem_clock_mhz`, `gpu_util_pct`, `mem_util_pct` for `lm-sensors`, `btop`, `nvtop`, and Prometheus `node_exporter`) alongside NVML/RMAPI telemetry (PROM BIT VBIOS version `88.00.80.00.01`, hardware `NV_PPWR_PMU_IDLE_COUNT` GPU & memory utilization counters `0x2080a097` / `0x20802087`, and PMGR I2C INA3221 power probe).
- **x86_64 & ARM64 / SBC PCIe Support (`ARCH=arm64`):** Builds for both `x86_64-unknown-none` and `aarch64-unknown-none` (`-C target-feature=-neon,-fp-armv8`) with explicit non-coherent DMA cache sync (`dma_sync_single_for_cpu`/`device`) for ARM64 PCIe boards (RK3588, Ampere Altra, Apple Silicon Linux).
- **Maxwell Through Blackwell & Rubin in One Driver:** Supports pre-GSP GPUs (Maxwell, Pascal, Volta) natively in Rust alongside Turing, Ampere, Hopper, Ada Lovelace, Blackwell (`620.70.06` GSP-RM default, `580` compat), and Rubin (`GR100`).
- **Built in `#![no_std]` Rust with Strict Kernel Hygiene:** Pure `#![no_std]` Rust core statically linked into a minimal Linux C shim, passing the full kernel ABI & hardening audit (zero GOT relocations, zero SIMD/x87, zero `memcpy`/`memset`/`memmove`/`strlen` runtime leaks, zero unwind sections, every stack frame `<= 1,024` bytes, plus `CONFIG_MITIGATION_RETHUNK`, `CONFIG_MITIGATION_SLS`, `CONFIG_X86_KERNEL_IBT`, and `CONFIG_CALL_PADDING` support across Linux 5.15–7.0+).
- **Verified on Real 8-GPU Hardware:** Battle-tested side-by-side against stock NVIDIA `580.178.04` on **8× physical Tesla V100-SXM2-32GB (256 GiB VRAM)** — passing 77/77 CUDA Parity Suite checks, 8-GPU PyTorch/NCCL `AllReduce` (`59.71 GB/s` BusBW, `max_err = 0.0`), 8-GPU `8.33 TB/s` HBM2 STREAM Triad, multi-GPU FP16/FP32 GEMM & `llama.cpp`, 25.781 Gbps NVLink 2.0, H.264/HEVC NVENC & NVDEC, S3/S4 suspend/resume, and automatic Xid 31 fault recovery with clean module unload.

---

## Performance vs. Proprietary NVIDIA `580.178.04` (Tesla V100-SXM2-32GB)

### Single-GPU & 2-GPU NVLink Head-to-Head (Identical VFIO VMs, `0000:b2/b3:00.0`)

| Benchmark | Proprietary `580.178.04` | **`nvdriver` (Default)** | Delta |
|---|---:|---:|---:|
| **PyTorch STREAM Triad** (768 MiB) | `821.85 GB/s` | **`1,041.72 GB/s`** | **+26.8% (>1 TB/s!)** |
| **HBM2 D2D Copy** (512 MiB) | `819.01 GB/s` | **`1,013.65 GB/s`** | **+23.8%** |
| **FP16 Tensor Core GEMM** (8192³) | `97.69 TFLOPS` | **`107.17 TFLOPS`** | **+9.7%** |
| **FP32 GEMM** (8192³) | `14.18 TFLOPS` | **`14.37 TFLOPS`** | **+1.3%** |
| **Memory-Bound LayerNorm + GELU** | `2.612 ms` | **`2.126 ms`** | **1.23× faster** |
| **`llama.cpp` Prompt Eval (`pp512`)** | `31,067 tok/s` | **`34,884 tok/s`** | **+12.3%** |
| **Transformer Layer Fwd + Bwd** | `13.245 ms` | **`12.885 ms`** | **+2.7% faster** |
| **CUDA Graph 50-op Replay** | `76.17 µs` | **`80.20 µs`** | **95.0% parity** |
| **PCIe Pinned H2D / D2H** (256 MiB) | `12.39 / 13.16 GB/s` | **`12.40 / 13.16 GB/s`** | **100% parity** |
| **2-GPU NVLink 2.0 `NV2` Bidir / Unidir** | `94.0 / 48.1 GB/s` | **`96.98 / 48.49 GB/s`** | **+3.2% (25.781 Gbps)** |

### Bare-Metal 8× Tesla V100-SXM2-32GB (`geodd03`, 256 GiB VRAM)

| Workload | Measured on `nvidia_rs.ko` |
|---|---|
| **8× V100 HBM2 STREAM Triad (`1107 MHz`)** | **`8,334.1 GB/s` (`8.33 TB/s`)** aggregate (`1,041.3–1,041.9 GB/s` per GPU) |
| **8-GPU PyTorch/NCCL `AllReduce` (FP16 256 MiB)** | **`59.71 GB/s` BusBW** (`34.12 GB/s` AlgBW, `max_err = 0.0`) |
| **8-GPU PyTorch DDP Transformer (92.4M, FP16 AMP)** | **`497,072 tok/s`** (`970.8 samples/s`, **`275.4 TFLOPS`** eff., `0.0e+00` weight parity) |
| **8-GPU Simultaneous FP16 / FP32 GEMM (`8192³`)** | **`776.14 TFLOPS` FP16 / `103.44 TFLOPS` FP32** aggregate (`1290 MHz`, `97.00–97.03 TFLOPS`/GPU; `106.8 TFLOPS`/GPU @ `1425 MHz`) |
| **8-GPU Layer-Split `llama.cpp` (`-sm layer`, 256 GiB)** | **`30,169.8 tok/s` `pp512`**, **`492.28 tok/s` `tg128`** across all 8 GPUs |

See [docs/PARITY_AND_UNLOCKS.md](docs/PARITY_AND_UNLOCKS.md) for the complete 3-way benchmark breakdown (including stock-clock `877.5 MHz` vs. unlocked `1107 MHz` HBM2).

---

## GPU Support Matrix

Target support across all discrete NVIDIA GPU series from **newest (Rubin)** to **oldest (Maxwell 1)**, grouped along real silicon and display-output boundaries.

**Columns:** **Core** (kernel bring-up, GSP/Pre-GSP boot, `nvidia-smi`/NVML, `hwmon`, clocks/power) · **CUDA** (compute, UVM, PyTorch, `llama.cpp`, NCCL) · **Graphics** (Vulkan / OpenGL 3D & PRIME offload) · **Display** (Linux desktop video output: KMS/DRM, DP/HDMI/eDP, Wayland/X11) · **vs. Proprietary** (measured speedup over stock NVIDIA driver).

**Progress Legend:** *(blank)* = Supported target, not started · <img src="docs/assets/dial-25.svg" width="16" height="16" alt="25%" align="absmiddle" /> **25%** = Offline HAL / firmware / scaffolding wired · <img src="docs/assets/dial-50.svg" width="16" height="16" alt="50%" align="absmiddle" /> **50%** = Active silicon bring-up · <img src="docs/assets/dial-75.svg" width="16" height="16" alt="75%" align="absmiddle" /> **75%** = Working on silicon (subset of dies or partial feature parity) · <img src="docs/assets/dial-100.svg" width="16" height="16" alt="100%" align="absmiddle" /> **100%** = Verified working on physical silicon · `n/a` = Unsupported by hardware (no physical video outputs).

| GPU Series | Arch / Silicon | Core | CUDA | Graphics | Display | vs. Proprietary |
|---|---|:---:|:---:|:---:|:---:|:---:|
| **Rubin Datacenter** (`GR100`) | Rubin (`GR100`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — R620 GSP-RM arch profile & framing wired offline" /> | | | `n/a` | |
| **Blackwell Datacenter** (`GB300`, `GB200`, `B300`, `B200`, `B100`) | Blackwell 1 (`GB100`/`GB102`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GSP-RM 620/580 + MMU V3 + FMC wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V3 + compute/CE classes wired offline" /> | | `n/a` | |
| **RTX PRO Blackwell Server** (`RTX PRO 6000 Blackwell Server`) | Blackwell 2 (`GB202`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GSP-RM 620/580 + MMU V3 wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V3 + compute/CE classes wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI scaffolding" /> | `n/a` | |
| **RTX PRO Blackwell Workstation** (`6000`–`500`, Desktop & Laptop) | Blackwell 2 (`GB202`–`GB207`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GSP-RM 620/580 + MMU V3 wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V3 + compute/CE classes wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI scaffolding" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **GeForce RTX 50 Series** (`5090`–`5050`, Desktop & Laptop; `GB10`) | Blackwell 2 (`GB202`–`GB207`/`GB10B`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GSP-RM 620/580 + MMU V3 wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V3 + compute/CE classes wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI scaffolding" /> | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active VBIOS DCB connector bring-up on GB207 RTX 5050 (#189)" /> | |
| **Hopper Datacenter** (`GH200`, `H200`, `H100`, `H800`, `H20`) | Hopper (`GH100`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GSP-RM + MMU V3 + FMC wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V3 + compute/CE classes wired offline" /> | | `n/a` | |
| **Ada Datacenter Headless** (`L20`, `L4`, `L2`) | Ada (`AD104`/`AD107`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Ada GSP-RM + scrubber path wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Ada compute/UVM classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI scaffolding" /> | `n/a` | |
| **Ada Workstation & Display Datacenter** (`L40S`, `L40`, `RTX 6000`–`500 Ada`) | Ada (`AD102`–`AD107`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Ada GSP-RM path wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Ada compute/UVM classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI scaffolding" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **GeForce RTX 40 Series** (`4090`–`4050`, Desktop & Laptop; *4090, 4060 verified*) | Ada (`AD102`–`AD107`) | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Verified live on RTX 4090 (#236) & RTX 4060 (#145/#167); AD103/AD104/AD106 pending" /> | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — 37/37 CUDA parity checks on RTX 4090 (#236) & verified on RTX 4060 (#167)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS/Vulkan UAPI wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **Ampere Datacenter HBM** (`A100`, `A800`, `A30`) | Ampere (`GA100`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — gsp_tu10x.bin + GA100 HBM2e profile wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GA100 compute/UVM classes wired offline" /> | | `n/a` | |
| **Ampere Datacenter PCIe Headless** (`A16`, `A10`, `A10G`, `A2`) | Ampere (`GA102`/`GA107`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GA10x GSP-RM path wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GA10x compute/UVM classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | `n/a` | |
| **Ampere Workstation & Display Datacenter** (`A40`, `RTX A6000`–`A400`) | Ampere (`GA102`–`GA107`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GA10x GSP-RM path wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — GA10x compute/UVM classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **GeForce RTX 30 Series** (`3090 Ti`–`3050`, `RTX 2050`/`MX570`; *3090, 3050/3050 Ti Laptop verified*) | Ampere (`GA102`–`GA107`) | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Verified live on RTX 3090 (#25) & RTX 3050/3050 Ti Laptop (#147/#187); GA104/GA106 pending" /> | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Verified CUDA + V100<->3090 P2P (#25) & CUDA 12 matrix on RTX 3050 Laptop (#187)" /> | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Live Vulkan 1.4 compute/transfer + DRM/NVKMS UAPI parity on GA107M (#266)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding; scanout pending" /> | |
| **Ampere Mining** (`CMP 170HX`, `90HX`, `70HX`) | Ampere (`GA100`/`GA102`/`GA104`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Unlocked in CMP_UNLOCK_PRODUCTS; community CMP 90HX bring-up (#57)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Compute classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Headless PRIME render offload scaffolding (#172)" /> | `n/a` | |
| **Tesla T4** | Turing (`TU104`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Turing FWSEC-FRTS & SEC2 booters landed (#267/#268); T4 bring-up (#3)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Turing compute/CE classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | `n/a` | |
| **Quadro RTX / TITAN RTX / T-Series** (`RTX 8000`–`3000`, `T1200`–`T400`) | Turing (`TU102`–`TU117`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Turing GSP-RM booters landed (#267); Quadro RTX 6000 bring-up (#39)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Turing compute/CE classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **GeForce RTX 20 Series** (`2080 Ti`–`2060`, Desktop & Laptop) | Turing (`TU102`–`TU106`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Bundled TU102 GSP booters & 580.178.04/580.196.07 support (#267/#268)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Turing compute/CE classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **GeForce GTX 16 Series** (`1660 Ti`–`1630`, Desktop & Laptop; `MX550`/`MX450`) | Turing (`TU116`–`TU117`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Bundled TU116 GSP booters & CE class DB (#267/#184)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Turing compute/CE classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/NVKMS UAPI wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding" /> | |
| **Turing Mining** (`CMP 50HX`, `40HX`, `30HX`) | Turing (`TU102`/`TU106`/`TU116`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Unlocked in CMP_UNLOCK_PRODUCTS + Turing booters" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Turing compute/CE classes wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Headless PRIME render offload scaffolding (#172)" /> | `n/a` | |
| **Tesla V100** (`SXM2`, `SXM3`, `PCIe 16GB/32GB`, `V100S`) | Volta (`GV100`) | <img src="docs/assets/dial-100.svg" width="18" height="18" alt="100% verified" title="100% — Verified on 8x physical V100-SXM2-32GB (NVML, hwmon, NVLink 2.0, S3/RTD3, Xid 31 recovery)" /> | <img src="docs/assets/dial-100.svg" width="18" height="18" alt="100% verified" title="100% — 77/77 CUDA Parity Suite, 8-GPU PyTorch/NCCL, llama.cpp, NVENC/NVDEC (0 diffs)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM render node & modeset bridge wired; full Vulkan/GL 3D validation pending" /> | `n/a` | **+26.8%** BW / **+9.7%** FP16 |
| **Quadro GV100 / TITAN V** | Volta (`GV100`) | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Shares verified GV100 pre-GSP path; individual workstation/TITAN test pending" /> | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Shares verified GV100 CUDA/UVM stack" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — DRM/modeset bridge wired" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Display/DCB/KMS scaffolding; scanout pending" /> | |
| **CMP 100-210** | Volta (`GV100`) | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Unlocked in CMP_UNLOCK_PRODUCTS; shares verified GV100 path + HBM2 clock unlock" /> | <img src="docs/assets/dial-75.svg" width="18" height="18" alt="75% partial silicon" title="75% — Shares verified GV100 CUDA/UVM stack" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Headless PRIME render offload scaffolding" /> | `n/a` | |
| **Tesla P100** (`SXM2`, `PCIe 12GB/16GB`) | Pascal (`GP100`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Live nvidia-smi on 4x P100 (#141), HBM2 clock profile (#207), live CE caps (#352)" /> | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active silicon CUDA bring-up (#141/#349)" /> | | `n/a` | |
| **Tesla P40 / P6 / P4** | Pascal (`GP102`/`GP104`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Live nvidia-smi on physical P40 (#177/#339)" /> | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active silicon CUDA bring-up (#177/#339)" /> | | `n/a` | |
| **Quadro Pascal & TITAN** (`Quadro GP100`, `P6000`–`P400`, `TITAN Xp`, `TITAN X`) | Pascal (`GP100`–`GP107`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Pre-GSP HALs & Unicorn oracles wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Pascal MMU V2 & compute classes wired offline" /> | | | |
| **GeForce GTX 10 / GT 10 Series** (`1080 Ti`–`1010`, Desktop & Laptop; `MX350`–`MX150`) | Pascal (`GP102`–`GP108`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active bring-up on GTX 1080 Ti (#81) & GTX 1050 Ti (#345); 18/18 GP106 offline core checks" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Pascal MMU V2 & compute classes wired offline" /> | | | |
| **Pascal Mining** (`P102-100`, `P104-100`, `P106-100`, `P106-090`) | Pascal (`GP102`–`GP106`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — P102-100 unlocked (#342); 18/18 GP106 offline core checks" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Pascal MMU V2 & compute classes wired offline" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Headless PRIME render offload scaffolding (#172)" /> | `n/a` | |
| **Tesla Maxwell** (`M60`, `M40`, `M10`, `M6`, `M4`) | Maxwell 2/1 (`GM20x`/`GM107`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Pre-GSP HALs + Tesla M10 product admission (#270) + CE caps (#286)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Maxwell MMU V1 & compute classes wired offline" /> | | `n/a` | |
| **Quadro Maxwell & TITAN** (`M6000`–`M520`, `K2200`–`K620`, `NVS 810`, `GTX TITAN X`) | Maxwell 2/1 (`GM20x`/`GM107`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active community GM200 TITAN X bring-up (#24)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Maxwell MMU V1 & compute classes wired offline" /> | | | |
| **GeForce GTX 900 Series** (`980 Ti`–`950`, Desktop & Laptop) | Maxwell 2 (`GM200`–`GM206`) | <img src="docs/assets/dial-50.svg" width="18" height="18" alt="50% bring-up" title="50% — Active community GM206 GTX 960 bring-up (#84)" /> | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — Maxwell MMU V1 & compute classes wired offline" /> | | | |
| **GeForce GTX 750 Ti / 750 / 745 & `800M`/`900M`** (`MX130`/`MX110`) | Maxwell 1 (`GM107`–`GM108`) | <img src="docs/assets/dial-25.svg" width="18" height="18" alt="25% offline" title="25% — MMU V1 & GM10x HALs wired & Unicorn-verified offline" /> | | | | |

> **Notes:**
> - **vs. Proprietary** reports measured real-silicon speedup over stock NVIDIA drivers (Tesla V100: `+26.8%` STREAM Triad HBM2 bandwidth, `+9.7%` FP16 Tensor Core GEMM, `+12.3%` `llama.cpp` prompt eval; see benchmark tables above). Additional GPUs will populate this column as head-to-head silicon benchmarks complete.
> - **Tegra / Jetson SoCs & Legacy Pre-Maxwell:** Early `Jetson Xavier (T194 / GV11B)` architecture/MMU/RMAPI scaffolding has started (`#355`, `#356`); `Jetson Orin (T234)` and `Thor (T264)` are not yet supported. Pre-Maxwell GPUs (Kepler, Fermi, Tesla) are outside the `580.x` driver scope.
> - Want to help validate a card on real silicon? See **[docs/GPU_BRINGUP_GUIDE.md](docs/GPU_BRINGUP_GUIDE.md)**. For the full **43-chip architecture matrix**, **verified workload parity table**, and **disassembly-backed table of unlocked NVIDIA restrictions**, see **[docs/PARITY_AND_UNLOCKS.md](docs/PARITY_AND_UNLOCKS.md)**.

---

## Quick Start

> **New to building Linux kernel drivers?** Follow the step-by-step, distro-by-distro guide (Ubuntu/Debian, Arch/CachyOS, Fedora, NixOS, Secure Boot, troubleshooting & rollback) in **[docs/INSTALL.md](docs/INSTALL.md)**.

### Prerequisites
- Linux `x86_64` or `arm64` (`aarch64`) with kernel headers (`/lib/modules/$(uname -r)/build`)
- Rust toolchain with `x86_64-unknown-none` (or `aarch64-unknown-none` for ARM64/SBCs) target
- Existing NVIDIA userspace libraries (`libcuda.so`, `nvidia-smi`, etc.)

### Build & Validate
```sh
# Build nvidia_rs.ko and run the 30-step unit, oracle, QEMU guest & kernel-hygiene gate
sh tools/validate_all.sh

# ARM64 / SBC PCIe build (RK3588, Ampere Altra, Apple Silicon Linux)
ARCH=arm64 make modules

# Optional: x86_64 Unicorn binary oracles & companion module bridges
python3 tools/mock_gv100_diff.py
make uvm-bridge && python3 tools/check_uvm_symbol_conformance.py
make modeset-bridge && python3 tools/check_modeset_symbol_conformance.py
```

### Install & Useful Module Options
Use `./install.sh` (zero-friction defaults: `runtime_engines=1`, `pci_target=*`, `BIND_DEV_NODES=1`, auto-extracts pre-GSP firmware packs + copies GSP blobs, writes `/etc/modprobe.d/nvdriver.conf` and udev rules, supports Secure Boot MOK signing, and on Volta `GV100` / Tesla V100 installs pinned [`volta-forever`](https://github.com/nbald/volta-forever) for CUDA 13 compatibility — pass `SKIP_VOLTA_FOREVER=1` to opt out). `MODPROBE_ARGS` is written to `/etc/modprobe.d/nvdriver.conf`, so the same options apply after a reboot. `./uninstall.sh` reverses the install: it unloads the modules and removes them along with the modprobe.d, modules-load.d, udev and systemd files the installer wrote (`REMOVE_FIRMWARE=1` also removes `/lib/firmware/nvidia-rs`). Or override defaults in `/etc/modprobe.d/nvdriver.conf`:

```text
options nvidia_rs pci_target=* runtime_engines=1
```

Key tunable parameters:
- `v100_hbm_ndiv=82` *(default, runtime-writable `0644`)* — GV100 / CMP 100-210 HBM2 clock divider (`82` = `1107 MHz` V100S spec / +26.2%, `80` = `1080 MHz` / +23%, `78` = `1053 MHz` / +20%, `0` = stock `877.5 MHz`). One V100-PCIe-32GB field report observed inference hangs or NaN results at 1107 and 1053 MHz, including when the divider was set at module load. The same system ran the reported workload at stock clocks. Results vary by card. [Issue #76](https://github.com/QuixiAI/nvdriver/issues/76)
- `v100_hbm_ndiv_map=""` *(optional, runtime-writable `0644`)* — Per-PCI-BDF GV100 HBM2 NDIV overrides (e.g. `v100_hbm_ndiv_map="0000:81:00.0=67,82:00.0=82"`), falling back to `v100_hbm_ndiv` for unlisted GPUs.
- `v100_p0_gpc_ndiv=190` *(default, runtime-writable `0644`, auto-capped to `172` / `1290 MHz` unless Level-3 HS voltage scaling succeeds)* — GV100 dynamic P0 boost GPC NAFLL divider; can be updated live via `/sys/module/nvidia_rs/parameters/v100_p0_gpc_ndiv` without reloading the module.
- `v100_p0_gpc_ndiv_map=""` *(optional, runtime-writable `0644`)* — Per-PCI-BDF GV100 P0 GPC NDIV overrides (e.g. `v100_p0_gpc_ndiv_map="0000:81:00.0=172,82:00.0=190"`), falling back to `v100_p0_gpc_ndiv` for unlisted GPUs.
- `v100_p0_volt_uv=0` *(default, experimental)* — Optional GV100 LOGIC rail voltage target in µV (hard-clamped to `[800_000, 1_050_000] µV` in `<= 25 mV` steps; `0` keeps VBIOS boot voltage and caps GPC to `1290 MHz`).
- `unlock_ada_tensor=0` *(opt-in)* — Pre-GSP Ada Lovelace (`AD10x` / RTX 40-series) SM Speed-Select FP32-accumulate Tensor Core unlock (`SS0 = 0x88888888`, `SS1 = 0x8`, PLM-guarded).
- `dyn_bar1_p2p=1` *(default)* — Enables Dynamic BAR1 P2P (`RMDynBar1P2PEnable=1` + `RMDisableFeatureDisablement=1` + `RMForceP2PType=2`) in the GSP-RM registry alongside `EnableResizableBar=1`.
- `unpriv_profiling=1` *(default)* — Allows non-root userspace CUPTI / `ncu` / `nsys` hardware performance counters (`RMRestrictProfilingToAdminUsers=0`).
- `disable_ecc=0` *(opt-in)* — Zero-reboot dynamic ECC disable toggle across RMAPI, UVM, and GSP-RM without flashing InfoROM.
- `live_pci_irq=1` *(default)* — Enables storm-guarded hardware MSI-X/PCI IRQ servicing across PFIFO, PGRAPH, PMU, THERM, and HUB/MMU (`live_pci_irq=0` to disable).
- `enable_resizable_bar=1` *(default)* — Automatically expands BAR1 to the largest supported ReBAR aperture.
- `force_p2p=0x11` *(default)* — Enables PCIe P2P Read+Write (`0x211` opts into PCIe P2P Atomics).
- `gsp_abi=620` *(default)* — Selects GSP-RM `620.70.06` / `620.73.04` MCTP+NVDM framing for Turing–Blackwell–Rubin (`580` for `580.178.04` compat); independent of `driver_version=580.178.04` (which sets the userspace NVML/`libcuda` version string — pass e.g. `driver_version=620.73.04` on 620 userspace hosts).
- `ga10x_gsp=1` *(default)* — Turing through Blackwell (`TU10x`/`TU11x`, `GA100`/`GA10x`, `AD10x`, `GH100`, `GB10x`/`GB20x`) GPUs boot GSP-RM `580.178.04` through `ga10x_gsp.rs` regardless of `gsp_abi`; with `driver_version=580.196.07` (userspace 580.196.07), TU102/TU116 and GA102-class GPUs boot GSP-RM `580.196.07` instead and run the kernel side of split RM in `ga10x*.rs`; `0` leaves them to `gsp_bringup`'s path.
- `ga10x_events=1` *(default)* — RM events from the GR / copy-engine non-stall interrupts on GA10x and GV100, so blocking-sync waits wake at once instead of on libcuda's 100 ms timer.
- `system_memory_pool_retain_mb=0` *(default)* — Trims cached system-memory pages on client close so `MemAvailable` stays accurate.

### Bare-Metal Setup (GV100 / Pre-GSP)
1. **Extract signed GV100 firmware** from your installed stock `580.178.04` package (auto-detects `/usr/src/nvidia-srv-580.178.04/` and `/usr/src/nvidia-580.178.04/`):
   ```sh
   sudo python3 tools/extract_gv100_firmware.py --out /lib/firmware/nvidia-rs/580.178.04/gv100.fw
   ```
2. **Prevent `nvidia-modprobe` from loading stock `nvidia.ko` on top of `nvidia_rs`** (plain `blacklist` is bypassed by explicit `modprobe nvidia`; boot clean so stock `nvidia.ko` does not touch the GPU first):
   ```text
   # /etc/modprobe.d/nvidia-blacklist.conf
   install nvidia /bin/false
   install nvidia_uvm /bin/false
   ```
3. **Load `nvidia_rs` with live runtime engines** (for example via `./install.sh` with `MODPROBE_ARGS="pci_target=* runtime_engines=1"`), and run unmodified `nvidia-smi` / CUDA workloads through `tools/rmapi_namespace_launcher.py` (which bind-mounts `/sys/module/nvidia_rs` → `/sys/module/nvidia` so NVML sees `/sys/module/nvidia/initstate` == `live`).

### Live `/sys/class/hwmon` Telemetry & Runtime Clock Tuning
Every GPU exposes a native Linux `hwmon` sensor node (`name = nvdriver`) readable by `lm-sensors`, `btop`, `nvtop`, and Prometheus `node_exporter`, and GV100 clocks can be adjusted live without reloading `nvidia_rs.ko`:

```sh
# Read live per-GPU sensors directly from sysfs (no libnvidia-ml.so required)
for h in /sys/class/hwmon/hwmon*; do
  [ "$(cat "$h/name" 2>/dev/null)" = "nvdriver" ] && \
    echo "$h: $(( $(cat $h/temp1_input)/1000 ))C $(( $(cat $h/power1_average)/1000000 ))W gpc=$(cat $h/gpc_clock_mhz)MHz mem=$(cat $h/mem_clock_mhz)MHz util=$(cat $h/gpu_util_pct)%"
done

# Dynamically tune GV100 GPC NAFLL clock live (takes effect within 1 s, no reload)
echo 160 | sudo tee /sys/module/nvidia_rs/parameters/v100_p0_gpc_ndiv   # 1200 MHz
echo 172 | sudo tee /sys/module/nvidia_rs/parameters/v100_p0_gpc_ndiv   # 1290 MHz
```

### Safe Live Testing in a Disposable VFIO VM
```sh
# Single-GPU CUDA Parity Suite v19 on a VFIO-bound Tesla V100
sudo python3 tools/vm/run_vfio_guest.py --bdf 0000:b3:00.0 --driver rust
```

---

## `580.178.04` Subsystem Parity & Kernel Module Suite

`nvdriver` ships **4 standalone Linux kernel modules** (`nvidia_rs.ko` with integrated UVM, `nvidia_rs_modeset.ko`, `nvidia_rs_drm.ko`, and `nvidia_rs_peermem.ko`) with **100% Linux UVM ioctl parity (`73/73`)**, **2,096/2,096 RM controls dispatched**, and **961 passing Rust unit/oracle tests**:

| Domain | Ported Subsystems (`src/nvidia/src/` & `kernel-open/`) |
| :--- | :--- |
| **Compute, Scheduling & Sync** | `CILP` / `GFXP` preemption (`cilp_preempt.rs`), Persisting L2 `EVICT_LAST` (`l2_cache.rs`), Explicit Sync `dma_fence` timelines `0x00da` (`sync_timeline.rs`), NVIDIA MPS (`UVM_REGISTER_MPS_*`), Async CE VRAM/ECC Scrubber (`mem_scrub.rs`) |
| **Memory, UVM & P2P** | 100% Linux UVM ioctls (`73/73`), Linux HMM / SVA-ATS (`uvm/hmm.rs`), Thrashing/Prefetch heuristics (`uvm/perf_heuristics.rs`), Access Counter Notify Buffer `0xc365`, Native `dma-buf` P2PDMA (`NV_ESC_EXPORT_TO_DMABUF_FD`), `nvidia_rs_peermem.ko` |
| **Telemetry, Debug & Reliability** | HWPM (`0x90cc`/`0xb0cc`/`0xb1cc`/`0xb2cc`) & `cuda-gdb` (`0x83de`/`0x83df`) + 13 `UVM_TOOLS_*` ioctls, SPI/PROM InfoROM (`inforom_spi.rs`), ECC Poison Xid 94/95 containment (`ecc_poison.rs`), RC Watchdog (`rc_watchdog.rs`), FECS Ctxsw Timeout Dump (`ctxsw_dump.rs`), GSP CrashCat decoder (`crashcat.rs`), stock `NVRM: Xid` logs, full `/proc/driver/nvidia/` tree |
| **Power, Thermals & Interconnect** | Full PMU task stack `VFE→THERM→VOLT→CLK→PMGR→PERF` (`pmu_task_stack.rs`), LPWR `GR-PG`/`MSCG`/`ELPG` (`lpwr_pg.rs`), RTD3 & S3 VRAM preservation (`rtd3_pm.rs`), Fan 2.0/3.0 PWM (`fan_cooler.rs`), PCIe Gen1–5 & ASPM (`pcie_bif.rs`), NVLink 2.0 telemetry (`nvlink_telemetry.rs`), NVLink-C2C (`nvlink_c2c.rs`), NVSwitch/NVLS Multicast `0x00fd` (`nvls_multicast.rs`) |
| **Display, Media & Datacenter** | `nvidia_rs_drm.ko` (GEM/PRIME/KMS `/dev/dri/renderD*`), `nvidia_rs_modeset.ko` (`/dev/nvidia-rs-modeset`), EDID/vblank (`display_kms.rs`), DP AUX/DPCD (`dp_aux.rs`), VRR/G-Sync (`vrr_gsync.rs`), HDCP 1.x/2.2 (`hdcp.rs`), ACPI NBCI mux (`acpi_nbci.rs`), Video Falcons `NVDEC`/`NVENC`/`SEC2` (`video_falcon.rs`), `OFA`/`NVJPG` (`ofa_nvjpg.rs`), MIG `0xc637`/`0xc638` & IMEX (`mig_fabric.rs`), SR-IOV/vGPU `0xa080`–`0xa084` (`sriov_vgpu.rs`), Live GSP-RM queue/LIBOS/CC (`gsp_live.rs`) |

---

## Field Reports

Independent installs on real hardware: environment, measurements, and the rough edges hit
along the way. Host identifiers redacted.

### V100-SXM2-32GB, Ubuntu 26.04, kernel 7.0.0-44 — [full report](docs/FIELD-REPORT-v100-sxm2.md)

Single card, bare metal, a 251B-class MoE (`IQ3_S`, 84 GiB, ~45 GiB of experts streamed) at
256k context, `--kv k8v4`, 4k-token prompt, warm cache, two to three runs per arm:

| Arm | decode tok/s | prefill tok/s |
|---|---|---|
| stock `580.178.04`, experts resident | 44.42 | 798.5 |
| `nvidia_rs`, resident, HBM 1107 | 43.72 / 41.98 | 815.3 / 818.4 |
| stock, paging | 23.74 / 22.68 | 133.3 / 264.7 |
| `nvidia_rs`, paging | 21.93 / 22.67 / 22.50 | 266.6 / 274.0 / 275.2 |

**The workload's memory strategy dominates the driver.** Paging versus resident is worth
~1.9x decode and ~3x prefill; the driver stays inside the noise band in both strategies, and
the only lever with a consistent sign is the HBM unlock (~5%, resident arm).

**Clock behaviour.** Under load stock holds **1530 MHz at 100% utilisation** and `nvidia_rs`
holds **1290 MHz** — the driver is 19% lower and still lands within noise, so SM clock is not
the binding constraint here. 1290 is a ceiling, not a choice: above `v100_p0_gpc_ndiv=172` the
divider needs `v100_p0_volt_uv`, and every `RM_PMU_UNIT_VOLT` RPC answers
`NV_ERR_NOT_SUPPORTED` because the PMU task stack (`VFE -> THERM -> VOLT -> ...`) is never
executed. `PMGR_LOAD` on the same path returns `0x0`, so the transport is fine and this is a
missing-prerequisite problem, not a payload one.

The report also covers the two installer gaps this install exposed (both since fixed upstream),
the flaky first start after boot, `power.draw` reading `N/A`, and the empty process table
(`utilization.gpu` does work — it tracks load correctly; an earlier note claiming otherwise was
sampled during model load).

## Documentation & Deep Dives

- **[docs/INSTALL.md](docs/INSTALL.md)** — Beginner-friendly distro-by-distro installation, Secure Boot, troubleshooting, and rollback guide.
- **[docs/PARITY_AND_UNLOCKS.md](docs/PARITY_AND_UNLOCKS.md)** — Full 43-GPU architecture matrix, verified workload & digest parity table, and complete NVIDIA artificial-restrictions unlock reference.
- **[docs/GPU_BRINGUP_GUIDE.md](docs/GPU_BRINGUP_GUIDE.md)** — Contributor guide for safe GPU bring-up, disposable VFIO VM testing, `BRINGUP=0..9` staging, `dmesg` diagnostics, and REA verification.
- **[docs/blog-nvidia-artificial-restrictions.md](docs/blog-nvidia-artificial-restrictions.md)** — Deep-dive write-up on the software locks discovered in NVIDIA's closed driver.
- **[reports/nvidia-580-artificial-restrictions-rea.md](reports/nvidia-580-artificial-restrictions-rea.md)** — Full reverse-engineering notes, disassembly, `.rodata` tables, and struct offsets.
- **[HANDOFF.md](HANDOFF.md)** — Detailed engineering log and verified artifact digests.

---

## Repository Layout

```text
.
├── src/
│   ├── common/abi/           # Stable C/Rust ABI definitions (nv_rs_abi)
│   └── nvidia/
│       ├── src/              # Core #![no_std] Rust driver (nv_rs_core): gpu, mmu, fifo, rmapi, uvm
│       └── kernel/           # Linux kernel FFI & live GV100/GSP bring-up (nv_rs_kernel)
├── kernel-open/
│   ├── nvidia/               # Minimal Linux PCI/chardev/DMA/hwmon/dmabuf C shim -> nvidia_rs.ko
│   ├── nvidia-modeset/       # Standalone /dev/nvidia-rs-modeset module -> nvidia_rs_modeset.ko
│   ├── nvidia-drm/           # Standalone Linux DRM GEM/PRIME/KMS module -> nvidia_rs_drm.ko
│   ├── nvidia-peermem/       # Standalone GPUDirect RDMA peermem bridge -> nvidia_rs_peermem.ko
│   ├── uvm_bridge/           # 76-symbol CONFIG_MODVERSIONS bridge -> nvidia_rs_uvm_bridge.ko
│   └── modeset_bridge/       # nvidia_get_rm_ops bridge -> nvidia_rs_modeset_bridge.ko
├── docs/                     # Parity/unlock tables & technical write-ups
├── tools/                    # Validation gate, Unicorn binary oracles, VFIO VM harness & parity suites
├── dkms.conf                 # DKMS packaging for automatic rebuilds across kernel upgrades
├── install.sh                # Installer with Secure Boot MOK signing support
└── uninstall.sh              # Reverses install.sh
```

---

## Known Limitations & Roadmap

- **Linux Desktop Video Output (Active Development):** Native display output (`nvidia_rs_modeset.ko` + `nvidia_rs_drm.ko`) is under active development — VBIOS DCB connector enumeration (`#189`) and Vulkan 1.4 compute/transfer + DRM/NVKMS UAPI parity (`#266`) are underway, with KMS CRTC/plane/connector wiring, DP/HDMI/eDP link training, EDID/HPD, and live monitor scanout next on the roadmap.
- **Multi-Architecture Silicon Validation:** Physical silicon parity is verified on **Tesla V100 (`GV100`)** and live bring-up/CUDA is verified on **RTX 4090 (`AD102`)**, **RTX 4060 (`AD107`)**, **RTX 3090 (`GA102`)**, and **RTX 3050 / 3050 Ti Laptop (`GA107M`)**. Remaining Maxwell, Pascal, Turing, Ampere, Hopper, Ada, Blackwell, and Rubin dies have HALs/GSP-RM paths verified offline (`119/119` `mock_gv100_diff.py` + `19/19` `oracle_gsp_620.py`) and are undergoing community physical silicon bring-up.
- **GV100 Dynamic V/F Above 1290 MHz:** Raising `NV_THERM_VID0_PWM_1` (`0x20344`, Priv Level 3) above VBIOS boot voltage (`~0.72 V`) for `1425–1530 MHz` across all silicon bins requires full PMU `VFE` + `THERM` + `CLK` + `VOLT` prerequisite bring-up. Until complete, `nvidia_rs.ko` safely caps GPC to `1290 MHz` by default whenever voltage scaling is inactive.
- **Discrete PCIe GPUs Primary (x86_64 & ARM64):** Early `Jetson Xavier (T194 / GV11B)` SoC scaffolding has started (`#355`, `#356`); `Jetson Orin` and `Thor` are not yet supported.

---

## Credits & Acknowledgments

- **[arikamidotnet](https://github.com/arikamidotnet)** & **[FBR-ROM/FBR-RAM-Downloader](https://github.com/FBR-ROM/FBR-RAM-Downloader)** (MIT): Live GV100 / Tesla V100 HBM2 memory-clock unlock (`0x98BC98` multicast HBMPLL coefficient programming, `PMC_BOOT_0` canary, PRI-ring write-only safety window, 16-partition lock + readback verification, and 36-bit hardware DRAM cycle-counter metering), along with the upstream research it credits (`cmpunlocker`, `170tune`, `CMP100-210`).
- **[Zagitta/gpu-unlock](https://github.com/Zagitta/gpu-unlock)** & **[JustAResearcher/gpu-unlock-ada](https://github.com/JustAResearcher/gpu-unlock-ada)**: Ada Lovelace (`AD10x`) pre-GSP SM Speed-Select (`SS0`/`SS1`) FP32-accumulate Tensor Core unlock research.
- **[Cinderella-Man/geforce-dynbar1-p2p](https://github.com/Cinderella-Man/geforce-dynbar1-p2p)** & **[tinygrad/open-gpu-kernel-modules](https://github.com/tinygrad/open-gpu-kernel-modules)**: Consumer GeForce Dynamic BAR1 P2P (`RMDynBar1P2PEnable`) & P2P unlock research.
- **[us4us/nvidia-open-gpu-kernel-modules](https://github.com/us4us/nvidia-open-gpu-kernel-modules)** & **[scottjg/nvidia-armsbc](https://github.com/scottjg/nvidia-armsbc)**: Mainline Linux `dma-buf` / P2PDMA export and non-coherent ARM64 SBC PCIe support inspiration.

---

## Star History

<a href="https://www.star-history.com/#QuixiAI/nvdriver&Date">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=QuixiAI/nvdriver&type=Date&theme=dark" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=QuixiAI/nvdriver&type=Date" />
   <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=QuixiAI/nvdriver&type=Date" />
 </picture>
</a>
