/*
 * accel_cfg_test.c - unit tests for the acceld config file parser
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel_cfg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;

#define CHECK(cond, name) do { \
    if (cond) printf("  %-40s PASS\n", name); \
    else { printf("  %-40s FAIL (line %d)\n", name, __LINE__); fails++; } \
} while (0)

static int parse(accel_cfg_t *c, const char *line)
{
    char err[256] = "";
    return accel_cfg_parse_line(c, line, 1, err, sizeof(err));
}

static void test_defaults(void)
{
    printf("defaults\n");
    accel_cfg_t c;
    accel_cfg_init(&c);
    CHECK(c.log_level == 1, "log_level defaults to info");
    CHECK(c.log_timestamp == 1, "log_timestamp defaults to yes");
    CHECK(c.trace == 0, "trace defaults to no");
    CHECK(strcmp(c.bin, "auto") == 0, "bin defaults to auto");
    CHECK(strcmp(c.ld_library_path, "/apex/com.android.i18n/lib64") == 0,
          "ld_library_path default");
    CHECK(c.socket[0] == '\0' && c.log_file[0] == '\0',
          "socket/log_file left empty (resolved later)");
    int all_auto = 1;
    for (int d = 0; d < ACCEL_DEVICE_MAX; d++)
        if (strcmp(c.backend[d], "auto") != 0)
            all_auto = 0;
    CHECK(all_auto, "all backends default to auto");
}

static void test_keys(void)
{
    printf("keys and values\n");
    accel_cfg_t c;
    accel_cfg_init(&c);
    CHECK(parse(&c, "socket = /tmp/a.sock") == 0 &&
          strcmp(c.socket, "/tmp/a.sock") == 0, "socket");
    CHECK(parse(&c, "log_file=/tmp/a.log") == 0 &&
          strcmp(c.log_file, "/tmp/a.log") == 0, "log_file without spaces");
    CHECK(parse(&c, "log_level   =   debug  ") == 0 && c.log_level == 2,
          "log_level debug + whitespace");
    CHECK(parse(&c, "log_level = error") == 0 && c.log_level == 0,
          "log_level error");
    CHECK(parse(&c, "log_level = info") == 0 && c.log_level == 1,
          "log_level info");
    CHECK(parse(&c, "log_timestamp = no") == 0 && c.log_timestamp == 0,
          "log_timestamp no");
    CHECK(parse(&c, "log_timestamp = TRUE") == 0 && c.log_timestamp == 1,
          "log_timestamp case-insensitive");
    CHECK(parse(&c, "trace = on") == 0 && c.trace == 1, "trace on");
    CHECK(parse(&c, "trace = 0") == 0 && c.trace == 0, "trace 0");
    CHECK(parse(&c, "backend.vdec = vdec.mediacodec") == 0 &&
          strcmp(c.backend[ACCEL_VDEC], "vdec.mediacodec") == 0,
          "backend.vdec");
    CHECK(parse(&c, "backend.venc = venc.mediacodec") == 0 &&
          strcmp(c.backend[ACCEL_VENC], "venc.mediacodec") == 0,
          "backend.venc");
    CHECK(parse(&c, "backend.npu = auto") == 0 &&
          strcmp(c.backend[ACCEL_NPU], "auto") == 0, "backend.npu");
    CHECK(parse(&c, "backend.gpu = auto") == 0 &&
          strcmp(c.backend[ACCEL_GPU], "auto") == 0, "backend.gpu");
    CHECK(parse(&c, "backend.cl = auto") == 0 &&
          strcmp(c.backend[ACCEL_CL], "auto") == 0, "backend.cl");
    CHECK(parse(&c, "bin = /data/x/acceld") == 0 &&
          strcmp(c.bin, "/data/x/acceld") == 0, "bin");
    CHECK(parse(&c, "ld_library_path = /apex/lib") == 0 &&
          strcmp(c.ld_library_path, "/apex/lib") == 0, "ld_library_path");
}

static void test_comments(void)
{
    printf("comments and blank lines\n");
    accel_cfg_t c;
    accel_cfg_init(&c);
    CHECK(parse(&c, "") == 0, "empty line ignored");
    CHECK(parse(&c, "   ") == 0, "whitespace line ignored");
    CHECK(parse(&c, "# whole-line comment") == 0, "comment line ignored");
    CHECK(parse(&c, "  # indented comment") == 0, "indented comment");
    CHECK(parse(&c, "trace = yes   # inline comment") == 0 && c.trace == 1,
          "inline comment stripped");
    CHECK(c.log_level == 1, "comments do not alter other fields");
}

static void test_errors(void)
{
    printf("error handling\n");
    accel_cfg_t c;
    accel_cfg_init(&c);
    CHECK(parse(&c, "no_equals_here") < 0, "missing '=' rejected");
    CHECK(parse(&c, "= value") < 0, "empty key rejected");
    CHECK(parse(&c, "log_level = verbose") < 0, "bad log_level rejected");
    CHECK(c.log_level == 1, "bad value leaves previous value");
    CHECK(parse(&c, "trace = maybe") < 0, "bad boolean rejected");
    CHECK(parse(&c, "backend.bogus = x") == 1, "unknown backend key warns");
    CHECK(parse(&c, "some_key = value") == 1, "unknown key warns");
    CHECK(c.warnings == 2, "warnings counted");
    CHECK(parse(&c, "bin = ") < 0, "empty bin rejected");

    char big[1200];
    big[0] = '\0';
    strcat(big, "socket = ");
    for (int i = 0; i < 700; i++)
        strcat(big, "x");
    CHECK(parse(&c, big) < 0, "overlong value rejected");
}

static void write_file(const char *path, const char *body)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(body, f);
    fclose(f);
}

static void test_load_and_search(void)
{
    printf("load and path search\n");
    char dir[] = "/tmp/tva-cfg-XXXXXX";
    if (!mkdtemp(dir)) {
        CHECK(0, "mkdtemp");
        return;
    }
    char home_cfg[1024], prefix_cfg[2048], prefix_etc[1024];
    snprintf(home_cfg, sizeof(home_cfg), "%s/home.conf", dir);
    snprintf(prefix_etc, sizeof(prefix_etc), "%s/etc", dir);
    mkdir(prefix_etc, 0755);
    snprintf(prefix_cfg, sizeof(prefix_cfg), "%s/termux-accel.conf", prefix_etc);

    write_file(home_cfg,
               "# test config\n"
               "log_level = debug\n"
               "trace = yes\n"
               "backend.vdec = vdec.mediacodec\n"
               "socket = /tmp/from-home.sock # inline\n");

    accel_cfg_t c;
    accel_cfg_init(&c);
    char out[ACCEL_CFG_PATH_MAX], err[512];
    setenv("HOME", dir, 1);
    setenv("PREFIX", dir, 1);
    unsetenv("TERMUX_ACCEL_CONFIG");

    /* explicit path wins over search */
    int found = accel_cfg_resolve_path(&c, home_cfg, out, sizeof(out));
    CHECK(found == 1 && strcmp(out, home_cfg) == 0, "explicit path used");

    /* ~/.config/termux-accel/acceld.conf */
    char dotdir[1024], dotcfg[2048];
    snprintf(dotdir, sizeof(dotdir), "%s/.config/termux-accel", dir);
    mkdir(dir, 0755);
    /* mkdir -p manually */
    snprintf(dotdir, sizeof(dotdir), "%s/.config", dir);
    mkdir(dotdir, 0755);
    snprintf(dotdir, sizeof(dotdir), "%s/.config/termux-accel", dir);
    mkdir(dotdir, 0755);
    snprintf(dotcfg, sizeof(dotcfg), "%s/acceld.conf", dotdir);
    write_file(dotcfg, "log_level = error\n");

    found = accel_cfg_resolve_path(&c, NULL, out, sizeof(out));
    CHECK(found == 1 && strcmp(out, dotcfg) == 0, "HOME config preferred");

    /* fall back to $PREFIX/etc when HOME has no config */
    unlink(dotcfg);
    rmdir(dotdir);
    snprintf(dotdir, sizeof(dotdir), "%s/.config", dir);
    rmdir(dotdir);
    write_file(prefix_cfg, "log_level = info\n");

    found = accel_cfg_resolve_path(&c, NULL, out, sizeof(out));
    CHECK(found == 1 && strcmp(out, prefix_cfg) == 0, "PREFIX config used");

    /* no config at all -> found = 0, out empty */
    unlink(prefix_cfg);
    found = accel_cfg_resolve_path(&c, NULL, out, sizeof(out));
    CHECK(found == 0 && out[0] == '\0', "no config file -> defaults");

    /* explicit missing file: resolve returns it, load fails with a message */
    char missing[512];
    snprintf(missing, sizeof(missing), "%s/nope.conf", dir);
    found = accel_cfg_resolve_path(&c, missing, out, sizeof(out));
    CHECK(found == 1 && strcmp(out, missing) == 0,
          "explicit missing path still chosen");
    accel_cfg_t c2;
    accel_cfg_init(&c2);
    err[0] = '\0';
    CHECK(accel_cfg_load(&c2, missing, err, sizeof(err)) < 0 &&
          err[0] != '\0', "load reports unreadable explicit file");

    /* load the real file */
    accel_cfg_init(&c);
    err[0] = '\0';
    CHECK(accel_cfg_load(&c, home_cfg, err, sizeof(err)) == 0 &&
          c.loaded == 1 && strcmp(c.config_path, home_cfg) == 0,
          "load sets loaded/config_path");
    CHECK(c.log_level == 2 && c.trace == 1 &&
          strcmp(c.backend[ACCEL_VDEC], "vdec.mediacodec") == 0 &&
          strcmp(c.socket, "/tmp/from-home.sock") == 0,
          "loaded values applied");

    /* bad line reports file and line number */
    char badcfg[512];
    snprintf(badcfg, sizeof(badcfg), "%s/bad.conf", dir);
    write_file(badcfg, "log_level = info\ntrace = nope\n");
    accel_cfg_t c3;
    accel_cfg_init(&c3);
    err[0] = '\0';
    CHECK(accel_cfg_load(&c3, badcfg, err, sizeof(err)) < 0 &&
          strstr(err, "line 2:") != NULL, "error names the bad line");

    unlink(home_cfg);
    unlink(badcfg);
    rmdir(dir);
}

int main(void)
{
    test_defaults();
    test_keys();
    test_comments();
    test_errors();
    test_load_and_search();

    if (fails) {
        printf("\nRESULT: FAIL (%d)\n", fails);
        return 1;
    }
    printf("\nRESULT: PASS\n");
    return 0;
}
