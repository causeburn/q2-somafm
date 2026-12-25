/* SomaFM for the Shanling Q2, a Q2 Pod card app (README.md). Q2 Pod draws the pages, which this
 * program fills over Q2SPOT/1 (q2-pod's docs/librespot.md), and shows what plays on its own Now
 * Playing (source=1, docs/internals.md "Now Playing sources"). A station is played by the Q2's
 * ffmpeg into Q2 Pod's q2video -s.
 *
 * Three threads share the data below under mu: main plays (keys, ffmpeg, the status file), pages
 * answers Q2 Pod's requests, worker fetches the station list and the pictures. */
#include "qr.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>

#define T "/tmp/q2-somafm"
#define SINK_SOCK "/tmp/q2sink.sock" /* q2video -s listens here for q */
#define CAPS "/tmp/q2-addon.caps"
#define AGENT "q2-somafm/" VERSION
#define CH_MAX 100
#define PL_MAX 10
#define ART_MAX 500 /* artists counted */
#define BODY_MAX (512 << 10)
#define REPLY_MAX (64 << 10) /* Q2SPOT/1's limits */
#define REQ_MAX (8 << 10)
#define ROWS 50
#define IDLE_S 600    /* nothing playing and no request this long: the app ends */
#define STALE_S 600   /* the station list is fetched again after this long, when a page asks */
#define ONNOW_S 30    /* and while On Now is open */
#define SONG_S 30     /* a song heard this long counts for its artist */
#define SILENT_MS 20000
#define TRIES 6
#define LEFT_MS 4500    /* a page Q2 Pod asks again every 2 s, silent this long with the screen on: left */
#define LEFT_WAKE_MS 30000 /* just after the screen came on, when a lock screen may cover the page */
#define LEFT_BLIND_MS 120000 /* over Cover Flow, which isn't asked again */
#define PROBE_MS 2500
#define PROBE_NP_MS 10000 /* while Now Playing is open */
#define GONE_MS 120000    /* left this long: the app ends */

#define LOCK pthread_mutex_lock(&mu)
#define UNLOCK pthread_mutex_unlock(&mu)
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    char url[160];
    char aac, he, mp3, low; /* its format, and whether it is the smallest */
} pl_t;
typedef struct {
    char id[32], title[96], desc[240], genre[96], dj[96], song[200], image[200];
    int listeners, npl;
    pl_t pl[PL_MAX];
    int shown; /* its pictures are in /tmp */
} ch_t;

static ch_t ch[CH_MAX];
static int nch;
static long long ch_at; /* when the list was fetched, ms; 0: it is the card's */
static int ch_failed;   /* the last fetch did */

/* Kept on the card: station ids. heard is in seconds. */
typedef struct {
    char id[CH_MAX][32];
    int n;
} ids_t;
static ids_t favs, hidden;
static struct {
    char id[32];
    unsigned secs;
} heard[CH_MAX];
static int nheard;
static struct {
    char name[96];
    unsigned songs;
} artist[ART_MAX];
static int nartist, stats_dirty;
static struct {
    int saver, favflow, sort; /* sort: 0 A to Z, 1 listeners, 2 most played */
    char last[32], list[64];  /* the station last played, and the list it was in */
} set;

/* What plays, for the pages; and what they ask of main. */
enum { IDLE, PLAYING, PAUSED };
static struct {
    int state, want, restart; /* want: play id; restart: the stream again */
    char id[32], list[64], wid[32], wlist[64];
} pl;
static int wake[2];
static long long asked, onnow_asked; /* the last request, and On Now's */
static volatile sig_atomic_t quit;

/* ---- Small things -------------------------------------------------------------------------- */

int pipe2(int[2], int); /* GNU's, declared here: _GNU_SOURCE would bind names newer than the Q2's glibc */
char *strcasestr(const char *, const char *);

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
static void nap(int ms) { poll(0, 0, ms); }
static const char *env(const char *name, const char *other) {
    const char *v = getenv(name);
    return v && *v ? v : other;
}
static const char *app_dir(void) { return env("Q2_APP_DIR", "/mnt/mmc/.somafm"); }
/* name in the app's userdata folder on the card, into out */
static char *user(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/userdata%s%s", app_dir(), *name ? "/" : "", name);
    return out;
}
static void copy(char *o, size_t n, const char *s) {
    size_t k = strlen(s);
    if (k >= n)
        for (k = n - 1; k && ((unsigned char)s[k] & 0xc0) == 0x80;) --k; /* whole characters */
    memmove(o, s, k);
    o[k] = 0;
}
static unsigned fnv(unsigned h, const char *s) {
    for (; *s; ++s) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}
#define FNV 2166136261u

/* path written whole, by rename; synced when it is the card's. */
static int put_file(const char *path, const void *data, size_t n, int sync) {
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), ok = fd >= 0;
    for (size_t at = 0; ok && at < n;) {
        ssize_t w = write(fd, (const char *)data + at, n - at);
        if (w <= 0)
            ok = 0;
        else
            at += (size_t)w;
    }
    if (ok && sync && fsync(fd)) ok = 0;
    if (fd >= 0 && close(fd)) ok = 0;
    if (ok && !rename(tmp, path)) return 1;
    unlink(tmp);
    return 0;
}
/* path's bytes, NUL-ended, to free; 0 when it can't be read or is over max. */
static char *get_file(const char *path, size_t max, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char *b = malloc(max + 2);
    size_t n = 0;
    ssize_t r = 0;
    while (b && n <= max && (r = read(fd, b + n, max + 1 - n)) > 0) n += (size_t)r;
    close(fd);
    if (!b || r < 0 || n > max) return free(b), (char *)0;
    b[n] = 0;
    if (len) *len = n;
    return b;
}
static int has_cap(const char *word) {
    char *c = get_file(env("SOMA_CAPS", CAPS), 4096, 0);
    int yes = 0;
    char *at = 0;
    for (char *w = c ? strtok_r(c, " \t\r\n", &at) : 0; w; w = strtok_r(0, " \t\r\n", &at))
        yes |= !strcmp(w, word);
    free(c);
    return yes;
}
/* Whether the Q2 has a way out: a default route. */
static int online(void) {
    char *t = get_file("/proc/net/route", 16384, 0), *at = 0;
    int up = 0;
    for (char *l = t ? strtok_r(t, "\n", &at) : 0; l; l = strtok_r(0, "\n", &at)) {
        unsigned dst;
        if (sscanf(l, "%*s %x", &dst) == 1 && !dst) up = 1;
    }
    free(t);
    return up || getenv("SOMA_API");
}

/* ---- Lists of ids, and the settings and stats on the card ----------------------------------- */

static int ids_find(const ids_t *l, const char *id) {
    for (int i = 0; i < l->n; ++i)
        if (!strcmp(l->id[i], id)) return i;
    return -1;
}
static void ids_load(ids_t *l, const char *name) {
    char p[400], *at = 0, *t = get_file(user(p, sizeof p, name), 8192, 0);
    l->n = 0;
    for (char *s = t ? strtok_r(t, "\r\n", &at) : 0; s && l->n < CH_MAX; s = strtok_r(0, "\r\n", &at))
        if (strlen(s) < 32 && ids_find(l, s) < 0) strcpy(l->id[l->n++], s);
    free(t);
}
static int ids_save(const ids_t *l, const char *name) {
    char p[400], t[CH_MAX * 33];
    size_t n = 0;
    for (int i = 0; i < l->n; ++i) n += (size_t)sprintf(t + n, "%s\n", l->id[i]);
    return put_file(user(p, sizeof p, name), t, n, 1);
}
/* id in l or out of it: 1 it is now in, 0 out, -1 the card didn't take it (l as it was). */
static int ids_flip(ids_t *l, const char *id, const char *name) {
    static ids_t was;
    was = *l;
    int i = ids_find(l, id);
    if (i >= 0) {
        memmove(l->id[i], l->id[i + 1], (size_t)(l->n - i - 1) * sizeof *l->id);
        --l->n;
    } else if (l->n < CH_MAX)
        copy(l->id[l->n++], 32, id);
    if (ids_save(l, name)) return i < 0;
    *l = was;
    return -1;
}

static int set_save(void) {
    char p[400], t[300];
    int n = snprintf(t, sizeof t, "saver=%d\nfavflow=%d\nsort=%d\nlast=%s\nlist=%s\n", set.saver,
                     set.favflow, set.sort, set.last, set.list);
    return put_file(user(p, sizeof p, "options.txt"), t, (size_t)n, 1);
}
static void set_load(void) {
    char p[400], *at = 0, *t = get_file(user(p, sizeof p, "options.txt"), 4096, 0);
    for (char *s = t ? strtok_r(t, "\r\n", &at) : 0; s; s = strtok_r(0, "\r\n", &at)) {
        char *v = strchr(s, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(s, "saver")) set.saver = *v == '1';
        if (!strcmp(s, "favflow")) set.favflow = *v == '1';
        if (!strcmp(s, "sort") && *v >= '0' && *v <= '2') set.sort = *v - '0';
        if (!strcmp(s, "last")) copy(set.last, sizeof set.last, v);
        if (!strcmp(s, "list")) copy(set.list, sizeof set.list, v);
    }
    free(t);
}

static unsigned *heard_of(const char *id, int add) {
    for (int i = 0; i < nheard; ++i)
        if (!strcmp(heard[i].id, id)) return &heard[i].secs;
    if (!add || nheard == CH_MAX) return 0;
    copy(heard[nheard].id, 32, id);
    heard[nheard].secs = 0;
    return &heard[nheard++].secs;
}
/* One more song of name's. Full, the artist heard least gives its place. */
static void artist_heard(const char *name) {
    int least = 0, i;
    for (i = 0; i < nartist && strcasecmp(artist[i].name, name); ++i)
        if (artist[i].songs < artist[least].songs) least = i;
    if (i == nartist) {
        if (nartist < ART_MAX)
            ++nartist;
        else
            i = least;
        copy(artist[i].name, sizeof artist[i].name, name);
        artist[i].songs = 0;
    }
    ++artist[i].songs;
    stats_dirty = 1;
}
/* The stats' text, to free. Called under mu; written without it, as the card can be slow. */
static char *stats_text(size_t *n) {
    char *t = malloc(CH_MAX * 48 + ART_MAX * 112 + 16);
    *n = 0;
    for (int i = 0; t && i < nheard; ++i)
        *n += (size_t)sprintf(t + *n, "s\t%u\t%s\n", heard[i].secs, heard[i].id);
    for (int i = 0; t && i < nartist; ++i)
        *n += (size_t)sprintf(t + *n, "a\t%u\t%s\n", artist[i].songs, artist[i].name);
    return t;
}
static int stats_save(void) {
    char p[400];
    size_t n;
    LOCK;
    char *t = stats_dirty ? stats_text(&n) : 0;
    stats_dirty = 0;
    UNLOCK;
    int ok = !t || put_file(user(p, sizeof p, "stats.txt"), t, n, 1);
    free(t);
    return ok;
}
static void stats_load(void) {
    char p[400], *at = 0, *t = get_file(user(p, sizeof p, "stats.txt"), 128 << 10, 0);
    for (char *s = t ? strtok_r(t, "\r\n", &at) : 0; s; s = strtok_r(0, "\r\n", &at)) {
        char *num = strchr(s, '\t'), *name = num ? strchr(num + 1, '\t') : 0;
        if (!name || !name[1]) continue;
        unsigned v = (unsigned)strtoul(num + 1, 0, 10);
        if (*s == 's') {
            unsigned *h = strlen(name + 1) < 32 ? heard_of(name + 1, 1) : 0;
            if (h) *h = v;
        } else if (*s == 'a' && nartist < ART_MAX) {
            copy(artist[nartist].name, sizeof artist->name, name + 1);
            artist[nartist++].songs = v;
        }
    }
    free(t);
}

/* ---- Fetching ------------------------------------------------------------------------------- */

/* The device's libcurl, linked as the Q2 has it: only what is used. */
void *curl_easy_init(void);
int curl_easy_setopt(void *, int, ...);
int curl_easy_perform(void *);
int curl_easy_getinfo(void *, int, ...);
int curl_global_init(long);

typedef struct {
    char *p;
    size_t n;
} body_t;
static size_t got(char *data, size_t size, size_t n, void *ctx) {
    body_t *b = ctx;
    if (b->n + size * n >= BODY_MAX) return 0; /* stops the transfer */
    memcpy(b->p + b->n, data, size * n);
    b->n += size * n;
    return size * n;
}
static int stop_fetch(void *u, long long a, long long b, long long c, long long d) { return quit; }

/* url's body, NUL-ended, to free; 0 when it didn't come. c: the calling thread's own handle, kept,
 * so its connection to SomaFM is too. */
static char *fetch(void **c, const char *url, long secs, size_t *len) {
    char ca[400];
    long code = 0;
    body_t b = { malloc(BODY_MAX + 1), 0 };
    if (!*c) *c = curl_easy_init();
    if (!*c || !b.p) return free(b.p), (char *)0;
    snprintf(ca, sizeof ca, "%s/cacert.pem", app_dir());
    curl_easy_setopt(*c, 10002, url);       /* URL */
    curl_easy_setopt(*c, 99, 1L);           /* NOSIGNAL */
    curl_easy_setopt(*c, 78, 6L);           /* CONNECTTIMEOUT */
    curl_easy_setopt(*c, 13, secs);         /* TIMEOUT */
    curl_easy_setopt(*c, 52, 1L);           /* FOLLOWLOCATION */
    curl_easy_setopt(*c, 68, 5L);           /* MAXREDIRS */
    curl_easy_setopt(*c, 10018, AGENT);     /* USERAGENT */
    curl_easy_setopt(*c, 20011, got);       /* WRITEFUNCTION */
    curl_easy_setopt(*c, 10001, &b);        /* WRITEDATA */
    curl_easy_setopt(*c, 20219, stop_fetch); /* XFERINFOFUNCTION */
    curl_easy_setopt(*c, 43, 0L);           /* NOPROGRESS off, for it */
    if (!access(ca, R_OK)) curl_easy_setopt(*c, 10065, ca); /* CAINFO */
    curl_easy_setopt(*c, 64, 1L);           /* SSL_VERIFYPEER */
    curl_easy_setopt(*c, 81, 2L);           /* SSL_VERIFYHOST */
    if (!curl_easy_perform(*c)) curl_easy_getinfo(*c, 0x200002, &code); /* RESPONSE_CODE */
    if (code != 200 || !b.n) return free(b.p), (char *)0;
    b.p[b.n] = 0;
    if (len) *len = b.n;
    return b.p;
}
static const char *api(void) { return env("SOMA_API", "https://api.somafm.com"); }

/* ---- JSON: just enough, over a NUL-ended text ------------------------------------------------ */

static const char *js_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    return p;
}
static int hexv(char c) {
    return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
}
static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; ++i) {
        int h = hexv(p[i]);
        if (h < 0) return -1;
        v = v << 4 | h;
    }
    return v;
}
static int utf8(char *o, unsigned c) {
    if (c < 0x80) return o[0] = (char)c, 1;
    if (c < 0x800) return o[0] = (char)(0xc0 | c >> 6), o[1] = (char)(0x80 | (c & 63)), 2;
    if (c < 0x10000)
        return o[0] = (char)(0xe0 | c >> 12), o[1] = (char)(0x80 | (c >> 6 & 63)),
               o[2] = (char)(0x80 | (c & 63)), 3;
    return o[0] = (char)(0xf0 | c >> 18), o[1] = (char)(0x80 | (c >> 12 & 63)),
           o[2] = (char)(0x80 | (c >> 6 & 63)), o[3] = (char)(0x80 | (c & 63)), 4;
}
/* The string at p into out (n bytes, cut on a character; out may be 0): past it, or 0. Control
 * characters, which a row's fields can't show, become spaces. */
static const char *js_str(const char *p, char *out, size_t n) {
    size_t k = 0;
    int full = 0;
    if (*p++ != '"') return 0;
    while (*p && *p != '"') {
        char u[4];
        int len = 1;
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            c = (unsigned char)*p;
            if (!c) return 0;
            ++p;
            if (c == 'u') {
                int v = hex4(p);
                if (v < 0) return 0;
                p += 4;
                if (v >= 0xd800 && v < 0xdc00 && p[0] == '\\' && p[1] == 'u') {
                    int w = hex4(p + 2);
                    if (w >= 0xdc00 && w < 0xe000) v = 0x10000 + ((v - 0xd800) << 10) + w - 0xdc00, p += 6;
                }
                if (v >= 0xd800 && v < 0xe000) v = '?';
                len = utf8(u, v < 32 ? ' ' : (unsigned)v);
            } else
                u[0] = strchr("nrtbf", c) ? ' ' : (char)c;
        } else if (c >= 0xc0) { /* a whole character or none */
            len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
            u[0] = (char)c;
            for (int i = 1; i < len; ++i) {
                if (((unsigned char)*p & 0xc0) != 0x80) {
                    len = 1, u[0] = '?';
                    break;
                }
                u[i] = *p++;
            }
        } else
            u[0] = c < 32 ? ' ' : c >= 0x80 ? '?' : (char)c;
        if (out && !full && k + (size_t)len < n)
            memcpy(out + k, u, (size_t)len), k += (size_t)len;
        else
            full = 1;
    }
    if (out) out[k] = 0;
    return *p ? p + 1 : 0;
}
static const char *js_skip(const char *p) {
    int depth = 0;
    do {
        p = js_ws(p);
        if (!*p) return 0;
        if (*p == '"') {
            if (!(p = js_str(p, 0, 0))) return 0;
        } else if (*p == '{' || *p == '[')
            ++depth, ++p;
        else if (*p == '}' || *p == ']')
            --depth, ++p;
        else if (*p == ',' || *p == ':')
            ++p;
        else
            while (*p && !strchr(",]} \t\r\n", *p)) ++p;
    } while (depth > 0);
    return depth ? 0 : p;
}
/* An object's next member: past its ':', its name in key; 0 at the end (*p past the '}') or when
 * it is no object (*p 0). *p starts at the '{'. */
static const char *js_member(const char **p, char *key, size_t n) {
    const char *s = js_ws(*p);
    if (*s == '{' || *s == ',') s = js_ws(s + 1);
    if (*s == '}') return *p = s + 1, (const char *)0;
    if (!(s = js_str(s, key, n)) || *(s = js_ws(s)) != ':') return *p = 0, (const char *)0;
    return js_ws(s + 1);
}
/* A string or a bare number as text */
static const char *js_text(const char *p, char *out, size_t n) {
    if (*p == '"') return js_str(p, out, n);
    const char *e = js_skip(p);
    out[0] = 0;
    if (e && *p != '{' && *p != '[' && strncmp(p, "null", 4)) snprintf(out, n, "%.*s", (int)(e - p), p);
    return e;
}
/* s's HTML entities as the characters they are: SomaFM's texts hold a few */
static void entities(char *s) {
    static const char *const e[][2] = { { "&amp;", "&" }, { "&quot;", "\"" }, { "&#39;", "'" },
                                        { "&#039;", "'" }, { "&lt;", "<" }, { "&gt;", ">" } };
    for (; (s = strchr(s, '&')); ++s)
        for (unsigned i = 0; i < sizeof e / sizeof *e; ++i) {
            size_t k = strlen(e[i][0]);
            if (strncmp(s, e[i][0], k)) continue;
            *s = *e[i][1];
            memmove(s + 1, s + k, strlen(s + k) + 1);
            break;
        }
}

/* An id goes into file names and addresses */
static int id_ok(const char *id) {
    if (!*id) return 0;
    for (; *id; ++id)
        if (!isalnum((unsigned char)*id) && *id != '-' && *id != '_') return 0;
    return 1;
}
static const char *parse_playlists(const char *p, ch_t *c) {
    if (*p != '[') return js_skip(p);
    for (p = js_ws(p + 1); p && *p && *p != ']';) {
        pl_t l = { 0 };
        char k[24], fmt[16] = "", q[16] = "";
        if (*p != '{') return 0;
        for (const char *v; (v = js_member(&p, k, sizeof k));) {
            p = !strcmp(k, "url")       ? js_text(v, l.url, sizeof l.url)
                : !strcmp(k, "format")  ? js_text(v, fmt, sizeof fmt)
                : !strcmp(k, "quality") ? js_text(v, q, sizeof q)
                                        : js_skip(v);
            if (!p) return 0;
        }
        if (!p) return 0;
        l.aac = !strcmp(fmt, "aac"), l.he = !strcmp(fmt, "aacp"), l.mp3 = !strcmp(fmt, "mp3");
        l.low = !strcmp(q, "low");
        if (c->npl < PL_MAX && !strncmp(l.url, "http", 4) && (l.aac || l.he || l.mp3)) c->pl[c->npl++] = l;
        p = js_ws(p);
        if (*p == ',') p = js_ws(p + 1);
    }
    return p && *p ? p + 1 : 0;
}
/* channels.json's stations into out: how many, 0 when it isn't one. */
static int parse_channels(const char *p, ch_t *out) {
    char k[24], num[16], small[200];
    int n = 0;
    const char *v;
    while ((v = js_member(&p, k, sizeof k)) && strcmp(k, "channels"))
        if (!(p = js_skip(v))) return 0;
    if (!v || *v != '[') return 0;
    for (p = js_ws(v + 1); p && *p == '{' && n < CH_MAX;) {
        ch_t *c = out + n;
        memset(c, 0, sizeof *c);
        small[0] = 0;
        while ((v = js_member(&p, k, sizeof k))) {
#define F(name, field) !strcmp(k, name) ? js_text(v, field, sizeof field)
            num[0] = 0;
            p = F("id", c->id)
                : F("title", c->title)
                : F("description", c->desc)
                : F("genre", c->genre)
                : F("dj", c->dj)
                : F("lastPlaying", c->song)
                : F("largeimage", c->image)
                : F("image", small)
                : F("listeners", num)
                : !strcmp(k, "playlists") ? parse_playlists(v, c)
                                          : js_skip(v);
            if (!p) return 0;
            if (num[0]) c->listeners = atoi(num);
        }
        if (!p) return 0;
        if (!c->image[0]) strcpy(c->image, small);
        entities(c->title), entities(c->desc), entities(c->song), entities(c->dj);
        if (id_ok(c->id) && c->title[0]) ++n;
        p = js_ws(p);
        if (*p == ',') p = js_ws(p + 1);
    }
    return n;
}

/* ---- The worker: the station list, and the pictures ------------------------------------------- */

static int find(const char *id) {
    for (int i = 0; i < nch; ++i)
        if (!strcmp(ch[i].id, id)) return i;
    return -1;
}
static int take_channels(const char *text, long long at) {
    ch_t *n = calloc(CH_MAX, sizeof *n);
    int k = n ? parse_channels(text, n) : 0;
    LOCK;
    if (k) {
        for (int i = 0; i < k; ++i) {
            int o = find(n[i].id);
            if (o >= 0 && !strcmp(n[i].image, ch[o].image)) n[i].shown = ch[o].shown;
        }
        memcpy(ch, n, (size_t)k * sizeof *n);
        nch = k, ch_at = at;
    }
    UNLOCK;
    free(n);
    return k;
}

/* In a child, before it runs another program: it ends with this one, even one that crashed. */
static void child_set(void) {
    signal(SIGPIPE, SIG_DFL);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
}

/* argv run, its output nowhere: whether it ended well inside ms. */
static int run(char *const *argv, int ms) {
    int pid = fork(), st = 0;
    if (!pid) {
        int nul = open("/dev/null", O_RDWR);
        dup2(nul, 0), dup2(nul, 1), dup2(nul, 2);
        child_set();
        execv(argv[0], argv);
        _exit(127);
    }
    if (pid < 0) return 0;
    for (long long end = now_ms() + ms; waitpid(pid, &st, WNOHANG) != pid; nap(20))
        if (now_ms() > end || quit) return kill(pid, SIGKILL), waitpid(pid, &st, 0), 0;
    return WIFEXITED(st) && !WEXITSTATUS(st);
}
static const char *ffmpeg(void) { return env("SOMA_FFMPEG", "/usr/bin/ffmpeg"); }

static const char SIZES[] = "lcn"; /* a list's 128 px, Cover Flow's 160, Now Playing's 240 */
/* c's picture of a size: the card's (a picture's address changes with it) or /tmp's */
static void art_card(char *o, size_t n, const ch_t *c, char size) {
    snprintf(o, n, "%s/userdata/art/%s-%08x-%c.jpg", app_dir(), c->id, fnv(FNV, c->image), size);
}
static void art_tmp(char *o, size_t n, const char *id, char size) {
    snprintf(o, n, T ".art/%s-%c.jpg", id, size);
}
/* c's pictures from the card into /tmp */
static int art_show(const ch_t *c) {
    char from[400], to[120];
    int ok = 1;
    for (const char *s = SIZES; *s && ok; ++s) {
        size_t n = 0;
        art_card(from, sizeof from, c, *s), art_tmp(to, sizeof to, c->id, *s);
        char *b = get_file(from, 256 << 10, &n);
        ok = b && n && put_file(to, b, n, 0);
        free(b);
    }
    return ok;
}
static int art_make(void **curl, const ch_t *c) {
    char to[400], sized[3][64], in[] = T ".art/in", vf[3][96];
    size_t n = 0;
    char *b = c->image[0] ? fetch(curl, c->image, 15, &n) : 0;
    int ok = b && put_file(in, b, n, 0);
    free(b);
    if (!ok) return 0;
    static const int px[] = { 128, 160, 240 };
    char *a[48];
    int k = 0;
    a[k++] = (char *)ffmpeg(), a[k++] = "-nostdin", a[k++] = "-y", a[k++] = "-i", a[k++] = in;
    for (int i = 0; i < 3; ++i) {
        snprintf(sized[i], sizeof *sized, T ".art/out-%c.jpg", SIZES[i]);
        snprintf(vf[i], sizeof *vf, "scale=%d:%d:force_original_aspect_ratio=decrease", px[i], px[i]);
        a[k++] = "-frames:v", a[k++] = "1", a[k++] = "-vf", a[k++] = vf[i], a[k++] = "-pix_fmt";
        a[k++] = "yuvj420p", a[k++] = "-q:v", a[k++] = "3", a[k++] = sized[i];
    }
    a[k] = 0;
    ok = run(a, 15000);
    unlink(in);
    for (int i = 0; i < 3; ++i) {
        b = ok ? get_file(sized[i], 256 << 10, &n) : 0;
        art_card(to, sizeof to, c, SIZES[i]);
        ok = b && n && put_file(to, b, n, 1);
        free(b);
        unlink(sized[i]);
    }
    return ok;
}

static void *worker(void *u) {
    static long long art_tried[CH_MAX];
    static char art_id[CH_MAX][32];
    void *curl = 0;
    long long next = 0;
    char p[400];
    (void)u;
    while (!quit) {
        long long now = now_ms();
        LOCK;
        long long age = ch_at ? now - ch_at : 1LL << 40;
        int due = now >= next && (age > STALE_S * 1000 || (now - onnow_asked < 8000 && age > ONNOW_S * 1000)) &&
                  (now - asked < 60000);
        UNLOCK;
        if (due && online()) {
            char url[200];
            size_t n = 0;
            snprintf(url, sizeof url, "%s/channels.json", api());
            char *b = fetch(&curl, url, 12, &n);
            int ok = b && take_channels(b, now_ms());
            LOCK;
            ch_failed = !ok;
            UNLOCK;
            if (ok && age > STALE_S * 1000) put_file(user(p, sizeof p, "channels.json"), b, n, 1);
            free(b);
            next = now_ms() + (ok ? 0 : 5000);
        }
        /* one station's pictures at a time, so the list never waits long */
        ch_t one;
        int at = -1;
        LOCK;
        for (int i = 0; i < nch && at < 0; ++i) {
            if (ch[i].shown) continue;
            if (!strcmp(art_id[i], ch[i].id) && art_tried[i] && now - art_tried[i] < 600000) continue;
            at = i, one = ch[i];
        }
        UNLOCK;
        if (at >= 0) {
            int ok = art_show(&one);
            if (!ok && online()) ok = art_make(&curl, &one) && art_show(&one);
            copy(art_id[at], 32, one.id), art_tried[at] = now_ms();
            LOCK;
            int i = find(one.id);
            if (ok && i >= 0 && !strcmp(ch[i].image, one.image)) ch[i].shown = 1;
            UNLOCK;
        } else
            nap(300);
    }
    return 0;
}

/* ---- Lists of stations ------------------------------------------------------------------------ */

static const char *no_the(const char *s) { return strncasecmp(s, "The ", 4) ? s : s + 4; }
static int by;
static int order(const void *a, const void *b) {
    const ch_t *x = ch + *(const int *)a, *y = ch + *(const int *)b;
    if (by == 1 && x->listeners != y->listeners) return x->listeners < y->listeners ? 1 : -1;
    if (by == 2) {
        unsigned *p = heard_of(x->id, 0), *q = heard_of(y->id, 0), h = p ? *p : 0, k = q ? *q : 0;
        if (h != k) return h < k ? 1 : -1;
    }
    return strcasecmp(no_the(x->title), no_the(y->title));
}
/* Whether c has genre g among its genres, "ambient|electronic" */
static int in_genre(const ch_t *c, const char *g) {
    size_t n = strlen(g);
    for (const char *s = c->genre; *s;) {
        size_t k = strcspn(s, "|");
        if (k == n && !strncasecmp(s, g, n)) return 1;
        s += k + (s[k] != 0);
    }
    return 0;
}
/* list, "op" or "op arg", as indexes into ch: how many. Under mu. */
static int stations(const char *list, int *out) {
    char op[16] = "";
    int n = 0, used = 0;
    sscanf(list, "%15s%n", op, &used);
    const char *arg = list[used] ? list + used + 1 : "";
    int fav = !strncmp(op, "fav", 3), hide = !strcmp(op, "hide");
    if (fav) { /* in the order they were added, unless a sort was chosen */
        for (int i = 0; i < favs.n; ++i) {
            int k = find(favs.id[i]);
            if (k >= 0) out[n++] = k;
        }
    } else
        for (int i = 0; i < nch; ++i) {
            if (!strcmp(op, "search")) {
                if (!strcasestr(ch[i].title, arg) && !strcasestr(ch[i].desc, arg) &&
                    !strcasestr(ch[i].genre, arg))
                    continue;
            } else if (!hide && ids_find(&hidden, ch[i].id) >= 0)
                continue;
            if (!strcmp(op, "genre") && !in_genre(ch + i, arg)) continue;
            out[n++] = i;
        }
    by = hide ? 0 : set.sort;
    if (!fav || by) qsort(out, (size_t)n, sizeof *out, order);
    return n;
}

/* ---- Playing (the main thread) ------------------------------------------------------------------ */

static struct {
    int ff, sink, err;  /* the children's pids, and ffmpeg's report */
    int tries, tick;    /* starts since the last sound; ticks of it counted */
    int fail, cover;
    long long began, moved, retry, sink_due, sung, saved, lines_at; /* ms */
    long long pos;       /* ffmpeg's position, as last reported */
    char id[32], name[96], desc[240], song[200], codec[16], rate[12], dev[24], line[700];
    int len, sound, counted;
} me = { .err = -1 };

static void state_write(int state) {
    char t[1500], title[200] = "", who[200] = "", album[96] = "", *dash;
    static char was[1500];
    if (state != IDLE) {
        if (me.fail)
            copy(title, sizeof title, me.name),
                copy(who, sizeof who, online() ? "Can't play this station" : "No Wi-Fi");
        else if (me.song[0]) {
            copy(title, sizeof title, me.song);
            if ((dash = strstr(title, " - "))) {
                *dash = 0;
                copy(who, sizeof who, title);
                memmove(title, dash + 3, strlen(dash + 3) + 1);
            }
            copy(album, sizeof album, me.name);
        } else
            copy(title, sizeof title, me.name),
                copy(who, sizeof who, state == PLAYING && !me.sound ? "Connecting…" : me.desc);
    }
    int n = snprintf(t, sizeof t, "state=%s\n", state == PLAYING ? "playing" : state == PAUSED ? "paused" : "none");
    if (state == PLAYING) n += snprintf(t + n, sizeof t - (size_t)n, "wifi_hold=1\n");
    if (state != IDLE)
        n += snprintf(t + n, sizeof t - (size_t)n,
                      "track=%s\ntitle=%s\nartist=%s\nalbum=%s\nduration=0\nposition=0\nat=%lld\ncover=%d\n"
                      "codec=%s\nbitrate=%s\n",
                      me.id, title, who, album, me.began, me.cover, me.codec, me.rate);
    n += snprintf(t + n, sizeof t - (size_t)n,
                  "addr=somafm.com/support\nnote=Scan to support SomaFM\nqrsize=%d\nqr=%s\n", QR_SIZE, QR_HEX);
    if (n >= (int)sizeof t || !strcmp(t, was)) return;
    if (put_file(T ".state", t, (size_t)n, 0)) strcpy(was, t);
}

/* A child gone inside ms, else killed. */
static void reap(int *pid, int ms) {
    if (*pid <= 0) return;
    for (long long end = now_ms() + ms; waitpid(*pid, 0, WNOHANG) == 0; nap(10))
        if (now_ms() >= end) {
            kill(*pid, SIGKILL);
            waitpid(*pid, 0, 0);
            break;
        }
    *pid = 0;
}
static void silence(void) {
    if (me.ff > 0) kill(me.ff, SIGKILL);
    if (me.sink > 0) {
        struct sockaddr_un to = { AF_UNIX, "" };
        strcpy(to.sun_path, env("SOMA_SINKSOCK", SINK_SOCK));
        int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sendto(s, "q", 1, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
        close(s);
    }
    reap(&me.ff, 0);
    reap(&me.sink, 700); /* Q2 Pod waits 1.5 s for the output */
    if (me.err >= 0) close(me.err);
    me.err = -1, me.sink_due = 0;
}

/* The stream to play of c: its address in SomaFM's list. Normal: 128k AAC, else MP3, else what
 * there is. The data saver: the smallest. */
static const char *stream_of(const ch_t *c, int saver) {
    int best = -1, score = -1;
    for (int i = 0; i < c->npl; ++i) {
        const pl_t *l = c->pl + i;
        int s = saver ? (l->low ? 8 : 0) + (l->he ? 4 : l->aac ? 2 : 1) : (l->low ? 0 : 8) + (l->aac ? 4 : l->mp3 ? 2 : 1);
        if (s > score) score = s, best = i;
    }
    return best < 0 ? "" : c->pl[best].url;
}

/* This program again as --stream: it reads the station's list of servers, then becomes ffmpeg. The
 * main thread never waits for the network. */
static int sink_pipe = -1;
static void out_read(char *dev, size_t dn, char *vol, size_t vn) {
    char *t = get_file(env("SOMA_OUT", T ".out"), 100, 0), d[64], v[16];
    snprintf(dev, dn, "plughw:0,0"), snprintf(vol, vn, "h20"); /* quiet, until Q2 Pod says */
    if (t && sscanf(t, "%63s %15s", d, v) == 2) copy(dev, dn, d), copy(vol, vn, v);
    free(t);
}
static void sink_start(void) {
    char vol[8];
    out_read(me.dev, sizeof me.dev, vol, sizeof vol);
    char *a[] = { (char *)env("SOMA_SINK", "/usr/bin/q2video"), "-s", me.dev, vol, 0 };
    if (!(me.sink = fork())) {
        int nul = open("/dev/null", O_RDWR);
        dup2(sink_pipe, 0), dup2(nul, 1), dup2(nul, 2);
        child_set();
        execv(a[0], a);
        _exit(127);
    }
    close(sink_pipe);
    sink_pipe = -1, me.sink_due = 0;
}
static void stream_start(int fresh) {
    int pcm[2], err[2];
    char url[160] = "", try[12];
    silence();
    if (sink_pipe >= 0) close(sink_pipe), sink_pipe = -1;
    LOCK;
    int i = find(me.id);
    if (i >= 0) copy(url, sizeof url, stream_of(ch + i, set.saver));
    UNLOCK;
    me.sound = me.len = 0, me.pos = -1;
    me.codec[0] = me.rate[0] = 0;
    me.began = me.moved = now_ms(), me.retry = 0;
    snprintf(try, sizeof try, "%d", me.tries);
    if (pipe2(pcm, O_CLOEXEC)) return;
    if (pipe2(err, O_CLOEXEC)) return (void)(close(pcm[0]), close(pcm[1]));
    char *a[] = { "q2-somafm", "--stream", me.id, url, try, 0 };
    if (!(me.ff = fork())) {
        int nul = open("/dev/null", O_RDWR);
        dup2(nul, 0), dup2(pcm[1], 1), dup2(err[1], 2);
        child_set();
        execv(env("SOMA_SELF", "/proc/self/exe"), a);
        _exit(127);
    }
    close(pcm[1]), close(err[1]);
    fcntl(err[0], F_SETFL, O_NONBLOCK);
    me.err = err[0], sink_pipe = pcm[0];
    /* Q2 Pod sees the status file, then takes the output from what had it: a sink started before
     * would find it busy, or the DAC off */
    if (fresh)
        me.sink_due = now_ms() + 1000;
    else
        sink_start();
}
static int stream_child(char **a) {
    char url[300], *t = 0, *hit[16];
    void *c = 0;
    int n = 0, try = atoi(a[4]);
    snprintf(url, sizeof url, "http://ice1.somafm.com/%s-128-mp3", a[2]);
    if (a[3][0] && (t = fetch(&c, a[3], 8, 0)))
        for (char *at = 0, *s = strtok_r(t, "\r\n", &at); s && n < 16; s = strtok_r(0, "\r\n", &at))
            if (!strncasecmp(s, "File", 4) && (s = strchr(s, '=')) && !strncmp(s + 1, "http", 4)) hit[n++] = s + 1;
    if (n) copy(url, sizeof url, hit[try % n]);
    const char *f[] = { ffmpeg(), "-nostdin", "-hide_banner", "-nostats", "-progress", "pipe:2", "-loglevel",
                        "verbose", "-user_agent", AGENT, "-icy", "1", "-reconnect", "1", "-reconnect_streamed",
                        "1", "-rw_timeout", "15000000", "-i", url, "-vn", "-ac", "2", "-ar", "44100", "-f",
                        "s16le", "pipe:1", 0 };
    execv(f[0], (char *const *)f);
    return 127;
}

/* KEY's value in a line of ffmpeg's report, after its ':', or 0 */
static char *value(char *line, const char *key) {
    char *s = strstr(line, key);
    if (!s) return 0;
    for (s += strlen(key); *s == ' '; ++s) {}
    if (*s != ':') return 0;
    for (++s; *s == ' '; ++s) {}
    for (size_t n = strlen(s); n && (unsigned char)s[n - 1] <= ' ';) s[--n] = 0;
    return s;
}
static void song_new(const char *s) {
    char t[200];
    copy(t, sizeof t, s);
    for (char *c = t; *c; ++c)
        if ((unsigned char)*c < 32) *c = ' ';
    if (!strcmp(t, me.song)) return;
    strcpy(me.song, t);
    me.sung = 0, me.counted = 0;
}
static void report(char *l) {
    char *v;
    if (!strncmp(l, "out_time_ms=", 12)) {
        long long at = atoll(l + 12), now = now_ms();
        if (at <= me.pos || at <= 0) return;
        long long d = me.sound ? now - me.moved : 0;
        if (d > 2000) d = 2000;
        if (!me.sound && me.sink > 0) me.sound = 1, me.began = now;
        me.pos = at, me.moved = now;
        if (at > 5000000) me.tries = 0;
        me.lines_at += d, me.sung += d;
        LOCK;
        if (me.lines_at >= 1000) {
            unsigned *h = heard_of(me.id, 1);
            if (h) *h += (unsigned)(me.lines_at / 1000);
            me.lines_at %= 1000, stats_dirty = 1;
        }
        char *dash = strstr(me.song, " - ");
        if (!me.counted && me.sung >= SONG_S * 1000 && dash) {
            char who[96];
            *dash = 0;
            copy(who, sizeof who, me.song);
            *dash = ' ';
            if (who[0]) artist_heard(who);
            me.counted = 1;
        }
        UNLOCK;
    } else if ((v = value(l, "StreamTitle")))
        song_new(v);
    else if ((v = value(l, "icy-br")))
        snprintf(me.rate, sizeof me.rate, "%d", atoi(v));
    else if (!me.codec[0] && strstr(l, "Stream #0") && (v = value(l, "Audio"))) {
        size_t n = strcspn(v, " ,");
        for (size_t i = 0; i < n && i < sizeof me.codec - 1; ++i)
            me.codec[i] = (char)toupper((unsigned char)v[i]), me.codec[i + 1] = 0;
    }
}

static void play(const char *id, const char *list, int fresh) {
    char from[120];
    LOCK;
    int i = find(id);
    if (i >= 0) {
        copy(me.id, sizeof me.id, id), copy(me.name, sizeof me.name, ch[i].title);
        copy(me.desc, sizeof me.desc, ch[i].desc);
        copy(pl.id, sizeof pl.id, id), copy(pl.list, sizeof pl.list, list);
        copy(set.last, sizeof set.last, id), copy(set.list, sizeof set.list, list);
        pl.state = PLAYING;
    }
    UNLOCK;
    if (i < 0) return;
    me.song[0] = 0, me.tries = me.fail = me.counted = 0, me.sung = 0, me.sound = 0, me.began = now_ms();
    art_tmp(from, sizeof from, id, 'n');
    size_t n = 0;
    char *b = get_file(from, 256 << 10, &n);
    if (!b || !put_file(T ".state.jpg", b, n, 0)) put_file(T ".state.jpg", "x", 1, 0); /* no picture: the placeholder, but a file watch() sees read */
    me.tick = b != 0; /* else the picture is taken when it comes */
    free(b);
    ++me.cover;
    state_write(PLAYING);
    stream_start(fresh);
    LOCK;
    set_save();
    UNLOCK;
}
static void pause_now(int fail) {
    silence();
    if (sink_pipe >= 0) close(sink_pipe), sink_pipe = -1;
    me.fail = fail, me.sound = 0;
    LOCK;
    pl.state = PAUSED;
    UNLOCK;
    state_write(PAUSED);
    stats_save();
}
static void resume(void) {
    me.fail = me.tries = me.sound = 0, me.song[0] = 0, me.began = now_ms();
    LOCK;
    pl.state = PLAYING;
    UNLOCK;
    state_write(PLAYING);
    stream_start(1);
}
/* The station d places on in the list the one playing was chosen from, round its ends */
static void step(int d) {
    int l[CH_MAX], at = -1, fresh;
    char id[32] = "", list[64];
    LOCK;
    copy(list, sizeof list, pl.list);
    int n = stations(list, l);
    for (int i = 0; i < n; ++i)
        if (!strcmp(ch[l[i]].id, pl.id)) at = i;
    if (n) copy(id, sizeof id, ch[l[at < 0 ? 0 : (at + d + n) % n]].id);
    fresh = pl.state != PLAYING;
    UNLOCK;
    if (id[0]) play(id, list, fresh);
}

static void key(char c) {
    LOCK;
    int s = pl.state;
    UNLOCK;
    if (s == IDLE) return;
    if ((c == 'p' && s == PLAYING) || c == 's') {
        if (s == PLAYING) pause_now(0);
    } else if (c == 'p' || c == 'P') {
        if (s == PAUSED) resume();
    } else if (c == 'n')
        step(1);
    else if (c == 'b')
        step(-1);
}

/* What plays, looked after: every pass of main's loop. */
static void tend(void) {
    char b[512];
    long long now = now_ms();
    ssize_t r = 0;
    if (me.err >= 0)
        while ((r = read(me.err, b, sizeof b)) > 0)
            for (ssize_t i = 0; i < r; ++i) {
                if (b[i] != '\n' && b[i] != '\r') {
                    if (me.len < (int)sizeof me.line - 1) me.line[me.len++] = b[i];
                    continue;
                }
                me.line[me.len] = 0, me.len = 0;
                report(me.line);
            }
    now = now_ms();
    if (me.sink_due && now >= me.sink_due) sink_start(), me.moved = now;
    if (!me.tick) { /* its picture has come since */
        char from[120];
        size_t n = 0;
        art_tmp(from, sizeof from, me.id, 'n');
        char *t = get_file(from, 256 << 10, &n);
        if (t && put_file(T ".state.jpg", t, n, 0)) me.tick = 1, ++me.cover;
        free(t);
    }
    if (!me.retry) {
        int gone = me.ff > 0 && waitpid(me.ff, 0, WNOHANG) == me.ff;
        if (gone) me.ff = 0;
        if (me.sink > 0 && waitpid(me.sink, 0, WNOHANG) == me.sink) me.sink = 0, gone = 1;
        char dev[24], vol[8];
        out_read(dev, sizeof dev, vol, sizeof vol);
        if (!gone && me.sink > 0 && strcmp(dev, me.dev)) { /* another output: Bluetooth, USB */
            stream_start(0);
        } else if (gone || (!me.sink_due && now - me.moved > SILENT_MS)) {
            silence();
            if (++me.tries >= TRIES) return pause_now(1);
            me.retry = now + 1000 * (me.tries > 4 ? 4 : me.tries);
            me.sound = 0;
        }
    } else if (now >= me.retry)
        stream_start(0);
    if (now - me.saved > 300000) me.saved = now, stats_save();
    state_write(PLAYING);
}

/* ---- Left or not (the main thread) --------------------------------------------------------------
 * Q2 Pod doesn't tell an app that its page has closed, so this works it out, while the screen is on
 * (q2app player=1: /tmp/q2-player says screen=). In front, a list is asked again every 2 s (each
 * replies "refresh"); Now Playing reads the picture again when cover= changes, which a silent page is
 * probed with; the QR code page reads the status file every second beside Q2 Pod's two reads. None of
 * them for LEFT_MS: the user has left, and the music stops. Search's keyboard and a menu over the
 * page look the same, so the next request without a new opening of the page (T.open) plays on. */
static struct {
    long long at, looked, probed, opens[8]; /* the last sign; opens: of the status file */
    long long quiet, tick; /* ms with the screen on since the last sign, up to tick */
    long long left;        /* when the user left, or 0 */
    int fd, np, lit, woke, was, o;
    char open[24];
} fr = { .fd = -1, .lit = 1 };
static struct { long long at; int busy, live, np; } req_; /* under mu: Q2 Pod's requests */

static void opened(char *o, size_t n) {
    char *t = get_file(T ".open", 64, 0);
    copy(o, n, t ? t : "");
    free(t);
}
static int screen(void) { /* 1 on, 0 off, -1 not known */
    char *t = get_file(env("SOMA_PLAYER", "/tmp/q2-player"), 256 << 10, 0), *s = t ? strstr(t, "\nscreen=") : 0;
    int on = !s ? -1 : !strncmp(s + 8, "on", 2);
    free(t);
    return on;
}
static void sign(long long now) { fr.at = now, fr.quiet = 0, fr.woke = 0; }
static void watch_files(long long now) {
    char b[4096] __attribute__((aligned(8)));
    ssize_t n;
    while (fr.fd >= 0 && (n = read(fr.fd, b, sizeof b)) > 0)
        for (char *p = b; p < b + n;) {
            struct inotify_event *e = (void *)p;
            p += sizeof *e + e->len;
            if (!e->len) continue;
            if (!strcmp(e->name, "q2-somafm.state.jpg"))
                fr.np = 1, sign(now);
            else if (!strcmp(e->name, "q2-somafm.state")) {
                if (fr.opens[fr.o] && now - fr.opens[fr.o] < 3000) sign(now); /* 8 more since: the QR page */
                fr.opens[fr.o] = now, fr.o = (fr.o + 1) % 8;
            }
        }
}
/* 1 once the app should end. */
static int watch(void) {
    long long now = now_ms(), at;
    int state, live, busy, np;
    char o[24];
    watch_files(now);
    LOCK;
    state = pl.state, at = req_.at, live = req_.live, busy = req_.busy, np = req_.np, req_.np = 0;
    UNLOCK;
    if (np) fr.np = 1, fr.probed = now; /* opening */
    if (busy || np || at > fr.at) {
        if (!busy && !np) fr.np = 0; /* a list is in front */
        sign(now);
    }
    if (fr.left) {
        if (!fr.quiet && fr.at > fr.left) {
            opened(o, sizeof o);
            if (state == IDLE && !strcmp(o, fr.open)) { /* it was only covered */
                if (fr.was == PLAYING) resume();
                if (fr.was == PAUSED) pause_now(0);
            }
            fr.left = 0, fr.tick = now;
            return 0;
        }
        return now - fr.left > GONE_MS;
    }
    if (now - fr.looked >= 1000) {
        int lit = screen();
        fr.looked = now;
        if (lit == 1 && !fr.lit) fr.woke = 1, fr.quiet = 0;
        fr.lit = lit;
    }
    if (fr.lit == 1) fr.quiet += now - fr.tick;
    fr.tick = now;
    if (fr.lit != 1 || fr.fd < 0) return 0;
    if (state != IDLE && fr.quiet > PROBE_MS && now - fr.probed > (fr.np ? PROBE_NP_MS : PROBE_MS)) {
        ++me.cover, fr.probed = now;
        state_write(state);
    } else if (fr.np && fr.quiet > PROBE_NP_MS + PROBE_MS)
        fr.np = 0, fr.quiet = 0; /* it didn't answer */
    if (fr.np || fr.quiet <= (!live ? LEFT_BLIND_MS : fr.woke ? LEFT_WAKE_MS : LEFT_MS)) return 0;
    fr.left = now, fr.was = state;
    opened(fr.open, sizeof fr.open);
    if (state != IDLE) {
        pause_now(0);
        LOCK;
        pl.state = IDLE;
        UNLOCK;
        state_write(IDLE);
    }
    return 0;
}

/* ---- Replies --------------------------------------------------------------------------------------- */

typedef struct {
    char rows[REPLY_MAX];
    int n, count;
    char status[16], msg[128], cursor[24];
} rep_t;

/* s escaped into o (room bytes), cut at max bytes on a character; its length, -1 without room */
static int esc(char *o, int room, const char *s, int max) {
    int k = 0, n = (int)strlen(s);
    if (n > max)
        for (n = max; n && ((unsigned char)s[n] & 0xc0) == 0x80;) --n;
    for (int i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (k + 4 >= room) return -1;
        if (c == '%' || c == '\t' || c == '\n' || c == '\r')
            k += sprintf(o + k, "%%%02X", c);
        else
            o[k++] = (char)c;
    }
    return k;
}
static int row(rep_t *r, const char *kind, const char *uri, const char *title, const char *sub,
               const char *ctx, const char *position) {
    const char *f[] = { kind, uri, title, sub, ctx, position };
    char text[2048];
    int k = 0;
    for (int i = 0; i < 6; ++i) {
        int n = esc(text + k, (int)sizeof text - k - 2, f[i], i == 2 || i == 3 ? 255 : 400);
        if (n < 0) return 1;
        k += n;
        text[k++] = i < 5 ? '\t' : '\n';
    }
    if (r->count == ROWS || r->n + k > REPLY_MAX - 512) return 0;
    memcpy(r->rows + r->n, text, (size_t)k);
    r->n += k, r->count++;
    return 1;
}
static void say(rep_t *r, const char *m) { copy(r->msg, sizeof r->msg, m); }
static void fail(rep_t *r, const char *m) { strcpy(r->status, "error"), say(r, m); }
static void info(rep_t *r, const char *t, const char *s) { row(r, "info", "", t, s, "", ""); }

/* A row's cover: Q2 Pod looks for it under a hash of the row's uri and context. Its file is a link
 * to the station's one picture. 1 when it is there. */
static int cover(const char *uri, const char *ctx, const ch_t *c, char size) {
    char from[120], to[120];
    if (!c->shown) return 0;
    art_tmp(from, sizeof from, c->id, size);
    snprintf(to, sizeof to, T ".art/%08x.jpg", fnv(fnv(fnv(FNV, uri), "\t"), ctx));
    return !link(from, to) || errno == EEXIST;
}
static int wait_channels(rep_t *r) {
    for (long long end = now_ms() + 13000; now_ms() < end && !quit; nap(50)) {
        LOCK;
        int n = nch, bad = ch_failed;
        UNLOCK;
        if (n) return 1;
        if (bad || !online()) break;
    }
    return fail(r, online() ? "Can't reach SomaFM" : "No Wi-Fi"), 0;
}

/* list's stations as rows. flow: as Cover Flow. */
static void page_stations(rep_t *r, const char *list, const char *cursor, int flow) {
    int l[CH_MAX], missing = 0, now = !strncmp(list, "now", 3), hide = !strcmp(list, "hide"),
                   songs = !strcmp(list, "songpick");
    if (!wait_channels(r)) return;
    int sw = has_cap("switch"), pages = has_cap("pages"), art = has_cap("art");
    if (flow) /* the covers open once: wait a little for the pictures still to come */
        for (long long end = now_ms() + 9000; now_ms() < end && !quit; nap(100)) {
            LOCK;
            int n = stations(list, l), k = 0;
            for (int i = 0; i < n; ++i) k += !ch[l[i]].shown;
            UNLOCK;
            if (!k) break;
        }
    LOCK;
    int n = stations(list, l), i = atoi(cursor), first = -1;
    if (i < 0) i = 0;
    for (; i < n; ++i) {
        const ch_t *c = ch + l[i];
        char ctx[120], sub[300], title[200];
        int fav = ids_find(&favs, c->id) >= 0;
        snprintf(ctx, sizeof ctx, "%s %s", c->id, list);
        copy(title, sizeof title, c->title);
        snprintf(sub, sizeof sub, "%s%s", fav && !(!flow && !strncmp(list, "fav", 3)) ? "Favourite · " : "", c->desc);
        if (now) { /* the song, then who plays it and where */
            const char *dash = strstr(c->song, " - ");
            if (dash)
                copy(title, sizeof title, dash + 3),
                    snprintf(sub, sizeof sub, "%.*s · %s", (int)(dash - c->song), c->song, c->title);
            else if (c->song[0])
                copy(title, sizeof title, c->song), copy(sub, sizeof sub, c->title);
        }
        if (!strcmp(c->id, pl.id) && first < 0) first = i;
        int ok;
        if (hide) {
            int on = ids_find(&hidden, c->id) < 0;
            ok = row(r, sw ? "switch" : "action", "hidden", c->title, sw ? (on ? "on" : "off") : on ? "Shown" : "Hidden",
                     c->id, "");
        } else if (songs) {
            if ((ok = row(r, "list", "songs", c->title, "", c->id, ""))) missing += art && !cover("songs", c->id, c, 'l');
        } else if ((ok = row(r, "action", "play", title, sub, ctx, "fav")))
            missing += art && !cover("play", ctx, c, flow ? 'c' : 'l');
        if (!ok) break;
    }
    UNLOCK;
    if (!n)
        return !strncmp(list, "fav", 3) ? info(r, "No favourites", "Hold Play/Pause on a station to add it")
                                        : info(r, "No stations", "");
    if (i < n) snprintf(r->cursor, sizeof r->cursor, "%d", i);
    if (flow && has_cap("covers")) {
        if (has_cap("coverat") && first > 0)
            snprintf(r->msg, sizeof r->msg, "covers %d", first);
        else
            say(r, "covers");
    } else if (i < n || atoi(cursor)) {
        if (i < n && pages) say(r, "pages");
    } else if (now || (missing && !hide))
        say(r, "refresh");
}

static void toggle(rep_t *r, const char *op, const char *title, int on) {
    if (has_cap("switch"))
        row(r, "switch", op, title, on ? "on" : "off", "", "");
    else
        row(r, "action", op, title, on ? "On" : "Off", "", "");
}

static void page_menu(rep_t *r) {
    char title[96] = "", ctx[120];
    LOCK;
    int state = pl.state, i = find(set.last), flow = set.favflow && has_cap("covers");
    if (i >= 0) copy(title, sizeof title, ch[i].title);
    snprintf(ctx, sizeof ctx, "%s %s", set.last, set.list);
    UNLOCK;
    row(r, "search", "", "Search", "", "", "");
    if (state != IDLE)
        row(r, "nowplaying", "", "Now Playing", title, "", "");
    else if (title[0])
        row(r, "action", "play", "Last Played", title, ctx, "fav");
    row(r, "list", flow ? "favflow" : "favs", "Favourites", "", "", "");
    row(r, "list", "all", "All Stations", "", "", "");
    row(r, "list", "now", "On Now", "", "", "");
    if (has_cap("covers")) row(r, "list", "flow", "Cover Flow", "", "", "");
    row(r, "action", "surprise", "Surprise Me", "", "", "");
    row(r, "list", "genres", "By Genre", "", "", "");
    row(r, "list", "songs", "Recent Songs", "", "", "");
    row(r, "list", "stats", "Listening Stats", "", "", "");
    row(r, "list", "settings", "Settings", "", "", "");
    row(r, "remote", "", "Support SomaFM", "", "", "");
    row(r, "action", "stop", "Exit SomaFM", "", "", ""); /* Q2 Pod's own op: it closes the page at the reply */
}

static int genre_cmp(const void *a, const void *b) { return strcasecmp(a, b); }
static void page_genres(rep_t *r) {
    static char g[CH_MAX * 3][32];
    int n = 0;
    if (!wait_channels(r)) return;
    LOCK;
    for (int i = 0; i < nch; ++i) {
        if (ids_find(&hidden, ch[i].id) >= 0) continue;
        for (const char *s = ch[i].genre; *s;) {
            size_t k = strcspn(s, "|");
            int dup = !k || k >= 32 || n == CH_MAX * 3;
            for (int j = 0; j < n && !dup; ++j) dup = strlen(g[j]) == k && !strncasecmp(g[j], s, k);
            if (!dup) memcpy(g[n], s, k), g[n++][k] = 0;
            s += k + (s[k] != 0);
        }
    }
    qsort(g, (size_t)n, sizeof *g, genre_cmp);
    for (int i = 0; i < n; ++i) {
        char t[32], sub[32];
        int k = 0;
        for (int j = 0; j < nch; ++j) k += ids_find(&hidden, ch[j].id) < 0 && in_genre(ch + j, g[i]);
        strcpy(t, g[i]);
        for (char *c = t; *c; ++c)
            if (c == t || c[-1] == ' ' || c[-1] == '/' || c[-1] == '-') *c = (char)toupper((unsigned char)*c);
        snprintf(sub, sizeof sub, "%d station%s", k, k == 1 ? "" : "s");
        row(r, "list", "genre", t, sub, g[i], "");
    }
    UNLOCK;
    if (!n) info(r, "No genres", "");
}

/* What a station played lately, from SomaFM: "songs" and maybe a station, else the one playing or
 * played last. */
static void page_songs(rep_t *r, const char *arg) {
    static void *curl;
    static char *body, bid[32];
    static long long at;
    char id[32], name[96] = "", url[240], key_[24], k[24];
    if (!wait_channels(r)) return;
    LOCK;
    copy(id, sizeof id, *arg ? arg : pl.id[0] ? pl.id : set.last);
    int i = find(id);
    if (i >= 0) copy(name, sizeof name, ch[i].title);
    UNLOCK;
    if (i < 0) return page_stations(r, "songpick", "", 0);
    if (!body || strcmp(bid, id) || now_ms() - at > 20000) {
        free(body);
        snprintf(url, sizeof url, "%s/songs/%s.json", api(), id);
        body = fetch(&curl, url, 10, 0);
        copy(bid, sizeof bid, id), at = now_ms();
    }
    if (!body) return fail(r, online() ? "Can't reach SomaFM" : "No Wi-Fi");
    row(r, "list", "about", name, "About this station", id, "");
    const char *p = body, *v;
    int n = 0;
    while ((v = js_member(&p, key_, sizeof key_)) && strcmp(key_, "songs"))
        if (!(p = js_skip(v))) break;
    if (v && *v == '[')
        for (p = js_ws(v + 1); p && *p == '{' && n < 30;) {
            char title[200] = "", who[200] = "", date[24] = "", sub[260];
            while ((v = js_member(&p, k, sizeof k))) {
                p = !strcmp(k, "title")    ? js_text(v, title, sizeof title)
                    : !strcmp(k, "artist") ? js_text(v, who, sizeof who)
                    : !strcmp(k, "date")   ? js_text(v, date, sizeof date)
                                           : js_skip(v);
                if (!p) break;
            }
            if (!p) break;
            entities(title), entities(who);
            long long ago = (long long)time(0) - atoll(date);
            int len = snprintf(sub, sizeof sub, "%s", who);
            /* the Q2's clock may not be set: no time rather than a wrong one */
            if (!n)
                snprintf(sub + len, sizeof sub - (size_t)len, " · Now");
            else if (ago > 0 && ago < 86400)
                snprintf(sub + len, sizeof sub - (size_t)len, ago < 3600 ? " · %lld min ago" : " · %lld h ago",
                         ago < 3600 ? (ago + 59) / 60 : ago / 3600);
            if (title[0]) info(r, title, sub), ++n;
            p = js_ws(p);
            if (*p == ',') p = js_ws(p + 1);
        }
    if (!n) info(r, "No songs", "");
    if (!*arg) row(r, "list", "songpick", "Another Station", "", "", "");
    say(r, "refresh");
}
static void page_about(rep_t *r, const char *id) {
    char t[64];
    LOCK;
    int i = find(id);
    if (i >= 0) {
        const ch_t *c = ch + i;
        char g[96];
        info(r, c->title, c->desc);
        copy(g, sizeof g, c->genre);
        for (char *s = g; *s; ++s)
            if (*s == '|') *s = ',';
        if (g[0]) info(r, "Genre", g);
        if (c->dj[0]) info(r, "DJ", c->dj);
        snprintf(t, sizeof t, "%d", c->listeners);
        if (c->listeners) info(r, "Listeners", t);
    }
    UNLOCK;
    if (i < 0) info(r, "Station not found", "");
}

static void span(char *o, size_t n, unsigned s) {
    if (s < 60)
        snprintf(o, n, "Under a minute");
    else if (s < 3600)
        snprintf(o, n, "%u min", s / 60);
    else
        snprintf(o, n, "%u h %u min", s / 3600, s / 60 % 60);
}
static void page_stats(rep_t *r) {
    char t[64], pm[12];
    int bar = has_cap("progress"), used[10], nu = 0;
    unsigned total = 0, songs = 0;
    LOCK;
    for (int i = 0; i < nheard; ++i) total += heard[i].secs;
    for (int i = 0; i < nartist; ++i) songs += artist[i].songs;
    if (!total) {
        info(r, "Nothing yet", "Play a station to start counting");
    } else {
        span(t, sizeof t, total);
        info(r, "Time Listened", t);
        snprintf(t, sizeof t, "%u", songs);
        info(r, "Songs Heard", t);
        info(r, "Top Stations", "");
        for (; nu < 10; ++nu) { /* the ten most heard, by picking the largest left */
            int b = -1;
            for (int i = 0; i < nheard; ++i) {
                int seen = !heard[i].secs;
                for (int j = 0; j < nu; ++j) seen |= used[j] == i;
                if (!seen && (b < 0 || heard[i].secs > heard[b].secs)) b = i;
            }
            if (b < 0) break;
            used[nu] = b;
            int c = find(heard[b].id);
            span(t, sizeof t, heard[b].secs);
            snprintf(pm, sizeof pm, "%u", (unsigned)(heard[b].secs * 1000ULL / total));
            row(r, bar ? "progress" : "info", "", c >= 0 ? ch[c].title : heard[b].id, t, "", bar ? pm : "");
        }
        if (nartist) info(r, "Top Artists", "");
        for (nu = 0; nu < 10; ++nu) {
            int b = -1;
            for (int i = 0; i < nartist; ++i) {
                int seen = 0;
                for (int j = 0; j < nu; ++j) seen |= used[j] == i;
                if (!seen && (b < 0 || artist[i].songs > artist[b].songs)) b = i;
            }
            if (b < 0) break;
            used[nu] = b;
            snprintf(t, sizeof t, "%u song%s", artist[b].songs, artist[b].songs == 1 ? "" : "s");
            info(r, artist[b].name, t);
        }
        row(r, "list", "clear", "Clear Stats", "", "", "");
    }
    UNLOCK;
}

static const char *const SORTS[] = { "A to Z", "Most Listeners", "Most Played" };
static void page_settings(rep_t *r) {
    char t[32];
    LOCK;
    int saver = set.saver, ff = set.favflow, s = set.sort, h = hidden.n;
    UNLOCK;
    toggle(r, "saver", "Data Saver", saver);
    row(r, "list", "sort", "Sort Stations", SORTS[s], "", "");
    snprintf(t, sizeof t, "%d hidden", h);
    row(r, "list", "hide", "Show or Hide Stations", h ? t : "All shown", "", "");
    if (has_cap("covers")) toggle(r, "favcovers", "Favourites as Covers", ff);
}
static void page_sort(rep_t *r) {
    LOCK;
    int s = set.sort;
    UNLOCK;
    for (int i = 0; i < 3; ++i) {
        char c[4];
        snprintf(c, sizeof c, "%d", i);
        row(r, "action", "sortby", SORTS[i], i == s ? "Selected" : "", c, "");
    }
}

/* ---- Actions ----------------------------------------------------------------------------------------- */

static void ask_play(rep_t *r, const char *id, const char *list) {
    if (!has_cap("source")) return say(r, "Update Q2 Pod to play stations");
    LOCK;
    int i = find(id);
    if (i >= 0) copy(pl.wid, sizeof pl.wid, id), copy(pl.wlist, sizeof pl.wlist, list), pl.want = 1;
    UNLOCK;
    if (i < 0) return say(r, "Station not found");
    if (!online()) say(r, "No Wi-Fi");
    if (write(wake[1], "x", 1) != 1) return;
    /* main has written the status file, so Now Playing opens on the station */
    for (int k = 0, w = 1; w && k < 100; ++k) {
        nap(10);
        LOCK;
        w = pl.want;
        UNLOCK;
    }
    if (has_cap("nowplaying")) say(r, "nowplaying");
}
static void act_play(rep_t *r, const char *ctx) {
    char id[32];
    size_t n = strcspn(ctx, " ");
    if (!n || n >= sizeof id) return say(r, "Can't play that");
    memcpy(id, ctx, n), id[n] = 0;
    ask_play(r, id, ctx[n] && ctx[n + 1] ? ctx + n + 1 : "all");
}
static void act_surprise(rep_t *r) {
    int l[CH_MAX], n, k = 0;
    unsigned rnd = (unsigned)now_ms();
    char id[32] = "";
    if (!wait_channels(r)) return (void)strcpy(r->status, "ok");
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &rnd, sizeof rnd) < 0) rnd ^= 0x5bd1e995u;
        close(fd);
    }
    LOCK;
    n = stations("all", l);
    for (int i = 0; i < n; ++i) /* never the one already on */
        if (strcmp(ch[l[i]].id, pl.id[0] ? pl.id : set.last)) l[k++] = l[i];
    if (k || n) copy(id, sizeof id, ch[l[k ? rnd % (unsigned)k : 0]].id);
    UNLOCK;
    if (!id[0]) return say(r, "No stations");
    ask_play(r, id, "all");
}
static void act_fav(rep_t *r, const char *ctx) {
    char id[32];
    size_t n = strcspn(ctx, " ");
    if (!n || n >= sizeof id) return;
    memcpy(id, ctx, n), id[n] = 0;
    LOCK;
    int on = ids_flip(&favs, id, "favourites.txt");
    UNLOCK;
    say(r, on < 0 ? "Could not save Favourites" : on ? "Added to Favourites" : "Removed from Favourites");
}
static void act_set(rep_t *r, int *field, int v) {
    int restart = 0;
    LOCK;
    int was = *field;
    *field = v;
    if (!set_save())
        *field = was, say(r, "Could not save");
    else if (field == &set.saver && pl.state == PLAYING)
        restart = pl.restart = 1;
    UNLOCK;
    if (restart && write(wake[1], "x", 1) != 1) say(r, "Applies to the next station");
}

static void handle(char **a, int n, rep_t *r) {
    const char *op = n > 1 ? a[1] : "", *x = n > 2 ? a[2] : "", *y = n > 3 ? a[3] : "";
    char list[64];
    strcpy(r->status, "ok");
    long long now = now_ms();
    LOCK;
    asked = now;
    if (!strcmp(op, "now")) onnow_asked = now;
    UNLOCK;
#define IS(s) !strcmp(op, s)
    if (IS("menu"))
        page_menu(r);
    else if (IS("all") || IS("now") || IS("favs") || IS("hide") || IS("songpick"))
        page_stations(r, op, x, 0);
    else if (IS("flow") || IS("favflow"))
        page_stations(r, op, x, 1);
    else if (IS("genre") || IS("search")) {
        snprintf(list, sizeof list, "%s %s", op, x);
        page_stations(r, list, y, 0);
    } else if (IS("genres"))
        page_genres(r);
    else if (IS("songs"))
        page_songs(r, x);
    else if (IS("about"))
        page_about(r, x);
    else if (IS("stats"))
        page_stats(r);
    else if (IS("clear")) {
        row(r, "action", "clearnow", "Clear Listening Stats", "This can't be undone", "", "");
    } else if (IS("settings"))
        page_settings(r);
    else if (IS("sort"))
        page_sort(r);
    else if (IS("play"))
        act_play(r, x);
    else if (IS("fav"))
        act_fav(r, x);
    else if (IS("surprise"))
        act_surprise(r);
    else if (IS("saver"))
        act_set(r, &set.saver, !set.saver);
    else if (IS("favcovers"))
        act_set(r, &set.favflow, !set.favflow);
    else if (IS("sortby") && *x >= '0' && *x <= '2')
        act_set(r, &set.sort, *x - '0');
    else if (IS("hidden") && *x) {
        LOCK;
        int k = ids_flip(&hidden, x, "hidden.txt");
        UNLOCK;
        if (k < 0) say(r, "Could not save");
    } else if (IS("clearnow")) {
        LOCK;
        nheard = nartist = 0, stats_dirty = 1;
        UNLOCK;
        say(r, stats_save() ? "Stats cleared" : "Could not save");
    } else if (!IS("stop")) /* serve_one ends the app after the reply */
        strcpy(r->status, "unsupported");
    static const char *const acts[] = { "play", "fav", "surprise", "saver", "favcovers", "sortby", "hidden", "clearnow", "stop" };
    int act = 0;
    for (size_t i = 0; i < sizeof acts / sizeof *acts; ++i) act |= IS(acts[i]);
    /* every list is asked again while it is in front (watch) */
    if (!act && !strcmp(r->status, "ok") && !r->msg[0]) say(r, "refresh");
    LOCK;
    if (!act) req_.live = !strcmp(r->msg, "refresh");
    if (!strcmp(r->msg, "nowplaying")) req_.np = 1;
    UNLOCK;
}

/* ---- The server ------------------------------------------------------------------------------------------ */

static int unescape(char *s) {
    char *o = s;
    for (; *s; ++o) {
        if (*s != '%') {
            *o = *s++;
            continue;
        }
        int hi = hexv(s[1]), lo = hi < 0 ? -1 : hexv(s[2]);
        if (lo < 0 || !(hi << 4 | lo)) return 0;
        *o = (char)(hi << 4 | lo), s += 3;
    }
    *o = 0;
    return 1;
}
static void serve_one(int fd) {
    static char req[REQ_MAX + 1];
    static rep_t r;
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int n = 0;
    for (int in; n < REQ_MAX && (in = (int)read(fd, req + n, (size_t)(REQ_MAX - n))) > 0;) n += in;
    req[n] = 0;
    struct pollfd p = { fd, 0, 0 }; /* given up on while it waited behind another */
    if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR))) return (void)close(fd);
    r.n = r.count = 0, r.status[0] = r.msg[0] = r.cursor[0] = 0;
    char *a[16], *s = n < REQ_MAX && !strncmp(req, "Q2SPOT/1\n", 9) ? req + 9 : 0;
    int k = 0;
    if (s) {
        s[strcspn(s, "\n")] = 0;
        while (s && k < 16) {
            char *tab = strchr(s, '\t');
            if (tab) *tab = 0;
            a[k++] = s, s = tab ? tab + 1 : 0;
        }
        for (int i = 0; i < k; ++i)
            if (!unescape(a[i])) k = 0;
    }
    LOCK;
    req_.busy = k >= 2;
    UNLOCK;
    if (k >= 2)
        handle(a, k, &r);
    else
        strcpy(r.status, "bad");
    char head[512], m[400];
    int mn = esc(m, sizeof m, r.msg, 120);
    m[mn < 0 ? 0 : mn] = 0;
    int h = snprintf(head, sizeof head, "Q2SPOT/1\n%.20s\t%s\t%s\t%s\n", k ? a[0] : "0", r.status, m, r.cursor);
    if (write(fd, head, (size_t)h) == h)
        for (int at = 0, w; at < r.n; at += w)
            if ((w = (int)write(fd, r.rows + at, (size_t)(r.n - at))) <= 0) break;
    close(fd);
    LOCK;
    if (req_.busy) req_.busy = 0, req_.at = now_ms();
    UNLOCK;
    if (k >= 2 && !strcmp(a[1], "stop")) quit = 1, k = (int)write(wake[1], "x", 1);
}
static int listener;
static void *pages(void *u) {
    (void)u;
    while (!quit) {
        struct pollfd p = { listener, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0) continue;
        int fd = accept(listener, 0, 0);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        serve_one(fd);
    }
    return 0;
}

static void on_term(int sig) {
    (void)sig;
    quit = 1;
}
static int bound(int type, const char *path) {
    struct sockaddr_un a = { AF_UNIX, "" };
    strcpy(a.sun_path, path);
    unlink(path);
    int s = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    return s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) ? -1 : s;
}
static void art_clear(void) {
    char p[400];
    DIR *d = opendir(T ".art");
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.') snprintf(p, sizeof p, T ".art/%s", e->d_name), unlink(p);
    if (d) closedir(d);
}

int main(int argc, char **argv) {
    char p[400], *t;
    pthread_t a, b;
    if (argc > 1 && !strcmp(argv[1], "--version")) return puts(VERSION) < 0;
    curl_global_init(3);
    if (argc == 5 && !strcmp(argv[1], "--stream")) return stream_child(argv);
    struct sigaction sa = { 0 };
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, 0), sigaction(SIGINT, &sa, 0);
    signal(SIGPIPE, SIG_IGN);
    mkdir(user(p, sizeof p, ""), 0777), mkdir(user(p, sizeof p, "art"), 0777);
    mkdir(T ".art", 0755);
    art_clear();
    set_load(), stats_load(), ids_load(&favs, "favourites.txt"), ids_load(&hidden, "hidden.txt");
    if ((t = get_file(user(p, sizeof p, "channels.json"), BODY_MAX, 0))) take_channels(t, 0);
    free(t);
    asked = now_ms(), onnow_asked = asked - 1000000, me.saved = asked;
    int keys = bound(SOCK_DGRAM, T ".sock");
    listener = bound(SOCK_STREAM, T ".browse.sock");
    if (keys < 0 || listener < 0 || listen(listener, 4) || pipe2(wake, O_CLOEXEC | O_NONBLOCK)) return 1;
    unlink(T ".state.jpg");
    state_write(IDLE);
    if (pthread_create(&a, 0, worker, 0) || pthread_create(&b, 0, pages, 0)) return 1;
    long long last = now_ms();
    fr.at = fr.tick = last;
    if ((fr.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) >= 0 && inotify_add_watch(fr.fd, "/tmp", IN_OPEN) < 0)
        close(fr.fd), fr.fd = -1;
    free(get_file(T ".state", 4096, 0));
    if (fr.fd >= 0 && (watch_files(last), !fr.opens[0])) /* it didn't see that: never a guess that the user left */
        close(fr.fd), fr.fd = -1;
    while (!quit) {
        struct pollfd f[] = { { keys, POLLIN, 0 }, { wake[0], POLLIN, 0 }, { me.err, POLLIN, 0 } };
        LOCK;
        int state = pl.state;
        UNLOCK;
        poll(f, me.err >= 0 ? 3 : 2, state == PLAYING ? 250 : 500);
        char c[16];
        ssize_t n;
        while (read(wake[0], c, sizeof c) > 0) {}
        LOCK;
        int want = pl.want, again = pl.restart;
        char id[32], list[64];
        strcpy(id, pl.wid), strcpy(list, pl.wlist);
        pl.restart = 0;
        UNLOCK;
        if (want) {
            /* the station already on goes on */
            if (state != PLAYING || strcmp(id, me.id)) play(id, list, state != PLAYING);
            LOCK;
            if (!strcmp(pl.id, id)) copy(pl.list, sizeof pl.list, list);
            pl.want = 0;
            UNLOCK;
        } else if (again && state == PLAYING)
            me.tries = 0, stream_start(0);
        while ((n = recv(keys, c, sizeof c, MSG_DONTWAIT)) > 0) key(c[0]);
        LOCK;
        state = pl.state;
        if (asked > last) last = asked;
        UNLOCK;
        if (state == PLAYING) tend(), last = now_ms();
        if (watch()) break;
        if (now_ms() - last > IDLE_S * 1000) break;
        if (me.err >= 0 && f[2].revents & POLLHUP) nap(100); /* ffmpeg ended: no spin till its retry */
    }
    quit = 1;
    silence();
    unlink(T ".state"), unlink(T ".state.jpg"), unlink(T ".sock"), unlink(T ".browse.sock");
    art_clear();
    rmdir(T ".art");
    stats_save();
    _exit(0); /* the other threads may be in a transfer */
}
