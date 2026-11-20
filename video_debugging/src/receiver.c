/*
 * receiver.c - H.264/RTP/UDP receiver with toggleable packet loss and Cairo OSD backlog.
 *
 * Usage: ./udp_receiver [-p port] [-d secs] [-l loss] [-s seed]
 *                       [-w backlog_ms] [-f none|leaky|optimized]
 *                       [-c csv] [-o snap_dir] [-r mp4] [-v]
 */

#include <cairo.h>
#include <glib-unix.h>
#include <gst/gst.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define RING_SZ 4096

typedef enum { FIX_NONE, FIX_LEAKY, FIX_OPTIMIZED } FixMode;
typedef struct { GstClockTime pts; gint64 rx_us; gboolean used; } Stamp;

typedef struct {
    GstElement *pipe, *jb, *proc_q;
    GMainLoop  *loop;
    GMutex      lock;
    FILE       *csv;

    /* Config */
    gdouble      loss_prob, backlog_ms;
    FixMode      fix;
    const gchar *snap_dir, *record_mp4;

    /* Counters & timing */
    gint64       start_us, last_tick_us, last_drop_us;
    guint64      rtp_in, rtp_drop, rx_frames, q_out, disp_frames;
    guint64      prev_rx, prev_disp, tick_cnt, tot_cnt;
    gdouble      tick_sum, tick_max, tot_sum, tot_max;
    guint        max_q;
    gint         sec, snaps;

    /* Packet-loss -> clean IDR recovery tracking */
    gboolean     corrupt, stopping;
    gdouble      corrupt_t, rec_sum, rec_max;
    guint64      clean_idrs, recoveries;

    Stamp        ring[RING_SZ];
    gint         ring_i;
} Recv;

/* Helper to attach a buffer probe to any named element/pad. */
static void add_probe(GstElement *pipe, const gchar *elem, const gchar *pad_name,
                      GstPadProbeCallback cb, gpointer data) {
    GstElement *e = gst_bin_get_by_name(GST_BIN(pipe), elem);
    GstPad *p = gst_element_get_static_pad(e, pad_name);
    gst_pad_add_probe(p, GST_PAD_PROBE_TYPE_BUFFER, cb, data, NULL);
    gst_object_unref(p);
    gst_object_unref(e);
}

/* Drops RTP packets deterministically after 150-packet warmup (lets initial IDR lock). */
static GstPadProbeReturn on_udp_src(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad; (void)info;
    Recv *r = (Recv *)data;
    gboolean drop = FALSE;

    g_mutex_lock(&r->lock);
    r->rtp_in++;
    if (r->loss_prob > 0.0 && r->rtp_in > 150 && ((gdouble)rand() / ((gdouble)RAND_MAX + 1.0)) < r->loss_prob) {
        drop = TRUE;
        r->rtp_drop++;
        r->last_drop_us = g_get_monotonic_time();
        if (r->start_us && !r->corrupt) {
            r->corrupt = TRUE;
            r->corrupt_t = (gdouble)(r->last_drop_us - r->start_us) / 1e6;
        }
    }
    g_mutex_unlock(&r->lock);
    return drop ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

/* Records frame arrival time right after rtpjitterbuffer. */
static GstPadProbeReturn on_jb_src(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad;
    Recv *r = (Recv *)data;
    GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!b || !GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(b))) return GST_PAD_PROBE_OK;

    g_mutex_lock(&r->lock);
    r->ring[r->ring_i] = (Stamp){ GST_BUFFER_PTS(b), g_get_monotonic_time(), TRUE };
    r->ring_i = (r->ring_i + 1) % RING_SZ;
    g_mutex_unlock(&r->lock);
    return GST_PAD_PROBE_OK;
}

/* Detects clean IDR frames entering avdec_h264 to measure corruption recovery time. */
static GstPadProbeReturn on_dec_sink(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad;
    Recv *r = (Recv *)data;
    GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!b || GST_BUFFER_FLAG_IS_SET(b, GST_BUFFER_FLAG_DELTA_UNIT) ||
        GST_BUFFER_FLAG_IS_SET(b, GST_BUFFER_FLAG_CORRUPTED))
        return GST_PAD_PROBE_OK;

    gint64 now = g_get_monotonic_time();
    g_mutex_lock(&r->lock);
    if (r->start_us && (now - r->last_drop_us) > 100000) {
        r->clean_idrs++;
        if (r->corrupt) {
            gdouble rec = ((gdouble)(now - r->start_us) / 1e6) - r->corrupt_t;
            if (rec < 0.0) rec = 0.0;
            r->recoveries++;
            r->rec_sum += rec;
            if (rec > r->rec_max) r->rec_max = rec;
            r->corrupt = FALSE;
        }
    }
    g_mutex_unlock(&r->lock);
    return GST_PAD_PROBE_OK;
}

/* Counts decoded frames entering and leaving proc_q. */
static GstPadProbeReturn on_q_sink(GstPad *p, GstPadProbeInfo *i, gpointer data) {
    (void)p; (void)i;
    Recv *r = (Recv *)data;
    g_mutex_lock(&r->lock);
    if (!r->start_us) r->start_us = g_get_monotonic_time();
    r->rx_frames++;
    g_mutex_unlock(&r->lock);
    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn on_q_src(GstPad *p, GstPadProbeInfo *i, gpointer data) {
    (void)p; (void)i;
    Recv *r = (Recv *)data;
    g_mutex_lock(&r->lock);
    r->q_out++;
    g_mutex_unlock(&r->lock);
    return GST_PAD_PROBE_OK;
}

/* cairooverlay callback: silent pass-through unless backlog_ms > 0; also saves PNG snapshots. */
static void on_draw(GstElement *osd, cairo_t *cr, guint64 ts, guint64 dur, gpointer data) {
    (void)osd; (void)ts; (void)dur;
    Recv *r = (Recv *)data;

    if (r->snap_dir) {
        g_mutex_lock(&r->lock);
        guint64 df = r->disp_frames;
        gboolean save = (df > 0 && df % 30 == 0 && r->snaps < 16);
        if (save) r->snaps++;
        g_mutex_unlock(&r->lock);
        if (save) {
            gchar *path = g_strdup_printf("%s/frame_%04" G_GUINT64_FORMAT ".png", r->snap_dir, df);
            cairo_surface_write_to_png(cairo_get_target(cr), path);
            g_free(path);
        }
    }

    if (r->backlog_ms <= 0.0 || r->fix == FIX_OPTIMIZED) return;

    gint64 t0 = g_get_monotonic_time();
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.45);
    cairo_rectangle(cr, 16, 650, 380, 46);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 0.2, 0.95);
    cairo_set_font_size(cr, 20.0);
    cairo_move_to(cr, 28, 680);
    gchar *lbl = g_strdup_printf("OSD %.0fms (%s)", r->backlog_ms, r->fix == FIX_LEAKY ? "leaky" : "unbounded");
    cairo_show_text(cr, lbl);
    g_free(lbl);

    gint64 rem_us = (gint64)(r->backlog_ms * 1000.0) - (g_get_monotonic_time() - t0);
    if (rem_us > 0) g_usleep((gulong)rem_us);
}

/* Tracks displayed frames and receiver-side queue/processing delay at the sink. */
static GstPadProbeReturn on_sink_in(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad;
    Recv *r = (Recv *)data;
    GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!b) return GST_PAD_PROBE_OK;

    gint64 now = g_get_monotonic_time();
    GstClockTime pts = GST_BUFFER_PTS(b);

    g_mutex_lock(&r->lock);
    r->disp_frames++;
    if (GST_CLOCK_TIME_IS_VALID(pts)) {
        for (int i = 0; i < RING_SZ; i++) {
            int k = (r->ring_i - 1 - i + RING_SZ) % RING_SZ;
            if (r->ring[k].used && r->ring[k].pts == pts) {
                gdouble d_ms = (gdouble)(now - r->ring[k].rx_us) / 1000.0;
                r->ring[k].used = FALSE;
                r->tick_sum += d_ms; r->tick_cnt++;
                if (d_ms > r->tick_max) r->tick_max = d_ms;
                r->tot_sum += d_ms; r->tot_cnt++;
                if (d_ms > r->tot_max) r->tot_max = d_ms;
                break;
            }
        }
    }
    g_mutex_unlock(&r->lock);
    return GST_PAD_PROBE_OK;
}

/* Queries rtpjitterbuffer lost/late counters safely. */
static void get_jb_stats(GstElement *jb, guint64 *lost, guint64 *late) {
    GstStructure *st = NULL;
    *lost = *late = 0;
    g_object_get(jb, "stats", &st, NULL);
    if (st) {
        gst_structure_get_uint64(st, "num-lost", lost);
        gst_structure_get_uint64(st, "num-late", late);
        gst_structure_free(st);
    }
}

/* Logs per-second FPS, delay, queue depth, drops, and RTP loss. */
static gboolean on_tick(gpointer data) {
    Recv *r = (Recv *)data;
    gint64 now = g_get_monotonic_time();
    guint q_bufs = 0;
    guint64 jb_lost = 0, jb_late = 0;

    g_object_get(r->proc_q, "current-level-buffers", &q_bufs, NULL);
    get_jb_stats(r->jb, &jb_lost, &jb_late);

    g_mutex_lock(&r->lock);
    if (!r->start_us) { r->last_tick_us = now; g_mutex_unlock(&r->lock); return G_SOURCE_CONTINUE; }

    gdouble dt = (gdouble)(now - r->last_tick_us) / 1e6;
    if (dt < 1e-6) dt = 1.0;
    r->last_tick_us = now;

    gdouble rx_fps   = (gdouble)(r->rx_frames - r->prev_rx) / dt;
    gdouble disp_fps = (gdouble)(r->disp_frames - r->prev_disp) / dt;
    r->prev_rx = r->rx_frames;
    r->prev_disp = r->disp_frames;

    gdouble avg_d = r->tick_cnt ? (r->tick_sum / (gdouble)r->tick_cnt) : 0.0;
    gdouble max_d = r->tick_max;
    r->tick_sum = r->tick_max = 0.0;
    r->tick_cnt = 0;

    if (q_bufs > r->max_q) r->max_q = q_bufs;
    gint64 q_drop = (gint64)r->rx_frames - (gint64)r->q_out - (gint64)q_bufs;
    if (q_drop < 0) q_drop = 0;

    gint sec = ++r->sec;
    guint64 rtp_in = r->rtp_in, rtp_drop = r->rtp_drop;
    g_mutex_unlock(&r->lock);

    g_print("[receiver t=%02ds] rx_fps=%5.1f disp_fps=%5.1f delay=%7.1fms (max %7.1fms) "
            "q=%3u q_drop=%" G_GINT64_FORMAT " rtp_in=%" G_GUINT64_FORMAT
            " sim_drop=%" G_GUINT64_FORMAT " jb_lost=%" G_GUINT64_FORMAT "\n",
            sec, rx_fps, disp_fps, avg_d, max_d, q_bufs, q_drop, rtp_in, rtp_drop, jb_lost);

    if (r->csv) {
        fprintf(r->csv, "%d,%.2f,%.2f,%.2f,%.2f,%u,%" G_GINT64_FORMAT ",%" G_GUINT64_FORMAT
                ",%" G_GUINT64_FORMAT ",%" G_GUINT64_FORMAT ",%" G_GUINT64_FORMAT "\n",
                sec, rx_fps, disp_fps, avg_d, max_d, q_bufs, q_drop, rtp_in, rtp_drop, jb_lost, jb_late);
        fflush(r->csv);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean quit_now(gpointer data) {
    Recv *r = (Recv *)data;
    gst_element_set_state(r->pipe, GST_STATE_NULL);
    if (g_main_loop_is_running(r->loop)) g_main_loop_quit(r->loop);
    return G_SOURCE_REMOVE;
}

/* Prints run summary and flushes EOS if MP4 recording is enabled. */
static gboolean stop_recv(gpointer data) {
    Recv *r = (Recv *)data;
    if (r->stopping) return G_SOURCE_REMOVE;
    r->stopping = TRUE;

    guint q_bufs = 0;
    guint64 jb_lost = 0, jb_late = 0;
    g_object_get(r->proc_q, "current-level-buffers", &q_bufs, NULL);
    get_jb_stats(r->jb, &jb_lost, &jb_late);

    g_mutex_lock(&r->lock);
    gdouble avg_d   = r->tot_cnt ? (r->tot_sum / (gdouble)r->tot_cnt) : 0.0;
    gdouble avg_rec = r->recoveries ? (r->rec_sum / (gdouble)r->recoveries) : 0.0;
    gint64 q_drop   = (gint64)r->rx_frames - (gint64)r->q_out - (gint64)q_bufs;
    if (q_drop < 0) q_drop = 0;

    g_print("[receiver] SUMMARY rx_frames=%" G_GUINT64_FORMAT " disp_frames=%" G_GUINT64_FORMAT
            " avg_delay_ms=%.1f max_delay_ms=%.1f max_q=%u q_drop=%" G_GINT64_FORMAT
            " rtp_in=%" G_GUINT64_FORMAT " sim_drop=%" G_GUINT64_FORMAT " jb_lost=%" G_GUINT64_FORMAT
            " clean_idrs=%" G_GUINT64_FORMAT " recoveries=%" G_GUINT64_FORMAT
            " avg_rec_s=%.2f max_rec_s=%.2f\n",
            r->rx_frames, r->disp_frames, avg_d, r->tot_max, r->max_q, q_drop,
            r->rtp_in, r->rtp_drop, jb_lost, r->clean_idrs, r->recoveries, avg_rec, r->rec_max);
    g_mutex_unlock(&r->lock);

    if (r->record_mp4) {
        gst_element_send_event(r->pipe, gst_event_new_eos());
        g_timeout_add(1500, quit_now, r);
    } else {
        quit_now(r);
    }
    return G_SOURCE_REMOVE;
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        quit_now(data);
    } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *e = NULL;
        gst_message_parse_error(msg, &e, NULL);
        g_printerr("[receiver] error: %s\n", e ? e->message : "unknown");
        g_clear_error(&e);
        quit_now(data);
    }
    return G_SOURCE_CONTINUE;
}

int main(int argc, char *argv[]) {
    int port = 5000, duration = 33, opt;
    guint seed = 42;
    gboolean display = FALSE;
    const gchar *csv_path = NULL;
    Recv r = {0};

    while ((opt = getopt(argc, argv, "p:d:l:s:w:f:c:o:r:v")) != -1) {
        if      (opt == 'p') port         = atoi(optarg);
        else if (opt == 'd') duration     = atoi(optarg);
        else if (opt == 'l') r.loss_prob  = atof(optarg);
        else if (opt == 's') seed         = (guint)atoi(optarg);
        else if (opt == 'w') r.backlog_ms = atof(optarg);
        else if (opt == 'f') r.fix = !g_strcmp0(optarg, "leaky") ? FIX_LEAKY
                                   : !g_strcmp0(optarg, "optimized") ? FIX_OPTIMIZED : FIX_NONE;
        else if (opt == 'c') csv_path     = optarg;
        else if (opt == 'o') r.snap_dir   = optarg;
        else if (opt == 'r') r.record_mp4 = optarg;
        else if (opt == 'v') display      = TRUE;
        else { g_printerr("Usage: %s [-p port] [-d secs] [-l loss] [-s seed] [-w ms] [-f none|leaky|optimized] [-c csv] [-o dir] [-r mp4] [-v]\n", argv[0]); return 1; }
    }

    srand(seed);
    gst_init(&argc, &argv);
    if (r.snap_dir) g_mkdir_with_parents(r.snap_dir, 0755);

    const gchar *q_str = (r.fix == FIX_NONE)
        ? "queue name=proc_q max-size-buffers=0 max-size-bytes=0 max-size-time=0 leaky=no"
        : "queue name=proc_q max-size-buffers=2 max-size-bytes=0 max-size-time=0 leaky=downstream";
    const gchar *sink = display ? "autovideosink name=sink sync=false qos=false"
                                : "fakesink name=sink sync=false qos=false";
    gchar *tail = r.record_mp4
        ? g_strdup_printf("tee name=t t. ! queue ! %s t. ! queue leaky=downstream max-size-buffers=30 ! "
                          "videoconvert ! x264enc tune=zerolatency speed-preset=ultrafast bitrate=2500 ! "
                          "mp4mux ! filesink async=false location=\"%s\"", sink, r.record_mp4)
        : g_strdup(sink);

    gchar *desc = g_strdup_printf(
        "udpsrc name=src port=%d buffer-size=2097152 "
        "caps=\"application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96\" ! "
        "rtpjitterbuffer name=jb latency=50 drop-on-latency=true ! "
        "rtph264depay ! h264parse ! avdec_h264 name=dec max-threads=1 output-corrupt=true ! "
        "videoconvert ! video/x-raw,format=BGRA ! %s ! cairooverlay name=osd ! videoconvert ! %s",
        port, q_str, tail);
    g_free(tail);

    GError *err = NULL;
    r.pipe = gst_parse_launch(desc, &err);
    g_free(desc);
    if (!r.pipe || err) { g_printerr("[receiver] build failed: %s\n", err ? err->message : "unknown"); g_clear_error(&err); return 1; }

    g_mutex_init(&r.lock);
    r.jb           = gst_bin_get_by_name(GST_BIN(r.pipe), "jb");
    r.proc_q       = gst_bin_get_by_name(GST_BIN(r.pipe), "proc_q");
    r.loop         = g_main_loop_new(NULL, FALSE);
    r.last_tick_us = g_get_monotonic_time();

    if (csv_path && (r.csv = fopen(csv_path, "w")))
        fprintf(r.csv, "elapsed_s,rx_fps,disp_fps,avg_delay_ms,max_delay_ms,q_bufs,q_drop,rtp_in,sim_drop,jb_lost,jb_late\n");

    add_probe(r.pipe, "src",    "src",  on_udp_src,  &r);
    add_probe(r.pipe, "jb",     "src",  on_jb_src,   &r);
    add_probe(r.pipe, "dec",    "sink", on_dec_sink, &r);
    add_probe(r.pipe, "proc_q", "sink", on_q_sink,   &r);
    add_probe(r.pipe, "proc_q", "src",  on_q_src,    &r);
    add_probe(r.pipe, "sink",   "sink", on_sink_in,  &r);

    GstElement *osd = gst_bin_get_by_name(GST_BIN(r.pipe), "osd");
    g_signal_connect(osd, "draw", G_CALLBACK(on_draw), &r);
    gst_object_unref(osd);

    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(r.pipe));
    gst_bus_add_watch(bus, on_bus, &r);
    gst_object_unref(bus);

    g_unix_signal_add(SIGINT,  stop_recv, &r);
    g_unix_signal_add(SIGTERM, stop_recv, &r);
    g_timeout_add_seconds(1, on_tick, &r);
    if (duration > 0) g_timeout_add_seconds((guint)duration, stop_recv, &r);

    if (gst_element_set_state(r.pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) return 1;
    gst_element_get_state(r.pipe, NULL, NULL, GST_SECOND);
    g_print("[receiver] READY port=%d loss=%.3f backlog_ms=%.1f fix=%d\n", port, r.loss_prob, r.backlog_ms, r.fix);

    g_main_loop_run(r.loop);

    gst_element_set_state(r.pipe, GST_STATE_NULL);
    if (r.csv) fclose(r.csv);
    gst_object_unref(r.jb);
    gst_object_unref(r.proc_q);
    gst_object_unref(r.pipe);
    g_main_loop_unref(r.loop);
    g_mutex_clear(&r.lock);
    return 0;
}
