/*
 * app.h - Shared configuration, state structures, and module prototypes.
 *
 * Pipeline 1 (capture.c):
 *   rtspsrc -> rtph264depay -> h264parse -> avdec_h264 -> videoconvert -> videorate
 *   -> x264enc (CBR, 30fps, 1s GOP) -> h264parse -> tee
 *        t1 -> fakesink | t2 -> fakesink | t3 -> appsink -> [GQueue of GOPs]
 *
 * Pipeline 2 (recorder.c, per clip):
 *   appsrc (rebased PTS=0) -> h264parse -> mp4mux -> filesink
 */

#ifndef APP_H
#define APP_H

#include <glib.h>
#include <gst/gst.h>

/* ── Configuration (edit here to tune timing/encoding) ── */
#define DEFAULT_RTSP_URL   "rtsp://127.0.0.1:8554/cam"
#define DEFAULT_OUT_DIR    "./clips"
#define PRE_EVENT_SEC      5.0
#define POST_EVENT_SEC     10.0
#define TARGET_FPS         30
#define BITRATE_KBPS       2000
#define GOP_FRAMES         30            /* 1 keyframe/sec at 30fps */
#define MAX_BUFFER_BYTES   (32 * 1024 * 1024)
#define HEARTBEAT_MS       2500
#define MAX_EVENTS         32

/* ── Recording State Machine ── */
typedef enum {
    REC_IDLE,                            /* Buffering only; ready for a trigger */
    REC_RECORDING,                       /* Writing live frames to Pipeline 2 */
    REC_FINALIZING                       /* EOS sent; waiting for mp4mux moov flush */
} RecState;

/* One complete GOP: starts with an IDR keyframe followed by its P-frames. */
typedef struct {
    GstClockTime start_pts;
    gint64       start_wall_us;
    gsize        bytes;
    GPtrArray   *buffers;                /* ref-counted GstBuffer* */
} Gop;

/* Active Pipeline 2 recording session and timing metadata for one MP4 clip. */
typedef struct {
    GstElement  *pipeline, *appsrc;
    gchar        path[256], reason[64];
    GstClockTime base_pts, last_pts;
    gint64       start_wall_us, last_wall_us;
    guint64      frames;
    guint        ev_ids[MAX_EVENTS], ev_count;
    GstClockTime ev_pts[MAX_EVENTS];
    gint64       ev_wall_us[MAX_EVENTS];
} Rec;

/* Shared application context (fields guarded by app->lock across threads). */
typedef struct {
    const gchar *rtsp_url, *out_dir;
    GMainLoop   *loop;
    GMutex       lock;

    /* Capture Pipeline 1 */
    GstElement  *cap_pipe, *depay;
    gboolean     source_up, shutting_down, pending_next;
    gint64       last_frame_mono_us;

    /* Bounded GOP Pre-Event Ring Buffer */
    GQueue      *gops;
    GstCaps     *caps;
    GstClockTime latest_pts;
    gsize        buf_bytes;

    /* Active Recording Pipeline 2 & GLib Timer IDs */
    RecState     state;
    Rec         *rec;
    guint        next_ev_id, watchdog_id, heartbeat_id, stdin_id;
} App;

/* ── gop_buffer.c: Bounded GOP ring buffer (caller holds app->lock) ── */
void     gop_clear(App *app);
gdouble  gop_buffered_sec(const App *app);
void     gop_push(App *app, GstBuffer *buf, GstCaps *caps, gint64 wall_us);

/* ── recorder.c: Static Pipeline 2 (appsrc -> mp4mux -> filesink) ── */
Rec     *rec_start(App *app, guint ev_id, gint64 wall_us);
void     rec_push(Rec *r, GstBuffer *buf, gint64 wall_us);

/* ── events.c: Event triggers, 10s watchdog, overlap extend & heartbeat ── */
void     trigger_event(App *app);
void     finalize_rec(App *app, const gchar *reason);
void     on_source_lost(App *app, const gchar *reason);
gboolean on_heartbeat(gpointer data);

/* ── capture.c: Static Pipeline 1 (rtspsrc -> x264enc -> tee -> appsink) ── */
gboolean start_capture(App *app);

#endif /* APP_H */
