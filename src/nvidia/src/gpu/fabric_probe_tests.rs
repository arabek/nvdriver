use super::*;

#[test]
fn retry_delay_follows_the_registry_key_and_the_nvswitch_default() {
    // No key, no NVSwitch: gpu.c leaves the delay at 0, which is what the A6000 has.
    assert_eq!(Facts::new().retry_delay(), 0);
    // NVSwitch detected: the default delay, with no key.
    assert_eq!(
        Facts {
            nvswitch_detected: true,
            ..Facts::new()
        }
        .retry_delay(),
        DEFAULT_RETRY_DELAY
    );
    // The key wins, in its order: bits 7:0 delay, bits 15:8 threshold.
    assert_eq!(
        Facts {
            reg_value: 0x8000_0003,
            ..Facts::new()
        }
        .retry_delay(),
        3
    );
    assert_eq!(reg_threshold(0x8000_0003), 0);
    assert_eq!(
        Facts {
            reg_value: 0x0207,
            ..Facts::new()
        }
        .retry_delay(),
        7
    );
    // A key that sets the delay back to 0 still wins over the NVSwitch default.
    assert_eq!(
        Facts {
            reg_value: 0x8000_0100,
            nvswitch_detected: true,
            ..Facts::new()
        }
        .retry_delay(),
        0
    );
}

#[test]
fn support_needs_a_delay_and_a_fabric_object() {
    assert!(!Facts::new().is_supported(false));
    assert!(!Facts::new().is_supported(true));
    let keyed = Facts {
        reg_value: 0x8000_0003,
        ..Facts::new()
    };
    // Virtual needs no KernelNvlink; a physical GPU does.
    assert!(keyed.is_supported(true));
    assert!(!keyed.is_supported(false));
    assert!(Facts {
        reg_value: 0x8000_0003,
        kernel_nvlink: true,
        ..Facts::new()
    }
    .is_supported(false));
    // The NVSwitch delay alone does not make a physical GPU supported: it still needs the
    // KernelNvlink child, and with it the branch holds.
    assert!(!Facts {
        nvswitch_detected: true,
        ..Facts::new()
    }
    .is_supported(false));
    assert!(Facts {
        nvswitch_detected: true,
        kernel_nvlink: true,
        ..Facts::new()
    }
    .is_supported(false));
}

#[test]
fn probe_info_answers_the_branches_stock_reaches() {
    // The A6000: no key, no NVSwitch -> state UNSUPPORTED, block zero, status OK.
    let mut block = [0u8; 320];
    block[3] = 7;
    assert_eq!(probe_info(&Facts::new(), false, &mut block), status::OK);
    assert_eq!(block[0], STATE_UNSUPPORTED);
    assert_eq!(block[3], 0);
    assert_eq!(
        u32::from_le_bytes(block[4..8].try_into().unwrap()),
        status::OK.0
    );

    // Supported but no probe object -> stock's degraded branch: state COMPLETE, inner NOT_SUPPORTED.
    let keyed = Facts {
        reg_value: 0x8000_0003,
        ..Facts::new()
    };
    let mut short = [0u8; 56];
    assert_eq!(probe_info(&keyed, true, &mut short), status::OK);
    assert_eq!(short[0], STATE_COMPLETE);
    assert_eq!(
        u32::from_le_bytes(short[4..8].try_into().unwrap()),
        status::NOT_SUPPORTED.0
    );

    // A block smaller than state + status is refused before anything is written.
    let mut tiny = [0u8; 4];
    assert_eq!(
        probe_info(&Facts::new(), false, &mut tiny),
        status::INVALID_ARGUMENT
    );
}

#[test]
fn the_body_runs_at_both_block_sizes() {
    // 580's block is 56 B, 620.85.02's is 320 B; the body writes only +0 and +4.
    assert_eq!(
        crate::rmapi::server::control_info_in(crate::rmapi::abi::Abi::R580, 0x2080_01a3)
            .unwrap()
            .param_size,
        56
    );
    assert!(crate::rmapi::abi::native_body_applies(
        crate::rmapi::abi::Abi::Gmc,
        0x2080_01a3,
        320
    ));
    assert!(crate::rmapi::abi::native_body_applies(
        crate::rmapi::abi::Abi::Gmc,
        0x2080_01a3,
        56
    ));
}
