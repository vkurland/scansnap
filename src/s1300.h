/*
 * Userspace driver for the Fujitsu ScanSnap S1300 (USB 04c5:11ed).
 *
 * The protocol, calibration algorithm and command tables follow the SANE
 * epjitsu backend (m. allan noah et al.). GPL-2.0-or-later.
 */
#ifndef S1300_H
#define S1300_H

#include <stddef.h>
#include <stdint.h>

#define S1300_VID 0x04c5
#define S1300_PID 0x11ed

enum {
    SS_OK = 0,
    SS_ERR_NOT_FOUND = -1, /* no scanner on the bus */
    SS_ERR_IO = -2,        /* USB transfer failed or scanner said no */
    SS_ERR_FIRMWARE = -3,  /* firmware file missing or upload failed */
    SS_ERR_NO_PAPER = -4,  /* feeder is empty */
    SS_ERR_NOMEM = -5,
    SS_ERR_INVAL = -6,
    SS_ERR_BUSY = -7,      /* another process holds the scanner */
    SS_ERR_UNSUPPORTED = -8,
};

typedef struct ss_device ss_device;

typedef struct {
    int paper_in_hopper; /* a sheet sits in the feeder */
    int paper_at_top;    /* a sheet is pulled partly into the feeder */
    int cover_open;      /* the feeder cover / paper chute is open */
    int button;          /* the blue Scan button is held down */
    int power_save;      /* scanner reports power-saving mode */
} ss_hw_status;

typedef struct {
    int dpi;         /* output resolution, 50..600. Hardware runs at 150, 200, 300 or 600 */
    int duplex;      /* capture the back side too (same pass, no speed cost) */
    int page_width;  /* in 1/1200 inch, centred. 0 = full sensor width (8.64 in) */
    int page_height; /* in 1/1200 inch. 0 = detect the end of each sheet */
    int brightness;  /* -127..127, applied by the scanner's LUT */
    int contrast;    /* -127..127 */
    int tone;        /* SS_TONE_LINEAR (as the sensor sees it, crisp text) or
                        SS_TONE_SRGB (display brightness, for photos); applied
                        in the scanner's 12-bit tone table */
} ss_scan_params;

enum { SS_TONE_LINEAR = 0, SS_TONE_SRGB = 1 };

typedef struct {
    int width, height; /* pixels */
    int dpi;
    size_t stride;     /* bytes per row, width * 3 */
    uint8_t *rgb;      /* 8-bit RGB, top row first */
} ss_page;

const char *ss_strerror(int err);

/* Log sink. Levels: 1 errors, 2 info, 3 protocol detail, 4 USB trace. */
void ss_set_log_level(int level);
void ss_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Default firmware search; returns a static path or NULL. */
const char *ss_find_firmware(void);

/* Is an S1300 attached right now? Cheap, does not open it. */
int ss_present(void);

/* Open the scanner, upload firmware if the scanner was just powered on. */
int ss_open(ss_device **out, const char *firmware_path);
void ss_close(ss_device *d);

const char *ss_vendor(const ss_device *d);
const char *ss_model(const ss_device *d);
int ss_usb_powered(const ss_device *d);

int ss_get_hw_status(ss_device *d, ss_hw_status *st);

/* A batch is one or more sheets fed with the same settings.
 * ss_begin() only records settings. The first ss_scan_sheet() feeds the
 * sheet and calibrates (lamp, offset, gain) before the first scan. */
int ss_begin(ss_device *d, const ss_scan_params *p);
/* Feed and scan one sheet. back may be NULL for simplex.
 * Returns SS_ERR_NO_PAPER when the feeder is empty. */
int ss_scan_sheet(ss_device *d, ss_page *front, ss_page *back);
void ss_end(ss_device *d);

/* Diagnostics: run the calibration for the current batch settings without
 * feeding paper (the lamp is left off afterwards). */
int ss_calibrate_only(ss_device *d);

/* Forget calibrations remembered from earlier batches (they are reused
 * until the scanner is switched off). */
void ss_forget_calibration(void);

/* Read the scanner's 256-byte information block (command 0x24). */
int ss_read_info(ss_device *d, unsigned char out[256]);

void ss_page_free(ss_page *p);

#endif
