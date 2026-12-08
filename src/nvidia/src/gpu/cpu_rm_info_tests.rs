use super::*;

fn list(entries: &[(u32, u32)]) -> [u8; 4 + 8 * 12] {
    let mut b = [0u8; 4 + 8 * 12];
    b[..4].copy_from_slice(&(entries.len() as u32).to_le_bytes());
    for (i, (index, data)) in entries.iter().enumerate() {
        b[4 + 8 * i..8 + 8 * i].copy_from_slice(&index.to_le_bytes());
        b[8 + 8 * i..12 + 8 * i].copy_from_slice(&data.to_le_bytes());
    }
    b
}

fn data(b: &[u8], i: usize) -> u32 {
    u32::from_le_bytes(b[8 + 8 * i..12 + 8 * i].try_into().unwrap())
}

#[test]
fn rtx4090_bus_info_of_the_615_cpu_rm() {
    // the CUDA init query of trial 615-8: GSP-RM's answers, and what stock 615 answered [O]
    let entries = [
        (0x00, 0x3),
        (0x02, 0x0),
        (0x0b, 0x0),
        (0x0f, 0xd),
        (0x10, 0x0),
        (0x2c, 0x0),
        (0x2d, 0x30_3000),
        (0x03, 0x45_7904),
        (0x06, 0x0),
    ];
    let mut b = list(&entries);
    let mut asked = 0;
    let caps = LinkCaps {
        gpu: 0x45_6904,
        root: 0x73_7904,
        ..Default::default()
    };
    patch_bus_info_list(&mut b, 4, entries.len(), || {
        asked += 1;
        caps
    });
    assert_eq!(asked, 1);
    let want = [
        0x3, 0x0, 0x5, 0xd, 0x0, 0x0, 0x30_3000, 0x45_6904, 0x73_7904,
    ];
    for (i, w) in want.iter().enumerate() {
        assert_eq!(data(&b, i), *w, "entry {i}");
    }
}

#[test]
fn indices_left_to_gsp_rm_and_config_space_not_read_without_need() {
    let entries = [
        (0x2d, 0x31_3000),
        (0x0c, 0),
        (0x16, 0x1234),
        (0x04, 9),
        (0x05, 9),
    ];
    let mut b = list(&entries[..2]);
    patch_bus_info_list(&mut b, 4, 2, || panic!("no link caps needed"));
    assert_eq!((data(&b, 0), data(&b, 1)), (0x31_3000, 5));
    let mut b = list(&entries[2..]);
    patch_bus_info_list(&mut b, 4, 3, || LinkCaps {
        gpu: 7,
        root: 8,
        ..Default::default()
    });
    assert_eq!((data(&b, 0), data(&b, 1), data(&b, 2)), (7, 8, 7));
    // a count past the buffer stops at its end
    let mut short = [0u8; 4 + 8];
    short[4] = 0x0b;
    patch_bus_info_list(&mut short, 4, 5, LinkCaps::default);
    assert_eq!(short[8], 5);
}

#[test]
fn link_control_status_of_the_a6000_answers_from_config_space() {
    // measured on the RTX A6000 (0000:0e:00.0) 2026-12-08: PCIe capability at config 0x78, Link Control
    // 0x140 and Link Status 0x1081 (Gen1, x8), so index 7 answers the +0x10 dword 0x1081_0140; the root
    // port 0000:00:03.2 (capability 0x58, Link Control 0xc40, Link Status 0x3081) answers 8 and 10.
    let caps = LinkCaps {
        gpu: 0x0445_4103,
        root: 0x04_2580,
        gpu_ctrl_status: 0x1081_0140,
        root_ctrl_status: 0x3081_0c40,
    };
    let entries = [(7, 0), (8, 0), (9, 0), (10, 0), (0x17, 0)];
    let mut b = list(&entries);
    patch_bus_info_list(&mut b, 4, entries.len(), || caps);
    let want = [
        0x1081_0140,
        0x3081_0c40,
        0x1081_0140,
        0x3081_0c40,
        0x1081_0140,
    ];
    for (i, w) in want.iter().enumerate() {
        assert_eq!(data(&b, i), *w, "entry {i}");
    }
}

#[test]
fn gpu_info_dmabuf_capability() {
    let entries = [(0x37, 1), (0x3d, 0), (0x3a, 0)];
    let mut b = list(&entries);
    patch_gpu_info_list(&mut b, 4, entries.len());
    assert_eq!((data(&b, 0), data(&b, 1), data(&b, 2)), (1, 1, 0));
}
