#ifndef SCANSNAP_SERVE_H
#define SCANSNAP_SERVE_H

#include "batch.h"

typedef struct {
    int port;          /* TCP port for eSCL; 0 = pick one */
    int local_only;    /* listen on loopback only, advertise to this Mac only */
    int no_escl;       /* button scanning only */
    double escl_gamma; /* applied to eSCL images; 1.0 = none (macOS 27 passes values through as sRGB) */
    int escl_quality;  /* JPEG quality for eSCL */
} serve_opts;

/* Run until *stop: keep the scanner connected, scan to o->dir on button
 * presses, and serve eSCL (AirScan) with Bonjour so Image Capture, Preview
 * and other Macs can scan. */
int serve_main(const opts_t *o, const serve_opts *so, volatile sig_atomic_t *stop);

#endif
