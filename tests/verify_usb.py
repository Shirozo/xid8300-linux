#!/usr/bin/env python3
"""Check the USB test cases written by tests/run.sh (run_usb_case).

The command order is compared with the Windows USB port monitor flow
(docs/PROTOCOL.md section 12), and every plane received over USB must be
byte-identical to the plane the network mock received for the same job.
"""

import os
import re
import struct
import sys

OUT = sys.argv[1]
FAIL = []

USB_ORDER = [0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x57, 0x55, 0x56, 0x48, 0x46,
             0x4A, 0x4B, 0xC8, 0x2A, 0x29, 0x28, 0x47, 0x5D, 0x5E, 0x5F]


def check(case, cond, msg):
    if not cond:
        FAIL.append("%s: %s" % (case, msg))


def log(case):
    path = os.path.join(OUT, case, "mock.log")
    return open(path).read().splitlines() if os.path.exists(path) else []


def flow(lines):
    """ImageOut / card-control lines, shortened."""
    keep = []
    for line in lines:
        line = line.replace(" immediate=1", "")
        m = re.match(r"CMD ImageOut plane=(\w+) second=(\d)", line)
        if m:
            keep.append("%s%s" % (m.group(1), "'" if m.group(2) == "1" else ""))
            continue
        m = re.match(r"CMD (Print|SecurityPrint) mask=(0x\w+) second=(\d)", line)
        if m:
            keep.append("%s(%s,%s)" % (m.group(1), m.group(2), m.group(3)))
            continue
        m = re.match(r"CMD (Retransfer\w*|LoadCard|MoveCard|RezeroUnit|ICControl)(.*)", line)
        if m:
            keep.append(m.group(1) + re.sub(r"\s+", " ", m.group(2)).rstrip())
    return keep


def same_planes(case, ref):
    d, r = os.path.join(OUT, case), os.path.join(OUT, ref)
    pgms = sorted(f for f in os.listdir(d) if f.endswith(".pgm"))
    check(case, pgms, "no planes received")
    for f in pgms:
        rp = os.path.join(r, f)
        check(case, os.path.exists(rp), "%s has no counterpart in %s" % (f, ref))
        if os.path.exists(rp):
            check(case, open(os.path.join(d, f), "rb").read() == open(rp, "rb").read(),
                  "%s differs from the network case %s" % (f, ref))


def settings_record(case):
    data = open(os.path.join(OUT, case, "job.xid"), "rb").read()
    off = 0
    while off + 20 <= len(data):
        t, n = struct.unpack("<II", data[off:off + 8])
        if t == 0xC0:
            return data[off + 20:off + 20 + n]
        off += 20 + n
    return b""


def common(case, lines, expect_job=True):
    check(case, any(l.startswith("CMD Inquiry") for l in lines), "no INQUIRY")
    check(case, not any("BAD" in l or "unknown opcode" in l for l in lines), "malformed command")
    if expect_job:
        check(case, any("user='tester' doc='Test %s'" % case in l for l in lines), "job info missing")
        check(case, lines and "user='' doc=''" in "\n".join(lines[-3:]), "no job-end WRITE BUFFER")


# Simplex / busy: one transfer that ejects the card.
for case in ("usb_simplex", "usb_busy"):
    lines = log(case)
    common(case, lines)
    f = [x for x in flow(lines) if not x.startswith("LoadCard")]
    check(case, f == ["Y", "M", "C", "K", "Print(0x03,0)", "RetransferAndEject"], "flow %s" % f)
    same_planes(case, "simplex")

case = "usb_duplex"
lines = log(case)
common(case, lines)
f = [x for x in flow(lines) if not x.startswith("LoadCard")]
check(case, f == ["Y", "M", "C", "K", "Print(0x03,0)", "RetransferAndTurn",
                  "Y'", "M'", "C'", "K'", "Print(0x03,1)", "RetransferAndEject"], "flow %s" % f)
same_planes(case, "duplex")

# UV with colour: colour transfer that keeps the card, then a UV-only pass.
case = "usb_uv"
lines = log(case)
common(case, lines)
f = [x for x in flow(lines) if not x.startswith("LoadCard")]
check(case, f[:6] == ["Y", "M", "C", "K", "Print(0x03,0)", "Retransfer"], "first pass %s" % f)
check(case, len(f) == 9 and f[6] == "UV" and f[7].startswith("Print(") and f[8] == "RetransferAndEject",
      "UV pass %s" % f)
same_planes(case, "uv")

case = "usb_asleep"
lines = log(case)
common(case, lines)
f = flow(lines)
check(case, "RezeroUnit arg=1" in f and f.index("RezeroUnit arg=1") < next(
    (i for i, x in enumerate(f) if x.startswith("LoadCard")), 99), "no RezeroUnit before LoadCard: %s" % f)

# Settings: MODE SELECT page 0x2B carries the 0xC0 items in the USB order.
case = "usb_settings"
lines = log(case)
common(case, lines)
items = settings_record(case)
vals = {}
i = 0
while i + 3 < len(items):
    if items[i + 2] >= 1:
        vals[items[i]] = items[i + 3]
    i += 2 + items[i + 1]
expect = bytes([0x2B, 0x16] + [vals.get(k, 0xFF) for k in USB_ORDER] + [0xFF, 0xFF]).hex()
sel = [l.split("data=")[1] for l in lines if l.startswith("CMD ModeSelect")]
check(case, len(vals) >= 3, "filter wrote too few settings: %r" % vals)
check(case, sel and sel[0] == expect, "MODE SELECT %s, expected %s" % (sel, expect))

# Smart card: contactless (unit 1, position 2), then contact (unit 0, position 1).
case = "usb_ic"
lines = log(case)
common(case, lines)
f = flow(lines)
ic = [x for x in f if x.startswith("ICControl")]
check(case, ic == ["ICControl unit=1 release=0", "ICControl unit=1 release=1",
                   "ICControl unit=0 release=0", "ICControl unit=0 release=1"], "IC order %s" % ic)
check(case, f and f[0].startswith("LoadCard pos=2"), "card not fed to the contactless station: %s" % f[:2])
iclog = open(os.path.join(OUT, case, "ic.log")).read() if os.path.exists(os.path.join(OUT, case, "ic.log")) else ""
check(case, iclog.count("info=A0A1A2A3A4A5A6A7A8A9") == 2, "encoder info not passed: %r" % iclog)

# Magnetic stripe over USB is refused before a card is fed.
case = "usb_mag"
lines = log(case)
blog = open(os.path.join(OUT, case, "backend.log")).read()
check(case, "Magnetic stripe encoding over USB is not supported" in blog, "no clear error")
check(case, not any(l.startswith("CMD LoadCard") for l in lines), "a card was fed")

if FAIL:
    for f in FAIL:
        print("FAIL " + f)
    sys.exit(1)
print("ok   usb flows and planes match the network transport")
