// Read-only probe of the ScanSnap S1300: descriptors, status, identity, hw sensors.
#include <stdio.h>
#include <string.h>
#include <libusb.h>

static int bulk(libusb_device_handle *h, unsigned char ep, unsigned char *buf, int len, int *got) {
    return libusb_bulk_transfer(h, ep, buf, len, got, 3000);
}

int main(void) {
    libusb_context *ctx; libusb_init(&ctx);
    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, 0x04c5, 0x11ed);
    if (!h) { fprintf(stderr, "open failed\n"); return 1; }
    libusb_device *d = libusb_get_device(h);
    struct libusb_device_descriptor dd; libusb_get_device_descriptor(d, &dd);
    printf("bcdUSB %04x class %02x/%02x/%02x maxpkt0 %d bcdDevice %04x nconf %d\n",
           dd.bcdUSB, dd.bDeviceClass, dd.bDeviceSubClass, dd.bDeviceProtocol,
           dd.bMaxPacketSize0, dd.bcdDevice, dd.bNumConfigurations);
    struct libusb_config_descriptor *cd;
    if (libusb_get_config_descriptor(d, 0, &cd) == 0) {
        printf("config %d: %d interfaces, maxpower %dmA attr %02x\n", cd->bConfigurationValue,
               cd->bNumInterfaces, cd->MaxPower * 2, cd->bmAttributes);
        for (int i = 0; i < cd->bNumInterfaces; i++)
            for (int a = 0; a < cd->interface[i].num_altsetting; a++) {
                const struct libusb_interface_descriptor *id = &cd->interface[i].altsetting[a];
                printf(" if %d alt %d class %02x/%02x/%02x eps %d\n", id->bInterfaceNumber,
                       id->bAlternateSetting, id->bInterfaceClass, id->bInterfaceSubClass,
                       id->bInterfaceProtocol, id->bNumEndpoints);
                for (int e = 0; e < id->bNumEndpoints; e++)
                    printf("  ep %02x attr %02x maxpkt %d\n", id->endpoint[e].bEndpointAddress,
                           id->endpoint[e].bmAttributes, id->endpoint[e].wMaxPacketSize);
            }
        libusb_free_config_descriptor(cd);
    }
    int cfg = -1; libusb_get_configuration(h, &cfg); printf("current config %d\n", cfg);
    if (cfg != 1) printf("set_configuration: %s\n", libusb_error_name(libusb_set_configuration(h, 1)));
    int r = libusb_claim_interface(h, 0);
    printf("claim: %s\n", libusb_error_name(r));
    if (r) return 1;

    unsigned char out_ep = 0x02, in_ep = 0x81; // confirmed from descriptor dump above
    unsigned char buf[64]; int got;
    struct { const char *name; unsigned char cmd[2]; int inlen; } q[] = {
        {"get_stat 1b03", {0x1b, 0x03}, 2},
        {"get_ident 1b13", {0x1b, 0x13}, 0x20},
        {"hw_status 1b33", {0x1b, 0x33}, 4},
    };
    for (int i = 0; i < 3; i++) {
        r = bulk(h, out_ep, q[i].cmd, 2, &got);
        if (r) { printf("%s write: %s\n", q[i].name, libusb_error_name(r)); continue; }
        memset(buf, 0, sizeof buf);
        r = bulk(h, in_ep, buf, q[i].inlen, &got);
        printf("%s -> %s, %d bytes:", q[i].name, libusb_error_name(r), got);
        for (int k = 0; k < got; k++) printf(" %02x", buf[k]);
        if (i == 1) printf("  \"%.*s\"", got, buf);
        printf("\n");
    }
    libusb_release_interface(h, 0);
    libusb_close(h); libusb_exit(ctx);
    return 0;
}
