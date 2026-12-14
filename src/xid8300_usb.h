/*
 * USB transport for the Matica XID8300 / XID8100 (docs/PROTOCOL.md §12).
 *
 * Over USB the printer is a SCSI device behind a vendor-class interface
 * (class 0xFF, subclass 6, protocol 0x50) that speaks USB Mass Storage
 * Bulk-Only Transport: a 31-byte CBW, an optional data stage, a 13-byte CSW.
 * The Windows kernel driver PDR23UD6.sys does exactly this; the SCSI command
 * blocks themselves are built by PCP23CT64.dll.
 */

#ifndef XID8300_USB_H
#define XID8300_USB_H

#include <stddef.h>
#include <stdint.h>

#define XID_USB_VID        0x04f1          /* Victor Company of Japan (JVC) */
#define XID_USB_PID_FIRST  0x405f          /* PDR23UD.inf lists 405F..4068 */
#define XID_USB_PID_LAST   0x4068

typedef struct xid_usb xid_usb_t;

/* Result of xid_usb_scsi(). */
#define XID_SCSI_GOOD      0               /* CSW status 0 */
#define XID_SCSI_CHECK     1               /* CSW status 1: read the sense data */
#define XID_SCSI_IOERR     (-1)            /* transport failure, device reset tried */

/* Open the printer selected by 'serial' (NULL or "" = the first one found) and
 * 'port' (USB port path "bus-p1.p2...", NULL = any).  With the environment
 * variable XID8300_USB_TEST_SOCKET set, a Unix socket that speaks raw BOT is
 * used instead (tests/mock_xid8300_usb.py).  Returns NULL with a message in
 * 'err' on failure. */
xid_usb_t *xid_usb_open(const char *serial, const char *port, char *err, size_t errlen);

/* Run one SCSI command.  'data_in' selects the data direction; 'len' may be 0.
 * '*actual' (optional) receives the number of data bytes transferred. */
int xid_usb_scsi(xid_usb_t *u, const uint8_t *cdb, int cdb_len, int data_in,
                 uint8_t *data, uint32_t len, uint32_t *actual, int timeout_ms);

void xid_usb_close(xid_usb_t *u);

/* CUPS device discovery: print one "direct xid8300usb://..." line per printer.
 * Returns the number of printers found. */
int xid_usb_list(void);

/* 1 if this build can talk to real USB devices (libusb was available). */
int xid_usb_available(void);

#endif /* XID8300_USB_H */
