#ifndef SCANSNAP_OUTPUT_H
#define SCANSNAP_OUTPUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* channels: 3 = RGB, 1 = 8-bit gray, 0 = 1-bit (MSB first, 1 = black) */
typedef struct {
    int width, height, dpi, channels;
    size_t stride;
    uint8_t *data;
} image_t;

void image_free(image_t *im);

/* Load any ImageIO-readable file as 8-bit RGB (stride = width*3). */
int read_image_rgb(const char *path, int *w, int *h, uint8_t **rgb);

/* JPEG via ImageIO. *out is malloc'd. */
int encode_jpeg(const image_t *im, int quality, uint8_t **out, size_t *outlen);

/* Encode one page as "image/jpeg", "image/png" or "application/pdf"
 * (single-page PDF, searchable when ocr is set). *out is malloc'd. */
int encode_document(const image_t *im, const char *mime, int quality, int ocr, uint8_t **out, size_t *outlen);

/* Write a single image; type from extension (.jpg .png .tif). */
int write_image_file(const char *path, const image_t *im, int quality);

/* Multi-page and searchable PDFs: see ocr.h */

#endif
