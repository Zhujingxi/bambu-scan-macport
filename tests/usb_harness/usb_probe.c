/* usb_probe.exe: drives the Bambu Lab S1 through the same libusb 1.0.30 WinUSB backend that
 * scan_device.dll / sss_io.dll link statically, exercising enumeration (hub IOCTLs, setupapi proxy),
 * SuperSpeed reporting, open/claim (wineusb.sys + IOKit), control transfers, clear-halt and bulk
 * transfer cancellation. Run inside the prefix; LIBUSB_DEBUG=4 for backend traces. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "libusb.h"

#define CHECK(expr) do { int r_ = (expr); if (r_ < 0) { printf("FAIL %s: %s\n", #expr, libusb_error_name(r_)); failures++; } } while (0)

static const char *speed_name(int s)
{
    static const char *names[] = { "unknown", "low", "full", "high", "super", "super+", "super+x2" };
    return s >= 0 && s <= 6 ? names[s] : "?";
}

int main(int argc, char **argv)
{
    unsigned vid = 0x39ed, pid = 0x0004;
    libusb_device **list, *dev = NULL;
    libusb_device_handle *h;
    struct libusb_device_descriptor dd;
    struct libusb_config_descriptor *cfg;
    unsigned char buf[16384];
    int failures = 0, n, i, j, k, len;
    ssize_t count;

    if (argc > 1) sscanf(argv[1], "%x:%x", &vid, &pid);
    if (libusb_init_context(NULL, NULL, 0)) return printf("FAIL libusb_init\n"), 1;

    count = libusb_get_device_list(NULL, &list);
    printf("devices: %zd\n", count);
    for (i = 0; i < count; i++) {
        libusb_get_device_descriptor(list[i], &dd);
        printf("  %04x:%04x bus %u port %u addr %u speed %s\n", dd.idVendor, dd.idProduct,
               libusb_get_bus_number(list[i]), libusb_get_port_number(list[i]),
               libusb_get_device_address(list[i]), speed_name(libusb_get_device_speed(list[i])));
        if (dd.idVendor == vid && dd.idProduct == pid) dev = list[i];
    }
    if (!dev) return printf("FAIL %04x:%04x not enumerated\n", vid, pid), 1;

    /* scan_device.dll rejects anything below LIBUSB_SPEED_SUPER */
    if (libusb_get_device_speed(dev) < LIBUSB_SPEED_SUPER) {
        printf("FAIL speed %s < super\n", speed_name(libusb_get_device_speed(dev)));
        failures++;
    }

    CHECK(libusb_get_active_config_descriptor(dev, &cfg));
    if (!cfg) return 1;
    printf("config %u: %u interfaces\n", cfg->bConfigurationValue, cfg->bNumInterfaces);
    for (i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface_descriptor *id = &cfg->interface[i].altsetting[0];
        printf("  if %u class %02x eps:", id->bInterfaceNumber, id->bInterfaceClass);
        for (j = 0; j < id->bNumEndpoints; j++)
            printf(" %02x/%s/%u", id->endpoint[j].bEndpointAddress,
                   (id->endpoint[j].bmAttributes & 3) == 2 ? "bulk" : (id->endpoint[j].bmAttributes & 3) == 3 ? "int" : "?",
                   id->endpoint[j].wMaxPacketSize);
        printf("\n");
    }

    CHECK(libusb_open(dev, &h));
    if (failures && !h) return 1;
    libusb_get_device_descriptor(dev, &dd);
    for (k = 1; k <= 3; k++) {
        unsigned char idx = k == 1 ? dd.iManufacturer : k == 2 ? dd.iProduct : dd.iSerialNumber;
        if (!idx) continue;
        len = libusb_get_string_descriptor_ascii(h, idx, buf, sizeof(buf));
        if (len < 0) { printf("FAIL string %u: %s\n", idx, libusb_error_name(len)); failures++; }
        else printf("string %u: %s\n", idx, buf);
    }

    /* like sss_io ProtoClientUsb::Init: claim every interface, alt 0, clear halt on all endpoints */
    for (i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface_descriptor *id = &cfg->interface[i].altsetting[0];
        CHECK(libusb_claim_interface(h, id->bInterfaceNumber));
        CHECK(libusb_set_interface_alt_setting(h, id->bInterfaceNumber, 0));
        for (j = 0; j < id->bNumEndpoints; j++) CHECK(libusb_clear_halt(h, id->endpoint[j].bEndpointAddress));
    }

    /* a bulk IN with nothing to read must time out (libusb cancels via CancelIoEx -> AbortPipe) */
    for (i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface_descriptor *id = &cfg->interface[i].altsetting[0];
        for (j = 0; j < id->bNumEndpoints; j++) {
            unsigned char ep = id->endpoint[j].bEndpointAddress;
            if (!(ep & 0x80) || (id->endpoint[j].bmAttributes & 3) != 2) continue;
            n = 0;
            k = libusb_bulk_transfer(h, ep, buf, sizeof(buf), &n, 300);
            printf("bulk in %02x: %s (%d bytes)\n", ep, k ? libusb_error_name(k) : "ok", n);
            if (k && k != LIBUSB_ERROR_TIMEOUT) failures++;
        }
    }

    for (i = 0; i < cfg->bNumInterfaces; i++) libusb_release_interface(h, cfg->interface[i].altsetting[0].bInterfaceNumber);
    libusb_close(h);
    libusb_free_config_descriptor(cfg);
    libusb_free_device_list(list, 1);
    libusb_exit(NULL);
    printf(failures ? "RESULT: %d failure(s)\n" : "RESULT: PASS\n", failures);
    return failures != 0;
}
