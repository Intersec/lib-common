/***************************************************************************/
/*                                                                         */
/* Copyright 2026 INTERSEC SA                                              */
/*                                                                         */
/* Licensed under the Apache License, Version 2.0 (the "License");         */
/* you may not use this file except in compliance with the License.        */
/* You may obtain a copy of the License at                                 */
/*                                                                         */
/*     http://www.apache.org/licenses/LICENSE-2.0                          */
/*                                                                         */
/* Unless required by applicable law or agreed to in writing, software     */
/* distributed under the License is distributed on an "AS IS" BASIS,       */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*/
/* See the License for the specific language governing permissions and     */
/* limitations under the License.                                          */
/*                                                                         */
/***************************************************************************/

#include <glob.h>
#include <sys/resource.h>

#include <lib-common/datetime.h>
#include <lib-common/el.h>
#include <lib-common/file-log.h>
#include <lib-common/unix.h>
#include <lib-common/z.h>

struct {
    int events[LOG_FILE_ROTATE + 1];
} log_files_calls_g;
#define _G log_files_calls_g

static void on_cb(
    struct log_file_t *file, enum log_file_event event, const char *fpath,
    void *priv
)
{
    _G.events[event]++;
}

static int z_create_file(const char *path, size_t size)
{
    t_scope;

    Z_ASSERT_N(xwrite_file(path, t_new(char, size), size));

    Z_HELPER_END;
}

typedef enum z_compression_failure_t {
    Z_GZIP_FAILS,
    Z_GZIP_MISSING,
    Z_FORK_FAILS,
} z_compression_failure_t;

/* Make each compression fail. The caller restores PATH and
 * RLIMIT_NPROC. */
static int z_make_compression_fail(z_compression_failure_t failure)
{
    t_scope;
    const char *bin_dir = t_fmt("%*pMbin", LSTR_FMT_ARG(z_tmpdir_g));
    lstr_t script = LSTR("#!/bin/sh\nexit 1\n");
    struct rlimit nproc;

    Z_ASSERT_N(mkdir_p(bin_dir, 0755));
    switch (failure) {
    case Z_GZIP_FAILS:
        /* Put a gzip that always fails first in PATH. */
        Z_ASSERT_N(xwrite_file_extended(
            t_fmt("%s/gzip", bin_dir), script.s, script.len,
            O_WRONLY | O_CREAT | O_TRUNC, 0755
        ));
        Z_ASSERT_N(
            setenv("PATH", t_fmt("%s:%s", bin_dir, getenv("PATH")), true)
        );
        break;

    case Z_GZIP_MISSING:
        /* Leave in PATH only a directory with no gzip. */
        Z_ASSERT_N(setenv("PATH", bin_dir, true));
        break;

    case Z_FORK_FAILS:
        Z_ASSERT_N(getrlimit(RLIMIT_NPROC, &nproc));
        nproc.rlim_cur = 0;
        Z_ASSERT_N(setrlimit(RLIMIT_NPROC, &nproc));
        break;
    }

    Z_HELPER_END;
}

/* Open a log whose compressions fail, then rotate it. Check that the
 * limits delete the file whose compression failed. */
static int z_check_failed_compression_deleted(
    z_compression_failure_t failure, int max_files, int max_total_size,
    int deleted_at_open
)
{
    t_scope;
    lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
    const char *oldest_gz = t_fmt("%s_19700101_000000.log.gz", path.s);
    const char *failed = t_fmt("%s_19700101_000001.log", path.s);
    const char *newer_gz = t_fmt("%s_19700101_000002.log.gz", path.s);
    const char *env_path = t_strdup(getenv("PATH"));
    struct rlimit nproc;
    log_file_t *log_file;

    _G.events[LOG_FILE_DELETE] = 0;

    /* With a total size limit of 1 MiB, only the file whose compression
     * fails goes past it. */
    Z_HELPER_RUN(z_create_file(oldest_gz, 256 << 10));
    Z_HELPER_RUN(z_create_file(failed, 2 << 20));
    Z_HELPER_RUN(z_create_file(newer_gz, 256 << 10));
    Z_HELPER_RUN(
        z_create_file(t_fmt("%s_19700101_000003.log", path.s), 1 << 10)
    );

    log_file = log_file_new(path.s, LOG_FILE_COMPRESS);
    log_file_set_maxfiles(log_file, max_files);
    log_file_set_maxtotalsize(log_file, max_total_size);
    log_file_set_file_cb(log_file, on_cb, NULL);

    Z_ASSERT_N(getrlimit(RLIMIT_NPROC, &nproc));
    Z_HELPER_RUN(z_make_compression_fail(failure));
    Z_ASSERT_N(log_file_open(log_file, false));
    Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], deleted_at_open);

    /* After the compression fails, the next rotation deletes the file. */
    el_loop();
    Z_ASSERT_N(log_file_rotate(log_file));
    el_loop();
    Z_ASSERT_N(setenv("PATH", env_path, true));
    Z_ASSERT_N(setrlimit(RLIMIT_NPROC, &nproc));
    Z_ASSERT_N(log_file_close(&log_file));

    Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], 2);
    Z_ASSERT_NEG(access(oldest_gz, F_OK));
    Z_ASSERT_NEG(access(failed, F_OK));
    Z_ASSERT_N(access(newer_gz, F_OK));

    Z_HELPER_END;
}

/* Rotate a log twice, so that the second rotation applies the limits
 * while the retry of a failed compression runs. Check that the limits
 * keep this file and the newer ones. */
static int z_check_retry_kept(int max_files, int max_total_size, int deleted)
{
    t_scope;
    lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
    const char *failed = t_fmt("%s_19700101_000001.log", path.s);
    const char *newer_gz = t_fmt("%s_19700101_000002.log.gz", path.s);
    const char *env_path = t_strdup(getenv("PATH"));
    log_file_t *log_file;

    _G.events[LOG_FILE_DELETE] = 0;

    Z_HELPER_RUN(
        z_create_file(t_fmt("%s_19700101_000000.log.gz", path.s), 256 << 10)
    );
    Z_HELPER_RUN(z_create_file(failed, 2 << 20));
    Z_HELPER_RUN(z_create_file(newer_gz, 256 << 10));
    Z_HELPER_RUN(
        z_create_file(t_fmt("%s_19700101_000003.log", path.s), 1 << 10)
    );

    log_file = log_file_new(path.s, LOG_FILE_COMPRESS);
    log_file_set_file_cb(log_file, on_cb, NULL);

    Z_HELPER_RUN(z_make_compression_fail(Z_GZIP_FAILS));
    Z_ASSERT_N(log_file_open(log_file, false));
    el_loop();

    /* The first rotation starts the retry, with no limit. */
    Z_ASSERT_N(log_file_rotate(log_file));
    log_file_set_maxfiles(log_file, max_files);
    log_file_set_maxtotalsize(log_file, max_total_size);

    /* A rotation in the same second does nothing. */
    while (time(NULL) <= log_file->open_date) {
        usleep(10000);
    }
    Z_ASSERT_N(log_file_rotate(log_file));
    Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], deleted);
    Z_ASSERT_N(access(failed, F_OK));
    Z_ASSERT_N(access(newer_gz, F_OK));

    el_loop();
    Z_ASSERT_N(setenv("PATH", env_path, true));
    Z_ASSERT_N(log_file_close(&log_file));

    Z_HELPER_END;
}

static int z_check_file_permission(const char *prefix, uint32_t mode)
{
    glob_t globbuf;
    char buf[PATH_MAX];
    struct stat st;

    snprintf(buf, sizeof(buf), "%s_????????_??????.log", prefix);
    Z_ASSERT_EQ(glob(buf, GLOB_BRACE, NULL, &globbuf), 0);

    Z_ASSERT_EQ(globbuf.gl_pathc, 1u);

    Z_ASSERT_EQ(stat(globbuf.gl_pathv[0], &st), 0);
    Z_ASSERT_EQ(st.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO), mode);

    Z_ASSERT_EQ(unlink(globbuf.gl_pathv[0]), 0);

    globfree(&globbuf);

    Z_HELPER_END;
}

Z_GROUP_EXPORT(file_log) {
#define RANDOM_DATA_SIZE (2 << 20)
#define NB_FILES 10

    Z_TEST(file_log_max_file_size) {
        t_scope;
        lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
        char *data = t_new_raw(char, RANDOM_DATA_SIZE);
        log_file_t *cfg;
        bool waiting = true;

        Z_TEST_FLAGS("redmine_43539");

        _G.events[LOG_FILE_DELETE] = 0;

        /* read random stuff to avoid perfect compression */
        {
            int fd = open("/dev/urandom", O_RDONLY);
            Z_ASSERT_EQ(read(fd, data, RANDOM_DATA_SIZE), RANDOM_DATA_SIZE);
            close(fd);
        }

        /* create dummy log file */
        for (int i = 0; i < NB_FILES; i++) {
            lstr_t name = t_lstr_fmt("%s_19700101_%06d.log", path.s, i);
            file_t *file = file_open(name.s, FILE_WRONLY | FILE_CREATE, 0666);

            file_write(file, data, RANDOM_DATA_SIZE);
            IGNORE(file_close(&file));
        }

        cfg = log_file_new(path.s, LOG_FILE_COMPRESS);
        log_file_set_maxtotalsize(cfg, 1);
        log_file_set_file_cb(cfg, on_cb, NULL);

        Z_ASSERT_EQ(log_file_open(cfg, false), 0);
        Z_ASSERT_EQ(log_file_close(&cfg), 0);

        /* for each gz file, check if uncompressed file is still here */
        while (waiting) {
            glob_t globbuf;
            char buf[PATH_MAX];
            char **fv;
            int fc, ret;
            struct stat st;

            snprintf(buf, sizeof(buf), "%s_????????_??????.log.gz", path.s);
            ret = glob(buf, GLOB_BRACE, NULL, &globbuf);
            if (ret == GLOB_NOMATCH) {
                continue;
            }
            Z_ASSERT_EQ(ret, 0);

            fv = globbuf.gl_pathv;
            fc = globbuf.gl_pathc;
            if (fc == NB_FILES - 1) {
                waiting = false;
                for (int i = 0; i < fc; i++) {
                    fv[i][strlen(fv[i]) - 3] = '\0';
                    if (stat(fv[i], &st) == 0) {
                        waiting = true;
                        break;
                    }
                }
            }
            globfree(&globbuf);
        }

        /* by calling log_file_open, we are sure that log_check_invariants
         * is called  */
        cfg = log_file_new(path.s, LOG_FILE_COMPRESS);
        log_file_set_maxtotalsize(cfg, 1);
        log_file_set_file_cb(cfg, on_cb, NULL);

        Z_ASSERT_EQ(log_file_open(cfg, false), 0);
        Z_ASSERT_EQ(log_file_close(&cfg), 0);

        /* last file may be reused */
        Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], NB_FILES - 1);

        /* Properly wait for gzip children termination. */
        el_loop();
    } Z_TEST_END;

#define NB_RECENT_FILES 3

    Z_TEST(file_log_max_file_age) {
        t_scope;
        lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
        char *data = t_new_raw(char, RANDOM_DATA_SIZE);
        log_file_t *cfg;
        time_t now = time(NULL);
        char date_buf[20];

        Z_TEST_FLAGS("redmine_97334");

        _G.events[LOG_FILE_DELETE] = 0;

        /* Read random stuff to avoid perfect compression. */
        {
            int fd = open("/dev/urandom", O_RDONLY);
            Z_ASSERT_EQ(read(fd, data, RANDOM_DATA_SIZE), RANDOM_DATA_SIZE);
            close(fd);
        }

        /* Retrieve the date from 1.5 years ago. */
        Z_ASSERT_GT(
            format_timestamp(
                "%Y%m%d", now - 47304000, NULL, date_buf, countof(date_buf)
            ),
            0
        );

        /* Create NB_FILES dummy log files that were created 1.5 years ago. */
        for (int i = 0; i < NB_FILES; i++) {
            lstr_t name = t_lstr_fmt("%s_%s_%06d.log", path.s, date_buf, i);
            file_t *file = file_open(name.s, FILE_WRONLY | FILE_CREATE, 0666);

            file_write(file, data, RANDOM_DATA_SIZE);
            IGNORE(file_close(&file));
        }

        /* Retrieve the current date. */
        Z_ASSERT_GT(
            format_timestamp(
                "%Y%m%d", now, NULL, date_buf, countof(date_buf)
            ),
            0
        );

        /* Create NB_RECENT_FILES recent dummy log files. */
        for (int i = 0; i < NB_RECENT_FILES; i++) {
            lstr_t name = t_lstr_fmt("%s_%s_%06d.log", path.s, date_buf, i);
            file_t *file = file_open(name.s, FILE_WRONLY | FILE_CREATE, 0666);

            file_write(file, data, RANDOM_DATA_SIZE);
            IGNORE(file_close(&file));
        }

        /* By calling log_file_open, we are sure that log_check_invariants is
         * called. */
        cfg = log_file_new(path.s, 0);
        log_file_set_max_file_age(cfg, 63072000); /* 730 days */
        log_file_set_file_cb(cfg, on_cb, NULL);

        Z_ASSERT_EQ(log_file_open(cfg, false), 0);
        Z_ASSERT_EQ(log_file_close(&cfg), 0);

        /* No log files should be deleted. */
        Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], 0);

        /* By calling log_file_open, we are sure that log_check_invariants is
         * called. */
        cfg = log_file_new(path.s, 0);
        log_file_set_max_file_age(cfg, 31536000); /* 365 days */
        log_file_set_rotate_delay(cfg, 31536000); /* 365 days */
        log_file_set_file_cb(cfg, on_cb, NULL);

        Z_ASSERT_EQ(log_file_open(cfg, false), 0);
        Z_ASSERT_EQ(log_file_close(&cfg), 0);

        /* No log files should be deleted because of the margin. */
        Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], 0);

        /* By calling log_file_open, we are sure that log_check_invariants is
         * called. */
        cfg = log_file_new(path.s, 0);
        log_file_set_max_file_age(cfg, 31536000); /* 365 days */
        log_file_set_file_cb(cfg, on_cb, NULL);

        Z_ASSERT_EQ(log_file_open(cfg, false), 0);
        Z_ASSERT_EQ(log_file_close(&cfg), 0);

        /* All 1.5 years old log files should have been deleted. */
        Z_ASSERT_EQ(_G.events[LOG_FILE_DELETE], NB_FILES);

        /* Properly wait for gzip children termination. */
        el_loop();
    } Z_TEST_END;
#undef NB_RECENT_FILES
#undef RANDOM_DATA_SIZE
#undef NB_FILES

    Z_TEST(file_log_name_of_compressed_file) {
        t_scope;
        lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
        time_t now = time(NULL);
        const char *names[10];
        log_file_t *log_file;

        Z_TEST_FLAGS("redmine_134261");

        /* After a backward clock step, the next seconds can have the
         * names of compressed files. */
        for (int i = 0; i < countof(names); i++) {
            time_t date = now + i;
            struct tm tm;

            localtime_r(&date, &tm);
            names[i] = t_fmt(
                "%s_" LOG_FILE_DATE_FMT ".log", path.s,
                LOG_FILE_DATE_FMT_ARG(tm)
            );
            Z_HELPER_RUN(z_create_file(t_fmt("%s.gz", names[i]), 1 << 10));
        }

        log_file = log_file_new(path.s, LOG_FILE_COMPRESS);
        Z_ASSERT_N(log_file_open(log_file, false));
        Z_ASSERT_N(log_file_close(&log_file));

        /* The new file takes no name of a compressed file. */
        for (int i = 0; i < countof(names); i++) {
            Z_ASSERT_NEG(access(names[i], F_OK));
        }
    } Z_TEST_END;

    Z_TEST(file_log_rotate_on_name_of_compressed_file) {
        t_scope;
        lstr_t path =
            t_lstr_fmt("%*pMtmp_rotate_log", LSTR_FMT_ARG(z_tmpdir_g));
        time_t now = time(NULL);
        log_file_t *log_file;

        Z_TEST_FLAGS("redmine_134261");

        for (int i = 0; i < 10; i++) {
            time_t date = now + i;
            struct tm tm;

            localtime_r(&date, &tm);
            Z_HELPER_RUN(z_create_file(
                t_fmt(
                    "%s_" LOG_FILE_DATE_FMT ".log.gz", path.s,
                    LOG_FILE_DATE_FMT_ARG(tm)
                ),
                1 << 10
            ));
        }

        _G.events[LOG_FILE_ROTATE] = 0;
        log_file = log_file_new(path.s, LOG_FILE_COMPRESS);
        log_file_set_maxsize(log_file, 100);
        log_file_set_file_cb(log_file, on_cb, NULL);
        Z_ASSERT_N(log_file_open(log_file, false));
        Z_ASSERT_EQ(log_file->open_date, now + 10);

        /* Until the open date, a rotation would reopen the same file. */
        for (int i = 0; i < 1000; i++) {
            Z_ASSERT_N(log_fprintf(log_file, "line %d\n", i));
        }
        Z_ASSERT_ZERO(_G.events[LOG_FILE_ROTATE]);
        Z_ASSERT_N(log_file_close(&log_file));
    } Z_TEST_END;

    Z_TEST(file_log_interrupted_compression) {
        t_scope;
        lstr_t path = t_lstr_fmt("%*pMtmp_log", LSTR_FMT_ARG(z_tmpdir_g));
        const char *rotated = t_fmt("%s_19700101_000000.log", path.s);
        const char *rotated_gz = t_fmt("%s.gz", rotated);
        log_file_t *log_file;

        Z_TEST_FLAGS("redmine_134261");

        /* A killed gzip leaves an incomplete .gz file next to the rotated
         * file. */
        Z_HELPER_RUN(z_create_file(rotated, 1 << 20));
        Z_HELPER_RUN(z_create_file(rotated_gz, 256 << 10));
        Z_HELPER_RUN(
            z_create_file(t_fmt("%s_19700101_000001.log", path.s), 1 << 10)
        );

        log_file = log_file_new(path.s, LOG_FILE_COMPRESS);
        Z_ASSERT_N(log_file_open(log_file, false));
        Z_ASSERT_N(log_file_close(&log_file));

        /* Wait for the end of gzip. */
        el_loop();

        /* gzip deletes the rotated file only if the compression succeeds. */
        Z_ASSERT_NEG(access(rotated, F_OK));
        Z_ASSERT_N(access(rotated_gz, F_OK));
    } Z_TEST_END;

    Z_TEST(file_log_max_total_size_failed_compression) {
        Z_TEST_FLAGS("redmine_134261");

        /* The open deletes no file: the limit does not count the
         * uncompressed file while it waits for its compression. */
        Z_HELPER_RUN(
            z_check_failed_compression_deleted(Z_GZIP_FAILS, 0, 1, 0)
        );
    } Z_TEST_END;

    Z_TEST(file_log_max_total_size_retry) {
        Z_TEST_FLAGS("redmine_134261");

        /* The limit does not count the file during its retry. */
        Z_HELPER_RUN(z_check_retry_kept(0, 1, 0));
    } Z_TEST_END;

    Z_TEST(file_log_missing_gzip) {
        Z_TEST_FLAGS("redmine_134261");

        /* If gzip cannot run, the compression fails too. */
        Z_HELPER_RUN(
            z_check_failed_compression_deleted(Z_GZIP_MISSING, 0, 1, 0)
        );
    } Z_TEST_END;

    Z_TEST(file_log_fork_failure) {
        Z_TEST_FLAGS("redmine_134261");

        if (geteuid() == 0) {
            Z_SKIP("root ignores RLIMIT_NPROC");
        }
        Z_HELPER_RUN(
            z_check_failed_compression_deleted(Z_FORK_FAILS, 0, 1, 0)
        );
    } Z_TEST_END;

    Z_TEST(file_log_max_files_failed_compression) {
        Z_TEST_FLAGS("redmine_134261");

        /* The open deletes only the oldest file, as maxFiles requires. */
        Z_HELPER_RUN(
            z_check_failed_compression_deleted(Z_GZIP_FAILS, 3, 0, 1)
        );
    } Z_TEST_END;

    Z_TEST(file_log_max_files_retry) {
        Z_TEST_FLAGS("redmine_134261");

        /* The limit deletes the oldest file, then stops at the file
         * during its retry. */
        Z_HELPER_RUN(z_check_retry_kept(3, 0, 1));
    } Z_TEST_END;

    Z_TEST(file_log_mode) {
        t_scope;
        lstr_t path;
        log_file_t *log_file;

        Z_TEST_FLAGS("redmine_52590");

        path = t_lstr_fmt("%*pMtmp_log_mode", LSTR_FMT_ARG(z_tmpdir_g));

        log_file = log_file_new(path.s, 0);
        Z_ASSERT_EQ(log_file_open(log_file, false), 0);
        Z_ASSERT_EQ(log_file_close(&log_file), 0);

        /* check default perm of file */
        Z_HELPER_RUN(z_check_file_permission(path.s, 0644u));

        log_file = log_file_new(path.s, 0);
        log_file_set_mode(log_file, 0640);
        Z_ASSERT_EQ(log_file_open(log_file, false), 0);
        Z_ASSERT_EQ(log_file_close(&log_file), 0);

        Z_HELPER_RUN(z_check_file_permission(path.s, 0640u));
    } Z_TEST_END;
} Z_GROUP_END;
