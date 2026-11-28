#ifndef BAMBUSCAN_USB_IOCTL_H
#define BAMBUSCAN_USB_IOCTL_H

/* Private IOCTLs between winusb.dll and wineusb.sys (device PDO file handles).
 * All METHOD_BUFFERED: input = struct bs_usb_ioctl [+ OUT data], output = IN data. */

/* FILE_DEVICE_UNKNOWN == FILE_DEVICE_USB, which only usbiodef.h defines */
#define BS_USB_CTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB00 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_BS_USB_CONTROL    BS_USB_CTL(0)  /* setup[] + OUT data; output receives IN data */
#define IOCTL_BS_USB_READ_PIPE  BS_USB_CTL(1)  /* endpoint; output receives data */
#define IOCTL_BS_USB_WRITE_PIPE BS_USB_CTL(2)  /* endpoint + data; Information = bytes written */
#define IOCTL_BS_USB_ABORT_PIPE BS_USB_CTL(3)  /* endpoint */
#define IOCTL_BS_USB_RESET_PIPE BS_USB_CTL(4)  /* endpoint: clear halt on both ends */
#define IOCTL_BS_USB_SET_ALT    BS_USB_CTL(5)  /* iface, alt */

struct bs_usb_ioctl {
    unsigned char endpoint;
    unsigned char iface;
    unsigned char alt;
    unsigned char pad[5];
    unsigned char setup[8];  /* WINUSB_SETUP_PACKET layout */
};

#endif
