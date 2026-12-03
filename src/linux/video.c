#include "lazy.h"

#include <civue/gfx.h>
#include <civue/video.h>
#include <civue/window.h>

#include <civue_lazy_libraries.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

// gstreamer is taken by the first video: every one of its functions called
// here.
#define GST_FUNCTIONS(X)              \
  X(gst_app_sink_pull_preroll)        \
  X(gst_app_sink_pull_sample)         \
  X(gst_app_sink_set_callbacks)       \
  X(gst_app_src_end_of_stream)        \
  X(gst_app_src_push_buffer)          \
  X(gst_app_src_set_callbacks)        \
  X(gst_buffer_map)                   \
  X(gst_buffer_new_allocate)          \
  X(gst_buffer_set_size)              \
  X(gst_buffer_unmap)                 \
  X(gst_bus_pop)                      \
  X(gst_bus_set_sync_handler)         \
  X(gst_caps_new_simple)              \
  X(gst_element_factory_make)         \
  X(gst_element_get_bus)              \
  X(gst_element_get_static_pad)       \
  X(gst_element_query)                \
  X(gst_element_query_duration)       \
  X(gst_element_query_position)       \
  X(gst_element_seek_simple)          \
  X(gst_element_set_state)            \
  X(gst_init_check)                   \
  X(gst_is_initialized)               \
  X(gst_message_parse_buffering)      \
  X(gst_message_parse_error)          \
  X(gst_mini_object_unref)            \
  X(gst_object_unref)                 \
  X(gst_pad_add_probe)                \
  X(gst_query_new_buffering)          \
  X(gst_query_parse_buffering_range)  \
  X(gst_sample_get_buffer)            \
  X(gst_sample_get_caps)              \
  X(gst_video_frame_map)              \
  X(gst_video_frame_unmap)            \
  X(gst_video_info_from_caps)

GST_FUNCTIONS(CIVUE_LAZY_FUNCTION)

// playbin's flags, which its header keeps to itself: the picture, the sound,
// the volume done in software, and a download kept on disk as it plays.
enum : u32 {
  PLAY_VIDEO = 1 << 0,
  PLAY_AUDIO = 1 << 1,
  PLAY_SOFT_VOLUME = 1 << 4,
  PLAY_DOWNLOAD = 1 << 7,
};

struct civue_video {
  GstElement *player;
  GstElement *sink;
  GstBus *bus;
  bool loop, ended, wanted, failed, ready;
  // a stream waits for data, paused meanwhile.
  bool buffering;
  bool muted;
  f32 volume;

  // the picture the streaming thread last made, taken by the next frame.
  pthread_mutex_t lock;
  GstSample *next;

  civue_gfx *gfx;
  civue_texture texture;
  u32 width, height;

  // the app's bytes, read by a thread of its own: their length first, which
  // playbin waits for before it starts, then what appsrc asks for. a read that
  // waits on appsrc's thread would hold a seek, and the window with it.
  const civue_video_source *source;
  void *file;
  pthread_t fetching;
  _Atomic(u8) described;
  bool started;
  uint64_t size;
  // an ogg file, given in the small parts appsrc asks for.
  bool ogg;

  // under `reads`: where the bytes appsrc gave last end, and the newest read
  // it asked for, `serial`, which the thread took. `open` until it was pushed
  // or a flush let it go, the bytes of where a seek left would play where it
  // went.
  pthread_mutex_t reads;
  pthread_cond_t asked;
  GstAppSrc *src;
  uint64_t left;
  uint64_t ask_at;
  usize ask_len;
  u64 serial, taken;
  bool open, quit;
  // the same as `left`, for the main thread to ask how far from there the
  // bytes came.
  _Atomic(uint64_t) reading;
  atomic_bool broken;
};

enum : u8 { DESCRIBING, DESCRIBED, UNDESCRIBED };

// whether gstreamer is there and started.
static bool gst_loaded;
static pthread_once_t gst_once = PTHREAD_ONCE_INIT;

static void start_gst() {
  static const char *const libraries[] = {CIVUE_GSTREAMER_LIBRARIES, nullptr};
  static const civue__lazy_symbol symbols[] = {
    GST_FUNCTIONS(CIVUE_LAZY_SYMBOL)};

  gst_loaded = civue__lazy_load(libraries, symbols, countof(symbols)) &&
               gst_init_check(nullptr, nullptr, nullptr);
}

// a picture is due: kept for the frame the window is asked for. on a
// streaming thread.
static GstFlowReturn keep(civue_video *v, GstSample *sample) {
  if (!sample) {
    return GST_FLOW_OK;
  }

  pthread_mutex_lock(&v->lock);
  GstSample *old = v->next;
  v->next = sample;
  pthread_mutex_unlock(&v->lock);

  if (old) {
    gst_sample_unref(old);
  }

  civue_window_wake();
  return GST_FLOW_OK;
}

static GstFlowReturn new_sample(GstAppSink *sink, void *data) {
  return keep(data, gst_app_sink_pull_sample(sink));
}

// the picture a paused video shows, the first one or a seek's.
static GstFlowReturn new_preroll(GstAppSink *sink, void *data) {
  return keep(data, gst_app_sink_pull_preroll(sink));
}

// libav decodes a frame on each core at once and holds them all, 35 MB more
// than two threads for a 1080p video. two keep up with what a chat plays.
static void added(GstBin *, GstBin *, GstElement *e, void *) {
  const char *name = GST_OBJECT_NAME(e);

  if (name && strncmp(name, "avdec_", 6) == 0 &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(e), "max-threads")) {
    g_object_set(e, "max-threads", 2, nullptr);
  }
}

// what the player has to say is read by the next frame. on any thread.
static GstBusSyncReply posted(GstBus *, GstMessage *, void *) {
  civue_window_wake();
  return GST_BUS_PASS;
}

static void set_state(civue_video *v) {
  // playbin reads the bytes' length when it starts, only known once described.
  if (v->file && !v->started) {
    return;
  }

  gst_element_set_state(v->player, v->wanted && !v->buffering
                                     ? GST_STATE_PLAYING
                                     : GST_STATE_PAUSED);
}

// reads what appsrc asked for, until the video goes.
static void fetch_all(civue_video *v) {
  pthread_mutex_lock(&v->reads);

  while (!v->quit) {
    if (!v->open || v->taken == v->serial) {
      pthread_cond_wait(&v->asked, &v->reads);
      continue;
    }

    u64 serial = v->taken = v->serial;
    uint64_t at = v->ask_at;
    usize want = v->ask_len;
    pthread_mutex_unlock(&v->reads);

    GstBuffer *buffer = gst_buffer_new_allocate(nullptr, want, nullptr);
    GstMapInfo map;
    usize got = 0;
    bool mapped = buffer && gst_buffer_map(buffer, &map, GST_MAP_WRITE);
    bool failed = !mapped;

    // what came, appsrc pushing takes fewer bytes than it asked for.
    if (mapped) {
      int64_t n = v->source->read(v->source->ctx, v->file, at, map.data, want);
      failed = n < 0;
      got = n > 0 ? (usize)n : 0;
    }

    if (mapped) {
      gst_buffer_unmap(buffer, &map);
    }

    pthread_mutex_lock(&v->reads);

    // a flush, a seek or another ask came meanwhile.
    if (serial != v->serial || !v->open || at != v->left || v->quit) {
      if (buffer) {
        gst_buffer_unref(buffer);
      }

      continue;
    }

    v->open = false;

    if (failed || got == 0) {
      if (buffer) {
        gst_buffer_unref(buffer);
      }

      atomic_store(&v->broken, failed);
      gst_app_src_end_of_stream(v->src);
      continue;
    }

    gst_buffer_set_size(buffer, (gssize)got);
    GST_BUFFER_OFFSET(buffer) = at;
    GST_BUFFER_OFFSET_END(buffer) = at + got;
    gst_app_src_push_buffer(v->src, buffer);
  }

  pthread_mutex_unlock(&v->reads);
}

static bool make_player(civue_video *v, const char *url);

// starting gstreamer and making playbin's elements would take the main thread
// up to 60 ms.
static void *fetch(void *data) {
  civue_video *v = data;
  pthread_once(&gst_once, start_gst);

  char type[CIVUE_VIDEO_TYPE_MAX] = {};
  uint64_t size = 0;
  bool ok = gst_loaded && make_player(v, "appsrc://") &&
            v->source->describe(v->source->ctx, v->file, &size, type);

  v->size = size;

  // the first bytes came with the length, they are at hand.
  u8 magic[4] = {};
  usize got = 0;

  while (ok && size >= 4 && got < 4) {
    int64_t n = v->source->read(v->source->ctx, v->file, got, magic + got,
                                4 - got);

    if (n <= 0) {
      break;
    }

    got += (usize)n;
  }

  v->ogg = got == 4 && !memcmp(magic, "OggS", 4);

  if (ok) {
    gst_element_set_state(v->player, GST_STATE_PAUSED);
  }

  atomic_store(&v->described, ok ? DESCRIBED : UNDESCRIBED);
  civue_window_wake();

  if (ok) {
    fetch_all(v);
  }

  return nullptr;
}

// what the player asks for from where the bytes it took end, pushed later by
// the thread reading it. on the streaming thread.
static void need_data(GstAppSrc *src, guint length, void *data) {
  civue_video *v = data;
  // appsrc asks for 4 KiB at a time. oggdemux goes on with the buffer it has
  // once it decided to seek, and takes its pages for where it seeks to: given
  // more than a few at once, an ogg file starts and ends near its end.
  usize want = v->ogg ? length : MAX(length, 64 << 10);

  pthread_mutex_lock(&v->reads);

  if (v->left >= v->size) {
    gst_app_src_end_of_stream(src);
  }
  else {
    want = MIN(want, v->size - v->left);
    bool coming = v->open && v->ask_at == v->left && v->ask_len == want;

    if (!coming) {
      v->serial++;
      v->ask_at = v->left;
      v->ask_len = want;
      v->open = true;
      pthread_cond_signal(&v->asked);
    }
  }

  pthread_mutex_unlock(&v->reads);
}

static gboolean seek_data(GstAppSrc *, guint64 offset, void *data) {
  civue_video *v = data;
  pthread_mutex_lock(&v->reads);
  v->left = offset;
  atomic_store(&v->reading, offset);
  pthread_mutex_unlock(&v->reads);
  return true;
}

// a seek flushes before appsrc asks from where it goes, the bytes read for
// where it was are not pushed.
static GstPadProbeReturn flushed(GstPad *, GstPadProbeInfo *, void *data) {
  civue_video *v = data;
  pthread_mutex_lock(&v->reads);
  v->open = false;
  pthread_mutex_unlock(&v->reads);
  return GST_PAD_PROBE_OK;
}

// a buffer appsrc gave. one it was given and a flush dropped never comes
// here, the next read starts where this one ends.
static GstPadProbeReturn gave(GstPad *, GstPadProbeInfo *info, void *data) {
  civue_video *v = data;
  GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);

  pthread_mutex_lock(&v->reads);
  v->left = GST_BUFFER_OFFSET_END(buffer);
  atomic_store(&v->reading, v->left);
  pthread_mutex_unlock(&v->reads);
  return GST_PAD_PROBE_OK;
}

// playbin made the appsrc the bytes go through.
static void source_setup(GstElement *, GstElement *src, void *data) {
  civue_video *v = data;

  // pushed rather than pulled: appsrc keeps a buffer pulled reads left after a
  // flush, and typefind pulling peeks at the end and the middle of the file.
  g_object_set(src, "stream-type", GST_APP_STREAM_TYPE_SEEKABLE, "format",
               GST_FORMAT_BYTES, "size", (gint64)v->size, nullptr);

  pthread_mutex_lock(&v->reads);
  v->src = (GstAppSrc *)src;
  pthread_mutex_unlock(&v->reads);

  GstAppSrcCallbacks calls = {.need_data = need_data, .seek_data = seek_data};
  gst_app_src_set_callbacks(v->src, &calls, v, nullptr);

  GstPad *pad = gst_element_get_static_pad(src, "src");

  if (pad) {
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, gave, v, nullptr);
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_FLUSH, flushed, v,
                      nullptr);
    gst_object_unref(pad);
  }
}

// the player, its picture sink and its bus, for `v`.
static bool make_player(civue_video *v, const char *url) {
  GstElement *player = gst_element_factory_make("playbin", nullptr);
  GstElement *sink = gst_element_factory_make("appsink", nullptr);

  if (!player || !sink) {
    LOG("video: gstreamer has no playbin or appsink");

    if (player) {
      gst_object_unref(player);
    }

    if (sink) {
      gst_object_unref(sink);
    }

    return false;
  }

  // pictures come as rgba at the times they are due, the late ones dropped.
  GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING,
                                      "RGBA", nullptr);
  g_object_set(sink, "caps", caps, "max-buffers", 1, "drop", true, "sync", true,
               nullptr);
  gst_caps_unref(caps);

  GstAppSinkCallbacks calls = {.new_preroll = new_preroll,
                               .new_sample = new_sample};
  gst_app_sink_set_callbacks((GstAppSink *)sink, &calls, v, nullptr);

  // the app's bytes are read as they are needed, nothing is downloaded ahead.
  u32 flags = PLAY_VIDEO | PLAY_AUDIO | PLAY_SOFT_VOLUME;
  g_object_set(player, "uri", url, "video-sink", sink, "flags",
               v->file ? flags : flags | PLAY_DOWNLOAD, nullptr);
  g_signal_connect(player, "deep-element-added", G_CALLBACK(added), nullptr);

  if (v->file) {
    g_signal_connect(player, "source-setup", G_CALLBACK(source_setup), v);
  }

  v->player = player;
  v->sink = sink;
  v->bus = gst_element_get_bus(player);
  gst_bus_set_sync_handler(v->bus, posted, nullptr, nullptr);
  return true;
}

// the sound as asked, once the player is the main thread's.
static void set_sound(civue_video *v) {
  g_object_set(v->player, "mute", v->muted, "volume", (gdouble)v->volume,
               nullptr);
}

civue_video *civue_video_new(const char *url, const civue_video_options *o) {
  if (!url) {
    return nullptr;
  }

  const civue_video_source *source = o ? o->source : nullptr;
  void *file = source ? source->open(source->ctx, url) : nullptr;

  if (!file) {
    pthread_once(&gst_once, start_gst);

    if (!gst_loaded || !gst_is_initialized()) {
      return nullptr;
    }
  }

  civue_video *v = own_new(sizeof(civue_video));
  v->loop = o && o->loop;
  v->muted = o && o->muted;
  v->volume = 1;
  v->wanted = o && o->autoplay;
  v->file = file;
  v->source = file ? source : nullptr;
  pthread_mutex_init(&v->lock, nullptr);
  pthread_mutex_init(&v->reads, nullptr);
  pthread_cond_init(&v->asked, nullptr);

  bool made = file ? pthread_create(&v->fetching, nullptr, fetch, v) == 0
                   : make_player(v, url);

  if (!made) {
    if (file) {
      source->close(source->ctx, file);
      v->file = nullptr;
    }

    civue_video_free(v);
    return nullptr;
  }

  if (!file) {
    set_sound(v);
    set_state(v);
  }

  return v;
}

void civue_video_free(civue_video *v) {
  if (!v) {
    return;
  }

  // the reads end before the appsrc they push to goes.
  if (v->file) {
    v->source->stop(v->source->ctx, v->file);
    pthread_mutex_lock(&v->reads);
    v->quit = true;
    pthread_cond_signal(&v->asked);
    pthread_mutex_unlock(&v->reads);
    pthread_join(v->fetching, nullptr);
  }

  // the streaming threads are stopped before what they write to goes.
  if (v->player) {
    gst_element_set_state(v->player, GST_STATE_NULL);
  }

  if (v->file) {
    v->source->close(v->source->ctx, v->file);
  }

  if (v->player) {
    gst_bus_set_sync_handler(v->bus, nullptr, nullptr, nullptr);
    gst_object_unref(v->bus);
    gst_object_unref(v->player);
  }

  if (v->next) {
    gst_sample_unref(v->next);
  }

  if (v->texture != 0 && v->gfx) {
    civue_gfx_free_texture(v->gfx, v->texture);
  }

  pthread_mutex_destroy(&v->lock);
  pthread_mutex_destroy(&v->reads);
  pthread_cond_destroy(&v->asked);
  own_free(v);
}

static void seek_to(civue_video *v, f64 seconds) {
  gst_element_seek_simple(v->player, GST_FORMAT_TIME,
                          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
                          (gint64)(MAX(seconds, 0) * GST_SECOND));
}

// what the player posted since the last frame.
static void read_bus(civue_video *v) {
  for (GstMessage *m; (m = gst_bus_pop(v->bus)); gst_message_unref(m)) {
    switch (GST_MESSAGE_TYPE(m)) {
      case GST_MESSAGE_ERROR: {
        GError *err = nullptr;
        gst_message_parse_error(m, &err, nullptr);
        LOG("video: %s", err ? err->message : "failed");
        g_clear_error(&err);
        v->failed = true;
        gst_element_set_state(v->player, GST_STATE_NULL);
        break;
      }

      case GST_MESSAGE_EOS:
        if (v->loop) {
          seek_to(v, 0);
        }
        else {
          v->ended = true;
          v->wanted = false;
          set_state(v);
        }

        break;

      case GST_MESSAGE_ASYNC_DONE:
        v->ready = true;
        break;

      case GST_MESSAGE_BUFFERING: {
        // a stream plays once enough of it came. a live one never pauses.
        gint percent = 0;
        gst_message_parse_buffering(m, &percent);

        bool buffering = percent < 100;

        if (buffering != v->buffering) {
          v->buffering = buffering;
          set_state(v);
        }

        break;
      }

      default:
        break;
    }
  }
}

// the newest picture as the texture: an image of civue's own, which the cpu
// draws when it has the time and the gpu otherwise.
static void take_picture(civue_video *v) {
  pthread_mutex_lock(&v->lock);
  GstSample *sample = v->next;
  v->next = nullptr;
  pthread_mutex_unlock(&v->lock);

  if (!sample) {
    return;
  }

  GstVideoInfo info;
  GstVideoFrame frame;
  GstCaps *caps = gst_sample_get_caps(sample);
  GstBuffer *buffer = gst_sample_get_buffer(sample);

  if (caps && buffer && gst_video_info_from_caps(&info, caps) &&
      gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ)) {
    u32 w = (u32)GST_VIDEO_FRAME_WIDTH(&frame);
    u32 h = (u32)GST_VIDEO_FRAME_HEIGHT(&frame);
    const u8 *pixels = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);
    usize stride = (usize)GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
    u8 *packed = nullptr;

    // rows longer than their pixels are packed first.
    if (stride != (usize)w * 4) {
      packed = xmalloc((usize)w * h * 4);

      for (u32 y = 0; y < h; y++) {
        memcpy(packed + (usize)y * w * 4, pixels + y * stride, (usize)w * 4);
      }

      pixels = packed;
    }

    if (v->texture != 0) {
      civue_gfx_free_texture(v->gfx, v->texture);
    }

    v->texture = civue_gfx_upload_image(v->gfx, w, h, pixels);
    v->width = w;
    v->height = h;
    free(packed);
    gst_video_frame_unmap(&frame);
  }

  gst_sample_unref(sample);
}

static f64 seconds_of(gint64 t) {
  return t > 0 ? (f64)t / GST_SECOND : 0;
}

civue_video_info civue_video_frame(civue_ui *ui, civue_video *v) {
  if (!v) {
    return (civue_video_info){.state = CIVUE_VIDEO_FAILED};
  }

  if (ui->gfx && v->gfx != ui->gfx) {
    v->gfx = ui->gfx;
  }

  if (v->file && !v->started && !v->failed) {
    u8 described = atomic_load(&v->described);
    v->failed = described == UNDESCRIBED;
    v->started = described == DESCRIBED;

    if (v->started) {
      set_sound(v);
      set_state(v);
    }
  }

  v->failed = v->failed || atomic_load(&v->broken);

  // the player is the fetching thread's until it started.
  if (v->file && !v->started && !v->failed) {
    return (civue_video_info){.state = CIVUE_VIDEO_LOADING,
                              .playing = v->wanted,
                              .stalled = v->wanted,
                              .muted = v->muted,
                              .volume = v->volume};
  }

  if (v->player) {
    read_bus(v);
  }

  if (v->failed) {
    return (civue_video_info){.state = CIVUE_VIDEO_FAILED,
                              .texture = v->texture,
                              .width = v->width,
                              .height = v->height};
  }

  if (v->gfx) {
    take_picture(v);
  }

  gint64 at = 0, length = 0;

  // a query waits on the streaming thread while the player first prerolls.
  if (v->ready) {
    gst_element_query_position(v->player, GST_FORMAT_TIME, &at);
    gst_element_query_duration(v->player, GST_FORMAT_TIME, &length);
  }

  f64 duration = seconds_of(length);
  // a file on disk is all there, a download says how far it got.
  f64 buffered = duration;

  if (v->file && v->source->held && v->size > 0) {
    // the app's bytes past where the player reads, as if the video took the
    // same bytes each second.
    uint64_t held = v->source->held(v->source->ctx, v->file,
                                    atomic_load(&v->reading));
    buffered = duration * (f64)MIN(held, v->size) / (f64)v->size;
    // what plays came, the guess aside.
    buffered = MAX(buffered, seconds_of(at));
  }
  else if (!v->file && v->ready) {
    GstQuery *q = gst_query_new_buffering(GST_FORMAT_PERCENT);

    if (gst_element_query(v->player, q)) {
      gint64 stop = 0;
      gst_query_parse_buffering_range(q, nullptr, nullptr, &stop, nullptr);

      if (stop >= 0) {
        buffered = duration * (f64)stop / GST_FORMAT_PERCENT_MAX;
      }
    }

    gst_query_unref(q);
  }

  return (civue_video_info){
    .state = v->ready ? CIVUE_VIDEO_READY : CIVUE_VIDEO_LOADING,
    .texture = v->texture,
    .width = v->width,
    .height = v->height,
    .time = seconds_of(at),
    .duration = duration,
    .buffered = buffered,
    .playing = v->wanted,
    .stalled = v->wanted && (v->buffering || !v->ready),
    .ended = v->ended,
    .muted = v->muted,
    .volume = v->volume,
  };
}

void civue_video_play(civue_video *v) {
  if (!v || v->failed) {
    return;
  }

  if (v->ended) {
    v->ended = false;
    seek_to(v, 0);
  }

  v->wanted = true;
  set_state(v);
}

void civue_video_pause(civue_video *v) {
  if (!v || v->failed) {
    return;
  }

  v->wanted = false;
  set_state(v);
}

void civue_video_seek(civue_video *v, double to) {
  // before it starts, a seek would wait for the thread starting it.
  if (!v || v->failed || (v->file && !v->started)) {
    return;
  }

  v->ended = false;
  seek_to(v, to);
}

void civue_video_set_muted(civue_video *v, bool muted) {
  if (v) {
    v->muted = muted;

    if (!v->file || v->started) {
      g_object_set(v->player, "mute", muted, nullptr);
    }
  }
}

void civue_video_set_volume(civue_video *v, float volume) {
  if (v) {
    v->volume = CLAMP(volume, 0.0f, 1.0f);

    if (!v->file || v->started) {
      g_object_set(v->player, "volume", (gdouble)v->volume, nullptr);
    }
  }
}

void civue_video_set_loop(civue_video *v, bool loop) {
  if (v) {
    v->loop = loop;
  }
}
