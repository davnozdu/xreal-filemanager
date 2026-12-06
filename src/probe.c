#define _GNU_SOURCE
#include "probe.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    MAX_VIDEO_WIDTH  = 1920,
    MAX_VIDEO_HEIGHT = 1080,
    PROBE_TIMEOUT_S  = 5,
};

/* Minimal opaque FFmpeg function signatures (no struct layout dependency). */
typedef int (*fn_av_dict_set)(void **pm, const char *key, const char *value, int flags);
typedef void (*fn_av_dict_free)(void **m);
typedef int (*fn_avformat_open_input)(void **ps, const char *url, const void *fmt, void **options);
typedef int (*fn_avformat_find_stream_info)(void *ic, void **options);
typedef int (*fn_av_find_best_stream)(void *ic, int type, int wanted, int related,
                                      const void **decoder_ret, int flags);
typedef void (*fn_av_dump_format)(void *ic, int index, const char *url, int is_output);
typedef void (*fn_avformat_close_input)(void **s);
typedef const void *(*fn_avcodec_find_decoder_by_name)(const char *name);

static void *dlopen_any(const char *const *paths) {
    for (int i = 0; paths[i]; i++) {
        void *h = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) return h;
    }
    return NULL;
}

static int is_image_demuxer(const char *dump) {
    /* Input #0, image2, from '...'  or jpeg_pipe / png_pipe / webp_pipe / bmp_pipe */
    const char *p = strstr(dump, "Input #0, ");
    if (!p) return 0;
    p += 10;
    const char *end = strstr(p, ", from ");
    if (!end) return 0;
    char fmt[128];
    size_t len = (size_t)(end - p);
    if (len >= sizeof(fmt)) len = sizeof(fmt) - 1;
    memcpy(fmt, p, len);
    fmt[len] = '\0';

    if (strstr(fmt, "image2") || strstr(fmt, "_pipe") || !strcmp(fmt, "gif")) return 1;
    return 0;
}

static void parse_video_line(const char *dump, int *w_out, int *h_out, int *is_10bit) {
    *w_out = 0;
    *h_out = 0;
    *is_10bit = 0;

    const char *p = dump;
    while ((p = strstr(p, "Video:")) != NULL) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[512];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';

        if (strstr(line, "10le") || strstr(line, "10be") || strstr(line, "p010")) {
            *is_10bit = 1;
        }

        /* Find ", WxH" pattern (e.g. ", 1920x1080") */
        for (char *q = line; *q; q++) {
            if ((q == line || q[-1] == ' ' || q[-1] == ',') && isdigit((unsigned char)*q)) {
                char *x = q;
                long w = strtol(q, &x, 10);
                if (*x == 'x' && isdigit((unsigned char)x[1])) {
                    char *end = NULL;
                    long h = strtol(x + 1, &end, 10);
                    if (w >= 64 && w <= 16384 && h >= 64 && h <= 16384 &&
                        (*end == '\0' || *end == ' ' || *end == ',' || *end == '[')) {
                        *w_out = (int)w;
                        *h_out = (int)h;
                        return;
                    }
                }
            }
        }
        p += 6;
    }
}

static void probe_in_child(const char *path, int res_fd) {
    struct probe_result res;
    memset(&res, 0, sizeof(res));
    snprintf(res.reason, sizeof(res.reason), "Unsupported format");

    /* Load all 5 FFmpeg libraries in dependency order (same as /usrdata/opt/ffmpeg60/preload) */
    static const char *const util_paths[] = {
        "/usrdata/opt/ffmpeg60/lib/libavutil.so.58",
        "/usrdata/pilot/bin/libavutil.so.58",
        "libavutil.so.58",
#ifdef __APPLE__
        "/opt/homebrew/lib/libavutil.dylib",
        "/usr/local/lib/libavutil.dylib",
#endif
        NULL
    };
    static const char *const swr_paths[] = {
        "/usrdata/opt/ffmpeg60/lib/libswresample.so.4",
        "/usrdata/pilot/bin/libswresample.so.4",
        "libswresample.so.4",
#ifdef __APPLE__
        "/opt/homebrew/lib/libswresample.dylib",
        "/usr/local/lib/libswresample.dylib",
#endif
        NULL
    };
    static const char *const sws_paths[] = {
        "/usrdata/opt/ffmpeg60/lib/libswscale.so.7",
        "/usrdata/pilot/bin/libswscale.so.7",
        "libswscale.so.7",
#ifdef __APPLE__
        "/opt/homebrew/lib/libswscale.dylib",
        "/usr/local/lib/libswscale.dylib",
#endif
        NULL
    };
    static const char *const codec_paths[] = {
        "/usrdata/opt/ffmpeg60/lib/libavcodec.so.60",
        "/usrdata/pilot/bin/libavcodec.so.60",
        "libavcodec.so.60",
#ifdef __APPLE__
        "/opt/homebrew/lib/libavcodec.dylib",
        "/usr/local/lib/libavcodec.dylib",
#endif
        NULL
    };
    static const char *const fmt_paths[] = {
        "/usrdata/opt/ffmpeg60/lib/libavformat.so.60",
        "/usrdata/pilot/bin/libavformat.so.60",
        "libavformat.so.60",
#ifdef __APPLE__
        "/opt/homebrew/lib/libavformat.dylib",
        "/usr/local/lib/libavformat.dylib",
#endif
        NULL
    };

    void *h_util = dlopen_any(util_paths);
    (void)dlopen_any(swr_paths);
    (void)dlopen_any(sws_paths);
    void *h_codec = dlopen_any(codec_paths);
    void *h_fmt = dlopen_any(fmt_paths);
    if (!h_util || !h_codec || !h_fmt) {
        snprintf(res.reason, sizeof(res.reason), "FFmpeg libraries not found");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    fn_av_dict_set p_dict_set = (fn_av_dict_set)dlsym(h_util, "av_dict_set");
    fn_av_dict_free p_dict_free = (fn_av_dict_free)dlsym(h_util, "av_dict_free");
    fn_avformat_open_input p_open = (fn_avformat_open_input)dlsym(h_fmt, "avformat_open_input");
    fn_avformat_find_stream_info p_info = (fn_avformat_find_stream_info)dlsym(h_fmt, "avformat_find_stream_info");
    fn_av_find_best_stream p_best = (fn_av_find_best_stream)dlsym(h_fmt, "av_find_best_stream");
    fn_av_dump_format p_dump = (fn_av_dump_format)dlsym(h_fmt, "av_dump_format");
    fn_avformat_close_input p_close = (fn_avformat_close_input)dlsym(h_fmt, "avformat_close_input");
    fn_avcodec_find_decoder_by_name p_dec_name = (fn_avcodec_find_decoder_by_name)dlsym(h_codec, "avcodec_find_decoder_by_name");

    if (!p_dict_set || !p_dict_free || !p_open || !p_info || !p_best || !p_dump || !p_close) {
        snprintf(res.reason, sizeof(res.reason), "Incompatible FFmpeg version");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    /* Keep the probe fast & lightweight (short header read, even over NFS) */
    void *opts = NULL;
    p_dict_set(&opts, "probesize", "524288", 0);        /* 512 KB */
    p_dict_set(&opts, "analyzeduration", "1500000", 0); /* 1.5 s */

    void *fmt = NULL;
    if (p_open(&fmt, path, NULL, &opts) < 0) {
        p_dict_free(&opts);
        snprintf(res.reason, sizeof(res.reason), "Unsupported container format");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }
    p_dict_free(&opts);

    if (p_info(fmt, NULL) < 0) {
        p_close(&fmt);
        snprintf(res.reason, sizeof(res.reason), "Cannot read stream info");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    /* AVMEDIA_TYPE_VIDEO == 0 */
    const void *decoder = NULL;
    int vidx = p_best(fmt, 0, -1, -1, &decoder, 0);
    if (vidx < 0) {
        p_close(&fmt);
        snprintf(res.reason, sizeof(res.reason), "No video stream in file");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }
    if (!decoder) {
        p_close(&fmt);
        snprintf(res.reason, sizeof(res.reason), "Unsupported video codec");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    /* First field of struct AVCodec is always `const char *name` */
    const char *cname = *(const char *const *)decoder;
    if (cname && cname[0]) snprintf(res.codec, sizeof(res.codec), "%s", cname);

    /* Reject native FFmpeg AV1 unless libdav1d/libaom-av1 is present (matches xreal_miniplay) */
    if (cname && strcmp(cname, "av1") == 0) {
        int has_sw_av1 = p_dec_name && (p_dec_name("libdav1d") || p_dec_name("libaom-av1"));
        if (!has_sw_av1) {
            p_close(&fmt);
            snprintf(res.reason, sizeof(res.reason), "AV1 codec is not supported");
            (void)!write(res_fd, &res, sizeof(res));
            _exit(0);
        }
    }

    /* Capture av_dump_format stderr into a pipe to inspect container, resolution, bit depth */
    int dpipe[2];
    char dump[4096] = "";
    if (pipe(dpipe) == 0) {
        int saved_err = dup(STDERR_FILENO);
        dup2(dpipe[1], STDERR_FILENO);
        close(dpipe[1]);
        p_dump(fmt, 0, path, 0);
        fflush(stderr);
        if (saved_err >= 0) {
            dup2(saved_err, STDERR_FILENO);
            close(saved_err);
        }
        ssize_t n = read(dpipe[0], dump, sizeof(dump) - 1);
        if (n > 0) dump[n] = '\0';
        close(dpipe[0]);
    }
    p_close(&fmt);

    if (is_image_demuxer(dump)) {
        snprintf(res.reason, sizeof(res.reason), "Image file, not a video");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    int is_10bit = 0;
    parse_video_line(dump, &res.width, &res.height, &is_10bit);

    if (res.width > MAX_VIDEO_WIDTH || res.height > MAX_VIDEO_HEIGHT) {
        snprintf(res.reason, sizeof(res.reason), "Resolution %dx%d exceeds 1080p", res.width, res.height);
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    if (cname && strcmp(cname, "hevc") == 0 && is_10bit) {
        snprintf(res.reason, sizeof(res.reason), "HEVC 10-bit is not supported");
        (void)!write(res_fd, &res, sizeof(res));
        _exit(0);
    }

    res.playable = 1;
    res.reason[0] = '\0';
    (void)!write(res_fd, &res, sizeof(res));
    _exit(0);
}

int probe_video_file(const char *path, struct probe_result *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->reason, sizeof(out->reason), "Unsupported format");

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
        snprintf(out->reason, sizeof(out->reason), "File unavailable or empty");
        return 0;
    }

    int pfd[2];
    if (pipe(pfd) != 0) return 0;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return 0;
    }
    if (pid == 0) {
        close(pfd[0]);
        alarm(PROBE_TIMEOUT_S);
        probe_in_child(path, pfd[1]);
        _exit(1);
    }
    close(pfd[1]);

    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    int status = 0;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        if (ts1.tv_sec - ts0.tv_sec >= PROBE_TIMEOUT_S + 1) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            close(pfd[0]);
            snprintf(out->reason, sizeof(out->reason), "Probe timed out");
            return 0;
        }
        usleep(20000);
    }

    struct probe_result got;
    ssize_t n = read(pfd[0], &got, sizeof(got));
    close(pfd[0]);
    if (n == (ssize_t)sizeof(got)) {
        *out = got;
        return out->playable;
    }
    snprintf(out->reason, sizeof(out->reason), "Format probe error");
    return 0;
}
