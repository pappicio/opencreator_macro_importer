/* macro_importer.c: native replacement for import_macros.py + daemon.sh.
 *
 *   macro-importer daemon                       watch the Fluidd macros.json and import on change
 *   macro-importer import <macros.json> fluidd|mainsail   one-shot import (same CLI as the old script)
 *
 * Talks to Moonraker on 127.0.0.1:7125 (database + objects/list). One static binary, no Python.
 * Test/override environment: MI_PORT, MI_SOURCE, MI_CONFIG_DIR, MI_BACKUP_DIR, MI_DATA_DIR, MI_TMP_DIR,
 * MI_FLUIDD_DIR, MI_MAINSAIL_DIR, MI_INTERVAL. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cjson/cJSON.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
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
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_S 8
#define MAX_BODY (8u << 20)

/* ---------------------------------------------------------------- configuration */
static int mr_port = 7125;
static char source_path[512] = "/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json";
static char config_dir[512] = "/usr/data/opencreator/klipper/config";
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

/* byte-for-byte compare (the old scripts used cmp -s) */
static bool files_equal(const char *a, const char *b) {
    size_t la, lb;
    char *x = read_file(a, &la), *y = read_file(b, &lb);
    bool eq = x && y && la == lb && !memcmp(x, y, la);
    free(x); free(y);
    return eq;
}

static int copy_file(const char *from, const char *to) {
    size_t n;
    char *d = read_file(from, &n);
    if (!d) return -1;
    FILE *f = fopen(to, "wb");
    int rc = (f && fwrite(d, 1, n, f) == n) ? 0 : -1;
    if (f && fclose(f) != 0) rc = -1;
    free(d);
    return rc;
}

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

/* database item value (detached), NULL when missing */
static cJSON *db_get(const char *ns, const char *key) {
    char path[256];
    snprintf(path, sizeof path, "/server/database/item?namespace=%s&key=%s", ns, key);
    cJSON *r = http_json(path);
    if (!r) return NULL;
    cJSON *res = cJSON_GetObjectItemCaseSensitive(r, "result");
    cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(res, "value");
    cJSON_Delete(r);
    return v;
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
    return st;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* sorted copy of the printer object names (caller frees the array and the strings) */
static char **object_names(int *n) {
    cJSON *r = http_json("/printer/objects/list");
    const cJSON *objs = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "result"), "objects");
    if (!cJSON_IsArray(objs)) { cJSON_Delete(r); fail("Could not read /printer/objects/list from Moonraker"); return NULL; }
    int cnt = cJSON_GetArraySize(objs), k = 0;
    char **v = calloc((size_t)cnt + 1, sizeof *v);
    const cJSON *o;
    cJSON_ArrayForEach(o, objs) if (cJSON_IsString(o)) v[k++] = strdup(o->valuestring);
    cJSON_Delete(r);
    qsort(v, (size_t)k, sizeof *v, cmp_str);
    *n = k;
    return v;
}
static void free_names(char **v, int n) { for (int i = 0; i < n; i++) free(v[i]); free(v); }

/* ---------------------------------------------------------------- macro list helpers */
static bool has_macro(const cJSON *stored, const char *name) {
    const cJSON *m;
    cJSON_ArrayForEach(m, stored) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(m, "name");
        if (cJSON_IsString(n) && !strcasecmp(n->valuestring, name)) return true;
    }
    return false;
}

static cJSON *ensure_category(cJSON *src, const char *name) {
    cJSON *cats = cJSON_GetObjectItemCaseSensitive(src, "categories"), *c;
    cJSON_ArrayForEach(c, cats) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(c, "name");
        if (cJSON_IsString(n) && !strcasecmp(n->valuestring, name)) return c;
    }
    char id[37];
    new_uuid(id);
    c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "id", id);
    cJSON_AddStringToObject(c, "name", name);
    cJSON_AddItemToArray(cats, c);
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(src, "expanded");
    if (!cJSON_IsArray(exp)) {
        exp = cJSON_CreateArray();
        if (cJSON_HasObjectItem(src, "expanded")) cJSON_ReplaceItemInObjectCaseSensitive(src, "expanded", exp);
        else cJSON_AddItemToObject(src, "expanded", exp);
    }
    cJSON_AddItemToArray(exp, cJSON_CreateNumber(cJSON_GetArraySize(cats)));
    return c;
}

static void add_macro(cJSON *src, const cJSON *cat, const char *name) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "alias", "");
    cJSON_AddBoolToObject(m, "visible", 1);
    cJSON_AddBoolToObject(m, "disabledWhilePrinting", 1);
    cJSON_AddStringToObject(m, "color", "");
    cJSON_AddStringToObject(m, "categoryId", cJSON_GetObjectItemCaseSensitive(cat, "id")->valuestring);
    cJSON_AddStringToObject(m, "name", name);
    cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(src, "stored"), m);
}

/* ---------------------------------------------------------------- source enrichment */
static void add_vds_macros(cJSON *src) {
    char acc[600], cfg[600];
    snprintf(acc, sizeof acc, "%s/printer.accessory.dryer.cfg", config_dir);
    snprintf(cfg, sizeof cfg, "%s/printer.dryer.cfg", config_dir);
    if (!file_exists(acc) || !file_exists(cfg)) return;
    char *txt = read_file(cfg, NULL);
    if (!txt) return;
    const char *pre = "[gcode_macro C5_DRYER_";
    char *names[256];
    int nn = 0;
    for (char *line = txt, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (strncmp(line, pre, strlen(pre)) || nn >= 256) continue;
        const char *p = line + strlen("[gcode_macro ");
        size_t k = strlen("C5_DRYER_");
        while (isalnum((unsigned char)p[k]) || p[k] == '_') k++;
        if (k == strlen("C5_DRYER_") || p[k] != ']') continue;    /* needs at least one name char and the closing ] */
        names[nn++] = strndup(p, k);
    }
    free(txt);
    if (!nn) return;
    cJSON *cat = ensure_category(src, "VDS Macros");
    cJSON *stored = cJSON_GetObjectItemCaseSensitive(src, "stored");
    int added = 0;
    for (int i = 0; i < nn; i++) {
        if (!has_macro(stored, names[i])) { add_macro(src, cat, names[i]); added++; }
        free(names[i]);
    }
    printf("  VDS Macros added: %d\n", added);
}

static const struct { const char *category, *pattern; } RULES[] = {
    { "AFC", "AFC" }, { "MIDI", "MIDI" }, { "NOZZLES", "NOZZLE" }, { "Motors", "MOTOR|VREF|STEPPER" },
    { "Calibrations", "CALIB|MESH|RESONANCE|SHAPER|VFA|SCREWS_TILT|BELTS_RESPONSES|VIBRATIONS_PROFILE|EXCITATE_AXIS|BABYSTEP|LEVEL_SAVE|CENTER_Z" },
    { "Filament", "FILAMENT|PURGE|TOOL_LOAD" },
    { "Toolhead", "TOOL_SELECT|SELECT_TOOL|UNSELECT_TOOL|CHANGE_TOOL|TOOLCHANGE" },
    { "Timelapse", "TIMELAPSE|HYPERLAPSE|STREAM_DELAY" },
    { "Print", "PRINT|CANCEL_PRINT|START_PRINT|PAUSE|RESUME|SMART_PARK|SET_PAUSE|SET_PRINT_STATS" },
    { "System", "CREATOR5|SCREEN_|SPEGNI_STAMPANTE" },
    { "On / Off", "NOTIFY_(ON|OFF)|PURGE_LINE_(ON|OFF)" },
};
#define NRULES (sizeof RULES / sizeof RULES[0])

static int categorize_macros(cJSON *src) {
    regex_t re[NRULES];
    for (size_t i = 0; i < NRULES; i++)
        if (regcomp(&re[i], RULES[i].pattern, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0) return fail("bad rule %s", RULES[i].category);
    int n;
    char **objs = object_names(&n);
    int rc = 0;
    if (!objs) rc = -1;
    int count[NRULES] = {0}, order[NRULES], norder = 0;
    cJSON *stored = cJSON_GetObjectItemCaseSensitive(src, "stored");
    for (int i = 0; objs && i < n; i++) {
        if (strncmp(objs[i], "gcode_macro ", 12)) continue;
        const char *name = objs[i] + 12;
        if (name[0] == '_' || has_macro(stored, name)) continue;
        for (size_t r = 0; r < NRULES; r++) {
            if (regexec(&re[r], name, 0, NULL, 0) != 0) continue;
            add_macro(src, ensure_category(src, RULES[r].category), name);
            if (!count[r]++) order[norder++] = (int)r;
            break;
        }
    }
    for (int i = 0; i < norder; i++) printf("  %s: %d macros added\n", RULES[order[i]].category, count[order[i]]);
    if (objs) free_names(objs, n);
    for (size_t i = 0; i < NRULES; i++) regfree(&re[i]);
    return rc;
}

/* ---------------------------------------------------------------- backups and targets */
static void backup(const char *ns, const cJSON *val) {
    if (!val) return;
    if (mkdir_p(backup_dir) != 0) { fprintf(stderr, "backup: cannot create %s\n", backup_dir); return; }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char path[700];
    snprintf(path, sizeof path, "%s/macros_backup_%s_%lld%09ld.json", backup_dir, ns, (long long)ts.tv_sec, ts.tv_nsec);
    char *txt = cJSON_Print(val);
    FILE *f = txt ? fopen(path, "w") : NULL;
    if (f) { fputs(txt, f); fputc('\n', f); fclose(f); printf("backup: %s\n", path); }
    else fprintf(stderr, "backup: cannot write %s\n", path);
    free(txt);
}

static int to_fluidd(cJSON *src) {
    cJSON *old = db_get("fluidd", "macros");
    backup("fluidd", old);
    cJSON_Delete(old);
    int st = db_post("fluidd", "macros", src);
    if (st < 0) return -1;
    printf("fluidd: %d\n", st);
    return 0;
}

static cJSON *new_macro_group(const char *name, char **names, const cJSON *stored, const char *cat_id) {
    cJSON *g = cJSON_CreateObject(), *list = cJSON_CreateArray();
    cJSON_AddStringToObject(g, "name", name);
    cJSON_AddStringToObject(g, "color", "primary");
    cJSON_AddStringToObject(g, "colorCustom", "#fff");
    cJSON_AddBoolToObject(g, "showInStandby", 1);
    cJSON_AddBoolToObject(g, "showInPause", 1);
    cJSON_AddBoolToObject(g, "showInPrinting", 1);
    cJSON_AddItemToObject(g, "macros", list);
    int pos = 0;
    const cJSON *m;
    for (int i = 0; names ? names[i] : 0; i++) {   /* explicit names (orphans) */
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "pos", ++pos);
        cJSON_AddStringToObject(e, "name", names[i]);
        cJSON_AddStringToObject(e, "color", "group");
        cJSON_AddBoolToObject(e, "showInStandby", 1);
        cJSON_AddBoolToObject(e, "showInPrinting", 1);
        cJSON_AddBoolToObject(e, "showInPause", 1);
        cJSON_AddItemToArray(list, e);
    }
    if (cat_id) cJSON_ArrayForEach(m, stored) {   /* macros of one category */
        const cJSON *cid = cJSON_GetObjectItemCaseSensitive(m, "categoryId"), *n = cJSON_GetObjectItemCaseSensitive(m, "name");
        if (!cJSON_IsString(cid) || strcmp(cid->valuestring, cat_id) || !cJSON_IsString(n)) continue;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "pos", ++pos);
        cJSON_AddStringToObject(e, "name", n->valuestring);
        cJSON_AddStringToObject(e, "color", "group");
        cJSON_AddBoolToObject(e, "showInStandby", 1);
        cJSON_AddBoolToObject(e, "showInPrinting", 1);
        cJSON_AddBoolToObject(e, "showInPause", 1);
        cJSON_AddItemToArray(list, e);
    }
    return g;
}

/* group id of the LAST group called `name` (dict comprehension semantics), or NULL */
static const char *group_id_by_name(const cJSON *groups, const char *name) {
    const char *id = NULL;
    const cJSON *g;
    cJSON_ArrayForEach(g, groups) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(g, "name");
        if (cJSON_IsString(n) && !strcmp(n->valuestring, name)) id = g->string;
    }
    return id;
}

static void set_group(cJSON *groups, const char *id, cJSON *g) {
    if (cJSON_HasObjectItem(groups, id)) cJSON_ReplaceItemInObjectCaseSensitive(groups, id, g);
    else cJSON_AddItemToObject(groups, id, g);
}

static int to_mainsail(cJSON *src) {
    cJSON *cur = db_get("mainsail", "macros");
    if (!cJSON_IsObject(cur) || cJSON_GetArraySize(cur) == 0) {
        cJSON_Delete(cur);
        cur = cJSON_CreateObject();
        cJSON_AddStringToObject(cur, "mode", "expert");
        cJSON_AddObjectToObject(cur, "macrogroups");
    }
    backup("mainsail", cur);
    if (cJSON_HasObjectItem(cur, "mode")) cJSON_ReplaceItemInObjectCaseSensitive(cur, "mode", cJSON_CreateString("expert"));
    else cJSON_AddStringToObject(cur, "mode", "expert");
    cJSON *groups = cJSON_GetObjectItemCaseSensitive(cur, "macrogroups");
    if (!cJSON_IsObject(groups)) { groups = cJSON_CreateObject(); cJSON_AddItemToObject(cur, "macrogroups", groups); }

    /* by_name is fixed before the loop, like the Python dict built once */
    cJSON *snapshot = cJSON_Duplicate(groups, 1);
    const cJSON *stored = cJSON_GetObjectItemCaseSensitive(src, "stored"), *cat;
    cJSON_ArrayForEach(cat, cJSON_GetObjectItemCaseSensitive(src, "categories")) {
        const cJSON *cn = cJSON_GetObjectItemCaseSensitive(cat, "name"), *ci = cJSON_GetObjectItemCaseSensitive(cat, "id");
        if (!cJSON_IsString(cn) || !cJSON_IsString(ci)) continue;
        char fresh[37];
        const char *gid = group_id_by_name(snapshot, cn->valuestring);
        if (!gid) { new_uuid(fresh); gid = fresh; }
        cJSON *g = new_macro_group(cn->valuestring, NULL, stored, ci->valuestring);
        printf("  %s: %d macros\n", cn->valuestring, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(g, "macros")));
        set_group(groups, gid, g);
    }

    int n, rc = 0;
    char **objs = object_names(&n);
    if (!objs) { cJSON_Delete(snapshot); cJSON_Delete(cur); return -1; }
    char **orphans = calloc((size_t)n + 1, sizeof *orphans);
    int no = 0;
    for (int i = 0; i < n; i++) {
        if (strncmp(objs[i], "gcode_macro ", 12) || objs[i][12] == '_') continue;
        const char *name = objs[i] + 12;
        bool used = false;
        const cJSON *g, *m;
        cJSON_ArrayForEach(g, groups) {
            const cJSON *gn = cJSON_GetObjectItemCaseSensitive(g, "name");
            if (cJSON_IsString(gn) && !strcmp(gn->valuestring, "Non categorizzate")) continue;
            cJSON_ArrayForEach(m, cJSON_GetObjectItemCaseSensitive(g, "macros")) {
                const cJSON *mn = cJSON_GetObjectItemCaseSensitive(m, "name");
                if (cJSON_IsString(mn) && !strcasecmp(mn->valuestring, name)) used = true;
            }
        }
        if (!used) orphans[no++] = (char *)name;
    }
    if (no) {
        char fresh[37];
        const char *gid = group_id_by_name(snapshot, "Non categorizzate");
        if (!gid) { new_uuid(fresh); gid = fresh; }
        set_group(groups, gid, new_macro_group("Non categorizzate", orphans, NULL, NULL));
        printf("  Non categorizzate: %d macros\n", no);
    }
    free(orphans);
    free_names(objs, n);
    cJSON_Delete(snapshot);

    printf("Total in source JSON: %d\n", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(src, "stored")));
    int st = db_post("mainsail", "macros", cur);
    if (st < 0) rc = -1; else printf("mainsail: %d\n", st);
    cJSON_Delete(cur);
    return rc;
}

static int import_file(const char *path, const char *target) {
    char *txt = read_file(path, NULL);
    if (!txt) return fail("cannot read %s", path);
    cJSON *src = cJSON_Parse(txt);
    free(txt);
    if (!cJSON_IsObject(src) || !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(src, "stored")) ||
        !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(src, "categories"))) {
        cJSON_Delete(src);
        return fail("Invalid Fluidd macros.json structure");
    }
    add_vds_macros(src);
    int rc = categorize_macros(src);
    if (rc == 0) rc = !strcmp(target, "fluidd") ? to_fluidd(src) : to_mainsail(src);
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

static void sync_target(const char *target, const char *dir) {
    if (!dir_exists(dir)) return;
    char state[600], snap[600], force[600];
    snprintf(state, sizeof state, "%s/last-successful-%s.json", data_dir, target);
    snprintf(snap, sizeof snap, "%s/.candidate-%s.json", data_dir, target);
    snprintf(force, sizeof force, "%s/opencreator-macro-importer-force-%s", tmp_dir, target);
    bool forced = file_exists(force);
    if (!forced && file_exists(state) && files_equal(source_path, state)) return;
    /* stable snapshot: if the source changes while copied, retry next cycle */
    if (copy_file(source_path, snap) != 0) { log_line("Could not snapshot source for %s.", target); unlink(snap); return; }
    if (!files_equal(source_path, snap)) { log_line("Source changed while being copied; retrying next cycle."); unlink(snap); return; }
    log_line("Detected new/changed macros.json; importing to %s.", target);
    fflush(stdout);
    if (import_file(snap, target) == 0) {
        if (rename(snap, state) == 0) { unlink(force); log_line("Import to %s completed; saved comparison baseline.", target); }
        else { log_line("Import to %s succeeded but baseline update failed; will retry.", target); unlink(snap); }
    } else {
        log_line("ERROR: %s", errbuf);
        log_line("Import to %s failed; previous baseline preserved.", target);
        unlink(snap);
    }
    fflush(stdout);
}

static int daemon_run(void) {
    char pidfile[300];
    snprintf(pidfile, sizeof pidfile, "%s/opencreator-macro-importer.pid", tmp_dir);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(data_dir);
    write_pid(pidfile);
    log_line("Monitor started; polling interval: %ds", interval_s);
    int last_missing = -1;   /* log "source missing" only when the state changes */
    while (!stop_flag) {
        bool have = file_exists(source_path);
        if (!have) {
            if (last_missing != 1) log_line("Source macros.json not found; waiting.");
            last_missing = 1;
        } else {
            last_missing = 0;
            sync_target("fluidd", fluidd_dir);
            sync_target("mainsail", mainsail_dir);
        }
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
        if (import_file(argv[2], argv[3]) != 0) { fprintf(stderr, "ERROR: %s\n", errbuf); return 1; }
        return 0;
    }
    fprintf(stderr, "Usage: %s daemon | import macros.json fluidd|mainsail\n", argv[0]);
    return 2;
}
