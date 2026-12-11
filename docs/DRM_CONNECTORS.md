# DRM connectors — one per physical connector, not per displayId

Read this before changing `kms_query_connectors`, before changing how a connector's connected state is
derived, or before answering a connector-count question in the guest.

Stock creates one DRM connector per **physical** connector: `nv_drm_connector_new` is driven by
`pResInfo->numConnectors`, which `NVKMS_IOCTL_QUERY_DISP` fills from the netlist's connector list
(`kapi/src/nvkms-kapi.c:1204`), not from the displayId mask. The model has no netlist, so its only source is
`NV0073_CTRL_CMD_SPECIFIC_GET_CONNECTOR_DATA`, and that control documents the rule directly: the `index` in
each entry is the connector index, and "if two displayIds share the same index, then they share the same
connector" (`ctrl0073specific.h:376-380`). DisplayIds sharing a connector also share the DDC line
(`DDCPartners`), so the group reads EDID through any of them.

`kms_query_connectors` now groups displayIds by that index: one entry per physical connector, the group keeps
the first displayId for the DDC reads, and the group is connected if any displayId in it is connected.

Invariants and edge cases:

- Nothing is keyed to a card's connector count. `NV0073_CTRL_MAX_CONNECTORS` (4) is the size of the reply
  array in the header, not the number of connectors a card has; the count is whatever the data says. A card
  with 8 displayIds across 4 connectors and a card with 4 across 4 both come out of the same code.
- A displayId whose `GET_CONNECTOR` returns `count == 0` has no connector data, so there is no index to group
  by and it stays its own entry. Stock's count for such a display is netlist data and cannot be reproduced.
- `sor_index` stays the model's stand-in (`count % max_sors`). Stock's SOR per connector is
  `pConnectorEvo->or.number`, netlist data, so grouping changes which stand-in value a connector receives, not
  the rule. `possible_heads` is the full head mask for every connector; stock restricts it per connector from
  the netlist.
- `best_encoder` is not a divergence: the core falls back to `drm_connector_get_single_encoder`
  (`drm_atomic_helper.c:136`) and the model attaches one encoder per connector, so it resolves to the same
  encoder stock's `nv_detected_encoder` returns. Stock can have several encoders on one connector (DP mux),
  which the model cannot represent.

Measured 2026-12-11 in the guests (`docs/tests/drm-plane-properties.md`, `docs/tests/drm-composition-path.md`):
arm 1 reports 4 connectors, exactly one connected — the only one physically connected on this card — and stock
reports 4 with one connected. Before the grouping arm 1 reported 8, because each displayId became its own
connector. The mode counts on the connected connector still differ (23 vs 18); that is the validation gate, not
the connector count — see [DRM_PLANE_PROPERTIES.md](DRM_PLANE_PROPERTIES.md).

## Change history

- 2026-12-11: group displayIds by the connector index. Measured 4 connectors on arm 1 against stock's 4.
