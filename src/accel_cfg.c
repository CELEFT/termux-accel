/*
 * accel_cfg.c - acceld configuration file parser
 *
 * SPDX-License-Identifier: MIT
 *
 * Deliberately tiny and dependency-free: "key = value" lines, '#' comments,
 * whitespace trimming.  No quoting/escaping: values are paths, backend names
 * and booleans, none of which need them.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel_cfg.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define TERMUX_DEFAULT_PREFIX "/data/data/com.termux/files/usr"

void accel_cfg_init(accel_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    /* socket / log_file empty = keep the historical resolution defaults */
    c->log_level = 1;          /* info */
    c->log_timestamp = 1;      /* yes: timestamps on by default */
    c->trace = 0;              /* no */
    for (int d = 0; d < ACCEL_DEVICE_MAX; d++)
        snprintf(c->backend[d], sizeof(c->backend[d]), "auto");
    snprintf(c->bin, sizeof(c->bin), "auto");
    snprintf(c->ld_library_path, sizeof(c->ld_library_path),
             "/apex/com.android.i18n/lib64");
}

const char *accel_cfg_level_name(int level)
{
    switch (level) {
    case 0: return "error";
    case 2: return "debug";
    default: return "info";
    }
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcasecmp(v, "yes") || !strcasecmp(v, "true") ||
        !strcasecmp(v, "on") || !strcmp(v, "1")) {
        *out = 1;
        return 0;
    }
    if (!strcasecmp(v, "no") || !strcasecmp(v, "false") ||
        !strcasecmp(v, "off") || !strcmp(v, "0")) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int copy_val(char *dst, size_t cap, const char *val)
{
    if (strlen(val) >= cap)
        return -1;
    memcpy(dst, val, strlen(val) + 1);
    return 0;
}

static int backend_index(const char *suffix)
{
    static const char *const names[ACCEL_DEVICE_MAX] = {
        [ACCEL_VDEC] = "vdec", [ACCEL_VENC] = "venc",
        [ACCEL_NPU] = "npu", [ACCEL_GPU] = "gpu", [ACCEL_CL] = "cl",
    };
    for (int d = 0; d < ACCEL_DEVICE_MAX; d++)
        if (names[d] && !strcmp(suffix, names[d]))
            return d;
    return -1;
}

int accel_cfg_parse_line(accel_cfg_t *c, const char *line, int lineno,
                         char *err, size_t errcap)
{
    char buf[1024];
    if (strlen(line) >= sizeof(buf)) {
        snprintf(err, errcap, "line %d: line too long", lineno);
        return -1;
    }
    memcpy(buf, line, strlen(line) + 1);

    /* strip comment (whole line or trailing) */
    char *hash = strchr(buf, '#');
    if (hash)
        *hash = '\0';

    char *p = trim(buf);
    if (!*p)
        return 0;

    char *eq = strchr(p, '=');
    if (!eq) {
        snprintf(err, errcap, "line %d: expected 'key = value'", lineno);
        return -1;
    }
    *eq = '\0';
    char *key = trim(p);
    char *val = trim(eq + 1);
    if (!*key) {
        snprintf(err, errcap, "line %d: empty key", lineno);
        return -1;
    }

    if (!strcmp(key, "socket")) {
        if (copy_val(c->socket, sizeof(c->socket), val)) goto too_long;
    } else if (!strcmp(key, "log_file")) {
        if (copy_val(c->log_file, sizeof(c->log_file), val)) goto too_long;
    } else if (!strcmp(key, "bin")) {
        if (!*val || copy_val(c->bin, sizeof(c->bin), val)) goto too_long;
    } else if (!strcmp(key, "ld_library_path")) {
        if (copy_val(c->ld_library_path, sizeof(c->ld_library_path), val))
            goto too_long;
    } else if (!strcmp(key, "log_level")) {
        if (!strcmp(val, "error") || !strcmp(val, "quiet"))
            c->log_level = 0;
        else if (!strcmp(val, "info"))
            c->log_level = 1;
        else if (!strcmp(val, "debug"))
            c->log_level = 2;
        else {
            snprintf(err, errcap,
                     "line %d: invalid log_level '%s' (error|info|debug)",
                     lineno, val);
            return -1;
        }
    } else if (!strcmp(key, "log_timestamp")) {
        if (parse_bool(val, &c->log_timestamp) < 0) {
            snprintf(err, errcap,
                     "line %d: invalid boolean '%s' for log_timestamp",
                     lineno, val);
            return -1;
        }
    } else if (!strcmp(key, "trace")) {
        if (parse_bool(val, &c->trace) < 0) {
            snprintf(err, errcap, "line %d: invalid boolean '%s' for trace",
                     lineno, val);
            return -1;
        }
    } else if (!strncmp(key, "backend.", 8)) {
        int d = backend_index(key + 8);
        if (d < 0) {
            fprintf(stderr, "acceld: config: unknown key '%s' at line %d "
                            "(ignored)\n", key, lineno);
            c->warnings++;
            return 1;
        }
        if (!*val || copy_val(c->backend[d], sizeof(c->backend[d]), val))
            goto too_long;
    } else {
        fprintf(stderr, "acceld: config: unknown key '%s' at line %d "
                        "(ignored)\n", key, lineno);
        c->warnings++;
        return 1;
    }
    return 0;

too_long:
    snprintf(err, errcap, "line %d: value for '%s' too long", lineno, key);
    return -1;
}

int accel_cfg_resolve_path(const accel_cfg_t *c, const char *explicit_path,
                           char *out, size_t cap)
{
    (void)c;
    if (out && cap)
        out[0] = '\0';
    if (!out || !cap)
        return 0;

    if (explicit_path && *explicit_path) {
        if (strlen(explicit_path) >= cap)
            return 0;
        strcpy(out, explicit_path);
        return 1;
    }

    const char *home = getenv("HOME");
    if (home && *home) {
        char cand[ACCEL_CFG_PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/.config/termux-accel/acceld.conf",
                 home);
        if (access(cand, R_OK) == 0 && strlen(cand) < cap) {
            strcpy(out, cand);
            return 1;
        }
    }

    const char *prefix = getenv("PREFIX");
    if (!prefix || !*prefix)
        prefix = TERMUX_DEFAULT_PREFIX;
    char cand[ACCEL_CFG_PATH_MAX];
    snprintf(cand, sizeof(cand), "%s/etc/termux-accel.conf", prefix);
    if (access(cand, R_OK) == 0 && strlen(cand) < cap) {
        strcpy(out, cand);
        return 1;
    }
    return 0;
}

int accel_cfg_load(accel_cfg_t *c, const char *path, char *err, size_t errcap)
{
    if (!path || !*path)
        return 0;
    FILE *f = fopen(path, "re");
    if (!f) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        return -1;
    }
    char line[1024];
    int lineno = 0;
    int failed = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t n = strlen(line);
        if (n && line[n - 1] == '\n')
            line[n - 1] = '\0';
        if (n && line[n - 1] == '\r')
            line[n - 1] = '\0';
        char perr[256];
        perr[0] = '\0';
        int rc = accel_cfg_parse_line(c, line, lineno, perr, sizeof(perr));
        if (rc < 0) {
            snprintf(err, errcap, "%s:%s", path, perr);
            failed = 1;
            break;
        }
    }
    fclose(f);
    if (failed)
        return -1;

    if (strlen(path) < sizeof(c->config_path))
        strcpy(c->config_path, path);
    c->loaded = 1;
    return 0;
}
