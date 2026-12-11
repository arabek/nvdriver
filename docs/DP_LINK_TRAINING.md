# Link training in the commit path — a failure is a log, not an error

Read this before changing the link-training gate in `kms_hw_commit_head`, before changing the `DP_CTRL`
force-retry bit, or before answering a diverging commit status in a headless guest.

Stock trains the link **after** the modeset is already committed, so training failure does not fail the
commit. `DPSerializerLinkTrain` (`src/nvidia-modeset/src/nvkms-evo.c:9383-9509`) logs
`"Link training failed"`, retries once with the force flag, logs `"Fake link training failed"` if that
fails too, and returns void. `nvkms-hdmi.c:2985-2998` states the reason: "Since link training happens after
we've already committed to a modeset and failing is not an option, try one last time with the 'bFakeLt'
parameter set, which should enable enough of the display hardware to prevent hangs when we attempt to drive
the OR with PROTOCOL_HDMI_FRL". NVKMS does not honor the DP library's failure either: `nvDPPreSetMode`
(`src/nvidia-modeset/src/dp/nvdp-connector.cpp:853`) calls `dpPreModeset`, which is void and discards
`notifyAttachBegin`'s return value (`dp_connectorimpl.cpp:4593-4597`: "DD didn't honor NAB failure"). The
head is programmed anyway.

The model returned `-EIO` from `kms_hw_commit_head` on a training failure, which stopped the commit before
the composition methods were pushed. Measured 2026-12-11 in the guest: arm 2 (stock) committed all three
blend-mode entries with no error, arm 1 (model) accepted all three and then failed every commit with `-EIO`,
so the composition encoding never ran on arm 1. The model now matches stock: log and continue.

Three divergences, all fixed 2026-12-11:

| item | stock | the model before |
| --- | --- | --- |
| force-retry flag | `FAKE_LINK_TRAINING` field (bits 12:11) set to `_DONOT_TOGGLE_TRANSMISSION` (value 1) → bit 11, `cmd |= 0x800` (`nvkms-evo.c:9492-9503`, `dp_evoadapter.cpp:1402`) | `FALLBACK_CONFIG` (bit 14, `0x4000`) — the flag for a fallback link config, not the force retry |
| effect of a failure | logged; commit continues; head programmed | `-EIO`, commit aborted |
| FRL params | full `NV0073_CTRL_SPECIFIC_SET_HDMI_FRL_LINK_CONFIG_PARAMS` (20 bytes: `data` +0x08, `bFakeLt` +0x0c, `bDoNotSkipLt` +0x0d, `bLtSkipped` +0x0e, `bLinkAssessmentOnly` +0x0f), 5 retries then one fake attempt (`nvhdmipkt_C671.c:175-186`, `nvkms-hdmi.c:2964` `MAX_RETRIES = 5`) | 16 bytes, no flags, one attempt |

Invariants and edge cases:

- The gate that decides **whether** to train at all is stock's DP library:
`ConnectorImpl::isLinkTrainingNeededForModeset` (`dp_connectorimpl.cpp:3887-3940`) — no training when the
connector is not plugged (and not client-forced-connected and not an internal dynamic-mux panel), none when
the link is active and the link config is unchanged, none when the config was only guessed. The model has no
link state at all — no DPCD read, no lane-status cache, no detection state — so it trains on every full
modeset. In a headless guest that means the model makes a call stock does not make, and the firmware answers
it with `NV_ERR_INVALID_ARGUMENT` (`0x1f`). Reproducing the decision needs the DP state machine, not a
parameter fix, so it stays unimplemented; the error-handling rule above is what makes the commit reach the
push regardless.
- `isLinkActive()` is `activeLinkConfig.isValid()` and `isLinkLost()` reads the lane status **cached from the
last interrupt** (`dp_connectorimpl.cpp:6311-6370`), so the decision depends on state the model never builds.
- Stock's fallback loop (`dp_evoadapter.cpp:1436-1470`, the CR/EQ fallback counts) is a state machine; the
model's single force retry is one step of it, not the machine.
- `DPSerializerLinkTrain` enters flush mode only when `reTrain` is true; the model brackets every training
with flush enter/exit. Recorded, not changed.
- Stock checks only the control status, not the reply's `err`, for link training (`dp_evoadapter.cpp:1683-1687):
`err` can be non-zero on a successful training (compliance tests set it deliberately). The model's DP 2.1
path treats `err != 0` as a stage failure; that is the DP2X control, a different call, so it is not the same
rule.

## Change history

- 2026-12-11: `kms_hw_commit_head` logs a link-training failure and continues instead of returning `-EIO`; the
  DP force retry uses `FAKE_LINK_TRAINING` (`0x800`); the FRL call sends the 20-byte struct with the flags,
  retries 5 times and makes one fake attempt. Measured before the fix: arm 1 `-EIO` on every commit, arm 2
  clean — see [tests/drm-composition-path.md](tests/drm-composition-path.md).
