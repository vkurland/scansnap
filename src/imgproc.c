#include "imgproc.h"
#include "ocr.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

static inline int luma(const uint8_t *p) { return (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8; }

/* SANE epjitsu's threshold LUT: maps local average brightness to a threshold */
static void load_lut(uint8_t *lut, int out_min, int out_max, int slope, int offset)
{
    double rise = tan((double)slope / 127 * M_PI / 2);
    double shift = 255.0 / 2 - rise * 255 / 2 + (double)offset / 127 * 255 / 2;
    for (int i = 0; i < 256; i++) {
        int j = (int)(rise * i + shift);
        lut[i] = (uint8_t)MAX(out_min, MIN(out_max, j));
    }
}

int page_convert(const ss_page *pg, int mode, int threshold, int curve, image_t *out)
{
    memset(out, 0, sizeof *out);
    out->width = pg->width;
    out->height = pg->height;
    out->dpi = pg->dpi;
    if (mode == MODE_COLOR) {
        out->channels = 3;
        out->stride = pg->stride;
        out->data = malloc(pg->stride * pg->height);
        if (!out->data)
            return -1;
        memcpy(out->data, pg->rgb, pg->stride * pg->height);
        return 0;
    }
    if (mode == MODE_GRAY) {
        out->channels = 1;
        out->stride = pg->width;
        out->data = malloc((size_t)pg->width * pg->height);
        if (!out->data)
            return -1;
        for (int y = 0; y < pg->height; y++) {
            const uint8_t *in = pg->rgb + (size_t)y * pg->stride;
            uint8_t *o = out->data + (size_t)y * out->stride;
            for (int x = 0; x < pg->width; x++, in += 3)
                o[x] = (uint8_t)luma(in);
        }
        return 0;
    }

    /* black & white: dynamic threshold over a ~1 mm sliding window (SANE) */
    out->channels = 0;
    out->stride = (pg->width + 7) / 8;
    out->data = calloc(out->stride, pg->height);
    uint8_t *g = malloc(pg->width), lut[256];
    if (!out->data || !g) {
        free(g);
        image_free(out);
        return -1;
    }
    load_lut(lut, 50, 205, curve, threshold - 127);
    int win = 6 * pg->dpi / 150;
    if (!(win % 2))
        win++;
    win = MIN(win, pg->width);
    for (int y = 0; y < pg->height; y++) {
        const uint8_t *in = pg->rgb + (size_t)y * pg->stride;
        uint8_t *o = out->data + (size_t)y * out->stride;
        for (int x = 0; x < pg->width; x++)
            g[x] = (uint8_t)luma(in + x * 3);
        int sum = 0;
        for (int j = 0; j < win; j++)
            sum += g[j];
        for (int x = 0; x < pg->width; x++) {
            int t = threshold;
            if (curve) {
                int add = x + win / 2, drop = add - win;
                if (drop >= 0 && add < pg->width) {
                    sum -= g[drop];
                    sum += g[add];
                }
                t = lut[sum / win];
            }
            if (g[x] <= t)
                o[x >> 3] |= 0x80 >> (x & 7);
        }
    }
    free(g);
    return 0;
}

int page_is_blank(const ss_page *pg, double *ink_ratio)
{
    int w = pg->width, h = pg->height;
    if (w < 16 || h < 16) {
        if (ink_ratio)
            *ink_ratio = 0;
        return 1;
    }
    /* ignore a margin where shadows, edges and punch holes live */
    int mx = MAX(w * 5 / 100, pg->dpi / 4), my = MAX(h * 4 / 100, pg->dpi / 4);
    int x0 = mx, x1 = w - mx, y0 = my, y1 = h - my;
    if (x1 <= x0 || y1 <= y0) {
        if (ink_ratio)
            *ink_ratio = 0;
        return 1;
    }

    /* paper brightness: 75th percentile of luma in the inner area */
    long hist[256] = {0}, n = 0;
    for (int y = y0; y < y1; y += 2)
        for (int x = x0; x < x1; x += 2) {
            hist[luma(pg->rgb + (size_t)y * pg->stride + x * 3)]++;
            n++;
        }
    long acc = 0;
    int paper = 255;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (acc >= n * 3 / 4) {
            paper = v;
            break;
        }
    }
    int dark = paper - 64;

    /* 1 mm blocks; a block counts as ink when >= 12% of it is dark */
    int bs = MAX(4, pg->dpi / 25);
    long blocks = 0, inked = 0;
    for (int by = y0; by + bs <= y1; by += bs)
        for (int bx = x0; bx + bs <= x1; bx += bs) {
            int cnt = 0;
            for (int y = by; y < by + bs; y++) {
                const uint8_t *p = pg->rgb + (size_t)y * pg->stride + bx * 3;
                for (int x = 0; x < bs; x++, p += 3)
                    cnt += luma(p) < dark;
            }
            blocks++;
            inked += cnt * 100 >= bs * bs * 12;
        }
    if (ink_ratio)
        *ink_ratio = blocks ? (double)inked / blocks : 0;
    return inked < 12;
}

static int median_of(int *v, int n)
{
    /* small n: insertion sort */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
            int t = v[j];
            v[j] = v[j - 1];
            v[j - 1] = t;
        }
    return n ? v[n / 2] : 0;
}

/* median of each channel over a rectangle, sampled */
static void strip_median_rgb(const ss_page *pg, int x0, int y0, int x1, int y1, int out[3])
{
    int v[3][512], n = 0;
    int sx = MAX(1, (x1 - x0) / 8), sy = MAX(1, (y1 - y0) / 60);
    for (int y = y0; y < y1 && n < 512; y += sy)
        for (int x = x0; x < x1 && n < 512; x += sx, n++) {
            const uint8_t *p = pg->rgb + (size_t)y * pg->stride + x * 3;
            v[0][n] = p[0];
            v[1][n] = p[1];
            v[2][n] = p[2];
        }
    for (int c = 0; c < 3; c++)
        out[c] = median_of(v[c], n);
}

static inline int rgb_dist(const uint8_t *p, const int bg[3])
{
    return abs(p[0] - bg[0]) + abs(p[1] - bg[1]) + abs(p[2] - bg[2]);
}

/* first index from `start` stepping `dir` where `run` consecutive entries
 * reach `min`, or -1 */
static int find_edge(const int *frac, int n, int start, int dir, int run, int min)
{
    for (int i = start; i >= 0 && i < n; i += dir) {
        int ok = 1;
        for (int k = 0; k < run && ok; k++) {
            int j = i + k * dir;
            ok = j >= 0 && j < n && frac[j] >= min;
        }
        if (ok)
            return i;
    }
    return -1;
}

/* median luma along a row (vertical = 0, idx = y) or column (vertical = 1,
 * idx = x), between from and to, skipping the outer 10% */
static int line_luma(const ss_page *pg, int vertical, int idx, int from, int to)
{
    int v[256], n = 0, span = to - from, a = from + span / 10, b = to - span / 10;
    int step = MAX(1, (b - a) / 256);
    for (int i = a; i < b && n < 256; i += step) {
        const uint8_t *p = vertical ? pg->rgb + (size_t)i * pg->stride + idx * 3
                                    : pg->rgb + (size_t)idx * pg->stride + i * 3;
        v[n++] = luma(p);
    }
    return median_of(v, n);
}

/* Where there is no paper the scanner sees a flat mid-gray (about 178 behind
 * the front sensor, 145 behind the back). The sensor is 8.64 in wide, wider
 * than any sheet, so the outermost columns always show it. Everything that
 * differs from that colour is the sheet: white paper as well as a dark photo.
 * The sheet is the span of columns and rows mostly made of such pixels; the
 * dark shadow line at its edge is trimmed. */
/* Background colour (median of the outer strips) and the colour distance
 * above which a pixel belongs to the sheet. -1 if the page is too small. */
static int find_background(const ss_page *pg, int bg[3], int *thr)
{
    int w = pg->width, h = pg->height, e = MAX(4, pg->dpi / 50);
    if (w < pg->dpi || h < pg->dpi)
        return -1;
    int bl[3], br[3], bb[3];
    strip_median_rgb(pg, 0, h / 10, e, h * 9 / 10, bl);
    strip_median_rgb(pg, w - e, h / 10, w, h * 9 / 10, br);
    if (abs(bl[0] - br[0]) + abs(bl[1] - br[1]) + abs(bl[2] - br[2]) <= 30) {
        for (int c = 0; c < 3; c++)
            bg[c] = (bl[c] + br[c]) / 2;
    } else {
        /* a skewed sheet touches one side: trust the side that matches the
         * bottom strip (the back side always ends in background) */
        strip_median_rgb(pg, w / 10, h - e, w * 9 / 10, h, bb);
        int dl = abs(bl[0] - bb[0]) + abs(bl[1] - bb[1]) + abs(bl[2] - bb[2]);
        int dr = abs(br[0] - bb[0]) + abs(br[1] - bb[1]) + abs(br[2] - bb[2]);
        memcpy(bg, dl <= dr ? bl : br, sizeof(int) * 3);
    }
    /* background noise sets the threshold */
    int dv[512], n = 0;
    for (int y = h / 10; y < h * 9 / 10 && n < 256; y += MAX(1, h / 300)) {
        dv[n++] = rgb_dist(pg->rgb + (size_t)y * pg->stride, bg);
        dv[n++] = rgb_dist(pg->rgb + (size_t)y * pg->stride + (w - 1) * 3, bg);
    }
    *thr = MAX(36, median_of(dv, n) * 6);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* deskew */

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* Theil-Sen fit of pos = a*t + b; returns the slope a, or NAN when fewer
 * than 60% of the points lie within `tol` of the line. */
static double robust_slope(const double *t, const double *pos, int n, double tol)
{
    if (n < 12)
        return NAN;
    double span = t[n - 1] - t[0];
    int cap = 4000, m = 0;
    double *sl = malloc(sizeof(double) * cap);
    if (!sl)
        return NAN;
    int step = MAX(1, n * n / (2 * cap));
    for (int i = 0; i < n && m < cap; i++)
        for (int j = i + 1; j < n && m < cap; j += step)
            if (t[j] - t[i] > span / 4)
                sl[m++] = (pos[j] - pos[i]) / (t[j] - t[i]);
    if (m < 8) {
        free(sl);
        return NAN;
    }
    qsort(sl, m, sizeof(double), cmp_double);
    double a = sl[m / 2];
    for (int i = 0; i < n; i++)
        sl[i % cap] = pos[i] - a * t[i];
    int k = MIN(n, cap);
    qsort(sl, k, sizeof(double), cmp_double);
    double b = sl[k / 2];
    free(sl);
    int in = 0;
    for (int i = 0; i < n; i++)
        in += fabs(pos[i] - a * t[i] - b) <= tol;
    return in * 10 >= n * 6 ? a : NAN;
}

/* Skew of the sheet in radians: positive when it is turned clockwise on
 * screen. Each of the four edges against the background gives an estimate;
 * points where the sheet runs off the sensor are ignored. NAN if unknown. */
static double estimate_skew(const ss_page *pg, const int bg[3], int thr)
{
    int w = pg->width, h = pg->height, run = MAX(3, pg->dpi / 100), samples = 160;
    double *t = malloc(sizeof(double) * samples), *pos = malloc(sizeof(double) * samples);
    double est[4];
    int ne = 0;
    if (!t || !pos)
        goto out;
    for (int edge = 0; edge < 4; edge++) {
        int vertical = edge < 2; /* left, right: scan along rows */
        int len = vertical ? h : w, across = vertical ? w : h;
        int n = 0;
        for (int k = 0; k < samples; k++) {
            int i = len / 10 + (int)((long)k * (len * 8 / 10) / samples);
            int found = -1, cnt = 0;
            for (int jj = 0; jj < across; jj++) {
                int j = (edge % 2 == 0) ? jj : across - 1 - jj;
                const uint8_t *p = vertical ? pg->rgb + (size_t)i * pg->stride + (size_t)j * 3
                                            : pg->rgb + (size_t)j * pg->stride + (size_t)i * 3;
                if (rgb_dist(p, bg) > thr) {
                    if (++cnt == run) {
                        found = (edge % 2 == 0) ? j - run + 1 : j + run - 1;
                        break;
                    }
                } else
                    cnt = 0;
            }
            /* sheet touching the image border: that point is not an edge */
            if (found <= 1 || found >= across - 2)
                continue;
            t[n] = i;
            pos[n] = found;
            n++;
        }
        double a = robust_slope(t, pos, n, MAX(2.0, pg->dpi / 100.0));
        if (isnan(a))
            continue;
        /* a sheet turned clockwise by th: left/right edges have dx/dy = -tan(th),
         * top/bottom edges have dy/dx = tan(th) */
        est[ne++] = vertical ? -atan(a) : atan(a);
    }
out:
    free(t);
    free(pos);
    if (!ne)
        return NAN;
    qsort(est, ne, sizeof(double), cmp_double);
    double med = ne % 2 ? est[ne / 2] : (est[ne / 2 - 1] + est[ne / 2]) / 2;
    /* the edges must agree to within half a degree */
    int agree = 0;
    for (int i = 0; i < ne; i++)
        agree += fabs(est[i] - med) < 0.5 * M_PI / 180;
    return agree * 2 > ne || ne == 1 ? med : NAN;
}

/* Rotate the page by -angle (undoing a clockwise skew of `angle`) onto a
 * canvas just big enough to hold it, filling the corners with background. */
static int rotate_page(ss_page *pg, double angle, const int bg[3])
{
    double c = cos(angle), s = sin(angle);
    int w = pg->width, h = pg->height;
    int nw = (int)ceil(w * fabs(c) + h * fabs(s)), nh = (int)ceil(h * fabs(c) + w * fabs(s));
    size_t nstride = (size_t)nw * 3;
    uint8_t *out = malloc(nstride * nh);
    if (!out)
        return -1;
    double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0, ncx = (nw - 1) / 2.0, ncy = (nh - 1) / 2.0;
    for (int y = 0; y < nh; y++) {
        uint8_t *o = out + (size_t)y * nstride;
        double v = y - ncy;
        for (int x = 0; x < nw; x++, o += 3) {
            double u = x - ncx;
            double sx = cx + u * c - v * s, sy = cy + u * s + v * c;
            int x0 = (int)floor(sx), y0 = (int)floor(sy);
            if (x0 < 0 || y0 < 0 || x0 >= w - 1 || y0 >= h - 1) {
                o[0] = (uint8_t)bg[0];
                o[1] = (uint8_t)bg[1];
                o[2] = (uint8_t)bg[2];
                continue;
            }
            double fx = sx - x0, fy = sy - y0;
            const uint8_t *p00 = pg->rgb + (size_t)y0 * pg->stride + (size_t)x0 * 3;
            const uint8_t *p10 = p00 + 3, *p01 = p00 + pg->stride, *p11 = p01 + 3;
            for (int k = 0; k < 3; k++) {
                double top = p00[k] + (p10[k] - p00[k]) * fx, bot = p01[k] + (p11[k] - p01[k]) * fx;
                o[k] = (uint8_t)(top + (bot - top) * fy + 0.5);
            }
        }
    }
    free(pg->rgb);
    pg->rgb = out;
    pg->width = nw;
    pg->height = nh;
    pg->stride = nstride;
    return 0;
}

double page_deskew(ss_page *pg)
{
    int bg[3], thr;
    if (find_background(pg, bg, &thr))
        return 0;
    double a = estimate_skew(pg, bg, thr);
    if (isnan(a))
        ss_log(2, "deskew: edges not straight enough to measure");
    else
        ss_log(2, "deskew: sheet is turned %.2f degrees", a * 180 / M_PI);
    if (isnan(a) || fabs(a) < 0.15 * M_PI / 180 || fabs(a) > 8 * M_PI / 180)
        return 0;
    return rotate_page(pg, a, bg) ? 0 : a * 180 / M_PI;
}

/* ------------------------------------------------------------------------ */

void page_autocrop(ss_page *pg)
{
    int w = pg->width, h = pg->height, bg[3], thr;
    if (find_background(pg, bg, &thr))
        return;

    int *frac = malloc(sizeof(int) * MAX(w, h));
    if (!frac)
        return;
    for (int x = 0; x < w; x++) {
        int c = 0, t = 0;
        for (int y = h / 10; y < h * 9 / 10; y += 3, t++)
            c += rgb_dist(pg->rgb + (size_t)y * pg->stride + x * 3, bg) > thr;
        frac[x] = c * 100 / MAX(1, t);
    }
    int run = MAX(3, pg->dpi / 100);
    int left = find_edge(frac, w, 0, 1, run, 30), right = find_edge(frac, w, w - 1, -1, run, 30);
    if (left < 0 || right - left < pg->dpi / 2) {
        free(frac);
        return;
    }
    int cx0 = left + (right - left) / 10, cx1 = right - (right - left) / 10;
    for (int y = 0; y < h; y++) {
        int c = 0, t = 0;
        const uint8_t *row = pg->rgb + (size_t)y * pg->stride;
        for (int x = cx0; x < cx1; x += 3, t++)
            c += rgb_dist(row + x * 3, bg) > thr;
        frac[y] = c * 100 / MAX(1, t);
    }
    int top = find_edge(frac, h, 0, 1, run, 30), bottom = find_edge(frac, h, h - 1, -1, run, 30);
    free(frac);
    if (top < 0 || bottom - top < pg->dpi / 2)
        return;

    /* the sheet's edges cast a dark line a few pixels wide; trim up to 1 mm
     * per edge while the edge line is much darker than the sheet just inside */
    int lim = MAX(2, pg->dpi / 25);
    if (right - left > 4 * lim && bottom - top > 4 * lim) {
        int ref;
        ref = line_luma(pg, 0, top + 2 * lim, left, right);
        for (int k = 0; k < lim && line_luma(pg, 0, top, left, right) < ref - 25; k++)
            top++;
        ref = line_luma(pg, 0, bottom - 2 * lim, left, right);
        for (int k = 0; k < lim && line_luma(pg, 0, bottom, left, right) < ref - 25; k++)
            bottom--;
        ref = line_luma(pg, 1, left + 2 * lim, top, bottom);
        for (int k = 0; k < lim && line_luma(pg, 1, left, top, bottom) < ref - 25; k++)
            left++;
        ref = line_luma(pg, 1, right - 2 * lim, top, bottom);
        for (int k = 0; k < lim && line_luma(pg, 1, right, top, bottom) < ref - 25; k++)
            right--;
    }
    int in = MAX(1, pg->dpi / 300);
    left = MIN(w - 1, left + in);
    right = MAX(0, right - in);
    top = MIN(h - 1, top + in);
    bottom = MAX(0, bottom - in);
    int nw = right - left + 1, nh = bottom - top + 1;
    if (nw <= 0 || nh <= 0 || (nw == w && nh == h))
        return;
    for (int y = 0; y < nh; y++)
        memmove(pg->rgb + (size_t)y * nw * 3, pg->rgb + (size_t)(y + top) * pg->stride + left * 3, (size_t)nw * 3);
    pg->width = nw;
    pg->height = nh;
    pg->stride = (size_t)nw * 3;
}

/* The scanner's values are close to linear in light, with black lifted to
 * about 15 by the offset calibration. That suits text, but photos need the
 * usual display encoding: remove the black level and apply the sRGB curve. */
void page_tone_srgb(ss_page *pg)
{
    const double black = 15, white = 240;
    uint8_t lut[256];
    for (int v = 0; v < 256; v++) {
        double l = (v - black) / (white - black);
        l = l < 0 ? 0 : l > 1 ? 1 : l;
        double s = l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055;
        lut[v] = (uint8_t)(s * 255 + 0.5);
    }
    for (int y = 0; y < pg->height; y++) {
        uint8_t *p = pg->rgb + (size_t)y * pg->stride;
        for (int x = 0; x < pg->width * 3; x++)
            p[x] = lut[p[x]];
    }
}

/* Map the paper colour to white per channel and stretch a little past it,
 * so off-white paper becomes white and faint show-through from the other
 * side disappears. Text and colours keep their relative contrast. */
void page_whiten(ss_page *pg, int strength)
{
    if (strength <= 0 || pg->width < 16 || pg->height < 16)
        return;
    int w = pg->width, h = pg->height;
    long hist[256] = {0}, n = 0;
    for (int y = h / 20; y < h - h / 20; y += 3)
        for (int x = w / 20; x < w - w / 20; x += 3, n++)
            hist[luma(pg->rgb + (size_t)y * pg->stride + x * 3)]++;
    int paper = 255;
    for (long acc = 0, v = 0; v < 256; v++)
        if ((acc += hist[v]) >= n * 3 / 4) {
            paper = (int)v;
            break;
        }
    if (paper < 140)
        return; /* mostly dark page (photo?): leave it */

    /* average colour of paper-like pixels */
    double sum[3] = {0, 0, 0};
    long cnt = 0;
    for (int y = h / 20; y < h - h / 20; y += 3)
        for (int x = w / 20; x < w - w / 20; x += 3) {
            const uint8_t *p = pg->rgb + (size_t)y * pg->stride + x * 3;
            if (abs(luma(p) - paper) <= 8) {
                sum[0] += p[0];
                sum[1] += p[1];
                sum[2] += p[2];
                cnt++;
            }
        }
    if (!cnt)
        return;
    /* knee: everything brighter than knee*paper becomes pure white */
    double knee = 1.0 - strength / 100.0;
    uint8_t lut[3][256];
    for (int c = 0; c < 3; c++) {
        double white = sum[c] / cnt * knee;
        if (white < 64)
            white = 64;
        for (int v = 0; v < 256; v++) {
            int o = (int)(v * 255.0 / white + 0.5);
            lut[c][v] = (uint8_t)MIN(255, o);
        }
    }
    for (int y = 0; y < h; y++) {
        uint8_t *p = pg->rgb + (size_t)y * pg->stride;
        for (int x = 0; x < w; x++, p += 3) {
            p[0] = lut[0][p[0]];
            p[1] = lut[1][p[1]];
            p[2] = lut[2][p[2]];
        }
    }
}

void page_gamma(ss_page *pg, double g)
{
    if (g <= 0 || fabs(g - 1.0) < 1e-3)
        return;
    uint8_t lut[256];
    for (int v = 0; v < 256; v++)
        lut[v] = (uint8_t)(255.0 * pow(v / 255.0, g) + 0.5);
    for (int y = 0; y < pg->height; y++) {
        uint8_t *p = pg->rgb + (size_t)y * pg->stride;
        for (int x = 0; x < pg->width * 3; x++)
            p[x] = lut[p[x]];
    }
}

int page_rotate_cw(ss_page *pg, int degrees)
{
    degrees = ((degrees % 360) + 360) % 360;
    if (!degrees)
        return 0;
    int w = pg->width, h = pg->height;
    int nw = degrees == 180 ? w : h, nh = degrees == 180 ? h : w;
    size_t nstride = (size_t)nw * 3;
    uint8_t *out = malloc(nstride * nh);
    if (!out)
        return -1;
    for (int y = 0; y < h; y++) {
        const uint8_t *in = pg->rgb + (size_t)y * pg->stride;
        for (int x = 0; x < w; x++, in += 3) {
            int nx, ny;
            if (degrees == 90) { /* top row becomes the right column */
                nx = h - 1 - y;
                ny = x;
            } else if (degrees == 180) {
                nx = w - 1 - x;
                ny = h - 1 - y;
            } else { /* 270: top row becomes the left column */
                nx = y;
                ny = w - 1 - x;
            }
            memcpy(out + (size_t)ny * nstride + (size_t)nx * 3, in, 3);
        }
    }
    free(pg->rgb);
    pg->rgb = out;
    pg->width = nw;
    pg->height = nh;
    pg->stride = nstride;
    return 0;
}

int process_page(ss_page *pg, const proc_opts *o, image_t *out, double *ink)
{
    if (o->autocrop && o->deskew)
        page_deskew(pg);
    if (o->autocrop)
        page_autocrop(pg);
    if (o->tone == TONE_PHOTO)
        page_tone_srgb(pg);
    page_whiten(pg, o->whiten);
    double r = 0;
    int blank = page_is_blank(pg, &r);
    if (ink)
        *ink = r;
    if (blank && !o->keep_blank)
        return 1;
    if (o->autorotate && !blank) {
        int deg = ocr_detect_rotation(pg);
        if (deg) {
            ss_log(2, "rotating the page %d degrees to make its text upright", deg);
            page_rotate_cw(pg, deg);
        }
    }
    if (o->mode != MODE_BW)
        page_gamma(pg, o->gamma);
    return page_convert(pg, o->mode, o->threshold, 55, out) ? -1 : 0;
}
