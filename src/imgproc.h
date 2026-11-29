#ifndef SCANSNAP_IMGPROC_H
#define SCANSNAP_IMGPROC_H

#include "output.h"
#include "s1300.h"

enum { MODE_COLOR, MODE_GRAY, MODE_BW };
enum { TONE_DOCUMENT, TONE_PHOTO };

/* Convert a scanned RGB page to the output mode. threshold 0..255 (bw),
 * curve 0..127 = how much the threshold follows local brightness. */
int page_convert(const ss_page *pg, int mode, int threshold, int curve, image_t *out);

/* Heuristic: no ink anywhere except near the edges. */
int page_is_blank(const ss_page *pg, double *ink_ratio);

/* Trim the region outside the sheet (scanner background) on all four sides.
 * Works in place. */
void page_autocrop(ss_page *pg);

/* Straighten a sheet fed at an angle (0.15 to 8 degrees), measured from its
 * edges against the scanner background. Returns the correction in degrees,
 * 0 if none was applied. Run before page_autocrop. */
double page_deskew(ss_page *pg);

/* Make the paper white: per-channel levels so the paper colour maps to
 * white, plus `strength` percent of headroom that wipes out faint
 * show-through. 0 disables, 10 is a good default for documents. */
void page_whiten(ss_page *pg, int strength);

/* Rotate clockwise by 90, 180 or 270 degrees. */
int page_rotate_cw(ss_page *pg, int degrees);

/* Convert the scanner's near-linear values to sRGB (for photos). */
void page_tone_srgb(ss_page *pg);

/* Apply out = in^g to every channel (g > 1 darkens midtones). */
void page_gamma(ss_page *pg, double g);

typedef struct {
    int mode;       /* MODE_COLOR / MODE_GRAY / MODE_BW */
    int autocrop;   /* trim scanner background */
    int deskew;     /* straighten before cropping (needs autocrop) */
    int autorotate; /* turn pages whose text is sideways or upside down */
    int whiten;     /* page_whiten strength, 0 = off */
    int keep_blank; /* 0 = report blank pages so callers drop them */
    int threshold;  /* bw threshold */
    int tone;       /* TONE_DOCUMENT (as scanned) or TONE_PHOTO (sRGB curve) */
    double gamma;   /* 1.0 = unchanged */
} proc_opts;

/* Full post-scan pipeline. Returns 1 if the page is blank and should be
 * dropped (out untouched), 0 with out filled, -1 on error. */
int process_page(ss_page *pg, const proc_opts *o, image_t *out, double *ink);

#endif
