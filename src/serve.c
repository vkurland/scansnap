/*
 * scansnap serve: the background service.
 *
 *  - keeps the S1300 connected across unplug / power-off, uploading firmware
 *    whenever it comes back
 *  - Scan button: scans the feeder into a PDF in --dir
 *  - eSCL (AirScan) over HTTP, advertised with Bonjour as _uscan._tcp while
 *    the scanner is connected, so Image Capture, Preview, "Printers &
 *    Scanners" and other Macs on the network can use it like any network
 *    scanner
 *
 * The device is only ever touched from the main thread (device_loop). HTTP
 * connections run on their own threads and talk to it through the job list.
 */
#include "serve.h"
#include "imgproc.h"

#include <CommonCrypto/CommonDigest.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAKE_MODEL "FUJITSU ScanSnap S1300"
/* eSCL geometry is in 1/300 inch */
#define MAX_W_300 2592  /* 8.64 in sensor */
#define MAX_H_300 5100  /* 17 in, what one pass can hold */
#define MIN_W_300 300
#define MIN_H_300 300

enum { JOB_PENDING, JOB_PROCESSING, JOB_COMPLETED, JOB_CANCELED, JOB_ABORTED };
static const char *job_state_name[] = {"Pending", "Processing", "Completed", "Canceled", "Aborted"};

typedef struct doc {
    uint8_t *data;
    size_t len;
    struct doc *next;
} doc_t;

typedef struct job {
    char id[40];
    int dpi, mode, duplex, photo;
    char mime[32];
    int state;
    const char *reason;
    doc_t *head, *tail;
    int scanned, delivered;
    int cancel;
    time_t created, touched;
    struct job *next;
} job_t;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const opts_t *o;
    const serve_opts *so;
    volatile sig_atomic_t *stop;

    int present, busy, usb_power;
    ss_hw_status hw;
    int hw_valid;
    job_t *jobs;

    int port;
    char uuid[40];
    char name[128];   /* Bonjour instance name */
    char host[256];   /* hostname.local */
    DNSServiceRef dns;
    dispatch_queue_t dnsq;
} S = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char ts[32];
    time_t t = time(NULL);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s scansnap: ", ts);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ------------------------------------------------------------------------ */
/* identity */

static void init_identity(void)
{
    char hn[256] = "mac";
    gethostname(hn, sizeof hn);
    char *dot = strchr(hn, '.');
    if (dot)
        *dot = 0;

    CFStringRef cn = SCDynamicStoreCopyComputerName(NULL, NULL);
    char comp[128] = "";
    if (cn) {
        CFStringGetCString(cn, comp, sizeof comp, kCFStringEncodingUTF8);
        CFRelease(cn);
    }
    snprintf(S.name, sizeof S.name, "ScanSnap S1300 @ %s", comp[0] ? comp : hn);

    CFStringRef lh = SCDynamicStoreCopyLocalHostName(NULL);
    char local[200] = "";
    if (lh) {
        CFStringGetCString(lh, local, sizeof local, kCFStringEncodingUTF8);
        CFRelease(lh);
    }
    snprintf(S.host, sizeof S.host, "%s.local", local[0] ? local : hn);

    /* stable per-machine UUID (name-based, v5 style) */
    unsigned char h[CC_SHA1_DIGEST_LENGTH];
    char seed[300];
    snprintf(seed, sizeof seed, "scansnap-s1300:%s", hn);
    CC_SHA1(seed, (CC_LONG)strlen(seed), h);
    h[6] = (h[6] & 0x0f) | 0x50;
    h[8] = (h[8] & 0x3f) | 0x80;
    snprintf(S.uuid, sizeof S.uuid, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
}

static void new_job_id(char *out)
{
    unsigned char r[16];
    arc4random_buf(r, sizeof r);
    r[6] = (r[6] & 0x0f) | 0x40;
    r[8] = (r[8] & 0x3f) | 0x80;
    snprintf(out, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2],
             r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* ------------------------------------------------------------------------ */
/* Bonjour */

static void dns_cb(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType err, const char *name,
                   const char *type, const char *domain, void *ctx)
{
    if (err)
        logf_("Bonjour registration failed (%d)", err);
    else
        logf_("advertising \"%s\" (%s%s)", name, type, domain);
}

static void txt_set(TXTRecordRef *t, const char *k, const char *v)
{
    TXTRecordSetValue(t, k, (uint8_t)strlen(v), v);
}

static void dns_register(void)
{
    if (S.dns || S.so->no_escl)
        return;
    TXTRecordRef t;
    char admin[300];
    TXTRecordCreate(&t, 0, NULL);
    txt_set(&t, "txtvers", "1");
    txt_set(&t, "vers", "2.0");
    txt_set(&t, "rs", "eSCL");
    txt_set(&t, "ty", MAKE_MODEL);
    txt_set(&t, "note", S.name + strlen("ScanSnap S1300 @ "));
    txt_set(&t, "uuid", S.uuid);
    txt_set(&t, "pdl", "application/pdf,image/jpeg,image/png");
    txt_set(&t, "cs", "color,grayscale,binary");
    txt_set(&t, "is", "adf");
    txt_set(&t, "duplex", "T");
    snprintf(admin, sizeof admin, "http://%s:%d/", S.host, S.port);
    txt_set(&t, "adminurl", admin);
    uint32_t ifc = S.so->local_only ? kDNSServiceInterfaceIndexLocalOnly : kDNSServiceInterfaceIndexAny;
    DNSServiceErrorType e = DNSServiceRegister(&S.dns, 0, ifc, S.name, "_uscan._tcp", NULL, NULL, htons(S.port),
                                               TXTRecordGetLength(&t), TXTRecordGetBytesPtr(&t), dns_cb, NULL);
    TXTRecordDeallocate(&t);
    if (e) {
        logf_("Bonjour: DNSServiceRegister failed (%d)", e);
        S.dns = NULL;
        return;
    }
    DNSServiceSetDispatchQueue(S.dns, S.dnsq);
}

static void dns_unregister(void)
{
    if (!S.dns)
        return;
    DNSServiceRef r = S.dns;
    S.dns = NULL;
    dispatch_sync(S.dnsq, ^{
      DNSServiceRefDeallocate(r);
    });
    logf_("stopped advertising");
}

/* ------------------------------------------------------------------------ */
/* jobs (S.mu held unless noted) */

static void job_free(job_t *j)
{
    for (doc_t *d = j->head, *n; d; d = n) {
        n = d->next;
        free(d->data);
        free(d);
    }
    free(j);
}

static job_t *job_find(const char *id)
{
    for (job_t *j = S.jobs; j; j = j->next)
        if (!strcmp(j->id, id))
            return j;
    return NULL;
}

static int job_active(void)
{
    for (job_t *j = S.jobs; j; j = j->next)
        if (j->state == JOB_PENDING || j->state == JOB_PROCESSING)
            return 1;
    return 0;
}

static void jobs_purge(void)
{
    time_t now = time(NULL);
    for (job_t **pp = &S.jobs; *pp;) {
        job_t *j = *pp;
        int finished = j->state >= JOB_COMPLETED;
        if ((finished && now - j->touched > 300) || (!finished && now - j->touched > 1800)) {
            *pp = j->next;
            job_free(j);
        } else
            pp = &j->next;
    }
}

/* device thread: encode a page and queue it for NextDocument */
static void job_add_page(job_t *job, ss_page *pg, const proc_opts *po)
{
    image_t im;
    double ink;
    int r = process_page(pg, po, &im, &ink);
    if (r) {
        if (r > 0)
            logf_("job %.8s: blank page dropped", job->id);
        return;
    }
    doc_t *d = calloc(1, sizeof *d);
    if (d && !encode_document(&im, job->mime, S.so->escl_quality, S.o->ocr && !job->photo, &d->data, &d->len)) {
        pthread_mutex_lock(&S.mu);
        if (job->tail)
            job->tail->next = d;
        else
            job->head = d;
        job->tail = d;
        job->scanned++;
        pthread_cond_broadcast(&S.cv);
        pthread_mutex_unlock(&S.mu);
    } else
        free(d);
    image_free(&im);
}

/* device thread: scan every sheet for an eSCL job */
static int run_job(ss_device *dev, job_t *job)
{
    const opts_t *o = S.o;
    int photo_tone = job->photo || o->tone == TONE_PHOTO;
    ss_scan_params p = {.dpi = job->dpi, .duplex = job->duplex,
                        .tone = photo_tone ? SS_TONE_SRGB : SS_TONE_LINEAR};
    /* the "Photo" intent gets photo processing: tone curve, no whitening,
     * nothing dropped as blank */
    proc_opts po = {.mode = job->mode, .autocrop = o->autocrop, .deskew = o->deskew,
                    .autorotate = o->autorotate && !job->photo,
                    .whiten = job->photo ? 0 : o->whiten,
                    .keep_blank = job->photo ? 1 : o->keep_blank, .threshold = o->threshold,
                    .tone = TONE_DOCUMENT /* applied by the scanner */, .gamma = S.so->escl_gamma};
    logf_("job %.8s: %d dpi %s %s, %s", job->id, job->dpi,
          job->mode == MODE_COLOR ? "color" : job->mode == MODE_GRAY ? "gray" : "bw",
          job->duplex ? "duplex" : "simplex", job->mime);
    int r = ss_begin(dev, &p), sheets = 0;
    while (!r) {
        pthread_mutex_lock(&S.mu);
        int cancel = job->cancel;
        pthread_mutex_unlock(&S.mu);
        if (cancel || *S.stop)
            break;
        ss_page f, b;
        r = ss_scan_sheet(dev, &f, job->duplex ? &b : NULL);
        if (r == SS_ERR_NO_PAPER) {
            r = sheets ? SS_OK : r;
            break;
        }
        if (r)
            break;
        sheets++;
        job_add_page(job, &f, &po);
        ss_page_free(&f);
        if (job->duplex) {
            job_add_page(job, &b, &po);
            ss_page_free(&b);
        }
    }
    ss_end(dev);

    pthread_mutex_lock(&S.mu);
    if (job->cancel) {
        job->state = JOB_CANCELED;
        job->reason = "JobCanceledByUser";
    } else if (r == SS_ERR_NO_PAPER) {
        job->state = JOB_ABORTED;
        job->reason = "ScannerAdfEmpty";
    } else if (r) {
        job->state = JOB_ABORTED;
        job->reason = "AbortedBySystem";
    } else {
        job->state = JOB_COMPLETED;
        job->reason = "JobCompletedSuccessfully";
    }
    job->touched = time(NULL);
    S.busy = 0;
    pthread_cond_broadcast(&S.cv);
    pthread_mutex_unlock(&S.mu);
    logf_("job %.8s: %s, %d sheet(s), %d page(s)%s%s", job->id, job_state_name[job->state], sheets, job->scanned,
          r && r != SS_ERR_NO_PAPER ? ": " : "", r && r != SS_ERR_NO_PAPER ? ss_strerror(r) : "");
    return r == SS_ERR_NO_PAPER ? 0 : r;
}

/* ------------------------------------------------------------------------ */
/* device thread */

static void set_present(int present, ss_device *d)
{
    pthread_mutex_lock(&S.mu);
    int was = S.present;
    S.present = present;
    S.hw_valid = 0;
    if (!present) {
        /* fail whatever was waiting */
        for (job_t *j = S.jobs; j; j = j->next)
            if (j->state == JOB_PENDING) {
                j->state = JOB_ABORTED;
                j->reason = "AbortedBySystem";
            }
    } else
        S.usb_power = ss_usb_powered(d);
    pthread_cond_broadcast(&S.cv);
    pthread_mutex_unlock(&S.mu);
    if (present && !was)
        dns_register();
    else if (!present && was)
        dns_unregister();
}

static void button_scan(ss_device *d)
{
    char path[PATH_MAX];
    default_path(S.o, path, sizeof path);
    logf_("Scan button: scanning to %s", path);
    int n = scan_batch(d, S.o, path, S.stop);
    if (n > 0) {
        logf_("saved %s", path);
        if (S.o->on_done)
            run_hook(S.o->on_done, path);
    }
}

static void wait_ms(int ms)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    long ns = (now.tv_usec + (long)ms * 1000) * 1000;
    struct timespec ts = {now.tv_sec + ns / 1000000000, ns % 1000000000};
    pthread_mutex_lock(&S.mu);
    pthread_cond_timedwait(&S.cv, &S.mu, &ts);
    pthread_mutex_unlock(&S.mu);
}

static void device_loop(void)
{
    ss_device *d = NULL;
    int was_down = 0, waiting_logged = 0;
    time_t last_purge = 0;
    while (!*S.stop) {
        if (time(NULL) - last_purge > 30) {
            pthread_mutex_lock(&S.mu);
            jobs_purge();
            pthread_mutex_unlock(&S.mu);
            last_purge = time(NULL);
        }
        if (!d) {
            if (!ss_present()) {
                if (!waiting_logged)
                    logf_("waiting for the scanner (open its feeder cover to switch it on)");
                waiting_logged = 1;
                wait_ms(1500);
                continue;
            }
            int r = ss_open(&d, S.o->firmware);
            if (r) {
                logf_("cannot open scanner: %s", ss_strerror(r));
                d = NULL;
                wait_ms(3000);
                continue;
            }
            logf_("%s %s connected, %s power", ss_vendor(d), ss_model(d), ss_usb_powered(d) ? "USB" : "AC");
            waiting_logged = 0;
            was_down = 1;
            set_present(1, d);
        }

        /* an eSCL job waiting? */
        job_t *job = NULL;
        pthread_mutex_lock(&S.mu);
        for (job_t *j = S.jobs; j; j = j->next)
            if (j->state == JOB_PENDING) {
                job = j;
                job->state = JOB_PROCESSING;
                job->reason = "JobScanning";
                S.busy = 1;
                break;
            }
        pthread_mutex_unlock(&S.mu);
        if (job) {
            if (run_job(d, job)) {
                ss_close(d);
                d = NULL;
                set_present(0, NULL);
            }
            continue;
        }

        ss_hw_status st;
        if (ss_get_hw_status(d, &st)) {
            logf_("scanner disconnected");
            ss_close(d);
            d = NULL;
            set_present(0, NULL);
            continue;
        }
        pthread_mutex_lock(&S.mu);
        S.hw = st;
        S.hw_valid = 1;
        pthread_mutex_unlock(&S.mu);

        if (st.button && !was_down) {
            pthread_mutex_lock(&S.mu);
            S.busy = 1;
            pthread_mutex_unlock(&S.mu);
            button_scan(d);
            pthread_mutex_lock(&S.mu);
            S.busy = 0;
            pthread_mutex_unlock(&S.mu);
            st.button = 1; /* don't retrigger on the same press */
        }
        was_down = st.button;
        wait_ms(80);
    }
    if (d)
        ss_close(d);
    set_present(0, NULL);
}

/* ------------------------------------------------------------------------ */
/* minimal HTTP/1.1 */

typedef struct {
    int fd;
    char method[8], path[512];
    char host[256], agent[256];
    int keep_alive;
    char *body;
    size_t body_len;
} req_t;

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Status";
    }
}

static int respond(req_t *rq, int code, const char *ctype, const void *body, size_t len, const char *extra)
{
    char hdr[1024];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nServer: scansnap-s1300\r\nContent-Length: %zu\r\n%s%s%s%s"
                     "Connection: %s\r\n\r\n",
                     code, status_text(code), len, ctype ? "Content-Type: " : "", ctype ? ctype : "",
                     ctype ? "\r\n" : "", extra ? extra : "", rq->keep_alive ? "keep-alive" : "close");
    if (send_all(rq->fd, hdr, n))
        return -1;
    return len && strcmp(rq->method, "HEAD") ? send_all(rq->fd, body, len) : 0;
}

/* growable string */
typedef struct {
    char *s;
    size_t len, cap;
} sb_t;

static void sb_printf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb_t *b, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(b->s ? b->s + b->len : NULL, b->s ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if (b->s && b->len + n < b->cap) {
            b->len += n;
            return;
        }
        b->cap = (b->cap + n + 1) * 2;
        b->s = realloc(b->s, b->cap);
    }
}

/* ------------------------------------------------------------------------ */
/* eSCL */

static void xml_settings_profile(sb_t *b)
{
    sb_printf(b,
              "<scan:SettingProfiles><scan:SettingProfile name=\"0\">"
              "<scan:ColorModes>"
              "<scan:ColorMode>BlackAndWhite1</scan:ColorMode>"
              "<scan:ColorMode>Grayscale8</scan:ColorMode>"
              "<scan:ColorMode>RGB24</scan:ColorMode>"
              "</scan:ColorModes>"
              "<scan:ColorSpaces><scan:ColorSpace>RGB</scan:ColorSpace></scan:ColorSpaces>"
              "<scan:SupportedResolutions><scan:DiscreteResolutions>");
    static const int res[] = {150, 200, 300, 600};
    for (int i = 0; i < 4; i++)
        sb_printf(b,
                  "<scan:DiscreteResolution><scan:XResolution>%d</scan:XResolution>"
                  "<scan:YResolution>%d</scan:YResolution></scan:DiscreteResolution>",
                  res[i], res[i]);
    sb_printf(b, "</scan:DiscreteResolutions></scan:SupportedResolutions>"
                 "<scan:DocumentFormats>"
                 "<pwg:DocumentFormat>image/jpeg</pwg:DocumentFormat>"
                 "<pwg:DocumentFormat>image/png</pwg:DocumentFormat>"
                 "<pwg:DocumentFormat>application/pdf</pwg:DocumentFormat>"
                 "</scan:DocumentFormats>"
                 "</scan:SettingProfile></scan:SettingProfiles>");
}

/* layout follows what Apple's AirScan client is known to accept */
static void xml_input_caps(sb_t *b)
{
    sb_printf(b,
              "<scan:MinWidth>%d</scan:MinWidth><scan:MinHeight>%d</scan:MinHeight>"
              "<scan:MaxWidth>%d</scan:MaxWidth><scan:MaxHeight>%d</scan:MaxHeight>"
              "<scan:MaxPhysicalWidth>%d</scan:MaxPhysicalWidth><scan:MaxPhysicalHeight>%d</scan:MaxPhysicalHeight>"
              "<scan:MaxOpticalXResolution>600</scan:MaxOpticalXResolution>"
              "<scan:MaxOpticalYResolution>600</scan:MaxOpticalYResolution>"
              "<scan:MaxScanRegions>1</scan:MaxScanRegions>",
              MIN_W_300, MIN_H_300, MAX_W_300, MAX_H_300, MAX_W_300, MAX_H_300);
    xml_settings_profile(b);
    sb_printf(b, "<scan:SupportedIntents>"
                 "<scan:SupportedIntent>Document</scan:SupportedIntent>"
                 "<scan:SupportedIntent>TextAndGraphic</scan:SupportedIntent>"
                 "<scan:SupportedIntent>Photo</scan:SupportedIntent>"
                 "</scan:SupportedIntents>");
}

static void handle_capabilities(req_t *rq)
{
    sb_t b = {0};
    sb_printf(&b,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
              "<scan:ScannerCapabilities xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
              "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">"
              "<pwg:Version>2.0</pwg:Version>"
              "<pwg:MakeAndModel>" MAKE_MODEL "</pwg:MakeAndModel>"
              "<pwg:SerialNumber>%.8s</pwg:SerialNumber>"
              "<scan:UUID>%s</scan:UUID>"
              "<scan:AdminURI>http://%s:%d/</scan:AdminURI>"
              "<scan:Adf><scan:AdfSimplexInputCaps>",
              S.uuid, S.uuid, S.host, S.port);
    xml_input_caps(&b);
    sb_printf(&b, "</scan:AdfSimplexInputCaps><scan:AdfDuplexInputCaps>");
    xml_input_caps(&b);
    sb_printf(&b, "</scan:AdfDuplexInputCaps>"
                  "<scan:AdfOptions><scan:AdfOption>Duplex</scan:AdfOption></scan:AdfOptions>"
                  "</scan:Adf></scan:ScannerCapabilities>\r\n");
    respond(rq, 200, "text/xml", b.s, b.len, NULL);
    free(b.s);
}

static void handle_status(req_t *rq)
{
    sb_t b = {0};
    pthread_mutex_lock(&S.mu);
    int pending_docs = 0;
    for (job_t *j = S.jobs; j; j = j->next)
        pending_docs |= j->head && j->state != JOB_CANCELED;
    const char *state = !S.present ? "Stopped" : S.busy || job_active() || pending_docs ? "Processing" : "Idle";
    const char *adf = getenv("SCANSNAP_FAKE_RAMP") ? "ScannerAdfLoaded"
                      : !S.hw_valid ? "ScannerAdfEmpty"
                      : S.hw.cover_open ? "ScannerAdfDoorOpen"
                      : (S.hw.paper_in_hopper || S.hw.paper_at_top) ? "ScannerAdfLoaded"
                                                                     : "ScannerAdfEmpty";
    sb_printf(&b,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
              "<scan:ScannerStatus xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
              "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">"
              "<pwg:Version>2.0</pwg:Version><pwg:State>%s</pwg:State>"
              "<scan:AdfState>%s</scan:AdfState><scan:Jobs>",
              state, adf);
    time_t now = time(NULL);
    for (job_t *j = S.jobs; j; j = j->next) {
        /* a job isn't finished for the client until every page is fetched */
        int st = j->head && j->state != JOB_CANCELED ? JOB_PROCESSING : j->state;
        const char *reason = st == JOB_PROCESSING ? "JobScanning" : j->reason ? j->reason : "None";
        sb_printf(&b,
                  "<scan:JobInfo><pwg:JobUri>/eSCL/ScanJobs/%s</pwg:JobUri><pwg:JobUuid>%s</pwg:JobUuid>"
                  "<scan:Age>%ld</scan:Age><pwg:ImagesCompleted>%d</pwg:ImagesCompleted>"
                  "<pwg:ImagesToTransfer>%d</pwg:ImagesToTransfer>"
                  "<pwg:JobState>%s</pwg:JobState><pwg:JobStateReasons><pwg:JobStateReason>%s"
                  "</pwg:JobStateReason></pwg:JobStateReasons></scan:JobInfo>",
                  j->id, j->id, (long)(now - j->created), j->delivered, j->scanned - j->delivered,
                  job_state_name[st], reason);
    }
    pthread_mutex_unlock(&S.mu);
    sb_printf(&b, "</scan:Jobs></scan:ScannerStatus>\r\n");
    respond(rq, 200, "text/xml", b.s, b.len, NULL);
    free(b.s);
}

/* value of <prefix:tag>...</prefix:tag>, namespace prefix ignored */
static int xml_get(const char *xml, const char *tag, char *out, size_t n)
{
    size_t tl = strlen(tag);
    for (const char *p = xml; (p = strchr(p, '<')); p++) {
        const char *q = p + 1;
        if (*q == '/' || *q == '?' || *q == '!')
            continue;
        const char *name = q;
        while (*q && *q != '>' && !isspace((unsigned char)*q)) {
            if (*q == ':')
                name = q + 1;
            q++;
        }
        if ((size_t)(q - name) != tl || strncmp(name, tag, tl))
            continue;
        q = strchr(q, '>');
        if (!q || q[-1] == '/')
            continue;
        q++;
        const char *e = strchr(q, '<');
        if (!e)
            return 0;
        while (q < e && isspace((unsigned char)*q))
            q++;
        size_t len = MIN((size_t)(e - q), n - 1);
        memcpy(out, q, len);
        while (len && isspace((unsigned char)out[len - 1]))
            len--;
        out[len] = 0;
        return 1;
    }
    return 0;
}

static void handle_new_job(req_t *rq)
{
    const char *x = rq->body ? rq->body : "";
    char v[128];
    job_t *j = calloc(1, sizeof *j);
    if (!j) {
        respond(rq, 500, NULL, NULL, 0, NULL);
        return;
    }
    j->dpi = 300;
    j->mode = MODE_COLOR;
    j->duplex = 0;
    snprintf(j->mime, sizeof j->mime, "image/jpeg");
    if (xml_get(x, "XResolution", v, sizeof v) && atoi(v) > 0)
        j->dpi = MAX(50, MIN(600, atoi(v)));
    if (xml_get(x, "ColorMode", v, sizeof v)) {
        if (!strncasecmp(v, "Grayscale", 9))
            j->mode = MODE_GRAY;
        else if (!strncasecmp(v, "BlackAndWhite", 13))
            j->mode = MODE_BW;
    }
    if (xml_get(x, "Intent", v, sizeof v))
        j->photo = !strcasecmp(v, "Photo");
    if (xml_get(x, "Duplex", v, sizeof v))
        j->duplex = !strcasecmp(v, "true") || !strcmp(v, "1");
    if ((xml_get(x, "DocumentFormatExt", v, sizeof v) || xml_get(x, "DocumentFormat", v, sizeof v)) &&
        (!strcmp(v, "application/pdf") || !strcmp(v, "image/png") || !strcmp(v, "image/jpeg")))
        snprintf(j->mime, sizeof j->mime, "%s", v);

    if (getenv("SCANSNAP_FAKE_RAMP")) {
        /* diagnostics: answer with a synthetic 16-step gray ramp so colour
         * handling in clients can be measured without paper */
        ss_page pg = {.width = 1600, .height = 400, .dpi = j->dpi, .stride = 1600 * 3};
        pg.rgb = malloc(pg.stride * pg.height);
        for (int y = 0; y < pg.height; y++)
            for (int x = 0; x < pg.width; x++)
                memset(pg.rgb + (size_t)y * pg.stride + x * 3, (x / 100) * 17, 3);
        proc_opts po = {.mode = j->mode, .keep_blank = 1, .threshold = 120, .gamma = S.so->escl_gamma};
        new_job_id(j->id);
        j->created = j->touched = time(NULL);
        job_add_page(j, &pg, &po);
        free(pg.rgb);
        pthread_mutex_lock(&S.mu);
        j->state = JOB_COMPLETED;
        j->reason = "JobCompletedSuccessfully";
        j->next = S.jobs;
        S.jobs = j;
        pthread_mutex_unlock(&S.mu);
        char loc[700];
        snprintf(loc, sizeof loc, "Location: http://%s/eSCL/ScanJobs/%s\r\n", rq->host, j->id);
        respond(rq, 201, NULL, NULL, 0, loc);
        return;
    }
    pthread_mutex_lock(&S.mu);
    int code = 0;
    if (!S.present)
        code = 503;
    else if (S.busy || job_active())
        code = 503;
    else if (S.hw_valid && !S.hw.paper_in_hopper && !S.hw.paper_at_top)
        code = 409; /* feeder empty */
    if (code) {
        pthread_mutex_unlock(&S.mu);
        free(j);
        logf_("scan request refused (%d): %s", code,
              code == 409 ? "feeder is empty" : S.present ? "scanner busy" : "scanner not connected");
        respond(rq, code, NULL, NULL, 0, code == 503 ? "Retry-After: 5\r\n" : NULL);
        return;
    }
    new_job_id(j->id);
    j->state = JOB_PENDING;
    j->reason = "JobQueued";
    j->created = j->touched = time(NULL);
    j->next = S.jobs;
    S.jobs = j;
    pthread_cond_broadcast(&S.cv);
    pthread_mutex_unlock(&S.mu);

    char loc[700];
    if (rq->host[0])
        snprintf(loc, sizeof loc, "Location: http://%s/eSCL/ScanJobs/%s\r\n", rq->host, j->id);
    else
        snprintf(loc, sizeof loc, "Location: /eSCL/ScanJobs/%s\r\n", j->id);
    respond(rq, 201, NULL, NULL, 0, loc);
}

static void handle_next_document(req_t *rq, const char *id)
{
    pthread_mutex_lock(&S.mu);
    job_t *j = job_find(id);
    if (!j) {
        pthread_mutex_unlock(&S.mu);
        respond(rq, 404, NULL, NULL, 0, NULL);
        return;
    }
    time_t deadline = time(NULL) + 90;
    while (!j->head && j->state <= JOB_PROCESSING && time(NULL) < deadline) {
        struct timespec ts = {time(NULL) + 1, 0};
        pthread_cond_timedwait(&S.cv, &S.mu, &ts);
        j = job_find(id); /* purge can't remove an active job, but be safe */
        if (!j)
            break;
    }
    if (!j) {
        pthread_mutex_unlock(&S.mu);
        respond(rq, 404, NULL, NULL, 0, NULL);
        return;
    }
    j->touched = time(NULL);
    doc_t *d = j->head;
    if (d) {
        j->head = d->next;
        if (!j->head)
            j->tail = NULL;
        j->delivered++;
        char mime[32];
        snprintf(mime, sizeof mime, "%s", j->mime);
        pthread_mutex_unlock(&S.mu);
        respond(rq, 200, mime, d->data, d->len, NULL);
        free(d->data);
        free(d);
        return;
    }
    int state = j->state, delivered = j->delivered;
    const char *reason = j->reason;
    pthread_mutex_unlock(&S.mu);
    if (state <= JOB_PROCESSING)
        respond(rq, 503, NULL, NULL, 0, "Retry-After: 2\r\n");
    else if (state == JOB_ABORTED && !delivered && reason && !strcmp(reason, "ScannerAdfEmpty"))
        respond(rq, 409, NULL, NULL, 0, NULL);
    else
        respond(rq, 404, NULL, NULL, 0, NULL); /* no more pages */
}

static void handle_delete_job(req_t *rq, const char *id)
{
    pthread_mutex_lock(&S.mu);
    job_t *j = job_find(id);
    if (j) {
        if (j->state <= JOB_PROCESSING)
            j->cancel = 1;
        if (j->state == JOB_PENDING) {
            j->state = JOB_CANCELED;
            j->reason = "JobCanceledByUser";
        }
        j->touched = time(NULL);
        pthread_cond_broadcast(&S.cv);
    }
    pthread_mutex_unlock(&S.mu);
    respond(rq, j ? 200 : 404, NULL, NULL, 0, NULL);
}

static void handle_index(req_t *rq)
{
    sb_t b = {0};
    pthread_mutex_lock(&S.mu);
    int present = S.present, busy = S.busy, usb = S.usb_power;
    ss_hw_status hw = S.hw;
    int hv = S.hw_valid;
    pthread_mutex_unlock(&S.mu);
    sb_printf(&b,
              "<!doctype html><html><head><meta charset=\"utf-8\"><title>%s</title>"
              "<style>body{font:15px -apple-system,sans-serif;margin:2em;max-width:40em}"
              "td{padding:.2em 1em .2em 0}</style></head><body><h1>%s</h1><table>"
              "<tr><td>Scanner</td><td>%s</td></tr>",
              S.name, S.name, present ? (busy ? "scanning" : "ready") : "not connected");
    if (present)
        sb_printf(&b, "<tr><td>Power</td><td>%s</td></tr><tr><td>Feeder</td><td>%s</td></tr>",
                  usb ? "USB bus power" : "AC adapter", hv && (hw.paper_in_hopper || hw.paper_at_top) ? "paper loaded" : "empty");
    sb_printf(&b,
              "<tr><td>Scan button saves to</td><td>%s</td></tr></table>"
              "<p>Scan from Image Capture, Preview (File &rarr; Import from Scanner) or "
              "System Settings &rarr; Printers &amp; Scanners.</p></body></html>",
              expand_home(S.o->dir));
    respond(rq, 200, "text/html; charset=utf-8", b.s, b.len, NULL);
    free(b.s);
}

static void route(req_t *rq)
{
    const char *p = rq->path;
    char *q = strchr(rq->path, '?');
    if (q)
        *q = 0;
    int get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    if (get && !strcmp(p, "/eSCL/ScannerCapabilities"))
        handle_capabilities(rq);
    else if (get && !strcmp(p, "/eSCL/ScannerStatus"))
        handle_status(rq);
    else if (!strcmp(rq->method, "POST") && (!strcmp(p, "/eSCL/ScanJobs") || !strcmp(p, "/eSCL/ScanJobs/")))
        handle_new_job(rq);
    else if (!strncmp(p, "/eSCL/ScanJobs/", 15)) {
        char id[64];
        snprintf(id, sizeof id, "%s", p + 15);
        char *slash = strchr(id, '/');
        if (slash)
            *slash = 0;
        if (slash && get && !strcmp(p + 15 + strlen(id), "/NextDocument"))
            handle_next_document(rq, id);
        else if (!slash && !strcmp(rq->method, "DELETE"))
            handle_delete_job(rq, id);
        else
            respond(rq, 404, NULL, NULL, 0, NULL);
    } else if (get && (!strcmp(p, "/") || !strcmp(p, "/index.html")))
        handle_index(rq);
    else
        respond(rq, 404, NULL, NULL, 0, NULL);
}

/* read one request; returns 0 ok, -1 closed/error */
static int read_request(int fd, char *buf, size_t cap, size_t *have, req_t *rq)
{
    char *end;
    for (;;) {
        buf[*have] = 0;
        if ((end = strstr(buf, "\r\n\r\n")))
            break;
        if (*have >= cap - 1)
            return -1;
        ssize_t n = recv(fd, buf + *have, cap - 1 - *have, 0);
        if (n <= 0)
            return -1;
        *have += n;
    }
    size_t hlen = end + 4 - buf;
    *end = 0;
    char version[16] = "";
    if (sscanf(buf, "%7s %511s %15s", rq->method, rq->path, version) != 3)
        return -1;
    rq->keep_alive = !strcmp(version, "HTTP/1.1");
    rq->host[0] = rq->agent[0] = 0;
    long clen = 0;
    int chunked = 0;
    for (char *line = strstr(buf, "\r\n"); line && line[2]; line = strstr(line + 2, "\r\n")) {
        char *h = line + 2, *colon = strchr(h, ':'), *eol = strstr(h, "\r\n");
        if (!colon || (eol && colon > eol))
            continue;
        char *v = colon + 1;
        while (*v == ' ')
            v++;
        size_t vl = eol ? (size_t)(eol - v) : strlen(v);
        if (!strncasecmp(h, "Content-Length:", 15))
            clen = atol(v);
        else if (!strncasecmp(h, "Transfer-Encoding:", 18) && strcasestr(v, "chunked"))
            chunked = 1;
        else if (!strncasecmp(h, "Connection:", 11))
            rq->keep_alive = !strncasecmp(v, "keep-alive", 10) || (rq->keep_alive && strncasecmp(v, "close", 5));
        else if (!strncasecmp(h, "Host:", 5))
            snprintf(rq->host, sizeof rq->host, "%.*s", (int)MIN(vl, sizeof rq->host - 1), v);
        else if (!strncasecmp(h, "User-Agent:", 11))
            snprintf(rq->agent, sizeof rq->agent, "%.*s", (int)MIN(vl, sizeof rq->agent - 1), v);
    }
    /* body */
    size_t rest = *have - hlen;
    memmove(buf, buf + hlen, rest);
    *have = rest;
    rq->body = NULL;
    rq->body_len = 0;
    if (chunked) {
        sb_t b = {0};
        for (;;) {
            char *nl;
            while (!(buf[*have] = 0, nl = strstr(buf, "\r\n"))) {
                ssize_t n = recv(fd, buf + *have, cap - 1 - *have, 0);
                if (n <= 0)
                    return free(b.s), -1;
                *have += n;
            }
            long sz = strtol(buf, NULL, 16);
            size_t used = nl + 2 - buf;
            while (*have < used + sz + 2) {
                if (*have >= cap - 1)
                    return free(b.s), -1;
                ssize_t n = recv(fd, buf + *have, cap - 1 - *have, 0);
                if (n <= 0)
                    return free(b.s), -1;
                *have += n;
            }
            if (sz)
                sb_printf(&b, "%.*s", (int)sz, buf + used);
            memmove(buf, buf + used + sz + 2, *have - used - sz - 2);
            *have -= used + sz + 2;
            if (!sz)
                break;
        }
        rq->body = b.s ? b.s : strdup("");
        rq->body_len = b.len;
    } else if (clen > 0) {
        if (clen > 1 << 20)
            return -1;
        rq->body = malloc(clen + 1);
        size_t got = MIN((size_t)clen, *have);
        memcpy(rq->body, buf, got);
        memmove(buf, buf + got, *have - got);
        *have -= got;
        while (got < (size_t)clen) {
            ssize_t n = recv(fd, rq->body + got, clen - got, 0);
            if (n <= 0)
                return free(rq->body), rq->body = NULL, -1;
            got += n;
        }
        rq->body[clen] = 0;
        rq->body_len = clen;
    }
    return 0;
}

static void *conn_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = {120, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    size_t cap = 65536, have = 0;
    char *buf = malloc(cap);
    req_t rq;
    while (buf && !read_request(fd, buf, cap, &have, &rq)) {
        rq.fd = fd;
        if (S.o && getenv("SCANSNAP_HTTP_LOG")) {
            logf_("%s %s (%s)", rq.method, rq.path, rq.agent);
            if (rq.body && rq.body_len)
                fprintf(stderr, "%s\n", rq.body);
        }
        route(&rq);
        free(rq.body);
        if (!rq.keep_alive)
            break;
    }
    free(buf);
    close(fd);
    return NULL;
}

static int listen_sock(int port, int local_only)
{
    int fd = socket(AF_INET6, SOCK_STREAM, 0), one = 1, zero = 0;
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        struct sockaddr_in6 a = {.sin6_len = sizeof a, .sin6_family = AF_INET6, .sin6_port = htons(port),
                                 .sin6_addr = local_only ? in6addr_loopback : in6addr_any};
        if (!bind(fd, (struct sockaddr *)&a, sizeof a) && !listen(fd, 16) && !local_only)
            return fd;
        close(fd);
    }
    /* IPv4 (loopback-only always uses v4 so 127.0.0.1 works) */
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(local_only ? INADDR_LOOPBACK : INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 16)) {
        close(fd);
        return -1;
    }
    return fd;
}

static void *accept_thread(void *arg)
{
    int lfd = (int)(intptr_t)arg;
    while (!*S.stop) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            usleep(100000);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, conn_thread, (void *)(intptr_t)fd))
            close(fd);
        else
            pthread_detach(t);
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */

int serve_main(const opts_t *o, const serve_opts *so, volatile sig_atomic_t *stop)
{
    S.o = o;
    S.so = so;
    S.stop = stop;
    S.dnsq = dispatch_queue_create("scansnap.bonjour", NULL);
    init_identity();
    signal(SIGPIPE, SIG_IGN);

    if (!so->no_escl) {
        int lfd = listen_sock(so->port, so->local_only);
        if (lfd < 0 && so->port) {
            logf_("port %d unavailable (%s), using any free port", so->port, strerror(errno));
            lfd = listen_sock(0, so->local_only);
        }
        if (lfd < 0) {
            logf_("cannot listen: %s", strerror(errno));
            return 1;
        }
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        getsockname(lfd, (struct sockaddr *)&ss, &sl);
        S.port = ntohs(ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port
                                                : ((struct sockaddr_in *)&ss)->sin_port);
        pthread_t t;
        pthread_create(&t, NULL, accept_thread, (void *)(intptr_t)lfd);
        pthread_detach(t);
        logf_("eSCL server on port %d (%s), status page http://%s:%d/", S.port,
              so->local_only ? "this Mac only" : "local network", S.host, S.port);
    }
    logf_("Scan button saves to %s", expand_home(o->dir));
    device_loop();
    logf_("stopped");
    return 0;
}
