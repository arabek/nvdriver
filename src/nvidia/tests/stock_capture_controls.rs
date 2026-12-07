//! Offline cross-check of the RM controls the stock driver actually served, recorded by
//! tools/ioctl_capture and committed as one control tsv per capture (captures/golden/controls*.tsv,
//! each naming the capture its rows came from).
//!
//! For every control that succeeded on the stock driver: the command must be a known
//! export and the parameter size the stock userspace sent must equal our table size.
//! Deviations are listed in captures/golden/known-gaps.tsv, so the test fails both on
//! a new deviation and on a listed one that no longer exists (shrink the list).
use nv_rs_core::rmapi::server::{control_info, control_size_matches};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

fn golden_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../captures/golden")
}

fn golden_path(name: &str) -> PathBuf {
    golden_dir().join(name)
}

/// Every committed control tsv, oldest capture first so the failure order is stable.
fn control_files() -> Vec<PathBuf> {
    let dir = golden_dir();
    let mut files: Vec<PathBuf> = fs::read_dir(&dir)
        .unwrap_or_else(|e| panic!("{}: {e}", dir.display()))
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| {
            let name = p
                .file_name()
                .map(|n| n.to_string_lossy().to_string())
                .unwrap_or_default();
            name.starts_with("controls") && name.ends_with(".tsv")
        })
        .collect();
    files.sort();
    files
}

fn rows(path: &Path) -> Vec<Vec<String>> {
    fs::read_to_string(path)
        .unwrap_or_else(|e| panic!("{}: {e}", path.display()))
        .lines()
        .filter(|l| !l.starts_with('#') && !l.trim().is_empty())
        .map(|l| l.split('\t').map(str::to_owned).collect())
        .collect()
}

fn hex(s: &str) -> u32 {
    u32::from_str_radix(s.trim_start_matches("0x"), 16).unwrap()
}

#[test]
fn stock_controls_are_known_with_matching_sizes() {
    let known: BTreeSet<String> = rows(&golden_path("known-gaps.tsv"))
        .into_iter()
        .map(|r| r[0].clone())
        .collect();
    let mut found = BTreeSet::new();
    for file in control_files() {
        for r in rows(&file) {
            if hex(&r[2]) != 0 {
                continue;
            }
            let (cmd, size): (u32, u32) = (hex(&r[0]), r[1].parse().unwrap());
            let problem = if control_size_matches(cmd, size) {
                None
            } else {
                match control_info(cmd) {
                    None => Some(format!("unknown control {cmd:#x}")),
                    Some(m) => Some(format!(
                        "control {cmd:#x} stock size {size}, table size {}",
                        m.param_size
                    )),
                }
            };
            if let Some(problem) = problem {
                found.insert(format!("{cmd:#x}"));
                eprintln!("{}: {problem}", file.display());
            }
        }
    }
    let new: Vec<_> = found.difference(&known).collect();
    let stale: Vec<_> = known.difference(&found).collect();
    assert!(
        !found.is_empty(),
        "no control tsv under captures/golden/ produced any successful control"
    );
    assert!(
        new.is_empty(),
        "new deviations from the stock transcript: {new:?}"
    );
    assert!(
        stale.is_empty(),
        "known-gaps.tsv lists fixed entries, remove them: {stale:?}"
    );
}
#[test]
fn ga107m_rtx3050_580_additional_controls_match_sizes() {
    // Observed status=0 controls from stock 580.178.04 on GA107M (RTX 3050 Mobile, 10de:25a2)
    // across nvidia-smi -L, nvidia-smi, and cuda_basic.py that are not in the AD107 620.73.04 set.
    for (cmd, size) in [
        (0x0000_0101u32, 40u32),
        (0x2080_0102, 564),
        (0x2080_0110, 132),
        (0x2080_018e, 14408),
        (0x2080_121b, 9240),
        (0x2080_1802, 16),
        (0x2080_3002, 13344),
        (0x2080_852e, 528),
        (0x2080_a612, 11680),
        (0x2080_a618, 8620),
        (0x2081_0108, 992),
    ] {
        assert!(
            control_size_matches(cmd, size),
            "GA107M 580.178.04 control {cmd:#010x} (size {size}) missing or mismatched: {:?}",
            control_info(cmd)
        );
    }
}
