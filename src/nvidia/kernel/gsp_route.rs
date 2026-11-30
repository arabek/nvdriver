//! Per-GPU routing of RM escapes for GA10x GPUs whose GSP-RM runs through `ga102_gsp.c`.
//!
//! Every escape goes to nvdriver's own server (`ControlNode`) as before; nothing is forwarded wholesale any more.
//! Devices (0x80) and subdevices (0x2080) made on a GPU with such a GSP-RM session are mirrored into GSP-RM with
//! the same client / object handles (the client itself is created there on first use, as NVIDIA's kernel-side RM
//! does for its `RS_FLAGS_ALLOC_RPC_TO_PHYS_RM` classes). Controls aimed at a mirrored object go to GSP-RM; when GSP-RM
//! answers `NV_ERR_NOT_SUPPORTED` the native answer is used. Frees and file closes are mirrored. All entry points run
//! under the RM API node mutex.
use core::ffi::c_void;

use crate::rmapi_node::Node;

extern "C" {
    fn nv_rs_ga102_rm_alloc(
        pci: *mut c_void,
        client: u32,
        parent: u32,
        object: u32,
        cls: u32,
        params: *mut u8,
        len: u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_rm_control(
        pci: *mut c_void,
        client: u32,
        object: u32,
        cmd: u32,
        params: *mut u8,
        len: u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_rm_free(pci: *mut c_void, client: u32, parent: u32, object: u32, status: *mut u32) -> i32;
    fn nv_rs_gsp_route_log(kind: u32, a: u32, b: u32, c: u32, d: u32);
    fn nv_rs_ga102_time_correlation(pci: *mut c_void, params: *mut u8, len: u32, status: *mut u32) -> i32;
    fn nv_rs_ga102_vas_kernel_side(pci: *mut c_void, client: u32, object: u32, root: *mut u64, status: *mut u32) -> i32;
    fn nv_rs_ga102_tsg_alloc(pci: *mut c_void, client: u32, parent: u32, object: u32, params: *mut u8, len: u32, status: *mut u32) -> i32;
    fn nv_rs_ga102_ctxshare_alloc(pci: *mut c_void, client: u32, parent: u32, object: u32, params: *mut u8, len: u32, status: *mut u32) -> i32;
    fn nv_rs_ga102_channel_alloc(
        pci: *mut c_void,
        client: u32,
        parent: u32,
        object: u32,
        params: *mut u8,
        len: u32,
        userd_pa: u64,
        err_pa: u64,
        chid: *mut u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_gr_object_alloc(
        pci: *mut c_void,
        client: u32,
        subdevice: u32,
        parent: u32,
        object: u32,
        class: u32,
        params: *mut u8,
        len: u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_obj_free(pci: *mut c_void, client: u32, object: u32);
    fn nv_rs_ga102_work_submit_token(pci: *mut c_void, client: u32, object: u32, token: *mut u32) -> i32;
    fn nv_rs_ga102_channel_chid(pci: *mut c_void, client: u32, object: u32, chid: *mut u32) -> i32;
    fn nv_rs_ga102_kernel_view(pci: *mut c_void, cmd: u32, params: *mut u8, len: u32) -> i32;
    fn nv_rs_ga102_bar1(pci: *mut c_void, phys: *mut u64, mapped: *mut u64) -> i32;
    fn nv_rs_ga102_set_page_directory(
        pci: *mut c_void,
        client: u32,
        device: u32,
        vas: u32,
        root: u64,
        entries: u32,
        sysmem: u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_unset_page_directory(pci: *mut c_void, client: u32, device: u32, vas: u32, status: *mut u32) -> i32;
    fn nv_rs_ga102_tlb_invalidate(pci: *mut c_void, pdb: u64) -> i32;
    fn nv_rs_ga102_channel_info(
        pci: *mut c_void,
        client: u32,
        handle: u32,
        runlist: *mut u32,
        tsg: *mut u32,
        ids: *mut u32,
        pa: *mut u64,
        size: *mut u64,
        n: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_bind_channel(
        pci: *mut c_void,
        client: u32,
        subdevice: u32,
        handle: u32,
        ids: *const u32,
        vas: *const u64,
        n: u32,
        status: *mut u32,
    ) -> i32;
    fn nv_rs_ga102_client_free(pci: *mut c_void, client: u32);
    fn nv_rs_rmapi_os_page_phys(token: u64, page_index: u64, phys: *mut u64) -> u32;
    fn nv_rs_ga102_events_arm(pci: *mut c_void, gpu: u32);
    fn nv_rs_ga102_stop_channel(pci: *mut c_void, client: u32, subdevice: u32, handle: u32) -> i32;
    fn nv_rs_rmapi_file_post(owner: u64);
}

/// log kinds (ga102_glue.c prints them)
const LOG_CTRL: u32 = 1;
const LOG_CTRL_NATIVE: u32 = 2;
const LOG_ALLOC: u32 = 3;
const LOG_FREE: u32 = 4;
const LOG_CTRL_KERNEL: u32 = 6;
const LOG_KERNEL_SIDE: u32 = 8;

const CLASS_ROOT: u32 = 0;

#[derive(Clone, Copy)]
struct Mirror {
    used: bool,
    gpu: u32,
    owner: u64,
    client: u32,
    parent: u32,
    object: u32,
    class: u32,
}

const EMPTY: Mirror = Mirror { used: false, gpu: 0, owner: 0, client: 0, parent: 0, object: 0, class: 0 };
const MAX_MIRRORS: usize = 1024;
static mut MIRRORS: [Mirror; MAX_MIRRORS] = [EMPTY; MAX_MIRRORS];

fn table() -> &'static mut [Mirror; MAX_MIRRORS] {
    unsafe { &mut *core::ptr::addr_of_mut!(MIRRORS) }
}

fn rd(b: &[u8], off: usize) -> u32 {
    if off + 4 > b.len() {
        return 0;
    }
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

fn wr(b: &mut [u8], off: usize, v: u32) {
    if off + 4 <= b.len() {
        b[off..off + 4].copy_from_slice(&v.to_le_bytes());
    }
}

/// Byte loops instead of slice fill / copy: those become memset / memcpy calls through the GOT, which the kernel's
/// module loader refuses (nvdriver's own `*_novec` helpers do the same).
fn zero(b: &mut [u8]) {
    for x in b.iter_mut() {
        *x = core::hint::black_box(0);
    }
}

fn copy(dst: &mut [u8], src: &[u8]) {
    for (d, s) in dst.iter_mut().zip(src.iter()) {
        *d = core::hint::black_box(*s);
    }
}

/// Parameter scratch for the GSP-side allocations (all callers hold the RM API node mutex).
static mut SCRATCH: [u8; 4096] = [0; 4096];

fn scratch(len: usize) -> &'static mut [u8] {
    let b = unsafe { &mut *core::ptr::addr_of_mut!(SCRATCH) };
    let b = &mut b[..len];
    zero(b);
    b
}

fn find(client: u32, object: u32) -> Option<Mirror> {
    table().iter().find(|m| m.used && m.client == client && m.object == object).copied()
}

fn add(m: Mirror) -> bool {
    match table().iter_mut().find(|e| !e.used) {
        Some(slot) => {
            *slot = Mirror { used: true, ..m };
            true
        }
        None => false,
    }
}

/// Drops `object` of `client` and every mirror below it (repeated passes: no temporaries); the GA10x kernel-side
/// state of each (channel groups, channels) goes with it.
unsafe fn drop_subtree(pci: *mut c_void, client: u32, object: u32) {
    let t = table();
    for e in t.iter_mut() {
        if e.used && e.client == client && e.object == object {
            e.used = false;
            nv_rs_ga102_obj_free(pci, client, object);
        }
    }
    loop {
        let mut changed = false;
        for i in 0..t.len() {
            let e = t[i];
            if !e.used || e.client != client || e.class == CLASS_ROOT {
                continue;
            }
            let parent_present = t.iter().any(|p| p.used && p.client == client && p.object == e.parent);
            if !parent_present {
                t[i].used = false;
                nv_rs_ga102_obj_free(pci, client, e.object);
                changed = true;
            }
        }
        if !changed {
            break;
        }
    }
}

fn drop_client(client: u32) {
    for e in table().iter_mut() {
        if e.used && e.client == client {
            e.used = false;
        }
    }
}

/// Forgets every mirror of `gpu` (its GSP-RM session ended).
pub(crate) fn forget_gpu(gpu: u32) {
    for e in table().iter_mut() {
        if e.used && e.gpu == gpu {
            e.used = false;
        }
    }
}

unsafe fn ensure_client(pci: *mut c_void, gpu: u32, client: u32, owner: u64) -> bool {
    if find(client, client).is_some() {
        return true;
    }
    // NV0000_ALLOC_PARAMETERS: hClient, processID, processName[100], pOsPidInfo (8-aligned): 120 bytes
    let p = scratch(120);
    wr(p, 0, client);
    wr(p, 4, u32::MAX);
    copy(&mut p[8..17], b"nvidia_rs");
    let mut st = 0u32;
    let rc = nv_rs_ga102_rm_alloc(pci, client, 0, client, CLASS_ROOT, p.as_mut_ptr(), p.len() as u32, &mut st);
    nv_rs_gsp_route_log(LOG_ALLOC, client, client, CLASS_ROOT, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
    if rc != 0 || st != 0 {
        return false;
    }
    add(Mirror { used: true, gpu, owner, client, parent: 0, object: client, class: CLASS_ROOT })
}

/// Before native execution: a control aimed at a mirrored device / subdevice goes to GSP-RM.
/// `Some(ioctl result)` when handled.
pub(crate) unsafe fn pre(escape: u32, top: &mut [u8], params: &mut [u8], nested: &mut [u8]) -> Option<i32> {
    if escape != 0x2a || top.len() < 32 {
        return None;
    }
    let (client, object, cmd) = (rd(top, 0), rd(top, 4), rd(top, 8));
    let m = find(client, object)?;
    if m.class == CLASS_ROOT {
        return None;
    }
    let pci = crate::gsp_bringup::external_session_pci(m.gpu)?;
    let mut st = 0u32;
    // Kernel-side controls (NVIDIA's split) answered here.
    if cmd == 0xc36f_0108 && m.class == 0xc56f && params.len() >= 4 {
        // NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: runlist << 16 | ChID (kfifoGenerateWorkSubmitTokenHal_GA100)
        let mut token = 0u32;
        let rc = nv_rs_ga102_work_submit_token(pci, client, object, &mut token);
        if rc == 0 {
            wr(params, 0, token);
            wr(top, 28, 0);
            nv_rs_gsp_route_log(LOG_CTRL_KERNEL, object, cmd, token, 0);
            return Some(0);
        }
    }
    if cmd == 0x0080_170d && m.class == 0x80 && params.len() >= 4 {
        // NV0080_CTRL_CMD_FIFO_GET_CHANNELLIST: the ChIDs of the listed channels (nvdriver's adapter gives the handle
        // list as nested words and takes the ChIDs back in place); GA10x channels are ours (kernel side)
        let count = rd(params, 0) as usize;
        if count == 0 || nested.len() < count * 4 {
            return None;
        }
        for i in 0..count {
            let mut chid = u32::MAX;
            let h = rd(nested, 4 * i);
            if nv_rs_ga102_channel_chid(pci, client, h, &mut chid) != 0 {
                chid = u32::MAX;
            }
            wr(nested, 4 * i, chid);
        }
        wr(top, 28, 0);
        nv_rs_gsp_route_log(LOG_CTRL_KERNEL, object, cmd, count as u32, 0);
        return Some(0);
    }
    if cmd == 0x2080_1218 && params.len() >= 16 {
        if let Some(total) = ctx_buffer_total(client, rd(params, 0)) {
            wr(params, 8, total as u32);
            wr(params, 12, (total >> 32) as u32);
            wr(top, 28, 0);
            nv_rs_gsp_route_log(LOG_CTRL_KERNEL, object, cmd, total as u32, 0);
            return Some(0);
        }
    }
    if cmd == 0x2080_0406 {
        // NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO: CPU clocks are not visible to GSP-RM
        if nv_rs_ga102_time_correlation(pci, params.as_mut_ptr(), params.len() as u32, &mut st) == 0 {
            wr(top, 28, st);
            nv_rs_gsp_route_log(LOG_CTRL_KERNEL, object, cmd, params.len() as u32, st);
            return Some(0);
        }
    }
    if cmd == 0x2080_1201 && params.len() >= 32 {
        // NV2080_CTRL_CMD_GR_GET_INFO: its list is behind a user pointer (nested); GSP-RM gets GR_GET_INFO_V2
        // (0x20801228: count, 58 inline {index, data}, route info at +472; 488 bytes).
        let n = rd(params, 0) as usize;
        if n > 58 || nested.len() < n * 8 {
            wr(top, 28, 0x1f);
            return Some(0);
        }
        let v2 = scratch(488);
        wr(v2, 0, n as u32);
        for i in 0..n {
            wr(v2, 4 + i * 8, rd(nested, i * 8));
        }
        copy(&mut v2[472..488], &params[16..32]);
        let rc = nv_rs_ga102_rm_control(pci, client, object, 0x2080_1228, v2.as_mut_ptr(), 488, &mut st);
        if rc == 0 && st == 0 {
            for i in 0..n {
                wr(nested, i * 8 + 4, rd(v2, 4 + i * 8 + 4));
            }
        }
        if rc != 0 {
            st = 0x40; // NV_ERR_INVALID_STATE
        }
        wr(top, 28, st);
        nv_rs_gsp_route_log(LOG_CTRL, object, cmd, n as u32, st);
        return Some(0);
    }
    if !nested.is_empty() {
        return None; // other controls with user pointers: native
    }
    let rc = nv_rs_ga102_rm_control(pci, client, object, cmd, params.as_mut_ptr(), params.len() as u32, &mut st);
    // Any GSP-RM error: nvdriver's own answer (kernel-side controls, e.g. GPU / CPU time correlation, live there).
    if rc != 0 || st != 0 {
        nv_rs_gsp_route_log(LOG_CTRL_NATIVE, object, cmd, params.len() as u32, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
        return None;
    }
    if cmd == 0x2080_0170 || cmd == 0x2080_2a0a {
        // answers NVIDIA's kernel side shapes from GSP-RM's (engines it exposes, CE roles)
        let _ = nv_rs_ga102_kernel_view(pci, cmd, params.as_mut_ptr(), params.len() as u32);
    }
    wr(top, 28, st);
    nv_rs_gsp_route_log(LOG_CTRL, object, cmd, params.len() as u32, st);
    if cmd == 0x906f_0101 && params.len() >= 16 {
        // what GSP-RM answered (hObject, classEngineID, classID, engineID)
        nv_rs_gsp_route_log(LOG_CTRL, rd(params, 0), rd(params, 4), rd(params, 8), rd(params, 12));
    }
    Some(0)
}

fn err(rc: i32, st: u32) -> u32 {
    if rc != 0 {
        0x8000_0000 | rc as u32
    } else {
        st
    }
}

/// After a successful native execution: mirror device / subdevice allocations and frees into GSP-RM, and give the
/// GSP-RM objects of a GA10x GPU their kernel-side parts (NVIDIA's split: memory and page tables on the CPU side).
/// A GSP-RM failure is returned to the caller in the escape's status.
pub(crate) unsafe fn post(node: &mut Node, escape: u32, top: &mut [u8], params: &mut [u8], owner: u64, value: i32) {
    if value != 0 {
        return;
    }
    match escape {
        0x2b if top.len() >= 0x20 => {
            let st_off = if top.len() >= 0x30 { 40 } else { 28 };
            if rd(top, st_off) != 0 {
                return;
            }
            let (client, parent, object, class) = (rd(top, 0), rd(top, 4), rd(top, 8), rd(top, 12));
            match class {
                0x80 => {
                    let Some(entry) = node.classes.find(client, object) else { return };
                    let gpu = entry.gpu_id;
                    let Some(pci) = crate::gsp_bringup::external_session_pci(gpu) else { return };
                    if !ensure_client(pci, gpu, client, owner) {
                        return;
                    }
                    // NV0080_ALLOC_PARAMETERS (56 bytes): GSP-RM has one device, 0; no shared / target clients.
                    let p = scratch(56);
                    copy(p, params);
                    wr(p, 0, 0);
                    wr(p, 4, 0);
                    wr(p, 8, 0);
                    wr(p, 12, 0);
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), p.len() as u32, &mut st);
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
                    if rc == 0 && st == 0 {
                        add(Mirror { used: true, gpu, owner, client, parent, object, class });
                    }
                }
                0x2080 => {
                    let Some(dev) = find(client, parent) else { return };
                    let Some(pci) = crate::gsp_bringup::external_session_pci(dev.gpu) else { return };
                    let p = scratch(4); // NV2080_ALLOC_PARAMETERS: subDeviceId 0
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), p.len() as u32, &mut st);
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
                    if rc == 0 && st == 0 {
                        add(Mirror { used: true, gpu: dev.gpu, owner, client, parent, object, class });
                    }
                }
                // FERMI_VASPACE_A: forwarded with the user's parameters (NV_VASPACE_ALLOCATION_PARAMETERS, 0x38 bytes).
                // One UVM will own (flags & IS_EXTERNALLY_OWNED 0x8) gets its page directory from UVM later
                // (NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY); any other gets ours, with GSP-RM's reserved range.
                0x90f1 => {
                    let Some(par) = find(client, parent) else { return };
                    let Some(pci) = crate::gsp_bringup::external_session_pci(par.gpu) else { return };
                    let p = scratch(0x38);
                    let n = params.len().min(0x38);
                    copy(&mut p[..n], &params[..n]);
                    let flags = rd(p, 4);
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), 0x38, &mut st);
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, err(rc, st));
                    if rc != 0 || st != 0 {
                        wr(top, st_off, if rc != 0 { 0x40 } else { st });
                        return;
                    }
                    add(Mirror { used: true, gpu: par.gpu, owner, client, parent, object, class });
                    if flags & 0x8 == 0 {
                        let (mut root, mut st2) = (0u64, 0u32);
                        let rc2 = nv_rs_ga102_vas_kernel_side(pci, client, object, &mut root, &mut st2);
                        nv_rs_gsp_route_log(LOG_KERNEL_SIDE, object, 0x90f1_0106, (root >> 12) as u32, err(rc2, st2));
                        if rc2 != 0 || st2 != 0 {
                            wr(top, st_off, if rc2 != 0 { 0x40 } else { st2 });
                        }
                    }
                }
                // Channel group, context share, channel, compute and copy objects: GSP-RM's, with the kernel-side parts
                // NVIDIA's kernel side adds (ga102_glue.c); nvdriver keeps a plain child for the handle.
                0xa06c | 0x9067 | 0xc56f | 0xc7c0 | 0xc7b5 => {
                    let Some(par) = find(client, parent) else { return };
                    let Some(pci) = crate::gsp_bringup::external_session_pci(par.gpu) else { return };
                    let len = params.len().min(0x400);
                    let p = scratch(len);
                    copy(p, &params[..len]);
                    let mut st = 0u32;
                    let rc = match class {
                        0xa06c => nv_rs_ga102_tsg_alloc(pci, client, parent, object, p.as_mut_ptr(), len as u32, &mut st),
                        0x9067 => nv_rs_ga102_ctxshare_alloc(pci, client, parent, object, p.as_mut_ptr(), len as u32, &mut st),
                        0xc56f => {
                            // USERD: hUserdMemory[0] (+0x20) + userdOffset[0] (+0x40) in video memory; the error
                            // notifier: hObjectError (+0) in system memory (its first page).
                            let userd = node.classes.memory.find(client, rd(p, 0x20));
                            let userd_pa = match userd.map(|m| m.backing) {
                                Some(nv_rs_core::rmapi::memory::Backing::Video { offset, .. }) => {
                                    offset + (rd(p, 0x40) as u64 | (rd(p, 0x44) as u64) << 32)
                                }
                                _ => 0,
                            };
                            let mut err_pa = 0u64;
                            if let Some(m) = node.classes.memory.find(client, rd(p, 0)) {
                                if let nv_rs_core::rmapi::memory::Backing::System { pages, .. } = m.backing {
                                    let _ = nv_rs_rmapi_os_page_phys(pages, 0, &mut err_pa);
                                }
                            }
                            if userd_pa == 0 {
                                st = 0x1f; // NV_ERR_INVALID_ARGUMENT: USERD must be video memory here
                                0
                            } else {
                                let mut chid = 0u32;
                                nv_rs_ga102_channel_alloc(pci, client, parent, object, p.as_mut_ptr(), len as u32, userd_pa, err_pa, &mut chid, &mut st)
                            }
                        }
                        0xc7c0 => {
                            let sub = table().iter().find(|m| m.used && m.client == client && m.class == 0x2080 && m.gpu == par.gpu).map(|m| m.object);
                            match sub {
                                Some(sub) => nv_rs_ga102_gr_object_alloc(pci, client, sub, parent, object, class, p.as_mut_ptr(), len as u32, &mut st),
                                None => -22,
                            }
                        }
                        _ => nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), len as u32, &mut st),
                    };
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, err(rc, st));
                    if rc != 0 || st != 0 {
                        wr(top, st_off, if rc != 0 { 0x40 } else { st });
                        return;
                    }
                    // what the caller gets back: the context share's subcontext id, a channel's ChID only (the
                    // kernel-side fields of NV_CHANNEL_ALLOC_PARAMS stay ours, as with NVIDIA's kernel side)
                    match class {
                        0xc56f => wr(params, 0x84, rd(p, 0x84)),
                        0x9067 => wr(params, 8, rd(p, 8)),
                        _ => {}
                    }
                    add(Mirror { used: true, gpu: par.gpu, owner, client, parent, object, class });
                }
                // Events (NV01_EVENT_OS_EVENT) and the debugger (GT200_DEBUGGER) below GSP-RM objects: forwarded as
                // NVIDIA's kernel side does (an event's OS-event pointer stays kernel-side: data 0). An event GSP-RM
                // refuses keeps nvdriver's own answer.
                0x79 | 0x83de => {
                    let Some(par) = find(client, parent) else { return };
                    let Some(pci) = crate::gsp_bringup::external_session_pci(par.gpu) else { return };
                    // A non-stall event on the subdevice (GR0, CE..): the GPU's non-stall watcher runs (ga102_glue.c).
                    if class == 0x79 && par.class == 0x2080 && rd(params, 12) & 0x0800_0000 != 0 {
                        nv_rs_ga102_events_arm(pci, par.gpu);
                    }
                    let len = params.len().min(0x400);
                    let p = scratch(len);
                    copy(p, &params[..len]);
                    if class == 0x79 && len >= 0x18 {
                        wr(p, 0x10, 0);
                        wr(p, 0x14, 0);
                    }
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), len as u32, &mut st);
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, err(rc, st));
                    if rc != 0 || st != 0 {
                        if class != 0x79 {
                            wr(top, st_off, if rc != 0 { 0x40 } else { st });
                        }
                        return;
                    }
                    add(Mirror { used: true, gpu: par.gpu, owner, client, parent, object, class });
                }
                // Pure GSP-side objects below a mirrored subdevice: NV2081_BINAPI.
                0x2081 => {
                    let Some(sub) = find(client, parent) else { return };
                    let Some(pci) = crate::gsp_bringup::external_session_pci(sub.gpu) else { return };
                    let p = scratch(params.len().min(256));
                    copy(p, params);
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_alloc(pci, client, parent, object, class, p.as_mut_ptr(), p.len() as u32, &mut st);
                    nv_rs_gsp_route_log(LOG_ALLOC, client, object, class, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
                    if rc == 0 && st == 0 {
                        add(Mirror { used: true, gpu: sub.gpu, owner, client, parent, object, class });
                    }
                }
                _ => {}
            }
        }
        0x29 if top.len() >= 16 => {
            if rd(top, 12) != 0 {
                return;
            }
            let (root, parent, object) = (rd(top, 0), rd(top, 4), rd(top, 8));
            if object == root {
                free_client(root);
            } else if let Some(m) = find(root, object) {
                if let Some(pci) = crate::gsp_bringup::external_session_pci(m.gpu) {
                    let mut st = 0u32;
                    let rc = nv_rs_ga102_rm_free(pci, root, parent, object, &mut st);
                    nv_rs_gsp_route_log(LOG_FREE, root, object, m.class, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
                    // The kernel-side state (and video memory) goes only when GSP-RM answered the free; after a
                    // transport failure it may still use it, so that stays (a leak, not a reuse).
                    drop_subtree(if rc == 0 { pci } else { core::ptr::null_mut() }, root, object);
                } else {
                    drop_subtree(core::ptr::null_mut(), root, object);
                }
            }
        }
        _ => {}
    }
}

unsafe fn free_client(client: u32) {
    if let Some(m) = find(client, client) {
        if let Some(pci) = crate::gsp_bringup::external_session_pci(m.gpu) {
            let mut st = 0u32;
            let rc = nv_rs_ga102_rm_free(pci, client, 0, client, &mut st);
            nv_rs_gsp_route_log(LOG_FREE, client, client, CLASS_ROOT, if rc != 0 { 0x8000_0000 | rc as u32 } else { st });
            if rc == 0 {
                nv_rs_ga102_client_free(pci, client);
            }
        }
    }
    drop_client(client);
}

/// A file was released: its clients go, in GSP-RM too.
pub(crate) unsafe fn close(owner: u64) {
    while let Some(c) = table().iter().find(|e| e.used && e.class == CLASS_ROOT && e.owner == owner).map(|e| e.client) {
        free_client(c);
    }
}

// ---- RM events (GA10x and GV100) ----

/// Event slots of ga102_glue.c's non-stall interrupt services: bit 0 = GR0 (subdevice notifier NV2080_NOTIFIERS_GR0
/// 12), bits 1..10 = CE0..9 (NV2080_NOTIFIERS_CE0 23..32).
fn event_slot(index: u32) -> Option<u32> {
    match index {
        12 => Some(0),
        23..=32 => Some(1 + index - 23),
        _ => None,
    }
}

/// The non-stall interrupts of nvdriver's GPU `gpu` whose slots are in `mask` happened: every OS-event file with a
/// non-stall event registered for one of them on a subdevice of `gpu` (nvdriver's own object table says which GPU) is
/// posted (engineNonStallIntrNotify -> nv_post_event: dataless, the file's poll reports it). Returns the number of
/// non-stall events registered on the GPU for any slot (0: a poller may stop). Runs under the RM API node mutex
/// (rmapi_node.c, nv_rs_rmapi_engine_events).
#[no_mangle]
pub unsafe extern "C" fn nv_rs_gpu_events(node: *mut c_void, gpu: u32, mask: u32) -> u32 {
    if node.is_null() {
        return 0;
    }
    let node = &*(node as *mut Node);
    let events = &node.classes.events;
    let mut registered = 0u32;
    for e in events.events.iter().flatten() {
        if !e.nonstall {
            continue;
        }
        let Some(slot) = event_slot(e.notify_index & 0xffff) else { continue };
        match node.classes.find(e.client, e.source) {
            Some(entry) if entry.gpu_id == gpu => {}
            _ => continue,
        }
        registered += 1;
        if mask & (1 << slot) == 0 {
            continue;
        }
        if let Some(os) = events.os.iter().flatten().find(|o| o.serial == e.record) {
            nv_rs_rmapi_file_post(os.file);
        }
    }
    registered
}

// ---- for nvdriver's UVM node (/dev/nvidia-rs-uvm) on a GA10x GPU ----

/// UVM stops a channel (`stop_channel_context`, before it unmaps the channel's buffers): a GA10x channel lives in
/// GSP-RM, so the stop and the eviction of its GR context go there (ga102_glue.c `nv_rs_ga102_stop_channel`). False:
/// not a GA10x channel.
pub(crate) unsafe fn ga10x_stop_channel(client: u32, handle: u32) -> bool {
    let Some(m) = find(client, handle) else { return false };
    if m.class != 0xc56f {
        return false;
    }
    let Some(pci) = crate::gsp_bringup::external_session_pci(m.gpu) else { return true };
    let sub = table()
        .iter()
        .find(|s| s.used && s.client == client && s.class == 0x2080 && s.gpu == m.gpu)
        .map_or(0, |s| s.object);
    let _ = nv_rs_ga102_stop_channel(pci, client, sub, handle);
    true
}

/// True when `gpu` is driven through a ga102_gsp.c GSP-RM session.
pub(crate) fn ga10x_gpu(gpu: u32) -> bool {
    crate::gsp_bringup::external_session_pci(gpu).is_some()
}

/// A leaf PTE for a GA10x GPU: Volta kinds UVM uses mapped to Ampere's (GENERIC_16BX2 0xfe -> GENERIC_MEMORY 0x06,
/// SMSKED_MESSAGE 0xca -> 0x0f; NVIDIA's Ampere dev_mmu.h).
pub(crate) fn ga10x_kind(gpu: u32, pte: u64) -> u64 {
    if pte & 1 == 0 || !ga10x_gpu(gpu) {
        return pte;
    }
    let kind = match (pte >> 56) & 0xff {
        0xfe => 0x06,
        0xca => 0x0f,
        k => k,
    };
    (pte & !(0xffu64 << 56)) | (kind << 56)
}

/// TLB invalidate of a GA10x GPU (all PDBs, through NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE). False: not one.
pub(crate) unsafe fn ga10x_flush(gpu: u32) -> bool {
    match crate::gsp_bringup::external_session_pci(gpu) {
        Some(pci) => {
            let _ = nv_rs_ga102_tlb_invalidate(pci, 0);
            true
        }
        None => false,
    }
}

/// The UVM page directory of an externally owned VA space of a GA10x GPU: NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY
/// (root, 4 PDE3 entries, aperture) or UNSET_PAGE_DIRECTORY in GSP-RM, on the device above the space.
pub(crate) unsafe fn ga10x_page_directory(
    client: u32,
    vas: u32,
    root: Option<u64>,
    sysmem: bool,
) -> Option<nv_rs_abi::NvStatus> {
    let m = find(client, vas)?;
    if m.class != 0x90f1 {
        return None;
    }
    let pci = crate::gsp_bringup::external_session_pci(m.gpu)?;
    let device = match find(client, m.parent) {
        Some(p) if p.class == 0x2080 => p.parent,
        Some(p) => p.object,
        None => return None,
    };
    let mut st = 0u32;
    let rc = match root {
        Some(r) => nv_rs_ga102_set_page_directory(pci, client, device, vas, r, 4, sysmem as u32, &mut st),
        None => nv_rs_ga102_unset_page_directory(pci, client, device, vas, &mut st),
    };
    nv_rs_gsp_route_log(
        LOG_KERNEL_SIDE,
        vas,
        if root.is_some() { 0x0080_1813 } else { 0x0080_1814 },
        (root.unwrap_or(0) >> 12) as u32,
        err(rc, st),
    );
    Some(nv_rs_abi::NvStatus(if rc != 0 { 0x40 } else { st }))
}

/// UVM_REGISTER_CHANNEL on a GA10x channel: `(runlist, tsg id, resource count)` with the context buffers by
/// PROMOTE_CTX id (bit 63 of the address: system memory).
pub(crate) unsafe fn ga10x_channel(
    client: u32,
    handle: u32,
    ids: &mut [u32; 12],
    pa: &mut [u64; 12],
    size: &mut [u64; 12],
) -> Option<(u32, u32, usize)> {
    let m = find(client, handle)?;
    if m.class != 0xc56f {
        return None;
    }
    let pci = crate::gsp_bringup::external_session_pci(m.gpu)?;
    let (mut runlist, mut tsg, mut n) = (0u32, 0u32, 0u32);
    let rc = nv_rs_ga102_channel_info(
        pci,
        client,
        handle,
        &mut runlist,
        &mut tsg,
        ids.as_mut_ptr(),
        pa.as_mut_ptr(),
        size.as_mut_ptr(),
        &mut n,
    );
    if rc != 0 {
        return None;
    }
    nv_rs_gsp_route_log(LOG_KERNEL_SIDE, handle, 0x7576_0001, n, runlist);
    Some((runlist, tsg, (n as usize).min(12)))
}

/// The binding of a GA10x channel's context buffers at the VAs UVM chose: PROMOTE_CTX with VAs in GSP-RM.
/// `(status, gpu)`.
pub(crate) unsafe fn ga10x_bind(client: u32, handle: u32, resources: &[(u32, u64)]) -> Option<(u32, u32)> {
    let m = find(client, handle)?;
    if m.class != 0xc56f {
        return None;
    }
    let pci = crate::gsp_bringup::external_session_pci(m.gpu)?;
    if resources.is_empty() {
        // a channel without a GR context (copy engines): nothing to bind (NVIDIA's UVM sends no PROMOTE_CTX either)
        return Some((0, m.gpu));
    }
    let sub = table()
        .iter()
        .find(|e| e.used && e.client == client && e.class == 0x2080 && e.gpu == m.gpu)
        .map(|e| e.object)?;
    let mut ids = [0u32; 16];
    let mut vas = [0u64; 16];
    let n = resources.len().min(16);
    for i in 0..n {
        ids[i] = resources[i].0;
        vas[i] = resources[i].1;
    }
    let mut st = 0u32;
    let rc = nv_rs_ga102_bind_channel(pci, client, sub, handle, ids.as_ptr(), vas.as_ptr(), n as u32, &mut st);
    Some((if rc != 0 { 0x40 } else { st }, m.gpu))
}

/// A debug line through the route log (kind 8, "kernel-side").
pub(crate) fn ga10x_log(a: u32, b: u32, c: u32, d: u32) {
    unsafe { nv_rs_gsp_route_log(LOG_KERNEL_SIDE, a, b, c, d) };
}

/// NV2080_CTRL_CMD_GR_GET_CTX_BUFFER_SIZE (hChannel, totalBufferSize): the sum of the channel's context buffers
/// (kernel side: kgrctxGetTotalCtxBufferSize). Out of line: keeps `pre`'s stack small.
#[inline(never)]
unsafe fn ctx_buffer_total(client: u32, channel: u32) -> Option<u64> {
    let (mut ids, mut pa, mut size) = ([0u32; 12], [0u64; 12], [0u64; 12]);
    let (_, _, n) = ga10x_channel(client, channel, &mut ids, &mut pa, &mut size)?;
    Some(size[..n].iter().sum())
}

/// UVM_REGISTER_CHANNEL on a GA10x channel, out of line (keeps nvdriver's generic `register_channel` frame small):
/// fills `out` with the channel's runlist, TSG and context buffers; false when the channel is not a GA10x one.
#[inline(never)]
pub(crate) unsafe fn ga10x_retain_into(client: u32, object: u32, out: &mut nv_rs_core::uvm::va_space::ChannelInfo) -> bool {
    let (mut ids, mut pa, mut size) = ([0u32; 12], [0u64; 12], [0u64; 12]);
    let Some((runlist, tsg, n)) = ga10x_channel(client, object, &mut ids, &mut pa, &mut size) else {
        return false;
    };
    out.token = (u64::from(client) << 32) | u64::from(object);
    out.runlist_id = runlist;
    out.tsg = Some(tsg);
    for i in 0..n.min(out.resources.len()) {
        out.resources[i] = nv_rs_core::uvm::va_space::ChannelResource {
            id: ids[i],
            descriptor: pa[i],
            alignment: 4096,
            size: size[i],
            page_size: 4096,
        };
    }
    out.resource_count = n.min(out.resources.len());
    true
}

/// Bytes of a V100's video memory its BAR1 identity window maps from 0 (nvdriver's own window is 0x7fe0_0000;
/// `LiveEngine::extend_bar1_identity` widens it at activation and records it here; 0 = back to nvdriver's).
static mut V100_IDENTITY: [(u32, u64); 8] = [(0, 0); 8];

pub(crate) fn v100_set_identity(gpu: u32, bytes: u64) {
    let t = unsafe { &mut *core::ptr::addr_of_mut!(V100_IDENTITY) };
    let slot = t.iter().position(|e| e.0 == gpu).or_else(|| t.iter().position(|e| e.0 == 0));
    if let Some(i) = slot {
        t[i] = if bytes == 0 { (0, 0) } else { (gpu, bytes) };
    }
    unsafe { nv_rs_gsp_route_log(LOG_KERNEL_SIDE, gpu, 0xba51_1d00, (bytes >> 20) as u32, 0) };
}

fn v100_identity(gpu: u32) -> u64 {
    let t = unsafe { &*core::ptr::addr_of!(V100_IDENTITY) };
    t.iter().find(|e| e.0 == gpu && e.1 != 0).map_or(0x7fe0_0000, |e| e.1)
}

/// P2P between GPUs one of which is a GA10x: the bus address of `owner`'s video memory at `vram_off` (`len` bytes)
/// through its BAR1 identity window (the GA10x one maps all of VRAM; a V100's nvdriver window its first 0x7fe0_0000
/// bytes, all of its user video memory once `LiveEngine::extend_bar1_identity` ran: `v100_identity`). The mapping GPU's PTEs then point there with
/// the system-memory aperture: a PCIe write to the peer's BAR, as DRMShare does (no mailbox, nothing asked of GSP-RM).
/// None: not such a pair, or outside the window.
pub(crate) unsafe fn ga10x_peer_bar1(local: u32, owner: u32, vram_off: u64, len: u64) -> Option<u64> {
    if !ga10x_gpu(local) && !ga10x_gpu(owner) {
        return None;
    }
    let end = vram_off.checked_add(len)?;
    if let Some(pci) = crate::gsp_bringup::external_session_pci(owner) {
        let (mut phys, mut mapped) = (0u64, 0u64);
        if nv_rs_ga102_bar1(pci, &mut phys, &mut mapped) != 0 || end > mapped {
            return None;
        }
        return Some(phys + vram_off);
    }
    if end > v100_identity(owner) {
        return None;
    }
    Some(crate::rmapi_node::bar1_p2p_bus_base(owner)? + vram_off)
}
