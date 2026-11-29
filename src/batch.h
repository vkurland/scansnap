#ifndef SCANSNAP_BATCH_H
#define SCANSNAP_BATCH_H

#include "ocr.h"
#include "output.h"
#include <limits.h>
#include "s1300.h"

#include <signal.h>
#include <stddef.h>

typedef struct {
    int dpi, mode, duplex, keep_blank, quality, autocrop, deskew, whiten;
    int ocr;            /* searchable PDF */
    int autorotate;     /* turn sideways and upside-down pages upright */
    int brightness, contrast, threshold, curve;
    int tone;           /* TONE_DOCUMENT or TONE_PHOTO */
    int photo;          /* photo preset: name files "Photo ...", one JPEG each */
    int auto_name;      /* name default-path PDFs after their text */
    int page_w, page_h; /* 1/1200 in, 0 = auto */
    const char *output;
    const char *dir;
    const char *firmware;
    const char *on_done; /* command run with the finished file */
} opts_t;


typedef struct {
    const opts_t *o;
    pdfdoc *pdf;
    char path[PATH_MAX], base[PATH_MAX], ext[16];
    int pages, dropped;
    int auto_name;      /* rename the PDF after its text when it is written */
} sink_t;

/* Collects processed pages into one PDF or numbered image files. With
 * o->auto_name (and text recognition) the PDF is written under a name made
 * from its text, in the same folder; s->path then holds that name. */
int sink_open(sink_t *s, const opts_t *o, const char *path);
int sink_add(sink_t *s, ss_page *pg, const char *label);
/* Write the PDF (if any). Returns pages saved, -1 on error. */
int sink_finish(sink_t *s);

/* "~/x" -> "$HOME/x"; returns a static buffer */
char *expand_home(const char *p);
int mkdirs(const char *path);

/* "<dir>/Scan YYYY-MM-DD at HH.MM.SS.pdf" (photos: "Photo ....jpg"), creating dir */
void default_path(const opts_t *o, char *out, size_t n);

/* Scan every sheet in the feeder into `path` (.pdf or image files), a
 * PATH_MAX buffer that is updated when the PDF gets a name from its text.
 * Returns pages written, 0 if the feeder was empty, -1 on error. */
int scan_batch(ss_device *d, const opts_t *o, char *path, volatile sig_atomic_t *stop);

/* run `sh -c cmd sh file` in the background */
void run_hook(const char *cmd, const char *file);

#endif
