// Distributed under GPLv3 only as specified in repository's root LICENSE file

// Direct wlr-screencopy capture client.
//
// Captures the current Wayland output via the wlr-screencopy-unstable-v1
// protocol (the same mechanism `grim` uses) and feeds it to AAServer's video
// pipeline through the gst-shm socket (/tmp/aacs_mixer by default).
//
// Unlike the old portal-based feeder (xdg-desktop-portal-wlr + PipeWire) this
// client requests copies on its own cadence instead of depending on the
// compositor's damage signals. Consequences:
//   - a static desktop still yields fresh captures, so the headunit is never
//     frozen on a stale frame after an application is closed;
//   - there is no long-lived portal/PipeWire stream that can wedge, leak
//     nodes, or silently stop delivering frames;
//   - recovery is simply "exit and let the daemon restart us".
//
// The copies are caches of the composite at the moment of the request, so a
// capture nearly always succeeds and never waits on damage.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#include <wayland-client.h>

#include <glib.h>
#include <gst/gst.h>

#include "zwlr-screencopy-protocol.h"

// ---------------------------------------------------------------------------
// configuration (CLI takes precedence over environment)
// ---------------------------------------------------------------------------
static int cfg_width = 0;    // 0 = infer from captured frame, feed through
static int cfg_height = 0;
static int cfg_fps = 30;
static const char *cfg_socket = "/tmp/aacs_mixer";

// ---------------------------------------------------------------------------
// wayland objects
// ---------------------------------------------------------------------------
static struct wl_display *wl_d = NULL;
static struct wl_shm *wl_shm = NULL;
static struct zwlr_screencopy_manager_v1 *sc_manager = NULL;
static struct wl_output *sc_output = NULL;

static int pool_fd = -1;
static void *pool_data = NULL;
static size_t pool_size = 0;
static struct wl_buffer *sc_buffer = NULL;

static uint32_t cap_format = 0;  // wl_shm/DRM pixel format from the compositor
static uint32_t cap_width = 0;
static uint32_t cap_height = 0;
static uint32_t cap_stride = 0;
static int have_geometry = 0;
static int have_buffer_done = 1;  // protocol v3
static int cap_y_invert = 0;

// ---------------------------------------------------------------------------
// gstreamer
// ---------------------------------------------------------------------------
static GstElement *pipeline = NULL;
static GstElement *appsrc = NULL;
static GstClockTime inter_frame_dur = 0;
static GstClockTime last_pts = 0;
static int gst_caps_set = 0;

// ---------------------------------------------------------------------------
// capture pacing / state
// ---------------------------------------------------------------------------
static struct zwlr_screencopy_frame_v1 *active_frame = NULL;
static int capture_busy = 0;
static gint64 last_request_at = 0;
static gint64 last_ready_at = 0;
static int fatal = 0;

static GMainLoop *main_loop = NULL;

// Real monotonic clock in nanoseconds, used to timestamp captured frames with
// their true capture time. The old code stamped every frame with a fixed
// last_pts += 1/fps counter, which drifts away from wall time whenever the
// real capture rate is not exactly cfg_fps (the compositor round-trip makes it
// ~28-30 fps), and the headunit / shm consumer then keeps scheduling the
// stream further and further behind (seconds of growing lag).
static GstClockTime mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (GstClockTime)ts.tv_sec * GST_SECOND + (GstClockTime)ts.tv_nsec;
}
static GstClockTime pts_base_ns = 0;

static void quit(void);
static void request_capture(void);

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------
static void die(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  exit(1);
}

static gint64 now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (gint64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void quit(void) {
  if (main_loop)
    g_main_loop_quit(main_loop);
}

// ---------------------------------------------------------------------------
// gstreamer pipeline: appsrc ! videoconvert ! videoscale ! videorate !
//                      capsfilter(BGRA WxH@fps) ! shmsink
// ---------------------------------------------------------------------------
static void set_shmsink_size(GObject *obj) {
  GParamSpec *ps =
      g_object_class_find_property(G_OBJECT_GET_CLASS(obj), "shm-size");
  if (!ps)
    return;
  GType t = G_PARAM_SPEC_VALUE_TYPE(ps);
  GValue v = G_VALUE_INIT;
  g_value_init(&v, t);
  guint64 size = (guint64)cfg_width * cfg_height * 4 * 22;
  if (t == G_TYPE_UINT)
    g_value_set_uint(&v, (guint)size);
  else if (t == G_TYPE_ULONG)
    g_value_set_ulong(&v, (gulong)size);
  else
    g_value_set_int64(&v, (gint64)size);
  g_object_set_property(obj, "shm-size", &v);
  g_value_unset(&v);
}

static int setup_gst(void) {
  GstCaps *shm_caps;
  GstElement *videoconvert, *videoscale, *videorate, *capsfilter, *shmsink;

  unlink(cfg_socket);

  pipeline = gst_pipeline_new("capture-pipeline");
  appsrc = gst_element_factory_make("appsrc", "appsrc");
  videoconvert = gst_element_factory_make("videoconvert", "videoconvert");
  videoscale = gst_element_factory_make("videoscale", "videoscale");
  videorate = gst_element_factory_make("videorate", "videorate");
  capsfilter = gst_element_factory_make("capsfilter", "capsfilter");
  shmsink = gst_element_factory_make("shmsink", "shmsink");

  if (!pipeline || !appsrc || !videoconvert || !videoscale || !videorate ||
      !capsfilter || !shmsink) {
    fprintf(stderr, "aacsscreencast: failed to create GStreamer elements\n");
    return -1;
  }

  g_object_set(appsrc, "format", GST_FORMAT_TIME, "is-live", TRUE,
               "do-timestamp", FALSE, NULL);
  g_object_set(shmsink, "socket-path", cfg_socket, "wait-for-connection",
               FALSE, NULL);
  set_shmsink_size(G_OBJECT(shmsink));

  shm_caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT,
      cfg_width, "height", G_TYPE_INT, cfg_height, "framerate",
      GST_TYPE_FRACTION, cfg_fps, 1, NULL);
  g_object_set(capsfilter, "caps", shm_caps, NULL);
  gst_caps_unref(shm_caps);

  gst_bin_add_many(GST_BIN(pipeline), appsrc, videoconvert, videoscale,
                   videorate, capsfilter, shmsink, NULL);
  if (!gst_element_link_many(appsrc, videoconvert, videoscale, videorate,
                             capsfilter, shmsink, NULL)) {
    fprintf(stderr, "aacsscreencast: failed to link capture pipeline\n");
    return -1;
  }

  if (gst_element_set_state(pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    fprintf(stderr, "aacsscreencast: pipeline failed to start\n");
    return -1;
  }

  inter_frame_dur = GST_SECOND / cfg_fps;
  return 0;
}

// ---------------------------------------------------------------------------
// wl_shm buffer / pool for the captured frame
// ---------------------------------------------------------------------------
static int ensure_shm_buffer(void) {
  size_t sz;
  if (sc_buffer)
    return 0;
  sz = (size_t)cap_stride * cap_height;
  pool_fd = memfd_create("aacsscreencast", MFD_CLOEXEC);
  if (pool_fd < 0 || ftruncate(pool_fd, (off_t)sz) < 0) {
    if (pool_fd >= 0)
      close(pool_fd);
    pool_fd = -1;
    return -1;
  }
  pool_data = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, pool_fd, 0);
  if (pool_data == MAP_FAILED) {
    close(pool_fd);
    pool_fd = -1;
    pool_data = NULL;
    return -1;
  }
  pool_size = sz;

  struct wl_shm_pool *pool = wl_shm_create_pool(wl_shm, pool_fd, (gint)sz);
  sc_buffer = wl_shm_pool_create_buffer(pool, 0, cap_width, cap_height,
                                        cap_stride, cap_format);
  wl_shm_pool_destroy(pool);
  return sc_buffer ? 0 : -1;
}

static void set_appsrc_caps(void) {
  if (gst_caps_set)
    return;
  // Map the wl_shm/DRM fourcc the compositor reported to the GStreamer caps
  // string that matches the actual byte order in memory, so videoconvert can
  // convert it to the BGRA that the rest of the pipeline expects. The common
  // case on wlroots is XBGR8888 ("XB24"), whose on-memory order is R,G,B,X.
  static const char *fmt = "BGRA";
  switch (cap_format) {
    case 0x34324258: // XBGR8888 (memory: R,G,B,X)
      fmt = "RGBx";
      break;
    case 0x34325258: // XRGB8888 (memory: B,G,R,X)
      fmt = "BGRx";
      break;
    case 0x34324241: // ABGR8888 (memory: R,G,B,A)
      fmt = "RGBA";
      break;
    case 0x34325241: // ARGB8888 (memory: B,G,R,A)
      fmt = "BGRA";
      break;
  }
  GstCaps *caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, fmt, "width", G_TYPE_INT,
      (gint)cap_width, "height", G_TYPE_INT, (gint)cap_height, "framerate",
      GST_TYPE_FRACTION, cfg_fps, 1, NULL);
  fprintf(stderr, "aacsscreencast: appsrc caps %s %dx%d@%d\n", fmt,
          cap_width, cap_height, cfg_fps);
  g_object_set(appsrc, "caps", caps, NULL);
  gst_caps_unref(caps);
  gst_caps_set = 1;
}

static void push_frame(void) {
  guint width = cap_width;
  guint height = cap_height;
  GstBuffer *buf;
  GstMapInfo map;
  const uint8_t *src;
  uint8_t *dst;
  guint row = width * 4;
  guint y;
  GstFlowReturn ret = GST_FLOW_OK;

  if (!have_geometry)
    return;

  set_appsrc_caps();

  buf = gst_buffer_new_and_alloc((gsize)row * height);
  if (!gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
    gst_buffer_unref(buf);
    return;
  }
  src = (const uint8_t *)pool_data;
  dst = (uint8_t *)map.data;
  for (y = 0; y < height; y++) {
    guint srcy = cap_y_invert ? (height - 1 - y) : y;
    memcpy(dst + (gsize)row * y, src + (gsize)cap_stride * srcy, row);
  }
  gst_buffer_unmap(buf, &map);

  {
    GstClockTime t = mono_ns();
    if (pts_base_ns == 0)
      pts_base_ns = t;
    last_pts = t - pts_base_ns;
  }

  GST_BUFFER_PTS(buf) = last_pts;
  GST_BUFFER_DURATION(buf) = inter_frame_dur;

  g_signal_emit_by_name(appsrc, "push-buffer", buf, &ret);
  gst_buffer_unref(buf);
  if (ret != GST_FLOW_OK && ret != GST_FLOW_FLUSHING)
    fprintf(stderr, "aacsscreencast: appsink push failed: %d\n", ret);
}

// ---------------------------------------------------------------------------
// wlr-screencopy frame listener
// ---------------------------------------------------------------------------
static void frame_handle_buffer(void *data,
                                struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t format, uint32_t width,
                                uint32_t height, uint32_t stride) {
  cap_format = format;
  cap_width = width;
  cap_height = height;
  cap_stride = stride;
  have_geometry = 1;
  if (!have_buffer_done) {
    // Protocol v1: no buffer_done event, copy right after buffer info.
    if (ensure_shm_buffer() == 0)
      zwlr_screencopy_frame_v1_copy(frame, sc_buffer);
  }
}

static void frame_handle_linux_dmabuf(void *data,
                                      struct zwlr_screencopy_frame_v1 *frame,
                                      uint32_t format, uint32_t width,
                                      uint32_t height) {
  // wl_shm is always supported; dmabuf offers are ignored.
}

static void frame_handle_buffer_done(void *data,
                                     struct zwlr_screencopy_frame_v1 *frame) {
  if (!have_geometry)
    return;
  if (ensure_shm_buffer() != 0) {
    fprintf(stderr, "aacsscreencast: cannot create wl_shm buffer\n");
    fatal = 1;
    return;
  }
  zwlr_screencopy_frame_v1_copy(frame, sc_buffer);
  wl_display_flush(wl_d);
}

static void frame_handle_flags(void *data,
                               struct zwlr_screencopy_frame_v1 *frame,
                               uint32_t flags) {
  cap_y_invert = !!(flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT);
}

static void frame_handle_ready(void *data,
                               struct zwlr_screencopy_frame_v1 *frame,
                               uint32_t tv_sec_hi, uint32_t tv_sec_lo,
                               uint32_t tv_nsec) {
  (void)tv_sec_hi;
  (void)tv_sec_lo;
  (void)tv_nsec;
  push_frame();
  last_ready_at = now_ms();
  zwlr_screencopy_frame_v1_destroy(frame);
  active_frame = NULL;
  capture_busy = 0;
}

static void frame_handle_failed(void *data,
                                struct zwlr_screencopy_frame_v1 *frame) {
  zwlr_screencopy_frame_v1_destroy(frame);
  active_frame = NULL;
  capture_busy = 0;
}

static void frame_handle_damage(void *data,
                                struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t x, uint32_t y, uint32_t width,
                                uint32_t height) {
  // Ignored: only `copy` (full frame, not copy_with_damage) is used.
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = frame_handle_buffer,
    .linux_dmabuf = frame_handle_linux_dmabuf,  // since v3
    .buffer_done = frame_handle_buffer_done,    // since v3
    .flags = frame_handle_flags,
    .ready = frame_handle_ready,
    .failed = frame_handle_failed,
    .damage = frame_handle_damage,  // since v2
};

// ---------------------------------------------------------------------------
// output listener (geometry only used for logging/sanity)
// ---------------------------------------------------------------------------
static void output_handle_geometry(void *data, struct wl_output *output,
                                   int32_t x, int32_t y,
                                   int32_t physical_width,
                                   int32_t physical_height, int32_t subpixel,
                                   const char *make, const char *model,
                                   int32_t transform) {}
static void output_handle_mode(void *data, struct wl_output *output,
                               uint32_t flags, int32_t width, int32_t height,
                               int32_t refresh) {
  if (!(flags & WL_OUTPUT_MODE_CURRENT))
    return;
  fprintf(stderr, "aacsscreencast: output is %dx%d\n", width, height);
}
static void output_handle_done(void *data, struct wl_output *output) {}
static void output_handle_scale(void *data, struct wl_output *output,
                                int32_t factor) {}

static const struct wl_output_listener output_listener = {
    .geometry = output_handle_geometry,
    .mode = output_handle_mode,
    .done = output_handle_done,
    .scale = output_handle_scale,
};

// ---------------------------------------------------------------------------
// registry
// ---------------------------------------------------------------------------
static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface,
                                   uint32_t version) {
  if (strcmp(interface, wl_shm_interface.name) == 0) {
    wl_shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) ==
             0) {
    uint32_t v = version < 3 ? version : 3;
    sc_manager = (struct zwlr_screencopy_manager_v1 *)wl_registry_bind(
        registry, name, &zwlr_screencopy_manager_v1_interface, v);
    have_buffer_done = (v >= 3);
  } else if (strcmp(interface, wl_output_interface.name) == 0) {
    if (!sc_output) {
      sc_output = wl_registry_bind(registry, name, &wl_output_interface,
                                   version < 3 ? version : 3);
      wl_output_add_listener(sc_output, &output_listener, NULL);
    }
  }
}

static void registry_handle_global_remove(void *data, struct wl_registry *reg,
                                          uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

// ---------------------------------------------------------------------------
// capture pacing
// ---------------------------------------------------------------------------
static void request_capture(void) {
  if (capture_busy || !sc_manager || !sc_output || fatal)
    return;
  // Pace on the re-request path so the compositor is asked at most once per
  // frame interval even though every ready() immediately re-enters here.
  if (now_ms() - last_request_at < 1000LL / cfg_fps)
    return;
  capture_busy = 1;
  last_request_at = now_ms();
  active_frame =
      zwlr_screencopy_manager_v1_capture_output(sc_manager, 1, sc_output);
  zwlr_screencopy_frame_v1_add_listener(active_frame, &frame_listener, NULL);
  wl_display_flush(wl_d);
}

static gboolean pacing_tick(gpointer unused) {
  request_capture();
  return G_SOURCE_CONTINUE;
}

// A broken capture (e.g. the output disappeared mid-copy) would otherwise
// hang us forever; exit so the daemon restarts us.
static gboolean watchdog_tick(gpointer unused) {
  gint64 now = now_ms();
  gint64 since;
  if (capture_busy) {
    since = now - last_request_at;
    if (since > 15000) {
      fprintf(stderr,
              "aacsscreencast: no answer for %" G_GINT64_FORMAT
              "ms, exiting for daemon restart\n",
              since);
      fatal = 1;
      quit();
    }
  } else if (have_geometry && last_ready_at != 0 && now - last_ready_at > 15000) {
    fprintf(stderr, "aacsscreencast: no successful capture for 15s, "
                    "exiting for daemon restart\n");
    fatal = 1;
    quit();
  }
  return G_SOURCE_CONTINUE;
}

static gboolean wl_fd_ready(GIOChannel *source, GIOCondition cond,
                            gpointer data) {
  if (cond & (G_IO_HUP | G_IO_ERR)) {
    fprintf(stderr, "aacsscreencast: wayland connection lost\n");
    quit();
    return G_SOURCE_REMOVE;
  }
  if (cond & G_IO_IN) {
    // Never use wl_display_dispatch() here: it blocks polling for more data
    // and would starve the GLib main loop. Read whatever is available now and
    // dispatch only what was actually received.
    if (wl_display_prepare_read(wl_d) == 0) {
      wl_display_read_events(wl_d);
      wl_display_dispatch_pending(wl_d);
      wl_display_flush(wl_d);
    } else {
      // EAGAIN: events are already buffered locally, dispatch them.
      wl_display_dispatch_pending(wl_d);
    }
  }
  request_capture();
  wl_display_flush(wl_d);
  return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
static void usage(const char *prog) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -w, --width=N     mixer width (default: env AACS_WIDTH=1280)\n"
          "  -h, --height=N    mixer height (default: env AACS_HEIGHT=480)\n"
          "  -f, --fps=N       capture/mixer frame rate "
          "(default: env AACS_FPS=30)\n"
          "  -s, --socket=PATH gst-shm socket path "
          "(default: env AACS_MIXER_SOCKET=/tmp/aacs_mixer)\n",
          prog);
  exit(1);
}

static void parse_argv(int argc, char **argv) {
  static const struct option longopts[] = {
      {"width", required_argument, 0, 'w'},
      {"height", required_argument, 0, 'h'},
      {"fps", required_argument, 0, 'f'},
      {"socket", required_argument, 0, 's'},
      {"help", no_argument, 0, '?'},
      {0, 0, 0, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "w:h:f:s:?", longopts, NULL)) != -1) {
    switch (c) {
    case 'w':
      cfg_width = atoi(optarg);
      break;
    case 'h':
      cfg_height = atoi(optarg);
      break;
    case 'f':
      cfg_fps = atoi(optarg);
      break;
    case 's':
      cfg_socket = optarg;
      break;
    default:
      usage(argv[0]);
    }
  }
}

static void cleanup(void) {
  if (sc_buffer)
    wl_buffer_destroy(sc_buffer);
  if (pool_data && pool_fd >= 0)
    munmap(pool_data, pool_size);
  if (pool_fd >= 0)
    close(pool_fd);
  if (sc_manager)
    zwlr_screencopy_manager_v1_destroy(sc_manager);
  if (sc_output)
    wl_output_destroy(sc_output);
  if (wl_shm)
    wl_shm_destroy(wl_shm);
  if (wl_d)
    wl_display_disconnect(wl_d);
  if (pipeline) {
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
  }
}

int main(int argc, char **argv) {
  struct wl_registry *registry;
  const char *env;

  parse_argv(argc, argv);

  if ((env = getenv("AACS_WIDTH")))
    cfg_width = atoi(env);
  if ((env = getenv("AACS_HEIGHT")))
    cfg_height = atoi(env);
  if ((env = getenv("AACS_FPS")))
    cfg_fps = atoi(env);
  if ((env = getenv("AACS_MIXER_SOCKET")))
    cfg_socket = env;

  if (cfg_width <= 0)
    cfg_width = 1280;
  if (cfg_height <= 0)
    cfg_height = 480;
  if (cfg_fps <= 0)
    cfg_fps = 30;

  gst_init(&argc, &argv);

  wl_d = wl_display_connect(NULL);
  if (!wl_d)
    die("aacsscreencast: cannot connect to Wayland (WAYLAND_DISPLAY=%s)",
        getenv("WAYLAND_DISPLAY") ?: "(unset)");

  registry = wl_display_get_registry(wl_d);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(wl_d);
  wl_registry_destroy(registry);

  if (!wl_shm || !sc_manager)
    die("aacsscreencast: missing required globals (wl_shm=%s screencopy=%s)",
        wl_shm ? "yes" : "no", sc_manager ? "yes" : "no");
  if (!sc_output)
    die("aacsscreencast: no wl_output to capture");

  if (setup_gst() != 0)
    die("aacsscreencast: pipeline setup failed");

  main_loop = g_main_loop_new(g_main_context_default(), FALSE);

  GIOChannel *wlio = g_io_channel_unix_new(wl_display_get_fd(wl_d));
  g_io_add_watch(wlio, G_IO_IN | G_IO_HUP | G_IO_ERR, wl_fd_ready, NULL);
  g_io_channel_unref(wlio);
  g_timeout_add((guint)(1000 / cfg_fps), pacing_tick, NULL);
  g_timeout_add(2000, watchdog_tick, NULL);

  fprintf(stderr, "aacsscreencast: capturing to %s (%dx%d@%d)\n", cfg_socket,
          cfg_width, cfg_height, cfg_fps);

  g_main_loop_run(main_loop);
  cleanup();
  return fatal ? 1 : 0;
}