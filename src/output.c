/* Image output using macOS's ImageIO; PDFs are written by ocr.m. */
#include "output.h"
#include "ocr.h"

#include <ApplicationServices/ApplicationServices.h>
#include <ImageIO/ImageIO.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

void image_free(image_t *im)
{
    if (!im)
        return;
    free(im->data);
    memset(im, 0, sizeof *im);
}

int read_image_rgb(const char *path, int *w, int *h, uint8_t **rgb)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src)
        return -1;
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    if (!img)
        return -1;
    *w = (int)CGImageGetWidth(img);
    *h = (int)CGImageGetHeight(img);
    uint8_t *rgbx = malloc((size_t)*w * *h * 4);
    *rgb = malloc((size_t)*w * *h * 3);
    if (!rgbx || !*rgb) {
        free(rgbx);
        free(*rgb);
        CGImageRelease(img);
        return -1;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(rgbx, *w, *h, 8, (size_t)*w * 4, cs,
                                             kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault);
    CGContextDrawImage(ctx, CGRectMake(0, 0, *w, *h), img);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CGImageRelease(img);
    for (size_t i = 0, n = (size_t)*w * *h; i < n; i++)
        memcpy(*rgb + i * 3, rgbx + i * 4, 3);
    free(rgbx);
    return 0;
}

/* 1-bit -> 8-bit gray copy (for formats that we don't write as bilevel) */
static uint8_t *expand_bw(const image_t *im)
{
    uint8_t *g = malloc((size_t)im->width * im->height);
    if (!g)
        return NULL;
    for (int y = 0; y < im->height; y++) {
        const uint8_t *row = im->data + (size_t)y * im->stride;
        for (int x = 0; x < im->width; x++)
            g[(size_t)y * im->width + x] = (row[x >> 3] & (0x80 >> (x & 7))) ? 0 : 255;
    }
    return g;
}

static CGImageRef make_cgimage(const image_t *im, uint8_t **owned)
{
    *owned = NULL;
    const uint8_t *data = im->data;
    size_t stride = im->stride;
    int ch = im->channels;
    if (ch == 0) {
        *owned = expand_bw(im);
        if (!*owned)
            return NULL;
        data = *owned;
        stride = im->width;
        ch = 1;
    }
    CGColorSpaceRef cs = ch == 3 ? CGColorSpaceCreateWithName(kCGColorSpaceSRGB)
                                 : CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, data, stride * im->height, NULL);
    CGImageRef img = CGImageCreate(im->width, im->height, 8, 8 * ch, stride, cs,
                                   kCGImageAlphaNone | kCGBitmapByteOrderDefault, dp, NULL, false,
                                   kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    return img;
}

static CFDictionaryRef dest_props(const image_t *im, int quality)
{
    double q = quality / 100.0, dpi = im->dpi;
    CFNumberRef nq = CFNumberCreate(NULL, kCFNumberDoubleType, &q);
    CFNumberRef nd = CFNumberCreate(NULL, kCFNumberDoubleType, &dpi);
    const void *keys[] = {kCGImageDestinationLossyCompressionQuality, kCGImagePropertyDPIWidth,
                          kCGImagePropertyDPIHeight};
    const void *vals[] = {nq, nd, nd};
    CFDictionaryRef d = CFDictionaryCreate(NULL, keys, vals, 3, &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);
    CFRelease(nq);
    CFRelease(nd);
    return d;
}

static int encode(const image_t *im, CFStringRef uti, int quality, CFMutableDataRef data, CFURLRef url)
{
    uint8_t *owned;
    CGImageRef img = make_cgimage(im, &owned);
    if (!img)
        return -1;
    CGImageDestinationRef dst = data ? CGImageDestinationCreateWithData(data, uti, 1, NULL)
                                     : CGImageDestinationCreateWithURL(url, uti, 1, NULL);
    int rc = -1;
    if (dst) {
        CFDictionaryRef props = dest_props(im, quality);
        CGImageDestinationAddImage(dst, img, props);
        rc = CGImageDestinationFinalize(dst) ? 0 : -1;
        CFRelease(props);
        CFRelease(dst);
    }
    CGImageRelease(img);
    free(owned);
    return rc;
}

static int encode_uti(const image_t *im, CFStringRef uti, int quality, uint8_t **out, size_t *outlen)
{
    CFMutableDataRef data = CFDataCreateMutable(NULL, 0);
    int rc = encode(im, uti, quality, data, NULL);
    if (!rc) {
        *outlen = CFDataGetLength(data);
        *out = malloc(*outlen);
        if (*out)
            memcpy(*out, CFDataGetBytePtr(data), *outlen);
        else
            rc = -1;
    }
    CFRelease(data);
    return rc;
}

int encode_jpeg(const image_t *im, int quality, uint8_t **out, size_t *outlen)
{
    return encode_uti(im, CFSTR("public.jpeg"), quality, out, outlen);
}

int encode_document(const image_t *im, const char *mime, int quality, int ocr, uint8_t **out, size_t *outlen)
{
    if (!strcmp(mime, "image/png"))
        return encode_uti(im, CFSTR("public.png"), quality, out, outlen);
    if (!strcmp(mime, "application/pdf")) {
        pdfdoc *d = pdfdoc_new(ocr);
        int r = !d || pdfdoc_add_page(d, im, quality) || pdfdoc_write_data(d, "Scan", out, outlen) ? -1 : 0;
        pdfdoc_free(d);
        return r;
    }
    return encode_jpeg(im, quality, out, outlen);
}

int write_image_file(const char *path, const image_t *im, int quality)
{
    const char *ext = strrchr(path, '.');
    CFStringRef uti = CFSTR("public.jpeg");
    if (ext && !strcasecmp(ext, ".png"))
        uti = CFSTR("public.png");
    else if (ext && (!strcasecmp(ext, ".tif") || !strcasecmp(ext, ".tiff")))
        uti = CFSTR("public.tiff");
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    int rc = encode(im, uti, quality, NULL, url);
    CFRelease(url);
    return rc;
}
