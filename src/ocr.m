/*
 * Text recognition, page orientation and searchable PDFs with Vision and
 * Core Graphics. Everything runs on the Mac.
 */
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>

#include "ocr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* recognition */

@interface OCRWord : NSObject
@property(copy) NSString *text;
@property CGRect box; /* normalized, origin bottom left */
@property BOOL spaceAfter;
@end
@implementation OCRWord
@end

/* Words with their boxes. Lines are split on whitespace; a word followed by
 * another on the same line is marked so the PDF gets a real space there. */
static NSArray<OCRWord *> *recognize_words(CGImageRef img)
{
    VNRecognizeTextRequest *req = [VNRecognizeTextRequest new];
    req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
    req.usesLanguageCorrection = YES;
    req.automaticallyDetectsLanguage = YES;
    VNImageRequestHandler *h = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
    NSMutableArray<OCRWord *> *out = [NSMutableArray array];
    if (![h performRequests:@[ req ] error:nil])
        return out;
    NSCharacterSet *ws = NSCharacterSet.whitespaceAndNewlineCharacterSet;
    for (VNRecognizedTextObservation *obs in req.results) {
        VNRecognizedText *cand = [obs topCandidates:1].firstObject;
        if (!cand)
            continue;
        NSString *s = cand.string;
        NSUInteger n = s.length, i = 0;
        OCRWord *last = nil;
        while (i < n) {
            while (i < n && [ws characterIsMember:[s characterAtIndex:i]])
                i++;
            NSUInteger j = i;
            while (j < n && ![ws characterIsMember:[s characterAtIndex:j]])
                j++;
            if (j > i) {
                VNRectangleObservation *r = [cand boundingBoxForRange:NSMakeRange(i, j - i) error:nil];
                if (r && r.boundingBox.size.width > 0) {
                    last.spaceAfter = YES;
                    OCRWord *w = [OCRWord new];
                    w.text = [s substringWithRange:NSMakeRange(i, j - i)];
                    w.box = r.boundingBox;
                    [out addObject:w];
                    last = w;
                }
            }
            i = j;
        }
        if (!last && n) {
            OCRWord *w = [OCRWord new];
            w.text = s;
            w.box = obs.boundingBox;
            [out addObject:w];
        }
    }
    return out;
}

void ocr_warm_up(void)
{
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
        CGContextRef ctx = CGBitmapContextCreate(NULL, 64, 32, 8, 0, cs, (CGBitmapInfo)kCGImageAlphaNone);
        CGColorSpaceRelease(cs);
        if (!ctx)
            return;
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        CGContextRelease(ctx);
        recognize_words(img);
        CGImageRelease(img);
    }
}

/* ------------------------------------------------------------------------ */
/* orientation */

/* Lines in right-to-left scripts store their first character on the right,
 * and Chinese or Japanese can be set vertically: neither says anything about
 * how the page is turned. */
static BOOL direction_neutral(NSString *s)
{
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar c = [s characterAtIndex:i];
        if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFEFF) || /* Hebrew, Arabic */
            (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x9FFF))   /* kana, CJK */
            return YES;
    }
    return NO;
}

int ocr_detect_rotation(const ss_page *pg)
{
    if (!pg->rgb || pg->width < 64 || pg->height < 64)
        return 0;
    @autoreleasepool {
        /* a reduced copy is plenty to read text direction */
        double scale = MIN(1.0, 1400.0 / MAX(pg->width, pg->height));
        size_t w = MAX(1, (size_t)(pg->width * scale)), h = MAX(1, (size_t)(pg->height * scale));
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, pg->rgb, pg->stride * pg->height, NULL);
        CGImageRef full = CGImageCreate(pg->width, pg->height, 8, 24, pg->stride, cs, (CGBitmapInfo)kCGImageAlphaNone, dp, NULL,
                                        false, kCGRenderingIntentDefault);
        CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, 0, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
        CGDataProviderRelease(dp);
        CGColorSpaceRelease(cs);
        if (!full || !ctx) {
            CGImageRelease(full);
            CGContextRelease(ctx);
            return 0;
        }
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), full);
        CGImageRelease(full);
        CGImageRef small = CGBitmapContextCreateImage(ctx);
        CGContextRelease(ctx);

        /* Vision's accurate recognizer reads text in any of the four
         * orientations and reports character boxes in the image as given.
         * So the direction from each line's first character to its last
         * shows how the page is turned: left to right when upright. */
        VNRecognizeTextRequest *req = [VNRecognizeTextRequest new];
        req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
        req.usesLanguageCorrection = YES; /* same settings as OCR: shares the loaded model */
        req.automaticallyDetectsLanguage = YES;
        VNImageRequestHandler *hd = [[VNImageRequestHandler alloc] initWithCGImage:small options:@{}];
        BOOL ok = [hd performRequests:@[ req ] error:nil];
        CGImageRelease(small);
        if (!ok)
            return 0;
        /* characters read in each direction: left to right, top to bottom,
         * right to left, bottom to top */
        double votes[4] = {0, 0, 0, 0}, total = 0;
        for (VNRecognizedTextObservation *obs in req.results) {
            VNRecognizedText *c = [obs topCandidates:1].firstObject;
            NSString *str = c.string;
            if (str.length < 6 || direction_neutral(str))
                continue;
            VNRectangleObservation *b0 = [c boundingBoxForRange:NSMakeRange(0, 1) error:nil];
            VNRectangleObservation *b1 = [c boundingBoxForRange:NSMakeRange(str.length - 1, 1) error:nil];
            if (!b0 || !b1)
                continue;
            /* normalized coordinates, y up; convert to pixels for the angle */
            double dx = (CGRectGetMidX(b1.boundingBox) - CGRectGetMidX(b0.boundingBox)) * w;
            double dy = (CGRectGetMidY(b1.boundingBox) - CGRectGetMidY(b0.boundingBox)) * h;
            double ang = atan2(dy, dx) * 180 / M_PI;
            int bin = ang > -45 && ang <= 45 ? 0 : ang < -45 && ang >= -135 ? 1 : ang > 45 && ang <= 135 ? 3 : 2;
            votes[bin] += str.length;
            total += str.length;
        }
        int best = 0;
        for (int i = 1; i < 4; i++)
            if (votes[i] > votes[best])
                best = i;
        ss_log(2, "orientation: characters reading left-to-right %.0f, top-to-bottom %.0f, right-to-left %.0f, "
                  "bottom-to-top %.0f",
               votes[0], votes[1], votes[2], votes[3]);
        /* rotate only on clear evidence */
        if (best == 0 || total < 30 || votes[best] < 0.7 * total)
            return 0;
        /* text running top to bottom: the page was turned 90 degrees clockwise,
         * so turn it 270 more; right to left: upside down; bottom to top: 90 */
        static const int fix[4] = {0, 270, 180, 90};
        return fix[best];
    }
}

/* ------------------------------------------------------------------------ */
/* searchable PDF */

@interface PDFPage : NSObject
@property int width, height, dpi;
@property(strong) NSData *jpeg;   /* colour or gray */
@property(strong) NSData *bits;   /* black & white, 1 = black */
@property size_t stride;
@property(atomic, strong) NSArray<OCRWord *> *words;
@end
@implementation PDFPage
@end

@interface PDFDoc : NSObject
@property BOOL ocr;
@property(strong) NSMutableArray<PDFPage *> *pages;
@property(strong) dispatch_group_t group;
@property(copy) NSString *author, *subject, *keywords;
@end
@implementation PDFDoc
@end

static PDFDoc *D(const pdfdoc *p) { return (__bridge PDFDoc *)p; }

pdfdoc *pdfdoc_new(int ocr)
{
    PDFDoc *d = [PDFDoc new];
    d.ocr = ocr != 0;
    d.pages = [NSMutableArray array];
    d.group = dispatch_group_create();
    return (pdfdoc *)CFBridgingRetain(d);
}

void pdfdoc_free(pdfdoc *p)
{
    if (!p)
        return;
    dispatch_group_wait(D(p).group, DISPATCH_TIME_FOREVER);
    CFBridgingRelease(p);
}

int pdfdoc_page_count(const pdfdoc *p) { return (int)D(p).pages.count; }

/* 8-bit copy of a page for Vision (it outlives the caller's buffer) */
static CGImageRef ocr_image(const image_t *im)
{
    size_t w = im->width, h = im->height;
    CGColorSpaceRef cs;
    NSMutableData *data;
    size_t stride, bpp;
    if (im->channels == 3) {
        cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        stride = im->stride;
        bpp = 24;
        data = [NSMutableData dataWithBytes:im->data length:stride * h];
    } else {
        cs = CGColorSpaceCreateDeviceGray();
        stride = w;
        bpp = 8;
        if (im->channels == 1) {
            data = [NSMutableData dataWithLength:w * h];
            for (size_t y = 0; y < h; y++)
                memcpy((uint8_t *)data.mutableBytes + y * w, im->data + y * im->stride, w);
        } else {
            data = [NSMutableData dataWithLength:w * h];
            uint8_t *g = data.mutableBytes;
            for (size_t y = 0; y < h; y++)
                for (size_t x = 0; x < w; x++)
                    g[y * w + x] = (im->data[y * im->stride + (x >> 3)] & (0x80 >> (x & 7))) ? 0 : 255;
        }
    }
    CGDataProviderRef dp = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGImageRef img = CGImageCreate(w, h, 8, bpp, stride, cs, (CGBitmapInfo)kCGImageAlphaNone, dp, NULL, true,
                                   kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    return img;
}

int pdfdoc_add_page(pdfdoc *p, const image_t *im, int quality)
{
    PDFDoc *d = D(p);
    PDFPage *page = [PDFPage new];
    page.width = im->width;
    page.height = im->height;
    page.dpi = im->dpi;
    if (im->channels == 0) {
        page.stride = (im->width + 7) / 8;
        NSMutableData *b = [NSMutableData dataWithLength:page.stride * im->height];
        for (int y = 0; y < im->height; y++)
            memcpy((uint8_t *)b.mutableBytes + y * page.stride, im->data + (size_t)y * im->stride, page.stride);
        page.bits = b;
    } else {
        uint8_t *jpg = NULL;
        size_t len = 0;
        if (encode_jpeg(im, quality, &jpg, &len))
            return -1;
        page.jpeg = [NSData dataWithBytesNoCopy:jpg length:len freeWhenDone:YES];
    }
    [d.pages addObject:page];
    if (d.ocr) {
        CGImageRef img = ocr_image(im);
        if (img)
            dispatch_group_async(d.group, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
              @autoreleasepool {
                  page.words = recognize_words(img);
                  CGImageRelease(img);
              }
            });
    }
    return 0;
}

char *pdfdoc_text(pdfdoc *p, size_t max)
{
    PDFDoc *d = D(p);
    if (!d.ocr || !max)
        return NULL;
    dispatch_group_wait(d.group, DISPATCH_TIME_FOREVER);
    @autoreleasepool {
        NSMutableString *s = [NSMutableString string];
        for (PDFPage *page in d.pages) {
            for (OCRWord *w in page.words) {
                [s appendString:w.text];
                [s appendString:w.spaceAfter ? @" " : @"\n"];
            }
            [s appendString:@"\n"];
            if ([s lengthOfBytesUsingEncoding:NSUTF8StringEncoding] >= max)
                break;
        }
        NSString *t = [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!t.length)
            return NULL;
        /* below max bytes, cut where a UTF-8 character starts */
        const char *u = t.UTF8String;
        size_t n = strlen(u);
        if (n >= max)
            for (n = max - 1; n && ((unsigned char)u[n] & 0xC0) == 0x80; n--)
                ;
        char *out = malloc(n + 1);
        if (out) {
            memcpy(out, u, n);
            out[n] = 0;
        }
        return out;
    }
}

void pdfdoc_set_info(pdfdoc *p, const char *author, const char *subject, const char *keywords)
{
    PDFDoc *d = D(p);
    d.author = author && *author ? @(author) : nil;
    d.subject = subject && *subject ? @(subject) : nil;
    d.keywords = keywords && *keywords ? @(keywords) : nil;
}

static CGImageRef page_image(PDFPage *page)
{
    if (page.jpeg) {
        /* handed over as JPEG so the PDF embeds the data unchanged */
        CGDataProviderRef dp = CGDataProviderCreateWithCFData((__bridge CFDataRef)page.jpeg);
        CGImageRef img = CGImageCreateWithJPEGDataProvider(dp, NULL, true, kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        return img;
    }
    const CGFloat decode[2] = {1, 0};
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
    CGDataProviderRef dp = CGDataProviderCreateWithCFData((__bridge CFDataRef)page.bits);
    CGImageRef img = CGImageCreate(page.width, page.height, 1, 1, page.stride, cs, (CGBitmapInfo)kCGImageAlphaNone, dp, decode,
                                   false, kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    return img;
}

static void draw_words(CGContextRef ctx, NSArray<OCRWord *> *words, CGRect box)
{
    if (!words.count)
        return;
    CTFontRef ref = CTFontCreateWithName(CFSTR("Helvetica"), 100, NULL);
    CGFloat per_point = (CTFontGetAscent(ref) + CTFontGetDescent(ref)) / 100;
    CFRelease(ref);
    CGContextSaveGState(ctx);
    CGContextSetTextDrawingMode(ctx, kCGTextInvisible);
    for (OCRWord *w in words) {
        CGRect r = CGRectMake(w.box.origin.x * box.size.width, w.box.origin.y * box.size.height,
                              w.box.size.width * box.size.width, w.box.size.height * box.size.height);
        CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica"), MAX(1, r.size.height / per_point), NULL);
        NSDictionary *attrs = @{(id)kCTFontAttributeName : (__bridge id)font};
        /* scale the word to its box; a trailing space marks where it ends */
        CTLineRef measure =
            CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)[[NSAttributedString alloc]
                                                                                initWithString:w.text
                                                                                    attributes:attrs]);
        double lw = CTLineGetTypographicBounds(measure, NULL, NULL, NULL);
        CFRelease(measure);
        if (lw > 0) {
            NSString *t = w.spaceAfter ? [w.text stringByAppendingString:@" "] : w.text;
            CTLineRef line = CTLineCreateWithAttributedString(
                (__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:t attributes:attrs]);
            CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(r.size.width / lw, 1));
            CGContextSetTextPosition(ctx, r.origin.x, r.origin.y + CTFontGetDescent(font));
            CTLineDraw(line, ctx);
            CFRelease(line);
        }
        CFRelease(font);
    }
    CGContextRestoreGState(ctx);
}

static int render(PDFDoc *d, CGDataConsumerRef consumer, const char *title)
{
    dispatch_group_wait(d.group, DISPATCH_TIME_FOREVER);
    NSMutableDictionary *info = [@{
        (id)kCGPDFContextCreator : @"ScanSnap S1300 on macOS",
        (id)kCGPDFContextTitle : title ? @(title) : @"Scan"
    } mutableCopy];
    if (d.author) {
        /* Spotlight lists the Creator as an author, so with a real author
         * it is left out */
        info[(id)kCGPDFContextAuthor] = d.author;
        [info removeObjectForKey:(id)kCGPDFContextCreator];
    }
    if (d.subject)
        info[(id)kCGPDFContextSubject] = d.subject;
    if (d.keywords)
        info[(id)kCGPDFContextKeywords] = [d.keywords componentsSeparatedByString:@", "]; /* one each */
    CGContextRef ctx = CGPDFContextCreate(consumer, NULL, (__bridge CFDictionaryRef)info);
    if (!ctx)
        return -1;
    for (PDFPage *page in d.pages) {
        CGRect box = CGRectMake(0, 0, page.width * 72.0 / page.dpi, page.height * 72.0 / page.dpi);
        NSData *boxData = [NSData dataWithBytes:&box length:sizeof box];
        CGPDFContextBeginPage(ctx, (__bridge CFDictionaryRef) @{(id)kCGPDFContextMediaBox : boxData});
        CGImageRef img = page_image(page);
        if (img) {
            CGContextDrawImage(ctx, box, img);
            CGImageRelease(img);
        }
        draw_words(ctx, page.words, box);
        CGPDFContextEndPage(ctx);
    }
    CGPDFContextClose(ctx);
    CGContextRelease(ctx);
    return 0;
}

int pdfdoc_write(pdfdoc *p, const char *path, const char *title)
{
    @autoreleasepool {
        char partial[4096];
        snprintf(partial, sizeof partial, "%s.partial", path);
        CFURLRef url =
            CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)partial, strlen(partial), false);
        CGDataConsumerRef c = CGDataConsumerCreateWithURL(url);
        CFRelease(url);
        if (!c)
            return -1;
        int r = render(D(p), c, title);
        CGDataConsumerRelease(c); /* flushes and closes the file */
        if (r || rename(partial, path)) {
            unlink(partial);
            return -1;
        }
        return 0;
    }
}

int pdfdoc_write_data(pdfdoc *p, const char *title, uint8_t **out, size_t *len)
{
    @autoreleasepool {
        CFMutableDataRef data = CFDataCreateMutable(NULL, 0);
        CGDataConsumerRef c = CGDataConsumerCreateWithCFData(data);
        int r = render(D(p), c, title);
        CGDataConsumerRelease(c);
        if (!r) {
            *len = CFDataGetLength(data);
            *out = malloc(*len);
            if (*out)
                memcpy(*out, CFDataGetBytePtr(data), *len);
            else
                r = -1;
        }
        CFRelease(data);
        return r;
    }
}
