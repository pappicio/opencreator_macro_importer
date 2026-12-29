/* macro_importer.c: groups the Klipper macros in Fluidd and/or Mainsail.
 *
 *   macro-importer daemon                       regroup when Klipper restarts or macros.json changes
 *   macro-importer plan [macros.json]           show the groups, write nothing
 *   macro-importer import <macros.json> fluidd|mainsail   one-shot import
 *
 * The macros are the ones Klipper has loaded; macros.json only suggests their category.
 * Talks to Moonraker on 127.0.0.1:7125. One static binary, no Python.
 * Test/override environment: MI_PORT, MI_SOURCE, MI_UDS, MI_CONFIG_DIR, MI_BACKUP_DIR, MI_DATA_DIR, MI_TMP_DIR,
 * MI_FLUIDD_DIR, MI_MAINSAIL_DIR, MI_INTERVAL. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cjson/cJSON.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <malloc.h>
#include <regex.h>
#include <stdbool.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_S 8
#define MAX_BODY (8u << 20)

/* ---------------------------------------------------------------- configuration */
static int mr_port = 7125;
static char source_path[512] = "/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json";
static char config_dir[512] = "/usr/data/opencreator/klipper/config";
static char uds_path[256] = "/tmp/uds";   /* Klipper's socket */
static char backup_dir[512], data_dir[512];
static char tmp_dir[256] = "/tmp";
static char fluidd_dir[256] = "/usr/data/fluidd", mainsail_dir[256] = "/usr/data/mainsail";
static int interval_s = 10;
static char errbuf[512];

static int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int fail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errbuf, sizeof errbuf, fmt, ap);
    va_end(ap);
    return -1;
}

static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char *fmt, ...) {
    char ts[32] = "time-unavailable";
    time_t t = time(NULL);
    struct tm tm;
    if (localtime_r(&t, &tm)) strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    printf("%s [macro-importer] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

static void env_str(const char *name, char *dst, size_t n) {
    const char *v = getenv(name);
    if (v && *v) snprintf(dst, n, "%s", v);
}

/* ---------------------------------------------------------------- small helpers */
static int mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return (mkdir(tmp, 0755) != 0 && errno != EEXIST) ? -1 : 0;
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap + 1);
    while (b) {
        size_t r = fread(b + n, 1, cap - n, f);
        n += r;
        if (n < cap) break;
        cap *= 2;
        char *nb = realloc(b, cap + 1);
        if (!nb) { free(b); b = NULL; break; }
        b = nb;
    }
    fclose(f);
    if (!b) return NULL;
    b[n] = 0;
    if (len) *len = n;
    return b;
}

static bool file_exists(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
static bool dir_exists(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }

static void new_uuid(char out[37]) {
    unsigned char b[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(b, 1, 16, f) != 16) for (int i = 0; i < 16; i++) b[i] = (unsigned char)rand();
    if (f) fclose(f);
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* ---------------------------------------------------------------- HTTP to Moonraker */
typedef struct { char *d; size_t len, cap; } buf_t;
static int buf_add(buf_t *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->len + n + 1) nc *= 2;
        char *nd = realloc(b->d, nc);
        if (!nd) return -1;
        b->d = nd; b->cap = nc;
    }
    memcpy(b->d + b->len, s, n);
    b->len += n;
    b->d[b->len] = 0;
    return 0;
}

/* Decode a chunked body in place; returns the new length or -1. */
static long dechunk(char *s, size_t n) {
    size_t in = 0, out = 0;
    while (in < n) {
        char *end;
        unsigned long sz = strtoul(s + in, &end, 16);
        if (end == s + in) return -1;
        char *nl = memchr(end, '\n', n - (size_t)(end - s));
        if (!nl) return -1;
        in = (size_t)(nl - s) + 1;
        if (sz == 0) return (long)out;
        if (in + sz > n) return -1;
        memmove(s + out, s + in, sz);
        out += sz; in += sz;
        if (in < n && s[in] == '\r') in++;
        if (in < n && s[in] == '\n') in++;
    }
    return (long)out;
}

/* One request, Connection: close. Returns the HTTP status (or -1) and a malloc'd NUL-terminated body in *out. */
static int http(const char *method, const char *path, const char *body, char **out) {
    *out = NULL;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)mr_port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { TIMEOUT_S, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    buf_t rq = {0};
    char head[512];
    size_t bl = body ? strlen(body) : 0;
    int hn = snprintf(head, sizeof head, "%s %s HTTP/1.1\r\nHost: localhost:%d\r\nConnection: close\r\nAccept: application/json\r\n",
                      method, path, mr_port);
    if (body) hn += snprintf(head + hn, sizeof head - (size_t)hn, "Content-Type: application/json\r\nContent-Length: %zu\r\n", bl);
    hn += snprintf(head + hn, sizeof head - (size_t)hn, "\r\n");
    if (hn <= 0 || hn >= (int)sizeof head || buf_add(&rq, head, (size_t)hn) || (body && buf_add(&rq, body, bl))) {
        free(rq.d); close(fd); return -1;
    }
    size_t sent = 0;
    while (sent < rq.len) {
        ssize_t w = write(fd, rq.d + sent, rq.len - sent);
        if (w <= 0) { free(rq.d); close(fd); return -1; }
        sent += (size_t)w;
    }
    free(rq.d);
    buf_t all = {0};
    char tmp[8192];
    ssize_t r;
    while ((r = read(fd, tmp, sizeof tmp)) > 0) {
        if (all.len + (size_t)r > MAX_BODY || buf_add(&all, tmp, (size_t)r)) { r = -1; break; }
    }
    close(fd);
    if (r < 0 || !all.d) { free(all.d); return -1; }
    char *sep = strstr(all.d, "\r\n\r\n");
    if (all.len < 12 || strncmp(all.d, "HTTP/1.", 7) || !sep) { free(all.d); return -1; }
    int status = atoi(all.d + 9);
    *sep = 0;
    bool chunked = strcasestr(all.d, "transfer-encoding: chunked") != NULL;
    char *bd = sep + 4;
    size_t bn = all.len - (size_t)(bd - all.d);
    if (chunked) { long m = dechunk(bd, bn); if (m < 0) { free(all.d); return -1; } bn = (size_t)m; }
    memmove(all.d, bd, bn);
    all.d[bn] = 0;
    *out = all.d;
    return status;
}

/* GET <path> -> parsed JSON (caller deletes) or NULL when the request or status failed. */
static cJSON *http_json(const char *path) {
    char *body;
    int st = http("GET", path, NULL, &body);
    cJSON *j = (st >= 200 && st < 300 && body) ? cJSON_Parse(body) : NULL;
    free(body);
    return j;
}

/* Current macros value in *out (NULL when the key does not exist). -1 on any other failure, so that a
 * hiccup of Moonraker is never taken for an empty list. */
static int db_read(const char *ns, cJSON **out) {
    char path[256], *body;
    *out = NULL;
    snprintf(path, sizeof path, "/server/database/item?namespace=%s&key=macros", ns);
    int st = http("GET", path, NULL, &body);
    cJSON *r = (st == 200 && body) ? cJSON_Parse(body) : NULL;
    free(body);
    if (st == 404) return 0;
    cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "result"), "value");
    cJSON_Delete(r);
    if (!v) return fail("Moonraker database GET %s failed (HTTP %d)", ns, st);
    *out = v;
    return 0;
}

static int db_post(const char *ns, const char *key, cJSON *val) {
    cJSON *w = cJSON_CreateObject();
    cJSON_AddStringToObject(w, "namespace", ns);
    cJSON_AddStringToObject(w, "key", key);
    cJSON_AddItemReferenceToObject(w, "value", val);
    char *txt = cJSON_PrintUnformatted(w);
    cJSON_Delete(w);
    if (!txt) return fail("out of memory");
    char *resp;
    int st = http("POST", "/server/database/item", txt, &resp);
    free(txt); free(resp);
    if (st < 200 || st >= 300) return fail("Moonraker database POST %s/%s failed (HTTP %d)", ns, key, st);
    return 0;
}

/* startup | ready | error | shutdown, or "" when Moonraker / Klipper do not answer */
static void klippy_state(char *dst, size_t n) {
    cJSON *r = http_json("/printer/info");
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "result"), "state");
    snprintf(dst, n, "%s", cJSON_IsString(s) ? s->valuestring : "");
    cJSON_Delete(r);
}

/* ---------------------------------------------------------------- string lists */
typedef struct { char **v; int n, cap; } list_t;
static void list_add(list_t *l, const char *s) {
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 64;
        char **nv = realloc(l->v, (size_t)nc * sizeof *nv);
        if (!nv) return;
        l->v = nv; l->cap = nc;
    }
    char *d = strdup(s);
    if (d) l->v[l->n++] = d;
}
static bool list_has(const list_t *l, const char *s) {
    for (int i = 0; i < l->n; i++) if (!strcasecmp(l->v[i], s)) return true;
    return false;
}
static void list_free(list_t *l) { for (int i = 0; i < l->n; i++) free(l->v[i]); free(l->v); memset(l, 0, sizeof *l); }
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int loaded_macros(list_t *out) {
    cJSON *r = http_json("/printer/objects/list");
    const cJSON *objs = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "result"), "objects"), *o;
    if (!cJSON_IsArray(objs)) { cJSON_Delete(r); return fail("Could not read /printer/objects/list from Moonraker"); }
    cJSON_ArrayForEach(o, objs) if (cJSON_IsString(o) && !strncmp(o->valuestring, "gcode_macro ", 12)) list_add(out, o->valuestring + 12);
    cJSON_Delete(r);
    if (out->n) qsort(out->v, (size_t)out->n, sizeof *out->v, cmp_str);
    return 0;
}

/* ---------------------------------------------------------------- where each macro comes from */
typedef struct { list_t seen, name, file; } origin_t;

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    return s;
}

/* Follow the [include]s from printer.cfg like Klipper does and note the file that defines each macro. */
static void scan_configs(const char *path, origin_t *o) {
    char real[PATH_MAX];
    if (!realpath(path, real)) return;
    for (int i = 0; i < o->seen.n; i++) if (!strcmp(o->seen.v[i], real)) return;
    list_add(&o->seen, real);
    char *txt = read_file(path, NULL);
    if (!txt) return;
    const char *slash = strrchr(path, '/');
    int dirlen = slash ? (int)(slash - path) + 1 : 0;
    for (char *line = txt, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        line[strcspn(line, "#")] = 0;
        char *end = strrchr(line, ']');
        if (line[0] != '[' || !end) continue;
        *end = 0;
        char *head = trim(line + 1);
        if (!strncmp(head, "include ", 8)) {
            char pat[PATH_MAX];
            char *inc = trim(head + 8);
            int k = *inc == '/' ? snprintf(pat, sizeof pat, "%s", inc) : snprintf(pat, sizeof pat, "%.*s%s", dirlen, path, inc);
            glob_t g;
            if (k <= 0 || k >= (int)sizeof pat) continue;
            if (glob(pat, 0, NULL, &g) == 0) for (size_t i = 0; i < g.gl_pathc; i++) scan_configs(g.gl_pathv[i], o);
            globfree(&g);
        } else if (!strncmp(head, "gcode_macro ", 12)) {
            list_add(&o->name, trim(head + 12));
            list_add(&o->file, path);
        }
    }
    free(txt);
}

static bool one_of(const char *s, const char *const *set) {
    for (; *set; set++) if (!strcasecmp(s, *set)) return true;
    return false;
}

/* printer.power_loss.cfg -> Power Loss, _oc-plugins.cfg -> OC Plugins */
static void file_label(const char *name, char *dst, size_t n) {
    static const char *const ACRONYMS[] = { "OC", "MPC", "MIDI", "AFC", "ACE", "WLED", "KAMP", "LED", "PID", "VDS", NULL };
    static const char *const GENERIC[] = { "", "printer", "macro", "macros", "misc", NULL };
    char b[256];
    const char *base = strrchr(name, '/');
    snprintf(b, sizeof b, "%s", base ? base + 1 : name);
    size_t l = strlen(b);
    if (l >= 4 && !strcmp(b + l - 4, ".cfg")) b[l - 4] = 0;
    char *s = !strncmp(b, "printer.", 8) ? b + 8 : b, *save = NULL;
    size_t k = 0;
    dst[0] = 0;
    for (char *w = strtok_r(s, "-_. ", &save); w; w = strtok_r(NULL, "-_. ", &save)) {
        if (one_of(w, ACRONYMS)) for (char *p = w; *p; p++) *p = (char)toupper((unsigned char)*p);
        else *w = (char)toupper((unsigned char)*w);
        k += (size_t)snprintf(dst + k, n - k, "%s%s", k ? " " : "", w);
        if (k >= n) break;
    }
    if (one_of(dst, GENERIC)) snprintf(dst, n, "Misc");
}

/* .../plugins/oc-tunneled-wled.cfg -> WLED, the same on both machines. false: not a file of a plugin.
 * The folders: of oc-plugin, of the API Server, of the Mode Monitor, of the notifier. */
static bool plugin_label(const char *path, char *dst, size_t n) {
    static const char *const FOLDERS[] = { "plugins", "api-server", "mode-monitor", "notifier", NULL };
    static const char *const EMPTY[] = { "OC", "opencreator", "tunneled", NULL };
    char dir[256], word[64];
    const char *file = strrchr(path, '/'), *from = file;
    if (!file) return false;
    while (from > path && from[-1] != '/') from--;
    snprintf(dir, sizeof dir, "%.*s", (int)(file - from), from);
    int i = 0;
    while (FOLDERS[i] && strcmp(FOLDERS[i], dir)) i++;
    if (!FOLDERS[i]) return false;
    file_label(path, dst, n);
    for (char *sp; (sp = strchr(dst, ' ')) != NULL; ) {
        snprintf(word, sizeof word, "%.*s", (int)(sp - dst), dst);
        if (!one_of(word, EMPTY)) break;
        memmove(dst, sp + 1, strlen(sp + 1) + 1);
    }
    if (!strcmp(dst, "Plugins")) snprintf(dst, n, "OC Plugins");
    return true;
}

/* ---------------------------------------------------------------- the plan: one category per visible macro */
/* First match wins. "On / Off" goes first: C5_MISC_PURGE_LINE_ON is a switch, not a filament macro. */
static const struct { const char *category, *pattern; } RULES[] = {
    { "On / Off", "^C5_MISC_.*_(ON|OFF)$|NOTIFY_(ON|OFF)|PURGE_LINE_(ON|OFF)" },
    { "VDS Macros", "^C5_DRYER_" },
    { "AFC", "AFC" }, { "MIDI", "MIDI" }, { "NOZZLES", "NOZZLE" }, { "Motors", "MOTOR|VREF|STEPPER" },
    { "Calibrations", "CALIB|MESH|RESONANCE|SHAPER|VFA|SCREWS_TILT|BELTS_RESPONSES|VIBRATIONS_PROFILE|EXCITATE_AXIS|BABYSTEP|LEVEL_SAVE|CENTER_Z" },
    { "Filament", "FILAMENT|PURGE|TOOL_LOAD|TOOL_UNLOAD|LOAD_SELECTED|LOAD_T[0-9]" },
    { "Toolhead", "TOOL_SELECT|SELECT_TOOL|UNSELECT_TOOL|CHANGE_TOOL|TOOLCHANGE|^T[0-9]+$" },
    { "Timelapse", "TIMELAPSE|HYPERLAPSE|STREAM_DELAY" },
    { "Print", "PRINT|CANCEL_PRINT|START_PRINT|PAUSE|RESUME|SMART_PARK|SET_PAUSE|SET_PRINT_STATS" },
    { "System", "CREATOR5|SCREEN_|SPEGNI|TUNNELED|REBOOT|SHUTDOWN" },
};
#define NRULES (sizeof RULES / sizeof RULES[0])
#define GCODE_RE "^[GM][0-9]+(\\.[0-9]+)?$"        /* M106 & co: overridden commands, not buttons */
#define OLD_ORPHANS "Non categorizzate"            /* group written by the versions before 1.2 */
/* the switches between modes and screens: together in System on both machines, whichever plugin brings them */
#define SWITCH_RE "^(TUNNELED_MODE|SOC_MODE|SCREEN_(GRUMPY|HELIX|HAPPY))$"
#define REBUILD "2"      /* when the way of grouping changes: the automatic groups are made again, once */

typedef struct { char *name, *cat; const cJSON *entry; } item_t;   /* entry: the macros.json one, or NULL */
typedef struct { item_t *v; int n; list_t before; } plan_t;       /* before: groups that the versions before 1.3 could have made */

static const char *str_of(const cJSON *o, const char *key) {
    const cJSON *s = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(s) ? s->valuestring : "";
}
static void plan_add(plan_t *p, const char *name, const char *cat, const cJSON *entry) {
    p->v[p->n++] = (item_t){ strdup(name), strdup(cat), entry };
}
static void plan_free(plan_t *p) {
    for (int i = 0; i < p->n; i++) { free(p->v[i].name); free(p->v[i].cat); }
    free(p->v);
    list_free(&p->before);
    memset(p, 0, sizeof *p);
}

/* WLED_ON -> WLED; empty when the first word says nothing (C5_, OC_, SET_...) */
static void family(const char *name, char *dst, size_t n) {
    static const char *const NO_FAMILY[] = { "GET", "SET", "TEST", "LIST", "START", "STOP", "RUN", NULL };
    size_t k = strcspn(name, "_");
    dst[0] = 0;
    if (!name[k] || k < 3 || k >= n) return;
    for (size_t i = 0; i <= k; i++) dst[i] = i < k ? (char)toupper((unsigned char)name[i]) : 0;
    if (one_of(dst, NO_FAMILY)) dst[0] = 0;
}

static int make_plan(const cJSON *src, const list_t *loaded, plan_t *p) {
    regex_t re[NRULES], gcode, sw;
    for (size_t i = 0; i < NRULES; i++)
        if (regcomp(&re[i], RULES[i].pattern, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0) return fail("bad rule %s", RULES[i].category);
    if (regcomp(&gcode, GCODE_RE, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0 ||
        regcomp(&sw, SWITCH_RE, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0) return fail("bad rule");
    int nl = loaded->n;
    p->n = 0;
    p->v = calloc((size_t)nl + 1, sizeof *p->v);
    bool *done = calloc((size_t)nl + 1, sizeof *done);
    int *rest = calloc((size_t)nl + 1, sizeof *rest), nrest = 0;
    char (*fam)[64] = calloc((size_t)nl + 1, sizeof *fam);
    const char **from = calloc((size_t)nl + 1, sizeof *from);       /* the file of each one */
    origin_t *o = calloc(1, sizeof *o);
    if (!p->v || !done || !rest || !fam || !from || !o) {
        free(done); free(rest); free(fam); free(from); free(o);
        return fail("out of memory");
    }
    char top[600], label[256];
    snprintf(top, sizeof top, "%s/printer.cfg", config_dir);
    scan_configs(top, o);
    list_add(&p->before, "My Printer");      /* the sections of the plugins were written there */
    for (int i = 0; i < nl; i++) {
        from[i] = "";
        for (int j = 0; j < o->name.n && j < o->file.n; j++) if (!strcasecmp(o->name.v[j], loaded->v[i])) from[i] = o->file.v[j];
    }
    for (int i = 0; i < nl; i++)
        if (loaded->v[i][0] == '_' || regexec(&gcode, loaded->v[i], 0, NULL, 0) == 0) done[i] = true;
        else {
            char head[64];
            file_label(from[i], label, sizeof label);
            if (!list_has(&p->before, label)) list_add(&p->before, label);
            family(loaded->v[i], head, sizeof head);
            if (*head && !list_has(&p->before, head)) list_add(&p->before, head);
        }

    const cJSON *m, *c, *cats = cJSON_GetObjectItemCaseSensitive(src, "categories");
    cJSON_ArrayForEach(m, cJSON_GetObjectItemCaseSensitive(src, "stored")) {
        const char *id = str_of(m, "categoryId"), *cat = NULL;
        cJSON_ArrayForEach(c, cats)
            if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(c, "id")) && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(c, "name")) &&
                !strcmp(str_of(c, "id"), id)) cat = str_of(c, "name");
        if (!cat || !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(m, "categoryId"))) continue;
        for (int i = 0; i < nl; i++)
            if (!done[i] && !strcasecmp(loaded->v[i], str_of(m, "name"))) { plan_add(p, loaded->v[i], cat, m); done[i] = true; break; }
    }
    for (int i = 0; i < nl; i++) {
        size_t r = 0;
        if (done[i]) continue;
        if (regexec(&sw, loaded->v[i], 0, NULL, 0) == 0) { plan_add(p, loaded->v[i], "System", NULL); continue; }
        if (plugin_label(from[i], label, sizeof label)) { plan_add(p, loaded->v[i], label, NULL); continue; }
        while (r < NRULES && regexec(&re[r], loaded->v[i], 0, NULL, 0) != 0) r++;
        if (r < NRULES) plan_add(p, loaded->v[i], RULES[r].category, NULL);
        else { family(loaded->v[i], fam[nrest], sizeof fam[0]); rest[nrest++] = i; }
    }
    for (int k = 0; k < nrest; k++) {
        int same = 0;
        for (int j = 0; fam[k][0] && j < nrest; j++) same += !strcmp(fam[j], fam[k]);
        file_label(from[rest[k]], label, sizeof label);
        plan_add(p, loaded->v[rest[k]], same >= 3 ? fam[k] : label, NULL);
    }
    list_free(&o->seen); list_free(&o->name); list_free(&o->file); free(o);
    free(done); free(rest); free(fam); free(from);
    for (size_t i = 0; i < NRULES; i++) regfree(&re[i]);
    regfree(&gcode);
    regfree(&sw);
    return 0;
}

/* asked only for a rebuild */
static bool managed(const plan_t *p, const char *cat) {
    if (list_has(&p->before, cat)) return true;
    for (int i = 0; i < p->n; i++) if (!strcasecmp(p->v[i].cat, cat)) return true;
    for (size_t i = 0; i < NRULES; i++) if (!strcasecmp(RULES[i].category, cat)) return true;
    return false;
}

/* ---------------------------------------------------------------- merge into what the interface has now */
/* Only adds new macros and removes the ones Klipper no longer has. `known` are the macros placed by a previous
 * run: if one is missing now, the user removed it, so it stays out. force: refill the managed groups from scratch. */
typedef struct { const plan_t *plan; const list_t *loaded; const list_t *known; bool force, first; int added, removed; } job_t;
static const list_t NOBODY;

static void set_item(cJSON *o, const char *key, cJSON *v) {
    if (cJSON_HasObjectItem(o, key)) cJSON_ReplaceItemInObjectCaseSensitive(o, key, v);
    else cJSON_AddItemToObject(o, key, v);
}
static cJSON *need_array(cJSON *o, const char *key) {
    if (!cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(o, key))) set_item(o, key, cJSON_CreateArray());
    return cJSON_GetObjectItemCaseSensitive(o, key);
}

static void merge_mainsail(cJSON *cur, job_t *j) {
    if (!cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(cur, "macrogroups"))) set_item(cur, "macrogroups", cJSON_CreateObject());
    if (j->first || j->force || !cJSON_GetObjectItemCaseSensitive(cur, "mode")) set_item(cur, "mode", cJSON_CreateString("expert"));
    cJSON *groups = cJSON_GetObjectItemCaseSensitive(cur, "macrogroups"), *g, *m, *next, *nextm;
    bool any = false;
    cJSON_ArrayForEach(g, groups) if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(g, "macros")) > 0) any = true;
    if (!any) j->known = &NOBODY;
    for (g = groups->child; g; g = next) {
        next = g->next;
        cJSON *list = cJSON_GetObjectItemCaseSensitive(g, "macros");
        if (!strcmp(str_of(g, "name"), OLD_ORPHANS)) { cJSON_Delete(cJSON_DetachItemViaPointer(groups, g)); continue; }
        if (!cJSON_IsArray(list) || !list->child) continue;
        if (j->force && managed(j->plan, str_of(g, "name"))) { set_item(g, "macros", cJSON_CreateArray()); continue; }
        for (m = list->child; m; m = nextm) {
            nextm = m->next;
            if (!list_has(j->loaded, str_of(m, "name"))) { cJSON_Delete(cJSON_DetachItemViaPointer(list, m)); j->removed++; }
        }
        if (!list->child) cJSON_Delete(cJSON_DetachItemViaPointer(groups, g));
    }
    for (int i = 0; i < j->plan->n; i++) {
        const item_t *it = &j->plan->v[i];
        bool placed = false;
        cJSON *home = NULL;
        cJSON_ArrayForEach(g, groups) {
            cJSON_ArrayForEach(m, cJSON_GetObjectItemCaseSensitive(g, "macros")) if (!strcasecmp(str_of(m, "name"), it->name)) placed = true;
            if (!home && !strcasecmp(str_of(g, "name"), it->cat)) home = g;
        }
        if (placed || (!j->force && list_has(j->known, it->name))) continue;
        if (!home) {
            char id[37];
            new_uuid(id);
            home = cJSON_CreateObject();
            cJSON_AddStringToObject(home, "name", it->cat);
            cJSON_AddStringToObject(home, "color", "primary");
            cJSON_AddStringToObject(home, "colorCustom", "#fff");
            cJSON_AddBoolToObject(home, "showInStandby", 1);
            cJSON_AddBoolToObject(home, "showInPause", 1);
            cJSON_AddBoolToObject(home, "showInPrinting", 1);
            cJSON_AddItemToObject(groups, id, home);
        }
        cJSON *list = need_array(home, "macros"), *e = cJSON_CreateObject();
        int pos = 0;
        cJSON_ArrayForEach(m, list) {
            const cJSON *n = cJSON_GetObjectItemCaseSensitive(m, "pos");
            if (cJSON_IsNumber(n) && n->valueint > pos) pos = n->valueint;
        }
        cJSON_AddNumberToObject(e, "pos", pos + 1);
        cJSON_AddStringToObject(e, "name", it->name);
        cJSON_AddStringToObject(e, "color", "group");
        cJSON_AddBoolToObject(e, "showInStandby", 1);
        cJSON_AddBoolToObject(e, "showInPrinting", 1);
        cJSON_AddBoolToObject(e, "showInPause", 1);
        cJSON_AddItemToArray(list, e);
        j->added++;
    }
    if (j->force) for (g = groups->child; g; g = next) {
        next = g->next;
        if (managed(j->plan, str_of(g, "name")) && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(g, "macros")) == 0)
            cJSON_Delete(cJSON_DetachItemViaPointer(groups, g));
    }
}

static cJSON *cat_by(const cJSON *cats, const char *key, const char *val, bool nocase) {
    cJSON *c;
    cJSON_ArrayForEach(c, cats) if (nocase ? !strcasecmp(str_of(c, key), val) : !strcmp(str_of(c, key), val)) return c;
    return NULL;
}

static void merge_fluidd(cJSON *cur, job_t *j) {
    cJSON *stored = need_array(cur, "stored"), *cats = need_array(cur, "categories"), *exp = need_array(cur, "expanded"), *m, *c, *next;
    bool any = false;
    cJSON_ArrayForEach(m, stored) if (cat_by(cats, "id", str_of(m, "categoryId"), false)) any = true;
    if (!any) j->known = &NOBODY;
    list_t touched = {0};
    for (m = stored->child; m; m = next) {
        next = m->next;
        const char *cid = str_of(m, "categoryId");
        c = cat_by(cats, "id", cid, false);
        bool dead = !list_has(j->loaded, str_of(m, "name"));
        if (!dead && !(j->force && c && managed(j->plan, str_of(c, "name")))) continue;
        if (dead) j->removed++;
        list_add(&touched, cid);
        cJSON_Delete(cJSON_DetachItemViaPointer(stored, m));
    }
    for (int i = 0; i < j->plan->n; i++) {
        const item_t *it = &j->plan->v[i];
        cJSON *old = NULL;
        cJSON_ArrayForEach(m, stored) if (!old && !strcasecmp(str_of(m, "name"), it->name)) old = m;
        if (old && cat_by(cats, "id", str_of(old, "categoryId"), false)) continue;
        if (!j->force && list_has(j->known, it->name)) continue;
        c = cat_by(cats, "name", it->cat, true);
        if (!c) {
            char fresh[37];
            const char *cid = str_of(it->entry, "categoryId");
            if (!*cid || cat_by(cats, "id", cid, false)) { new_uuid(fresh); cid = fresh; }
            c = cJSON_CreateObject();
            cJSON_AddStringToObject(c, "id", cid);
            cJSON_AddStringToObject(c, "name", it->cat);
            cJSON_AddItemToArray(cats, c);
            cJSON_AddItemToArray(exp, cJSON_CreateNumber(cJSON_GetArraySize(cats)));
        }
        if (!old) {
            old = it->entry ? cJSON_Duplicate(it->entry, 1) : cJSON_CreateObject();
            if (!it->entry) {
                cJSON_AddStringToObject(old, "alias", "");
                cJSON_AddBoolToObject(old, "visible", 1);
                cJSON_AddBoolToObject(old, "disabledWhilePrinting", 1);
                cJSON_AddStringToObject(old, "color", "");
            }
            set_item(old, "name", cJSON_CreateString(it->name));
            cJSON_AddItemToArray(stored, old);
        }
        set_item(old, "categoryId", cJSON_CreateString(str_of(c, "id")));
        j->added++;
    }
    for (c = cats->child; c; c = next) {
        next = c->next;
        bool used = false, hit = false;
        for (int i = 0; i < touched.n; i++) if (!strcmp(touched.v[i], str_of(c, "id"))) hit = true;
        cJSON_ArrayForEach(m, stored) if (!strcmp(str_of(m, "categoryId"), str_of(c, "id"))) used = true;
        if (hit && !used) cJSON_Delete(cJSON_DetachItemViaPointer(cats, c));
    }
    list_free(&touched);
}

/* ---------------------------------------------------------------- import */
static cJSON *load_source(const char *path) {
    if (!path) return cJSON_Parse("{\"stored\":[],\"categories\":[]}");
    char *txt = read_file(path, NULL);
    if (!txt) { fail("cannot read %s", path); return NULL; }
    cJSON *src = cJSON_Parse(txt);
    free(txt);
    if (!cJSON_IsObject(src) || !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(src, "stored")) ||
        !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(src, "categories"))) {
        cJSON_Delete(src);
        fail("Invalid Fluidd macros.json structure");
        return NULL;
    }
    return src;
}

static void backup(const char *ns, const cJSON *val) {
    if (!val) return;
    if (mkdir_p(backup_dir) != 0) { fprintf(stderr, "backup: cannot create %s\n", backup_dir); return; }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char path[700];
    snprintf(path, sizeof path, "%s/macros_backup_%s_%lld%09ld.json", backup_dir, ns, (long long)ts.tv_sec, ts.tv_nsec);
    char *txt = cJSON_Print(val);
    FILE *f = txt ? fopen(path, "w") : NULL;
    if (f) { fputs(txt, f); fputc('\n', f); fclose(f); }
    else fprintf(stderr, "backup: cannot write %s\n", path);
    free(txt);
}

/* false when there is no previous run */
static bool read_known(const char *target, list_t *out) {
    char path[600], *save = NULL;
    snprintf(path, sizeof path, "%s/placed-%s.txt", data_dir, target);
    char *txt = read_file(path, NULL);
    if (!txt) return false;
    for (char *w = strtok_r(txt, " \r\n", &save); w; w = strtok_r(NULL, " \r\n", &save)) list_add(out, w);
    free(txt);
    return true;
}

static int write_known(const char *target, const plan_t *p) {
    char path[600], tmp[610];
    snprintf(path, sizeof path, "%s/placed-%s.txt", data_dir, target);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return fail("cannot write %s", tmp);
    for (int i = 0; i < p->n; i++) fprintf(f, "%s\n", p->v[i].name);
    if (fclose(f) != 0 || rename(tmp, path) != 0) return fail("cannot write %s", path);
    return 0;
}

/* The groups here are of a version that made them in another way */
static bool must_rebuild(const char *target) {
    char path[600];
    snprintf(path, sizeof path, "%s/rebuilt-%s.txt", data_dir, target);
    char *txt = read_file(path, NULL);
    bool same = txt && !strncmp(txt, REBUILD "\n", sizeof REBUILD);
    free(txt);
    return !same;
}
static void write_rebuilt(const char *target) {
    char path[600];
    snprintf(path, sizeof path, "%s/rebuilt-%s.txt", data_dir, target);
    FILE *f = fopen(path, "w");
    if (f) { fputs(REBUILD "\n", f); fclose(f); }
}

/* known == NULL: first run */
static int import_target(const char *target, const list_t *loaded, const plan_t *plan, const list_t *known, bool force) {
    cJSON *before;
    if (db_read(target, &before) != 0) return -1;
    job_t j = { .plan = plan, .loaded = loaded, .known = known ? known : &NOBODY, .force = force, .first = known == NULL };
    cJSON *after = cJSON_IsObject(before) ? cJSON_Duplicate(before, 1) : cJSON_CreateObject();
    if (!strcmp(target, "fluidd")) merge_fluidd(after, &j); else merge_mainsail(after, &j);
    int rc = 0;
    if (before && cJSON_Compare(before, after, 1)) log_line("%s: nothing to change", target);
    else {
        backup(target, before);
        rc = db_post(target, "macros", after);
        if (rc == 0) log_line("%s: %d macros added, %d removed%s", target, j.added, j.removed, force ? " (rebuilt)" : "");
    }
    cJSON_Delete(before);
    cJSON_Delete(after);
    return rc;
}

static void show_plan(const plan_t *p) {
    int groups = 0;
    for (int i = 0; i < p->n; i++) {
        int n = 0;
        bool first = true;
        for (int k = 0; k < p->n; k++) if (!strcmp(p->v[k].cat, p->v[i].cat)) { if (k < i) first = false; n++; }
        if (!first) continue;
        groups++;
        printf("%s (%d):", p->v[i].cat, n);
        for (int k = i; k < p->n; k++) if (!strcmp(p->v[k].cat, p->v[i].cat)) printf(" %s", p->v[k].name);
        putchar('\n');
    }
    printf("Total: %d macros in %d groups\n", p->n, groups);
}

/* plan (target NULL) or one-shot import */
static int one_shot(const char *file, const char *target) {
    cJSON *src = load_source(file);
    list_t loaded = {0};
    plan_t plan = {0};
    int rc = src ? loaded_macros(&loaded) : -1;
    if (rc == 0) rc = make_plan(src, &loaded, &plan);
    if (rc == 0) { if (target) rc = import_target(target, &loaded, &plan, NULL, false); else show_plan(&plan); }
    plan_free(&plan);
    list_free(&loaded);
    cJSON_Delete(src);
    return rc;
}

/* ---------------------------------------------------------------- daemon */
static volatile sig_atomic_t stop_flag;
static void on_signal(int s) { (void)s; stop_flag = 1; }

static void write_pid(const char *pidfile) {
    FILE *f = fopen(pidfile, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
}

typedef struct { bool there; unsigned long long ino; long long size, sec; long nsec; } stamp_t;
static stamp_t stamp(const char *path) {
    struct stat st;
    stamp_t s;
    memset(&s, 0, sizeof s);
    if (stat(path, &st) != 0) return s;
    s.there = true; s.ino = st.st_ino; s.size = st.st_size; s.sec = st.st_mtim.tv_sec; s.nsec = st.st_mtim.tv_nsec;
    return s;
}
static bool same_stamp(const stamp_t *a, const stamp_t *b) {
    return a->there == b->there && a->ino == b->ino && a->size == b->size && a->sec == b->sec && a->nsec == b->nsec;
}

static char last_note[600];
static void say_once(const char *msg) {
    if (strcmp(msg, last_note)) log_line("%s", msg);
    snprintf(last_note, sizeof last_note, "%s", msg);
}
static void say_error(void) {
    char b[600];
    snprintf(b, sizeof b, "ERROR: %s; will retry.", errbuf);
    say_once(b);
}

static const char *const TARGETS[2] = { "fluidd", "mainsail" };
static void force_path(int t, char *dst, size_t n) { snprintf(dst, n, "%s/opencreator-macro-importer-force-%s", tmp_dir, TARGETS[t]); }

typedef struct { bool done[2]; char err[sizeof errbuf]; } work_t;

/* The import itself: all the configs and what Moonraker answers are in memory here */
static work_t import_all(bool with_source, const bool todo[2], const bool forced[2]) {
    work_t w;
    memset(&w, 0, sizeof w);
    cJSON *src = load_source(with_source ? source_path : NULL);
    list_t loaded = {0};
    plan_t plan = {0};
    if (!src || loaded_macros(&loaded) != 0 || make_plan(src, &loaded, &plan) != 0) snprintf(w.err, sizeof w.err, "%s", errbuf);
    else for (int t = 0; t < 2; t++) {
        if (!todo[t]) continue;
        list_t known = {0};
        bool have = read_known(TARGETS[t], &known);
        if (import_target(TARGETS[t], &loaded, &plan, have ? &known : NULL, forced[t] || (have && must_rebuild(TARGETS[t]))) != 0 || write_known(TARGETS[t], &plan) != 0)
            snprintf(w.err, sizeof w.err, "%s", errbuf);
        else {
            write_rebuilt(TARGETS[t]);
            w.done[t] = true;
        }
        list_free(&known);
    }
    plan_free(&plan);
    list_free(&loaded);
    cJSON_Delete(src);
    return w;
}

/* Done by a process that ends: its memory goes with it, and the monitor, that is always there, stays small */
static work_t in_child(bool with_source, const bool todo[2], const bool forced[2]) {
    work_t w;
    int fd[2], status = 0;
    size_t got = 0;
    memset(&w, 0, sizeof w);
    fflush(stdout);
    if (pipe(fd) != 0) { snprintf(w.err, sizeof w.err, "pipe: %s", strerror(errno)); return w; }
    pid_t pid = fork();
    if (pid == 0) {
        close(fd[0]);
        srand((unsigned)time(NULL) ^ (unsigned)getpid() << 8);      /* not the same ids of the child before */
        w = import_all(with_source, todo, forced);
        fflush(stdout);
        ssize_t n = write(fd[1], &w, sizeof w);     /* smaller than PIPE_BUF: all at once */
        _exit(n == (ssize_t)sizeof w ? 0 : 1);
    }
    int why = errno;
    close(fd[1]);
    while (pid > 0 && got < sizeof w) {
        ssize_t n = read(fd[0], (char *)&w + got, sizeof w - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd[0]);
    if (pid > 0) while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (pid < 0 || got < sizeof w) {
        memset(&w, 0, sizeof w);
        if (pid < 0) snprintf(w.err, sizeof w.err, "fork: %s", strerror(why));
        else snprintf(w.err, sizeof w.err, "the import stopped by itself (status %d)", status);
    }
    return w;
}

/* A few stat() calls. Configs and Moonraker are read only after a trigger: Klipper (re)started (its socket is
 * recreated every time), macros.json changed, force requested, or the monitor itself just started. */
static void tick(void) {
    static stamp_t last_sock, last_src;
    static bool started, todo[2];
    const char *dirs[2] = { fluidd_dir, mainsail_dir };
    stamp_t sock = stamp(uds_path), srcst = stamp(source_path);
    if (!started || !same_stamp(&sock, &last_sock) || !same_stamp(&srcst, &last_src)) {
        started = true;
        last_sock = sock; last_src = srcst;
        todo[0] = todo[1] = true;
        last_note[0] = 0;
    }
    bool forced[2];
    char fp[400];
    for (int t = 0; t < 2; t++) {
        bool here = dir_exists(dirs[t]);
        force_path(t, fp, sizeof fp);
        forced[t] = here && file_exists(fp);
        todo[t] = here && (todo[t] || forced[t]);
    }
    if ((!todo[0] && !todo[1]) || !sock.there) return;     /* no socket: Klipper is not running here */
    char state[32];
    klippy_state(state, sizeof state);
    if (!strcmp(state, "error") || !strcmp(state, "shutdown")) {   /* only a restart gets out of these: wait for the next socket */
        char b[120];
        snprintf(b, sizeof b, "Klipper is in %s state; waiting for its next start.", state);
        say_once(b);
        todo[0] = todo[1] = false;
        return;
    }
    if (strcmp(state, "ready")) return;

    work_t w = in_child(srcst.there, todo, forced);
    for (int t = 0; t < 2; t++) {
        if (!w.done[t]) continue;
        force_path(t, fp, sizeof fp);
        if (forced[t]) unlink(fp);
        todo[t] = false;
    }
    if (w.err[0]) { snprintf(errbuf, sizeof errbuf, "%s", w.err); say_error(); }
}

static int daemon_run(void) {
    char pidfile[300];
    snprintf(pidfile, sizeof pidfile, "%s/opencreator-macro-importer.pid", tmp_dir);
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(data_dir);
    write_pid(pidfile);
    log_line("Monitor started; waiting for Klipper starts on %s", uds_path);
    while (!stop_flag) {
        tick();
        fflush(stdout);
        for (int i = 0; i < interval_s && !stop_flag; i++) sleep(1);
    }
    log_line("Monitor stopped.");
    unlink(pidfile);
    return 0;
}

int main(int argc, char **argv) {
    char exe[400] = "";
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    char plugin_dir[400] = ".";
    if (n > 0) {   /* <plugin>/bin/macro-importer -> <plugin> */
        exe[n] = 0;
        char *s = strrchr(exe, '/');
        if (s) { *s = 0; s = strrchr(exe, '/'); if (s) *s = 0; }
        snprintf(plugin_dir, sizeof plugin_dir, "%s", exe);
    }
    env_str("OC_PLUGIN_DIR", plugin_dir, sizeof plugin_dir);
    snprintf(backup_dir, sizeof backup_dir, "%s/data/backups", plugin_dir);
    snprintf(data_dir, sizeof data_dir, "%s/data", plugin_dir);
    env_str("MI_SOURCE", source_path, sizeof source_path);
    env_str("MI_UDS", uds_path, sizeof uds_path);
    env_str("MI_CONFIG_DIR", config_dir, sizeof config_dir);
    env_str("MI_BACKUP_DIR", backup_dir, sizeof backup_dir);
    env_str("MI_DATA_DIR", data_dir, sizeof data_dir);
    env_str("MI_TMP_DIR", tmp_dir, sizeof tmp_dir);
    env_str("MI_FLUIDD_DIR", fluidd_dir, sizeof fluidd_dir);
    env_str("MI_MAINSAIL_DIR", mainsail_dir, sizeof mainsail_dir);
    if (getenv("MI_PORT")) mr_port = atoi(getenv("MI_PORT"));
    if (getenv("MI_INTERVAL") && atoi(getenv("MI_INTERVAL")) > 0) interval_s = atoi(getenv("MI_INTERVAL"));
    setvbuf(stdout, NULL, _IOLBF, 0);
    srand((unsigned)time(NULL) ^ (unsigned)getpid());

    if (argc == 2 && !strcmp(argv[1], "daemon")) return daemon_run();
    if (argc == 4 && !strcmp(argv[1], "import") && (!strcmp(argv[3], "fluidd") || !strcmp(argv[3], "mainsail"))) {
        if (one_shot(argv[2], argv[3]) != 0) { fprintf(stderr, "ERROR: %s\n", errbuf); return 1; }
        return 0;
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "plan")) {
        if (one_shot(argc == 3 ? argv[2] : file_exists(source_path) ? source_path : NULL, NULL) != 0) { fprintf(stderr, "ERROR: %s\n", errbuf); return 1; }
        return 0;
    }
    fprintf(stderr, "Usage: %s daemon | plan [macros.json] | import macros.json fluidd|mainsail\n", argv[0]);
    return 2;
}
