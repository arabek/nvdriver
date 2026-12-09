#!/usr/bin/env python3
# Decodes NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS (0x20803002, 27704 B) from an ioctl-capture
# pair and reports the field-by-field difference between the stock answer and ours. Offsets come
# from the 620.85.02 headers (tmp/nvlink_status_layout.c), not from hand counting.
#
#   python3 docs/tests/nvlink-status.py <stock.jsonl> <ours.jsonl>
import json, struct, sys

OFF = {
    "capsTbl": 0, "phyType": 4, "subLinkWidth": 5, "linkState": 8, "rx": 12, "tx": 13,
    "laneRev": 14, "nvVer": 15, "nciVer": 16, "phyVer": 17, "clockKHz": 20, "commonKHz": 24,
    "refKHz": 28, "commonMhz": 32, "lineRate": 36, "clkMhz": 40, "refType": 44, "dataRate": 48,
    "refMhz": 52, "connected": 56, "loopProperty": 57, "remoteLink": 58, "localLink": 59,
    "remoteSid": 64, "localSid": 72, "rxdet": 80, "minL1": 84, "maxL1": 88, "units": 92,
    "remoteInfo": 96, "localInfo": 152, "nvlpwIdx": 208,
}
U64 = {"remoteSid", "localSid"}
U8 = {"phyType", "subLinkWidth", "rx", "tx", "laneRev", "nvVer", "nciVer", "phyVer",
      "refType", "connected", "loopProperty", "remoteLink", "localLink"}
ENTRY, INFO = 216, 56
HEAD = {"enabledLinkMask": 0, "enabledLinks": 8, "bSublinkStateInst": 32, "bNvleModeEnabled": 33,
        "bNvleSelective": 34, "linkInfo": 40, "enabledNvlpwMask": 27688, "bNvleModeReady": 27696}
CMD = 0x20803002


def records(path):
    for line in open(path):
        r = json.loads(line)
        if r.get("nr") != "0x2a":
            continue
        b = bytes.fromhex(r.get("in") or "")
        if len(b) < 12 or struct.unpack_from("<I", b, 8)[0] != CMD:
            continue
        yield bytes.fromhex(r.get("pout") or "")


def field(p, base, name):
    o = base + OFF[name]
    if name in U8:
        return p[o]
    return struct.unpack_from("<Q" if name in U64 else "<I", p, o)[0]


def device(p, o):
    return dict(flags=struct.unpack_from("<I", p, o)[0], domain=struct.unpack_from("<I", p, o + 4)[0],
                bus=struct.unpack_from("<H", p, o + 8)[0], device=struct.unpack_from("<H", p, o + 10)[0],
                function=struct.unpack_from("<H", p, o + 12)[0], pci=struct.unpack_from("<I", p, o + 16)[0],
                kind=struct.unpack_from("<Q", p, o + 24)[0], uuid=p[o + 32:o + 48].hex(),
                fabric=struct.unpack_from("<I", p, o + 48)[0])


def decode(p):
    out = {
        "enabledLinkMask": struct.unpack_from("<I", p, HEAD["enabledLinkMask"])[0],
        "enabledLinks.lenMasks": p[HEAD["enabledLinks"]],
        "enabledLinks.mask": struct.unpack_from("<Q", p, HEAD["enabledLinks"] + 8)[0],
        "bSublinkStateInst": p[HEAD["bSublinkStateInst"]],
        "bNvleModeEnabled": p[HEAD["bNvleModeEnabled"]],
        "bNvleSelective": p[HEAD["bNvleSelective"]],
        "enabledNvlpwMask": struct.unpack_from("<Q", p, HEAD["enabledNvlpwMask"])[0],
        "bNvleModeReady": p[HEAD["bNvleModeReady"]],
        "links": [{name: field(p, HEAD["linkInfo"] + ENTRY * i, name) for name in OFF} for i in range(4)],
    }
    for i, link in enumerate(out["links"]):
        for which in ("remoteInfo", "localInfo"):
            link[which] = device(p, HEAD["linkInfo"] + ENTRY * i + OFF[which])
    return out


def main():
    stock, ours = list(records(sys.argv[1])), list(records(sys.argv[2]))
    if len(stock) != len(ours):
        print("record count differs:", len(stock), len(ours))
        return 1
    bad = 0
    for n, (a, b) in enumerate(zip(stock, ours)):
        da, db = decode(a), decode(b)
        for key in ("enabledLinkMask", "enabledNvlpwMask", "bNvleModeReady"):
            if da[key] != db[key]:
                print("seq %d %s: stock %x ours %x" % (n, key, da[key], db[key]))
                bad += 1
        for key in ("enabledLinks.lenMasks", "enabledLinks.mask", "bSublinkStateInst",
                    "bNvleModeEnabled", "bNvleSelective"):
            if da[key] != db[key]:
                print("seq %d %s: stock %x ours %x" % (n, key, da[key], db[key]))
                bad += 1
        for i in range(4):
            for name in sorted(OFF):
                x, y = da["links"][i][name], db["links"][i][name]
                if x != y:
                    if isinstance(x, dict):
                        print("seq %d link %d %s: stock %s ours %s" % (n, i, name, x, y))
                    else:
                        print("seq %d link %d %s: stock %x ours %x" % (n, i, name, x, y))
                    bad += 1
    print("differing fields:", bad)
    print("stock decode:")
    print(json.dumps(decode(records(sys.argv[1]).__next__()), indent=1, default=str))
    return 0


if __name__ == "__main__":
    sys.exit(main())
