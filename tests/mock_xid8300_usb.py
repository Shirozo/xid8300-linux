#!/usr/bin/env python3
"""Mock Matica XID8300 USB printer for testing the xid8300usb backend.

Speaks USB Mass Storage Bulk-Only Transport (31-byte CBW, data, 13-byte CSW)
over a Unix stream socket; the backend uses it when XID8300_USB_TEST_SOCKET
names that socket.  The SCSI commands are those of docs/PROTOCOL.md section 12.
It is NOT a model of the real printer: INQUIRY and MODE SENSE data are made up.

  mock_xid8300_usb.py --socket PATH [--out DIR] [--sessions N] [--busy] [--asleep]

Every command is logged as one line on stdout; WRITE(10) planes are saved as
PGM files in DIR with the same names as tests/mock_xid8300.py, so the two
transports can be compared plane by plane.
"""

import argparse
import os
import socket
import struct

W, H = 1036, 664
PLANES = {3: "Y", 2: "M", 1: "C", 0: "K", 4: "UV", 5: "P86"}
CARD_OPS = {0x01: "LoadCard", 0x08: "Print", 0x09: "RetransferAndEject",
            0x0A: "RetransferAndTurn", 0x0B: "MoveCard", 0x0C: "SecurityPrint",
            0x0D: "Retransfer"}


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError
        buf += chunk
    return buf


class Printer:
    def __init__(self, out, busy, asleep):
        self.out = out
        self.busy = busy
        self.asleep = asleep
        self.card_pos = None
        self.card = 0
        self.passes = 0
        self.sense = (0, 0, 0)
        self.after_print = []

    def log(self, msg):
        print(msg, flush=True)

    def check(self, status):
        self.sense = ((status >> 16) & 0xFF, (status >> 8) & 0xFF, status & 0xFF)
        return 1

    def save_plane(self, plane, second, data):
        path = os.path.join(self.out, "card%d_pass%d_%s%s.pgm" % (
            self.card, self.passes + 1, PLANES.get(plane, "%02x" % plane),
            "_second" if second else ""))
        with open(path, "wb") as f:
            f.write(b"P5\n%d %d\n255\n" % (W, H))
            f.write(data)

    def command(self, cdb, data_out, in_len):
        """Returns (CSW status, data-in bytes)."""
        op = cdb[0]

        if op == 0x03:                                  # REQUEST SENSE
            k, asc, ascq = self.sense
            self.sense = (0, 0, 0)
            s = bytearray(18)
            s[0], s[2], s[7], s[12], s[13] = 0x70, k, 10, asc, ascq
            return 0, bytes(s)

        if op == 0x12:                                  # INQUIRY
            self.log("CMD Inquiry len=%d" % cdb[4])
            d = bytearray(in_len)
            d[0:4] = b"\x03\x00\x02\x02"
            d[8:36] = b"JVC     CARD PRINTER    0001"
            return 0, bytes(d)

        if op == 0x3B:                                  # WRITE BUFFER: job info
            user = data_out[:32].decode("utf-16-le").rstrip("\0")
            doc = data_out[32:96].decode("utf-16-le").rstrip("\0")
            self.log("CMD JobInfo mode=%d id=0x%02x len=%d user=%r doc=%r" % (
                cdb[1] & 7, cdb[2], len(data_out), user, doc))
            return 0, b""

        if op == 0x1A:                                  # MODE SENSE
            self.log("CMD ModeSense page=0x%02x len=%d" % (cdb[2] & 0x3F, cdb[4]))
            d = bytearray(in_len)
            if (cdb[2] & 0x3F) == 0x2D:
                d[21:31] = bytes(range(0xA0, 0xAA))     # encoder info
            return 0, bytes(d)

        if op == 0x15:                                  # MODE SELECT: settings
            self.log("CMD ModeSelect page=0x%02x len=%d data=%s" % (
                cdb[2], cdb[4], data_out.hex()))
            ok = cdb[1] == 0x10 and len(data_out) == 24 and data_out[0] == 0x2B and data_out[1] == 0x16
            return (0 if ok else self.check(0x52400)), b""

        if op == 0x00:                                  # TEST UNIT READY
            if self.asleep:
                return self.check(0x2FD00), b""
            if self.after_print:
                return self.check(self.after_print.pop(0)), b""
            return 0, b""

        if op == 0x01:                                  # REZERO UNIT
            self.log("CMD RezeroUnit arg=%d" % cdb[1])
            self.asleep = False
            return 0, b""

        if op == 0x34:                                  # READ POSITION
            d = bytearray(8)
            if self.card_pos is None:
                d[0] = 4
            else:
                d[7] = self.card_pos
            self.log("CMD ReadPosition -> %s" % self.card_pos)
            return 0, bytes(d)

        if op == 0x2A:                                  # WRITE(10): ImageOut
            plane, second = cdb[2] & 7, (cdb[2] >> 3) & 1
            dlen = (cdb[6] << 16) | (cdb[7] << 8) | cdb[8]
            off = (cdb[3] << 16) | (cdb[4] << 8) | cdb[5]
            ok = dlen == len(data_out) == W * H and off == 0
            self.log("CMD ImageOut plane=%s second=%d len=%d %s" % (
                PLANES.get(plane, "?%d" % plane), second, dlen, "ok" if ok else "BAD"))
            if ok:
                self.save_plane(plane, second, data_out)
            return 0, b""

        if op == 0x31:                                  # card control
            sub, b2, b4, pos = cdb[1] & 0x1F, cdb[2], cdb[4], cdb[7]
            name = CARD_OPS.get(sub, "Card?%d" % sub)
            if self.asleep and sub in (0x01, 0x0B):
                return self.check(0x2FD00), b""
            extra = ""
            if sub == 0x01:
                self.card += 1
                self.passes = 0
                self.card_pos = pos
                extra = " pos=%d flags=0x%02x" % (pos, b4)
            elif sub == 0x0B:
                self.card_pos = None if pos == 4 else pos
                extra = " pos=%d flags=0x%02x" % (pos, b4)
            elif sub in (0x08, 0x0C):
                self.passes += 1
                extra = " mask=0x%02x second=%d" % (b2 >> 1, b4 & 1)
                if self.busy:
                    self.after_print = [0x2D500, 0x2D400, 0x2D300]
            elif sub == 0x09:
                self.card_pos = None
            self.log("CMD %s immediate=%d%s" % (name, b2 & 1, extra))
            return 0, b""

        if op == 0x32:                                  # IC station
            self.log("CMD ICControl unit=%d release=%d" % ((cdb[1] >> 2) & 1, cdb[1] & 1))
            return 0, b""

        self.log("CMD unknown opcode 0x%02x" % op)
        return self.check(0x52000), b""

    def session(self, conn):
        self.log("SESSION start")
        try:
            while True:
                cbw = recv_exact(conn, 31)
                sig, tag, dlen, flags, lun, cblen = struct.unpack("<IIIBBB", cbw[:15])
                if sig != 0x43425355:
                    self.log("BAD CBW signature")
                    return
                cdb = cbw[15:15 + cblen]
                data_in = bool(flags & 0x80)
                data_out = recv_exact(conn, dlen) if dlen and not data_in else b""
                status, reply = self.command(cdb, data_out, dlen if data_in else 0)
                if data_in and dlen:
                    reply = (reply + bytes(dlen))[:dlen]
                    conn.sendall(reply)
                conn.sendall(struct.pack("<IIIB", 0x53425355, tag, 0, status))
        except EOFError:
            pass
        self.log("SESSION end")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--socket", required=True)
    ap.add_argument("--out", default=".")
    ap.add_argument("--sessions", type=int, default=1)
    ap.add_argument("--busy", action="store_true")
    ap.add_argument("--asleep", action="store_true")
    a = ap.parse_args()

    if os.path.exists(a.socket):
        os.unlink(a.socket)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(a.socket)
    srv.listen(1)
    p = Printer(a.out, a.busy, a.asleep)
    for _ in range(a.sessions):
        conn, _ = srv.accept()
        p.session(conn)
        conn.close()
    srv.close()
    os.unlink(a.socket)


if __name__ == "__main__":
    main()
