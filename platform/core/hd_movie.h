#ifndef KH_HD_MOVIE_H
#define KH_HD_MOVIE_H

#include "paths.h"
#include <stddef.h>
#include <stdint.h>

#define KH_MOVIE_DIR KH_DATA_DIR "/movie"

typedef struct {
    int first, end, x, y, u, v, w, h;
    int fade_in, fade_out;
} MovieSubtitleLine;

typedef struct {
    MovieSubtitleLine *lines;
    size_t count;
    unsigned texture;
    int picture_w, picture_h, atlas_w, atlas_h, rate;
    uint64_t start_ms;
} MovieSubtitles;

/* Game thread requests playback. The display thread owns AvPlayer and GL. */
int kh_hd_movie_begin(const char *native_path);
const uint8_t *kh_hd_movie_story(const char *key, const uint8_t *start,
                                 const uint8_t *command, const uint8_t *target);
int kh_hd_movie_available(const char *stem);
int kh_hd_movie_theater(const char *stem);
int kh_hd_movie_theater_active(void);
void kh_hd_movie_stop(int cancel);
void kh_hd_movie_service(void);
void video_draw_movie(const void *pixels, unsigned width, unsigned height,
                      const MovieSubtitles *subtitles, uint64_t time_ms);

#endif
