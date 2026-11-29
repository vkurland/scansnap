#ifndef SCANSNAP_ESCL_CLIENT_H
#define SCANSNAP_ESCL_CLIENT_H

#include "batch.h"

/* GET /eSCL/ScannerStatus from the local service into out. 0 on success. */
int escl_status(int port, char *out, size_t n);

/* Scan the feeder through the local service into path (a PATH_MAX buffer,
 * updated like scan_batch's). Returns pages
 * written, 0 if the feeder was empty, -1 on error. */
int escl_scan(int port, const opts_t *o, char *path);

#endif
