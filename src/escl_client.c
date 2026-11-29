/* Tiny eSCL client used by the CLI when the background service owns the
 * scanner: scan through http://127.0.0.1:<port>/eSCL like any AirScan app. */
#include "escl_client.h"
#include "imgproc.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct {
    int status;
    char location[512];
    uint8_t *body;
    size_t len;
} resp_t;

static int http(int port, const char *method, const char *path, const char *body, resp_t *r, int timeout_s)
{
    memset(r, 0, sizeof *r);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct timeval tv = {timeout_s, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) {
        close(fd);
        return -1;
    }
    char hdr[1024];
    size_t bl = body ? strlen(body) : 0;
    int n = body ? snprintf(hdr, sizeof hdr,
                            "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: scansnap-cli\r\n"
                            "Connection: close\r\nContent-Type: text/xml\r\nContent-Length: %zu\r\n\r\n",
                            method, path, port, bl)
                 : snprintf(hdr, sizeof hdr,
                            "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: scansnap-cli\r\n"
                            "Connection: close\r\n\r\n",
                            method, path, port);
    if (send(fd, hdr, n, 0) != n || (bl && send(fd, body, bl, 0) != (ssize_t)bl)) {
        close(fd);
        return -1;
    }
    size_t cap = 1 << 16, have = 0;
    uint8_t *buf = malloc(cap);
    for (;;) {
        if (have == cap)
            buf = realloc(buf, cap *= 2);
        ssize_t k = recv(fd, buf + have, cap - have, 0);
        if (k <= 0)
            break;
        have += k;
    }
    close(fd);
    uint8_t *end = NULL;
    for (size_t i = 0; i + 3 < have; i++)
        if (!memcmp(buf + i, "\r\n\r\n", 4)) {
            end = buf + i;
            break;
        }
    if (!end) {
        free(buf);
        return -1;
    }
    *end = 0;
    sscanf((char *)buf, "HTTP/%*s %d", &r->status);
    char *loc = strcasestr((char *)buf, "\r\nLocation: ");
    if (loc) {
        loc += 12;
        size_t l = strcspn(loc, "\r\n");
        snprintf(r->location, sizeof r->location, "%.*s", (int)l, loc);
    }
    r->len = have - (end + 4 - buf);
    r->body = malloc(r->len + 1);
    memcpy(r->body, end + 4, r->len);
    r->body[r->len] = 0;
    free(buf);
    return 0;
}

int escl_status(int port, char *out, size_t n)
{
    resp_t r;
    if (http(port, "GET", "/eSCL/ScannerStatus", NULL, &r, 5) || r.status != 200) {
        free(r.body);
        return -1;
    }
    snprintf(out, n, "%s", (char *)r.body);
    free(r.body);
    return 0;
}

int escl_scan(int port, const opts_t *o, char *path)
{
    const char *mode = o->mode == MODE_COLOR ? "RGB24" : "Grayscale8";
    char settings[1024];
    snprintf(settings, sizeof settings,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<scan:ScanSettings xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
             "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\"><pwg:Version>2.0</pwg:Version>"
             "<scan:Intent>%s</scan:Intent>"
             "<pwg:InputSource>Feeder</pwg:InputSource><scan:ColorMode>%s</scan:ColorMode>"
             "<scan:XResolution>%d</scan:XResolution><scan:YResolution>%d</scan:YResolution>"
             "<scan:Duplex>%s</scan:Duplex><pwg:DocumentFormat>image/png</pwg:DocumentFormat>"
             "</scan:ScanSettings>",
             o->photo || o->tone == TONE_PHOTO ? "Photo" : "Document", mode, o->dpi, o->dpi,
             o->duplex ? "true" : "false");
    resp_t r;
    if (http(port, "POST", "/eSCL/ScanJobs", settings, &r, 10)) {
        fprintf(stderr, "scansnap: cannot reach the scansnap service on port %d\n", port);
        return -1;
    }
    free(r.body);
    if (r.status == 409) {
        fprintf(stderr, "scansnap: the feeder is empty\n");
        return 0;
    }
    if (r.status != 201 || !r.location[0]) {
        fprintf(stderr, "scansnap: service refused the scan (HTTP %d)%s\n", r.status,
                r.status == 503 ? ": scanner busy or not connected" : "");
        return -1;
    }
    const char *job = strstr(r.location, "/eSCL/");
    if (!job)
        job = r.location;
    char next[600];
    snprintf(next, sizeof next, "%s/NextDocument", job);
    fprintf(stderr, "scansnap: scanning through the scansnap service\n");

    sink_t sink;
    opts_t so = *o;
    so.autocrop = 0;   /* the service already cropped, whitened and */
    so.whiten = 0;     /* dropped blank pages */
    so.keep_blank = 1;
    so.tone = TONE_DOCUMENT;
    so.deskew = 0;
    so.autorotate = 0;  /* the service did these; text recognition happens here */
    if (sink_open(&sink, &so, path))
        return -1;
    int err = 0;
    for (;;) {
        resp_t d;
        if (http(port, "GET", next, NULL, &d, 150)) {
            err = 1;
            break;
        }
        if (d.status == 503) {
            free(d.body);
            continue;
        }
        if (d.status != 200) {
            free(d.body);
            if (d.status != 404)
                err = 1;
            break;
        }
        char tmp[] = "/tmp/scansnap-XXXXXX";
        int fd = mkstemp(tmp);
        if (fd < 0 || write(fd, d.body, d.len) != (ssize_t)d.len) {
            free(d.body);
            err = 1;
            break;
        }
        close(fd);
        free(d.body);
        ss_page pg = {.dpi = o->dpi};
        int rr = read_image_rgb(tmp, &pg.width, &pg.height, &pg.rgb);
        unlink(tmp);
        if (rr) {
            err = 1;
            break;
        }
        pg.stride = (size_t)pg.width * 3;
        char label[32];
        snprintf(label, sizeof label, "page %d", sink.pages + 1);
        if (sink_add(&sink, &pg, label))
            err = 1;
        ss_page_free(&pg);
        if (err)
            break;
    }
    resp_t del;
    if (!http(port, "DELETE", job, NULL, &del, 5))
        free(del.body);
    int saved = sink_finish(&sink);
    snprintf(path, PATH_MAX, "%s", sink.path);
    if (saved < 0)
        return -1;
    if (!saved && !err)
        fprintf(stderr, "scansnap: no pages\n");
    fprintf(stderr, "scansnap: %d page(s) saved\n", sink.pages);
    return err ? -1 : sink.pages;
}
