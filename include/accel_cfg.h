/*
 * accel_cfg.h - acceld configuration file (see doc/CONFIG-DESIGN.md)
 *
 * SPDX-License-Identifier: MIT
 *
 * Simple "key = value" file with built-in defaults.  Search order:
 *   --config <path> > $TERMUX_ACCEL_CONFIG
 *   > ~/.config/termux-accel/acceld.conf
 *   > $PREFIX/etc/termux-accel.conf (PREFIX defaults to the Termux prefix)
 *   > built-in defaults
 *
 * Precedence at runtime is CLI > environment > config file > defaults; this
 * module only parses the file and exposes defaults, the caller applies the
 * environment/CLI overrides.
 */
#ifndef ACCEL_CFG_H
#define ACCEL_CFG_H

#include <stddef.h>
#include <stdint.h>

#include "accel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ACCEL_CFG_PATH_MAX 512
#define ACCEL_CFG_VAL_MAX  512

typedef struct accel_cfg {
    char socket[ACCEL_CFG_PATH_MAX];
    char log_file[ACCEL_CFG_PATH_MAX];
    int  log_level;             /* 0=error, 1=info, 2=debug */
    int  log_timestamp;         /* 0/1 */
    int  trace;                 /* 0/1 */
    char backend[ACCEL_DEVICE_MAX][64];
    char bin[ACCEL_CFG_PATH_MAX];
    char ld_library_path[ACCEL_CFG_PATH_MAX];

    char config_path[ACCEL_CFG_PATH_MAX]; /* resolved file, "" if none */
    int  loaded;                /* 1 if a config file was read */
    int  warnings;              /* unknown keys etc. */
} accel_cfg_t;

void accel_cfg_init(accel_cfg_t *c);

/* Resolve which file to read.  `explicit_path` is --config or
 * $TERMUX_ACCEL_CONFIG (NULL/empty if neither).  Returns 1 if a path was
 * chosen (out filled), 0 if none exists (out becomes "").  An explicit path is
 * returned as-is; the loader reports if it cannot be opened. */
int  accel_cfg_resolve_path(const accel_cfg_t *c, const char *explicit_path,
                            char *out, size_t cap);

/* Load `path` on top of *c (defaults must already be initialised).  Returns 0
 * on success (unknown keys only increment warnings and print a notice), -1 on
 * error with a "file:line: message" error string in err. */
int  accel_cfg_load(accel_cfg_t *c, const char *path, char *err, size_t errcap);

/* Parse one "key = value" line (exported for unit tests).  Returns 0 ok,
 * 1 unknown key (warning), -1 invalid (err filled). */
int  accel_cfg_parse_line(accel_cfg_t *c, const char *line, int lineno,
                          char *err, size_t errcap);

/* Text helpers for --print-config. */
const char *accel_cfg_level_name(int level);

#ifdef __cplusplus
}
#endif
#endif /* ACCEL_CFG_H */
