#ifndef XREAL_FM_PROBE_H
#define XREAL_FM_PROBE_H

struct probe_result {
    int playable;         /* 1 = player can play it, 0 = unsupported */
    int width;
    int height;
    char codec[32];       /* e.g. h264, hevc, vp9 */
    char reason[128];     /* human-readable Russian reason when playable == 0 */
};

/* Performs a fast header-only probe in an isolated child process using the
 * glasses' FFmpeg libraries (the same ones xreal_miniplay uses).
 * Checks container, video stream presence, decoder availability, 1080p limit,
 * and unsupported codec profiles (native AV1, 10-bit HEVC, still images). */
int probe_video_file(const char *path, struct probe_result *out);

#endif
