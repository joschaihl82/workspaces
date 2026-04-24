/*
 usb_ioctl_probe.c
 Listet USB-Geräte über /dev/bus/usb und liest Device- und Config-Deskriptoren
 mittels USBDEVFS_CONTROL ioctl (GET_DESCRIPTOR). Keine Schreib-/Flash-Operationen.
 Compile: gcc usb_ioctl_probe.c -o usb_ioctl_probe
 Run: sudo ./usb_ioctl_probe
*/

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <dirent.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>

#include <linux/usb/ch9.h>            /* USB descriptor constants */
#include <linux/usbdevice_fs.h>       /* struct usbdevfs_ctrltransfer, USBDEVFS_CONTROL */

static int do_get_descriptor(int fd, uint8_t desc_type, uint8_t desc_index,
                             void *buf, uint16_t len, int timeout_ms)
{
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    /* bmRequestType: Device-to-host | Standard | Device */
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
    ctrl.wValue = (desc_type << 8) | desc_index;
    ctrl.wIndex = 0;
    ctrl.wLength = len;
    ctrl.timeout = timeout_ms;
    ctrl.data = buf;

    int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0) {
        return -1;
    }
    return ret; /* number of bytes returned */
}

static void parse_and_print_device_descriptor(const uint8_t *buf, int len)
{
    if (len < sizeof(struct usb_device_descriptor)) {
        printf("  Device descriptor too short (%d bytes)\n", len);
        return;
    }
    const struct usb_device_descriptor *d = (const struct usb_device_descriptor *)buf;
    printf("  Device Descriptor:\n");
    printf("    bLength: %u\n", d->bLength);
    printf("    bDescriptorType: %u\n", d->bDescriptorType);
    printf("    bcdUSB: %x.%02x\n", d->bcdUSB >> 8, d->bcdUSB & 0xff);
    printf("    bDeviceClass: 0x%02x\n", d->bDeviceClass);
    printf("    bDeviceSubClass: 0x%02x\n", d->bDeviceSubClass);
    printf("    bDeviceProtocol: 0x%02x\n", d->bDeviceProtocol);
    printf("    bMaxPacketSize0: %u\n", d->bMaxPacketSize0);
    printf("    idVendor: 0x%04x\n", d->idVendor);
    printf("    idProduct: 0x%04x\n", d->idProduct);
    printf("    bcdDevice: %x.%02x\n", d->bcdDevice >> 8, d->bcdDevice & 0xff);
    printf("    iManufacturer: %u\n", d->iManufacturer);
    printf("    iProduct: %u\n", d->iProduct);
    printf("    iSerialNumber: %u\n", d->iSerialNumber);
    printf("    bNumConfigurations: %u\n", d->bNumConfigurations);
}

static void hexdump(const uint8_t *buf, int len)
{
    for (int i = 0; i < len; i++) {
        if (i % 16 == 0) printf("    %04x: ", i);
        printf("%02x ", buf[i]);
        if ((i % 16) == 15) printf("\n");
    }
    if (len % 16) printf("\n");
}

static void parse_and_print_config_descriptor(const uint8_t *buf, int len)
{
    if (len < 9) {
        printf("  Config descriptor too short (%d bytes)\n", len);
        return;
    }
    /* First 9 bytes are config descriptor header */
    uint8_t bLength = buf[0];
    uint8_t bDescriptorType = buf[1];
    uint16_t wTotalLength = buf[2] | (buf[3] << 8);
    uint8_t bNumInterfaces = buf[4];
    uint8_t bConfigurationValue = buf[5];
    uint8_t iConfiguration = buf[6];
    uint8_t bmAttributes = buf[7];
    uint8_t bMaxPower = buf[8];

    printf("  Config Descriptor:\n");
    printf("    wTotalLength: %u\n", wTotalLength);
    printf("    bNumInterfaces: %u\n", bNumInterfaces);
    printf("    bConfigurationValue: %u\n", bConfigurationValue);
    printf("    bmAttributes: 0x%02x\n", bmAttributes);
    printf("    bMaxPower (2mA units): %u\n", bMaxPower);

    /* For clarity, dump raw bytes (safe, read-only) */
    printf("  Raw config descriptor (%d bytes):\n", len);
    hexdump(buf, len);
}

static int probe_device_node(const char *path)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        /* Try read-only open if write not permitted */
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "  Could not open %s: %s\n", path, strerror(errno));
            return -1;
        }
    }

    printf("Device node: %s\n", path);

    /* Read Device Descriptor (standard length 18) */
    uint8_t devbuf[18];
    int r = do_get_descriptor(fd, USB_DT_DEVICE, 0, devbuf, sizeof(devbuf), 1000);
    if (r < 0) {
        fprintf(stderr, "  GET_DESCRIPTOR(Device) failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    parse_and_print_device_descriptor(devbuf, r);

    /* Read first 9 bytes of Config Descriptor to get total length */
    uint8_t cfghdr[9];
    r = do_get_descriptor(fd, USB_DT_CONFIG, 0, cfghdr, sizeof(cfghdr), 1000);
    if (r < 0) {
        fprintf(stderr, "  GET_DESCRIPTOR(Config header) failed: %s\n", strerror(errno));
        close(fd);
        return 0; /* device may have no config? continue */
    }
    uint16_t total_len = cfghdr[2] | (cfghdr[3] << 8);
    if (total_len < 9) total_len = 9;
    if (total_len > 4096) total_len = 4096; /* safety cap */

    uint8_t *cfgbuf = malloc(total_len);
    if (!cfgbuf) {
        fprintf(stderr, "  malloc failed\n");
        close(fd);
        return -1;
    }
    r = do_get_descriptor(fd, USB_DT_CONFIG, 0, cfgbuf, total_len, 2000);
    if (r < 0) {
        fprintf(stderr, "  GET_DESCRIPTOR(Config full) failed: %s\n", strerror(errno));
        free(cfgbuf);
        close(fd);
        return -1;
    }
    parse_and_print_config_descriptor(cfgbuf, r);
    free(cfgbuf);

    close(fd);
    return 0;
}

static void scan_dev_bus_usb(void)
{
    const char *base = "/dev/bus/usb";
    DIR *d = opendir(base);
    if (!d) {
        fprintf(stderr, "Could not open %s: %s\n", base, strerror(errno));
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        /* entry->d_name is bus number directory */
        char busdir[PATH_MAX];
        snprintf(busdir, sizeof(busdir), "%s/%s", base, entry->d_name);
        DIR *bd = opendir(busdir);
        if (!bd) continue;
        struct dirent *devent;
        while ((devent = readdir(bd)) != NULL) {
            if (devent->d_name[0] == '.') continue;
            char devpath[PATH_MAX];
            snprintf(devpath, sizeof(devpath), "%s/%s", busdir, devent->d_name);
            /* Probe device node (read-only safe operations) */
            probe_device_node(devpath);
            printf("\n");
        }
        closedir(bd);
    }
    closedir(d);
}

int main(int argc, char **argv)
{
    printf("USB ioctl probe (nur lesend). Starte Scan von /dev/bus/usb\n");
    printf("Hinweis: Root-Rechte können erforderlich sein.\n\n");

    scan_dev_bus_usb();

    printf("Scan beendet.\n");
    return 0;
}
