//! GP106 mapped, synchronous HS runner (_nv028470rm, DMA index 1).
//! The owner supplies real VM publication and retirement services. Reset,
//! binding, loader transfer, CPU start and halt use the selected GP106 leaves.
use super::{gp106_sec2_boot as boot, gp106_sec2_control as control};
use crate::mmu::gp106_sec2::Mapping;
use nv_rs_abi::NvStatus;

pub trait Services: control::Retire {
    /// _nv028420rm: instance, address space, root pin and instance PDB.
    /// Partial allocations must remain owned on either kind of failure.
    fn create_space(&mut self) -> Result<NvStatus, NvStatus>;
    /// _nv028379rm: install the HS mapping and complete its visibility chain.
    /// The supplied descriptor already contains the single-VA fixups.
    fn map_image(&mut self) -> Result<NvStatus, NvStatus>;
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    State,
    Service(NvStatus),
    Executed(NvStatus),
    Loader(boot::Error),
}
impl From<NvStatus> for Error {
    fn from(status: NvStatus) -> Self {
        Self::Service(status)
    }
}

/// Retained even when the first register service fails. A failed or completed
/// run cannot be submitted again without an explicit owner recovery/reset.
#[derive(Clone, Copy, Debug)]
pub struct State {
    pub submitted: bool,
    pub resources: control::RunState,
    pub saved_irq: Option<u32>,
    pub irq_restored: bool,
    pub reset: [Option<control::ResetStatus>; 3],
    pub binding: Option<control::BindStatus>,
    pub completion: Option<NvStatus>,
}
impl State {
    pub const fn new() -> Self {
        Self {
            submitted: false,
            resources: control::RunState {
                running: false,
                mapped: false,
                pinned: false,
                space: false,
                instance: false,
            },
            saved_irq: None,
            irq_restored: false,
            reset: [None; 3],
            binding: None,
            completion: None,
        }
    }
}
impl Default for State {
    fn default() -> Self {
        Self::new()
    }
}

/// Selected MC+198 _nv043581rm -> GP106 MC+1a8 _nv043589rm.
/// GPU+997 is zero on the admitted normal physical PF. Native diagnostics
/// on an unexpected 20c value do not abort the void MC operation.
fn prepare_mc<I: control::Io>(io: &mut I) -> Result<(), NvStatus> {
    if (io.read32(0x80)? ^ 0x70) & 0x70 == 0 {
        let value = io.read32(0x20c)?;
        io.write32(0x20c, value | 0x2000_000c)?;
        io.delay_us(2)?;
    } else {
        io.read32(0x20c)?;
    }
    Ok(())
}

/// Caller admits a present MC and idle Falcon (+582=0), normal PF GPU+997=0,
/// one HS image and no second mapping. Loader validation and the unpublished
/// descriptor must complete before entry. The owner serializes the operation.
/// Executed bind/scrub statuses retain their original void-call semantics and
/// are recorded. Nonzero halt status retains all VM resources and is returned
/// after restoring the saved DMA-index register, as in the native runner.
pub fn run<I: Services>(
    io: &mut I,
    state: &mut State,
    fields: &mut control::ResetFields,
    inputs: control::ResetInputs,
    mapping: &Mapping,
    descriptor: &[u8; 0x54],
    loader: &boot::Loader<'_>,
) -> Result<NvStatus, Error> {
    if state.submitted
        || state.resources.running
        || state.resources.mapped
        || state.resources.pinned
        || state.resources.space
        || state.resources.instance
        || u32::from_le_bytes(descriptor[0x20..0x24].try_into().unwrap()) != 1
    {
        return Err(Error::State);
    }
    if fields.word_582 as u8 != 0 {
        return Err(Error::Executed(NvStatus(0x63)));
    }
    state.submitted = true;
    prepare_mc(io)?;
    for (index, enable) in [true, false, true].into_iter().enumerate() {
        state.reset[index] = Some(control::reset(io, fields, inputs, enable)?);
    }
    io.delay_us(1)?;
    io.write32(boot::BASE + 0x14, u32::MAX)?;
    let saved = io.read32(boot::BASE + 4)?;
    state.saved_irq = Some(saved);
    io.write32(boot::BASE + 4, 0)?;
    let status = io.create_space()?;
    if status != NvStatus::OK {
        return Err(Error::Executed(status));
    }
    state.resources.instance = true;
    state.resources.space = true;
    state.resources.pinned = true;
    let status = io.map_image()?;
    if status != NvStatus::OK {
        return Err(Error::Executed(status));
    }
    state.resources.mapped = true;
    state.binding = Some(control::bind(io, mapping, false)?);
    loader.load(io, descriptor).map_err(Error::Loader)?;
    // A failed write service may already have issued CPU start. Retain the
    // running ownership before entering that service, including its read.
    state.resources.running = true;
    boot::start(io).map_err(Error::Loader)?;
    let status = control::finish(io, &mut state.resources)?;
    state.completion = Some(status);
    io.write32(boot::BASE + 4, saved)?;
    state.irq_restored = true;
    Ok(status)
}

#[cfg(test)]
#[path = "gp106_sec2_run_tests.rs"]
mod tests;
