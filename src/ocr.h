/*
 * Text recognition, page orientation and searchable PDFs, using macOS's
 * Vision framework (on-device; nothing leaves the Mac) and Core Graphics.
 */
#ifndef SCANSNAP_OCR_H
#define SCANSNAP_OCR_H

#include "output.h"
#include "s1300.h"

/* Clockwise rotation in degrees (0, 90, 180 or 270) that turns the page's
 * text upright. 0 when the page has too little text to tell. */
int ocr_detect_rotation(const ss_page *pg);

/* Load Vision's text model ahead of the first page (the very first use on a
 * Mac takes about 25 s; later ones a fraction of a second). */
void ocr_warm_up(void);

/* A multi-page PDF built in memory: one image per page, JPEG for colour and
 * gray, 1-bit for black & white, plus an invisible text layer when `ocr` is
 * set. Recognition runs in the background as pages are added; writing waits
 * for it. Pages can be added after a write and the PDF written again. */
typedef struct pdfdoc pdfdoc;

pdfdoc *pdfdoc_new(int ocr);
void pdfdoc_free(pdfdoc *d);
int pdfdoc_add_page(pdfdoc *d, const image_t *im, int jpeg_quality);
int pdfdoc_page_count(const pdfdoc *d);
/* The recognized text of all pages, a line per text line, at most `max`
 * bytes; waits for recognition. malloc'd, NULL without OCR or text. */
char *pdfdoc_text(pdfdoc *d, size_t max);
/* Author (who the document is from), Subject and Keywords for the PDF's
 * document information, shown by Finder's Get Info and searched by
 * Spotlight. NULL or "" leaves a field out. */
void pdfdoc_set_info(pdfdoc *d, const char *author, const char *subject, const char *keywords);
/* Write to `path` via `path.partial` and a rename. 0 on success. */
int pdfdoc_write(pdfdoc *d, const char *path, const char *title);
/* Same, into memory; *out is malloc'd. */
int pdfdoc_write_data(pdfdoc *d, const char *title, uint8_t **out, size_t *len);

#endif
