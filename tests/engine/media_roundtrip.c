/* Exercise both encoders and read every frame back with the packaged FFmpeg.
 * No browser, Python extension or system media tools are needed. */
#include <stdio.h>
#include <zebkit/media_tools.h>
#include <zebkit/vendor/ffmpeg.h>

#include "media_probe.h"

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s clip.webm output.mp4\n", argv[0]);
        return 2;
    }
    const char *args[] = {"-i", argv[1], "-c:v", "h264", "-c:a", "aac", argv[2]};
    char *error = NULL;
    if (zebkit_ffmpeg(sizeof args / sizeof *args, args, NULL, NULL, &error)) {
        fprintf(stderr, "encode failed: %s\n", error ? error : "unknown error");
        zebkit_free(error);
        return 1;
    }
    probe_t p = probe(argv[2]);
    printf("decoded %d video and %d audio frames, %d errors\n",
           p.video_frames, p.audio_frames, p.errors);
    return !(p.ok && p.streams == 2 && p.video == AV_CODEC_ID_H264 &&
             p.audio == AV_CODEC_ID_AAC && p.video_frames == 192 &&
             p.audio_frames > 0 && p.errors == 0);
}
