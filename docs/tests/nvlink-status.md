# NVLink status payload decode (`nvlink-status.py`)

**Source:** [`nvlink-status.py`](nvlink-status.py) — decodes the
`NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS` (`0x20803002`, 27,704 B) reply of a capture pair and reports
the field-by-field difference between the stock answer and ours.

**Verifies:** that our reply for this control is byte-identical to stock's, field by field, not just
status-identical. The replay gate compares statuses only, so an all-zero reply passes it; this test is
what shows the payload. Offsets come from the 620.85.02 headers compiled with
`tmp/nvlink_status_layout.c` and `tmp/nvlink_internal_layout.c`, not from hand counting.

**How to run:**

```sh
python3 docs/tests/nvlink-status.py <stock.jsonl> <ours.jsonl>
```

Both files are ioctl captures (`tools/ioctl_capture/capture_stock.sh run NAME -- python3
docs/tests/meminfo-ab.py`); the payload is recorded whole in `pout`.

**Measured (2026-12-09, oldbox, RTX A6000, kernel 7.3.7-gentoo):**

- `captures/meminfo-ab-stock.jsonl` vs `captures/nvlink-ours-now.jsonl` (before the fix): **78 differing
  fields** — ours answered all zeros, because the firmware formats this control from its own
  `bIsNvlinkReady` gate, which is false for our session.
- `captures/meminfo-ab-stock.jsonl` vs `captures/meminfo-ours-now.jsonl` (after, same stock capture):
  **0 differing fields**. Stock's answer for link 0, reproduced by ours: `capsTbl 0x1180`,
  `phyType 1` (NVHS), `subLinkWidth 4`, `linkState 0`, `rx`/`tx` 7, `nvVer`/`nciVer` 6 (3.1),
  `phyVer 1`, `clockKHz 25781250`, `commonKHz 1611328` (= clockKHz/16), `refKHz 156250`,
  `commonMhz 1611`, `refType 1`, `refMhz 25781`, `remoteLink 255`, `localLink` = link index,
  `nvlpwIdx` = link index, `localDeviceInfo` flags 1, bus `0x0e`, pci `0x223010DE`, kind 2;
  `enabledLinkMask`/`enabledLinks`/`enabledNvlpwMask` `0x0f`, `lenMasks` 2, the `bNvle*` flags 0.

The per-link values are what the firmware answered for the two internal controls in our own session
(`0x20800a87` and `0x20800a93`, dmesg: `nvlink state captured: discovered f, enabled f, ipVer 6,
refClkKHz 0x2625a`), so no value here is guessed; see [../NVLINK_STATUS.md](../NVLINK_STATUS.md).
