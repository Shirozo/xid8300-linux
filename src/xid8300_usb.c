/*
 * USB transport for the Matica XID8300 / XID8100: SCSI commands over USB
 * Mass Storage Bulk-Only Transport, as done by the Windows kernel driver
 * PDR23UD6.sys (docs/PROTOCOL.md §12.1).
 *
 * Built with libusb-1.0 when HAVE_LIBUSB is defined.  Without it only the
 * test transport (XID8300_USB_TEST_SOCKET) works.
 */

#include "xid8300_usb.h"
#include "xid8300.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef HAVE_LIBUSB
#  include <libusb.h>
#endif

#define CBW_LEN  31
#define CSW_LEN  13
#define CBW_SIG  0x43425355     /* "USBC" */
#define CSW_SIG  0x53425355     /* "USBS" */

struct xid_usb
{
  int      sock;                /* test transport: Unix socket, else -1 */
  uint32_t tag;
#ifdef HAVE_LIBUSB
  libusb_context       *ctx;
  libusb_device_handle *h;
  int                  iface;
  unsigned char        ep_in, ep_out;
#endif
};


/*
 * Test transport: the same bytes as the bulk pipes, over a Unix stream socket.
 * The mock answers a data-in stage with exactly the requested length.
 */

static int
sock_write(int fd, const uint8_t *p, size_t len)
{
  while (len)
  {
    ssize_t n = write(fd, p, len);

    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return (-1);
    p   += n;
    len -= (size_t)n;
  }
  return (0);
}

static int
sock_read(int fd, uint8_t *p, size_t len)
{
  while (len)
  {
    ssize_t n = read(fd, p, len);

    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return (-1);
    p   += n;
    len -= (size_t)n;
  }
  return (0);
}

static xid_usb_t *
open_test_socket(const char *path, char *err, size_t errlen)
{
  struct sockaddr_un sa;
  xid_usb_t          *u;
  int                fd;

  memset(&sa, 0, sizeof(sa));
  sa.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(sa.sun_path))
  {
    snprintf(err, errlen, "test socket path too long");
    return (NULL);
  }
  strcpy(sa.sun_path, path);

  if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
      connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
  {
    snprintf(err, errlen, "test socket %s: %s", path, strerror(errno));
    if (fd >= 0)
      close(fd);
    return (NULL);
  }

  if ((u = calloc(1, sizeof(*u))) == NULL)
  {
    close(fd);
    snprintf(err, errlen, "out of memory");
    return (NULL);
  }
  u->sock = fd;
  return (u);
}


#ifdef HAVE_LIBUSB

static int
is_xid(const struct libusb_device_descriptor *d)
{
  return (d->idVendor == XID_USB_VID && d->idProduct >= XID_USB_PID_FIRST &&
          d->idProduct <= XID_USB_PID_LAST);
}

/* "bus-p1.p2..." like the Linux sysfs name. */
static void
port_path(libusb_device *dev, char *buf, size_t len)
{
  uint8_t ports[8];
  int     n = libusb_get_port_numbers(dev, ports, (int)sizeof(ports));
  size_t  o;

  o = (size_t)snprintf(buf, len, "%u", libusb_get_bus_number(dev));
  for (int i = 0; i < n && o < len; i ++)
    o += (size_t)snprintf(buf + o, len - o, "%c%u", i ? '.' : '-', ports[i]);
}

static void
serial_of(libusb_device_handle *h, const struct libusb_device_descriptor *d, char *buf, int len)
{
  buf[0] = '\0';
  if (d->iSerialNumber &&
      libusb_get_string_descriptor_ascii(h, d->iSerialNumber, (unsigned char *)buf, len) < 0)
    buf[0] = '\0';
}

/* Interface 0xFF/0x06/0x50 with one bulk IN and one bulk OUT endpoint. */
static int
find_interface(libusb_device *dev, int *iface, unsigned char *ep_in, unsigned char *ep_out)
{
  struct libusb_config_descriptor *cfg;
  int                              found = 0;

  if (libusb_get_active_config_descriptor(dev, &cfg) != 0 &&
      libusb_get_config_descriptor(dev, 0, &cfg) != 0)
    return (0);

  for (int i = 0; i < cfg->bNumInterfaces && !found; i ++)
  {
    for (int a = 0; a < cfg->interface[i].num_altsetting && !found; a ++)
    {
      const struct libusb_interface_descriptor *id = cfg->interface[i].altsetting + a;
      unsigned char in = 0, out = 0;

      for (int e = 0; e < id->bNumEndpoints; e ++)
      {
        const struct libusb_endpoint_descriptor *ed = id->endpoint + e;

        if ((ed->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK)
          continue;
        if (ed->bEndpointAddress & LIBUSB_ENDPOINT_IN)
          in = in ? in : ed->bEndpointAddress;
        else
          out = out ? out : ed->bEndpointAddress;
      }

      if (in && out && (id->bInterfaceClass == 0xff || id->bInterfaceClass == 0x08))
      {
        *iface  = id->bInterfaceNumber;
        *ep_in  = in;
        *ep_out = out;
        found   = 1;
      }
    }
  }

  libusb_free_config_descriptor(cfg);
  return (found);
}

/* Bulk-Only Mass Storage Reset, then clear both halts (BOT §5.3.4). */
static void
reset_recovery(xid_usb_t *u)
{
  libusb_control_transfer(u->h, 0x21, 0xff, 0, (uint16_t)u->iface, NULL, 0, 2000);
  libusb_clear_halt(u->h, u->ep_in);
  libusb_clear_halt(u->h, u->ep_out);
}

static int
bulk(xid_usb_t *u, unsigned char ep, uint8_t *p, uint32_t len, uint32_t *done, int ms)
{
  uint32_t got = 0;
  int      rc  = 0;

  /* libusb splits large transfers itself; loop only on partial OUT writes. */
  while (got < len)
  {
    int chunk = 0;

    rc = libusb_bulk_transfer(u->h, ep, p + got, (int)(len - got), &chunk, ms);
    got += (uint32_t)chunk;
    if (rc != 0 || (ep & LIBUSB_ENDPOINT_IN))
      break;
  }

  if (done)
    *done = got;
  return (rc);
}

#endif /* HAVE_LIBUSB */


xid_usb_t *
xid_usb_open(const char *serial, const char *port, char *err, size_t errlen)
{
  const char *test = getenv("XID8300_USB_TEST_SOCKET");

  if (test && *test)
    return (open_test_socket(test, err, errlen));

#ifdef HAVE_LIBUSB
  libusb_context *ctx = NULL;
  libusb_device  **list = NULL, *pick = NULL;
  ssize_t        n;
  xid_usb_t      *u;
  int            rc;

  if ((rc = libusb_init(&ctx)) != 0)
  {
    snprintf(err, errlen, "libusb_init: %s", libusb_strerror(rc));
    return (NULL);
  }

  if ((n = libusb_get_device_list(ctx, &list)) < 0)
  {
    snprintf(err, errlen, "libusb_get_device_list: %s", libusb_strerror((int)n));
    libusb_exit(ctx);
    return (NULL);
  }

  /* Pass 0: serial and port must match.  Pass 1: serial only - the port is
   * just a tie-breaker, the cable may have moved to another socket. */
  for (int pass = (port && *port) ? 0 : 1; pass < 2 && !pick; pass ++)
  {
    for (ssize_t i = 0; i < n && !pick; i ++)
    {
      struct libusb_device_descriptor d;
      libusb_device_handle            *h;
      char                            sn[128], pp[64];

      if (libusb_get_device_descriptor(list[i], &d) || !is_xid(&d))
        continue;

      port_path(list[i], pp, sizeof(pp));
      if (pass == 0 && strcmp(port, pp))
        continue;

      if (serial && *serial && strcmp(serial, "unknown"))
      {
        if (libusb_open(list[i], &h))
          continue;
        serial_of(h, &d, sn, sizeof(sn));
        libusb_close(h);
        if (strcmp(sn, serial))
          continue;
      }

      pick = libusb_ref_device(list[i]);
    }
  }

  libusb_free_device_list(list, 1);

  if (!pick)
  {
    snprintf(err, errlen, "no Matica card printer found on USB%s%s",
             serial && *serial ? " with serial number " : "", serial && *serial ? serial : "");
    libusb_exit(ctx);
    return (NULL);
  }

  if ((u = calloc(1, sizeof(*u))) == NULL)
  {
    libusb_unref_device(pick);
    libusb_exit(ctx);
    snprintf(err, errlen, "out of memory");
    return (NULL);
  }
  u->sock = -1;
  u->ctx  = ctx;

  if (!find_interface(pick, &u->iface, &u->ep_in, &u->ep_out))
  {
    snprintf(err, errlen, "printer has no bulk-only interface");
    goto fail;
  }

  if ((rc = libusb_open(pick, &u->h)) != 0)
  {
    snprintf(err, errlen, "cannot open the printer: %s%s", libusb_strerror(rc),
             rc == LIBUSB_ERROR_ACCESS ? " (the backend must run as root, or install the udev rule)" : "");
    goto fail;
  }

  libusb_set_auto_detach_kernel_driver(u->h, 1);

  if ((rc = libusb_claim_interface(u->h, u->iface)) != 0)
  {
    snprintf(err, errlen, "cannot claim the printer interface: %s%s", libusb_strerror(rc),
             rc == LIBUSB_ERROR_BUSY ? " (another program, such as ipp-usb, is using it)" : "");
    libusb_close(u->h);
    u->h = NULL;
    goto fail;
  }

  libusb_unref_device(pick);
  return (u);

fail:
  libusb_unref_device(pick);
  libusb_exit(ctx);
  free(u);
  return (NULL);

#else
  (void)serial;
  (void)port;
  snprintf(err, errlen, "this backend was built without libusb, so USB is not available");
  return (NULL);
#endif
}


int
xid_usb_scsi(xid_usb_t *u, const uint8_t *cdb, int cdb_len, int data_in,
             uint8_t *data, uint32_t len, uint32_t *actual, int timeout_ms)
{
  uint8_t  cbw[CBW_LEN], csw[CSW_LEN];
  uint32_t done = 0;

  if (actual)
    *actual = 0;
#ifndef HAVE_LIBUSB
  (void)timeout_ms;
#endif

  /* CBW (BOT §5.1).  PDR23UD6.sys: LUN 0, flags 0x80 unless the SRB asked for
   * data out, CB length = the real CDB length. */
  memset(cbw, 0, sizeof(cbw));
  xid_put_le32(cbw, CBW_SIG);
  xid_put_le32(cbw + 4, ++ u->tag);
  xid_put_le32(cbw + 8, len);
  cbw[12] = (len && !data_in) ? 0x00 : 0x80;
  cbw[13] = 0;
  cbw[14] = (uint8_t)cdb_len;
  memcpy(cbw + 15, cdb, (size_t)cdb_len);

  if (u->sock >= 0)
  {
    if (sock_write(u->sock, cbw, sizeof(cbw)))
      return (XID_SCSI_IOERR);
    if (len && (data_in ? sock_read(u->sock, data, len) : sock_write(u->sock, data, len)))
      return (XID_SCSI_IOERR);
    done = len;
    if (sock_read(u->sock, csw, sizeof(csw)))
      return (XID_SCSI_IOERR);
  }
#ifdef HAVE_LIBUSB
  else
  {
    int rc;

    if ((rc = bulk(u, u->ep_out, cbw, sizeof(cbw), NULL, 5000)) != 0)
    {
      fprintf(stderr, "DEBUG: USB: CBW failed: %s\n", libusb_strerror(rc));
      reset_recovery(u);
      return (XID_SCSI_IOERR);
    }

    if (len)
    {
      rc = bulk(u, data_in ? u->ep_in : u->ep_out, data, len, &done, timeout_ms);
      if (rc == LIBUSB_ERROR_PIPE)                  /* device ended the data stage */
        libusb_clear_halt(u->h, data_in ? u->ep_in : u->ep_out);
      else if (rc != 0)
      {
        fprintf(stderr, "DEBUG: USB: data stage failed: %s\n", libusb_strerror(rc));
        reset_recovery(u);
        return (XID_SCSI_IOERR);
      }
    }

    uint32_t got = 0;

    rc = bulk(u, u->ep_in, csw, sizeof(csw), &got, timeout_ms);
    if (rc == LIBUSB_ERROR_PIPE)
    {
      libusb_clear_halt(u->h, u->ep_in);
      rc = bulk(u, u->ep_in, csw, sizeof(csw), &got, timeout_ms);
    }
    if (rc != 0 || got != CSW_LEN)
    {
      fprintf(stderr, "DEBUG: USB: no status (CSW) from printer: %s\n",
              rc ? libusb_strerror(rc) : "short read");
      reset_recovery(u);
      return (XID_SCSI_IOERR);
    }
  }
#endif

  if (xid_get_le32(csw) != CSW_SIG)
  {
    fputs("DEBUG: USB: bad CSW signature.\n", stderr);
#ifdef HAVE_LIBUSB
    if (u->sock < 0)
      reset_recovery(u);
#endif
    return (XID_SCSI_IOERR);
  }

  if (xid_get_le32(csw + 4) != u->tag)
    fprintf(stderr, "DEBUG: USB: CSW tag %u, expected %u.\n", xid_get_le32(csw + 4), u->tag);

  if (actual)
  {
    uint32_t residue = xid_get_le32(csw + 8);

    *actual = residue <= done ? done - residue : done;
  }

  switch (csw[12])
  {
    case 0 :
      return (XID_SCSI_GOOD);
    case 1 :
      return (XID_SCSI_CHECK);
    default :                                       /* phase error */
      fputs("DEBUG: USB: phase error, resetting the printer interface.\n", stderr);
#ifdef HAVE_LIBUSB
      if (u->sock < 0)
        reset_recovery(u);
#endif
      return (XID_SCSI_IOERR);
  }
}


void
xid_usb_close(xid_usb_t *u)
{
  if (!u)
    return;

  if (u->sock >= 0)
    close(u->sock);
#ifdef HAVE_LIBUSB
  if (u->h)
  {
    libusb_release_interface(u->h, u->iface);
    libusb_close(u->h);
  }
  if (u->ctx)
    libusb_exit(u->ctx);
#endif
  free(u);
}


int
xid_usb_list(void)
{
#ifdef HAVE_LIBUSB
  libusb_context *ctx = NULL;
  libusb_device  **list = NULL;
  ssize_t        n;
  int            found = 0;

  if (libusb_init(&ctx) != 0)
    return (0);

  if ((n = libusb_get_device_list(ctx, &list)) < 0)
  {
    libusb_exit(ctx);
    return (0);
  }

  for (ssize_t i = 0; i < n; i ++)
  {
    struct libusb_device_descriptor d;
    libusb_device_handle            *h;
    char                            sn[128] = "", pp[64];

    if (libusb_get_device_descriptor(list[i], &d) || !is_xid(&d))
      continue;

    port_path(list[i], pp, sizeof(pp));
    if (libusb_open(list[i], &h) == 0)
    {
      serial_of(h, &d, sn, sizeof(sn));
      libusb_close(h);
    }

    /* The serial number may be the same on every unit (seen: "0000000001"),
     * so the port is part of the URI too; it is only a tie-breaker. */
    printf("direct xid8300usb://Matica/XID8300?serial=%s&port=%s \"Matica XID8300\" "
           "\"Matica XID8300/XID8100 (USB)\" \"MFG:Matica;MDL:XID8300;CMD:XID8300;\" \"USB %s\"\n",
           sn[0] ? sn : "unknown", pp, pp);
    found ++;
  }

  libusb_free_device_list(list, 1);
  libusb_exit(ctx);
  return (found);
#else
  return (0);
#endif
}


int
xid_usb_available(void)
{
#ifdef HAVE_LIBUSB
  return (1);
#else
  return (0);
#endif
}
