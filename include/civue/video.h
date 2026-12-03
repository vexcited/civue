#ifndef CIVUE_VIDEO_H
#define CIVUE_VIDEO_H

#include <civue/ui.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================== */
/* a video from an url, played by the system with its sound, its picture a    */
/* texture to draw. AVFoundation on macos, GStreamer on linux, where a build  */
/* without it has civue_video_new answer nullptr and the rest take it.        */
/* everything here runs on the main thread.                                   */
/*                                                                            */
/*   civue_video *v = civue_video_new(url, &(civue_video_options){.loop = 1});*/
/*   ... each frame it shows:                                                 */
/*   civue_video_info i = civue_video_frame(ui, v);                           */
/*   if (i.texture != 0) civue_image(ui, i.texture, rect, ...);               */
/* ========================================================================== */

typedef struct civue_video civue_video;

constexpr size_t CIVUE_VIDEO_TYPE_MAX = 64;

// the bytes of a video, read by the app with its own http client rather than
// by the system's. the player reads them as it plays, from any offset, on
// threads of its own. only `open`, `held` and `stop` are called from the main
// thread, and only they must not block.
typedef struct {
  void *ctx;
  // starts reading `url` and answers what the others take. null leaves the
  // url to the system.
  void *(*open)(void *ctx, const char *url);
  // waits for the length of the file in bytes and its media type, such as
  // video/mp4, into `type`, empty when the server gave none. false when the
  // url gave nothing.
  bool (*describe)(void *ctx, void *file, uint64_t *size,
                   char type[static CIVUE_VIDEO_TYPE_MAX]);
  // waits for some of the `len` bytes at `offset` and copies them to `out`.
  // answers how many came, 0 at the end and -1 when it failed or stopped.
  // reads of one file may run at once, from several threads.
  int64_t (*read)(void *ctx, void *file, uint64_t offset, void *out,
                  size_t len);
  // how far the bytes from `offset` already came, `offset` when none did,
  // for how much of the video is loaded where the system cannot tell. may
  // be null. from the main thread, so it must not block.
  uint64_t (*held)(void *ctx, void *file, uint64_t offset);
  // makes what waits on `file` fail at once, and every call after. the video
  // is going.
  void (*stop)(void *ctx, void *file);
  // frees `file` once nothing runs on it, from any thread, maybe after
  // civue_video_free returned.
  void (*close)(void *ctx, void *file);
} civue_video_source;

typedef struct {
  // starts playing as soon as it can.
  bool autoplay;
  // starts again from the start once it ends.
  bool loop;
  bool muted;
  // where the bytes come from, the system's own loading when null. it lives
  // as long as the videos that use it.
  const civue_video_source *source;
} civue_video_options;

typedef enum : uint8_t {
  // nothing is known of it yet.
  CIVUE_VIDEO_LOADING,
  CIVUE_VIDEO_READY,
  // the url gave nothing the system can play.
  CIVUE_VIDEO_FAILED,
} civue_video_state;

typedef struct {
  civue_video_state state;
  // the picture due now and its pixels, 0 before the first one.
  civue_texture texture;
  uint32_t width, height;
  // in seconds, `duration` 0 while unknown. `buffered` is how far from the
  // start it is loaded.
  double time, duration, buffered;
  // asked to play, and waiting for data to do so.
  bool playing, stalled;
  // it reached its end and stopped there, never true when it loops.
  bool ended;
  bool muted;
  float volume;
} civue_video_info;

// starts loading `url` at once, an http one or a file:// one, through the
// options' source when it takes it.
civue_video *civue_video_new(const char *url, const civue_video_options *o);
void civue_video_free(civue_video *v);

// what it shows now, for a frame that draws it. while it plays or loads it
// asks for the frames it needs.
civue_video_info civue_video_frame(civue_ui *ui, civue_video *v);

// playing a video that ended starts it again.
void civue_video_play(civue_video *v);
void civue_video_pause(civue_video *v);
void civue_video_seek(civue_video *v, double seconds);
void civue_video_set_muted(civue_video *v, bool muted);
// from 0 to 1.
void civue_video_set_volume(civue_video *v, float volume);
void civue_video_set_loop(civue_video *v, bool loop);

#ifdef __cplusplus
}
#endif

#endif
