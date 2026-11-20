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

enum fix_mode {
    FIX_NONE = 0,
    FIX_LEAKY,
    FIX_OPTIMIZED,
};

struct frame_stamp {
    GstClockTime pts;
    gint64 rx_us;
    gboolean used;
};

struct recv_ctx {
    GstElement *pipe;
    GstElement *jb;
    GstElement *proc_q;
    GMainLoop *loop;
    GMutex lock;
    FILE *csv;

    gdouble loss_prob;
    gdouble backlog_ms;
    enum fix_mode fix;
    const gchar *snap_dir;
    const gchar *record_mp4;

    gint64 start_us;
    gint64 last_tick_us;
    gint64 last_drop_us;
    guint64 rtp_in;
    guint64 rtp_drop;
    guint64 rx_frames;
    guint64 q_out;
    guint64 disp_frames;
    guint64 prev_rx;
    guint64 prev_disp;
    guint64 tick_cnt;
    guint64 tot_cnt;
    gdouble tick_sum;
    gdouble tick_max;
    gdouble tot_sum;
    gdouble tot_max;
    guint max_q;
    gint sec;
    gint snaps;

    /* Packet-loss and IDR recovery tracking */
    gboolean corrupt;
    gboolean stopping;
    gdouble corrupt_t;
    gdouble rec_sum;
    gdouble rec_max;
    guint64 clean_idrs;
    guint64 recoveries;

    struct frame_stamp ring[RING_SZ];
    gint ring_i;
};

static void usage(const char *prog)
{
    g_printerr("Usage: %s [-p port] [-d secs] [-l loss] [-s seed] [-w ms] "
               "[-f none|leaky|optimized] [-c csv] [-o dir] [-r mp4] [-v]\n",
               prog);
}

static enum fix_mode parse_fix_mode(const char *arg)
{
    if (g_strcmp0(arg, "leaky") == 0)
        return FIX_LEAKY;
    if (g_strcmp0(arg, "optimized") == 0)
        return FIX_OPTIMIZED;
    return FIX_NONE;
}

static void add_probe(GstElement *pipe, const gchar *elem_name, const gchar *pad_name,
                      GstPadProbeCallback cb, gpointer data)
{
    GstElement *elem = gst_bin_get_by_name(GST_BIN(pipe), elem_name);
    GstPad *pad = gst_element_get_static_pad(elem, pad_name);

    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, cb, data, NULL);
    gst_object_unref(pad);
    gst_object_unref(elem);
}

/*
 * Drop RTP packets deterministically after a 150-packet warmup so the decoder
 * locks onto the first IDR frame before loss starts.
 */
static GstPadProbeReturn on_udp_src(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;
    gboolean drop = FALSE;

    (void)pad;
    (void)info;

    g_mutex_lock(&ctx->lock);
    ctx->rtp_in++;
    if (ctx->loss_prob > 0.0 && ctx->rtp_in > 150) {
        gdouble sample = (gdouble)rand() / ((gdouble)RAND_MAX + 1.0);

        if (sample < ctx->loss_prob) {
            drop = TRUE;
            ctx->rtp_drop++;
            ctx->last_drop_us = g_get_monotonic_time();
            if (ctx->start_us && !ctx->corrupt) {
                ctx->corrupt = TRUE;
                ctx->corrupt_t = (gdouble)(ctx->last_drop_us - ctx->start_us) / 1e6;
            }
        }
    }
    g_mutex_unlock(&ctx->lock);

    return drop ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

static GstPadProbeReturn on_jb_src(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);

    (void)pad;

    if (!buf || !GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(buf)))
        return GST_PAD_PROBE_OK;

    g_mutex_lock(&ctx->lock);
    ctx->ring[ctx->ring_i].pts = GST_BUFFER_PTS(buf);
    ctx->ring[ctx->ring_i].rx_us = g_get_monotonic_time();
    ctx->ring[ctx->ring_i].used = TRUE;
    ctx->ring_i = (ctx->ring_i + 1) % RING_SZ;
    g_mutex_unlock(&ctx->lock);

    return GST_PAD_PROBE_OK;
}

/* Watch for clean IDR frames entering avdec_h264 to measure recovery time. */
static GstPadProbeReturn on_dec_sink(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    gint64 now;

    (void)pad;

    if (!buf)
        return GST_PAD_PROBE_OK;
    if (GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT) ||
        GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_CORRUPTED))
        return GST_PAD_PROBE_OK;

    now = g_get_monotonic_time();

    g_mutex_lock(&ctx->lock);
    if (ctx->start_us && (now - ctx->last_drop_us) > 100000) {
        ctx->clean_idrs++;
        if (ctx->corrupt) {
            gdouble rec = ((gdouble)(now - ctx->start_us) / 1e6) - ctx->corrupt_t;

            if (rec < 0.0)
                rec = 0.0;
            ctx->recoveries++;
            ctx->rec_sum += rec;
            if (rec > ctx->rec_max)
                ctx->rec_max = rec;
            ctx->corrupt = FALSE;
        }
    }
    g_mutex_unlock(&ctx->lock);

    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn on_q_sink(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;

    (void)pad;
    (void)info;

    g_mutex_lock(&ctx->lock);
    if (!ctx->start_us)
        ctx->start_us = g_get_monotonic_time();
    ctx->rx_frames++;
    g_mutex_unlock(&ctx->lock);

    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn on_q_src(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;

    (void)pad;
    (void)info;

    g_mutex_lock(&ctx->lock);
    ctx->q_out++;
    g_mutex_unlock(&ctx->lock);

    return GST_PAD_PROBE_OK;
}

/*
 * cairooverlay callback: pass-through unless backlog_ms > 0 (simulates heavy OSD work),
 * and optionally dumps periodic PNG snapshots.
 */
static void on_draw(GstElement *osd, cairo_t *cr, guint64 ts, guint64 dur, gpointer data)
{
    struct recv_ctx *ctx = data;
    gint64 t0;
    gint64 rem_us;
    gchar *lbl;

    (void)osd;
    (void)ts;
    (void)dur;

    if (ctx->snap_dir) {
        guint64 df;
        gboolean save;

        g_mutex_lock(&ctx->lock);
        df = ctx->disp_frames;
        save = (df > 0 && (df % 30) == 0 && ctx->snaps < 16);
        if (save)
            ctx->snaps++;
        g_mutex_unlock(&ctx->lock);

        if (save) {
            gchar *path = g_strdup_printf("%s/frame_%04" G_GUINT64_FORMAT ".png",
                                          ctx->snap_dir, df);
            cairo_surface_write_to_png(cairo_get_target(cr), path);
            g_free(path);
        }
    }

    if (ctx->backlog_ms <= 0.0 || ctx->fix == FIX_OPTIMIZED)
        return;

    t0 = g_get_monotonic_time();
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.45);
    cairo_rectangle(cr, 16, 650, 380, 46);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 0.2, 0.95);
    cairo_set_font_size(cr, 20.0);
    cairo_move_to(cr, 28, 680);

    lbl = g_strdup_printf("OSD %.0fms (%s)", ctx->backlog_ms,
                          ctx->fix == FIX_LEAKY ? "leaky" : "unbounded");
    cairo_show_text(cr, lbl);
    g_free(lbl);

    rem_us = (gint64)(ctx->backlog_ms * 1000.0) - (g_get_monotonic_time() - t0);
    if (rem_us > 0)
        g_usleep((gulong)rem_us);
}

static GstPadProbeReturn on_sink_in(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct recv_ctx *ctx = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstClockTime pts;
    gint64 now;

    (void)pad;

    if (!buf)
        return GST_PAD_PROBE_OK;

    now = g_get_monotonic_time();
    pts = GST_BUFFER_PTS(buf);

    g_mutex_lock(&ctx->lock);
    ctx->disp_frames++;
    if (GST_CLOCK_TIME_IS_VALID(pts)) {
        for (int i = 0; i < RING_SZ; i++) {
            int idx = (ctx->ring_i - 1 - i + RING_SZ) % RING_SZ;

            if (ctx->ring[idx].used && ctx->ring[idx].pts == pts) {
                gdouble d_ms = (gdouble)(now - ctx->ring[idx].rx_us) / 1000.0;

                ctx->ring[idx].used = FALSE;
                ctx->tick_sum += d_ms;
                ctx->tick_cnt++;
                if (d_ms > ctx->tick_max)
                    ctx->tick_max = d_ms;

                ctx->tot_sum += d_ms;
                ctx->tot_cnt++;
                if (d_ms > ctx->tot_max)
                    ctx->tot_max = d_ms;
                break;
            }
        }
    }
    g_mutex_unlock(&ctx->lock);

    return GST_PAD_PROBE_OK;
}

static void get_jb_stats(GstElement *jb, guint64 *lost, guint64 *late)
{
    GstStructure *stats = NULL;

    *lost = 0;
    *late = 0;
    g_object_get(jb, "stats", &stats, NULL);
    if (stats) {
        gst_structure_get_uint64(stats, "num-lost", lost);
        gst_structure_get_uint64(stats, "num-late", late);
        gst_structure_free(stats);
    }
}

static gboolean on_tick(gpointer data)
{
    struct recv_ctx *ctx = data;
    gint64 now = g_get_monotonic_time();
    guint q_bufs = 0;
    guint64 jb_lost = 0;
    guint64 jb_late = 0;
    gdouble dt;
    gdouble rx_fps;
    gdouble disp_fps;
    gdouble avg_d;
    gdouble max_d;
    gint64 q_drop;
    gint sec;
    guint64 rtp_in;
    guint64 rtp_drop;

    g_object_get(ctx->proc_q, "current-level-buffers", &q_bufs, NULL);
    get_jb_stats(ctx->jb, &jb_lost, &jb_late);

    g_mutex_lock(&ctx->lock);
    if (!ctx->start_us) {
        ctx->last_tick_us = now;
        g_mutex_unlock(&ctx->lock);
        return G_SOURCE_CONTINUE;
    }

    dt = (gdouble)(now - ctx->last_tick_us) / 1e6;
    if (dt < 1e-6)
        dt = 1.0;
    ctx->last_tick_us = now;

    rx_fps = (gdouble)(ctx->rx_frames - ctx->prev_rx) / dt;
    disp_fps = (gdouble)(ctx->disp_frames - ctx->prev_disp) / dt;
    ctx->prev_rx = ctx->rx_frames;
    ctx->prev_disp = ctx->disp_frames;

    avg_d = ctx->tick_cnt ? (ctx->tick_sum / (gdouble)ctx->tick_cnt) : 0.0;
    max_d = ctx->tick_max;
    ctx->tick_sum = 0.0;
    ctx->tick_max = 0.0;
    ctx->tick_cnt = 0;

    if (q_bufs > ctx->max_q)
        ctx->max_q = q_bufs;

    q_drop = (gint64)ctx->rx_frames - (gint64)ctx->q_out - (gint64)q_bufs;
    if (q_drop < 0)
        q_drop = 0;

    sec = ++ctx->sec;
    rtp_in = ctx->rtp_in;
    rtp_drop = ctx->rtp_drop;
    g_mutex_unlock(&ctx->lock);

    g_print("[receiver t=%02ds] rx_fps=%5.1f disp_fps=%5.1f delay=%7.1fms (max %7.1fms) "
            "q=%3u q_drop=%" G_GINT64_FORMAT " rtp_in=%" G_GUINT64_FORMAT
            " sim_drop=%" G_GUINT64_FORMAT " jb_lost=%" G_GUINT64_FORMAT "\n",
            sec, rx_fps, disp_fps, avg_d, max_d, q_bufs, q_drop, rtp_in, rtp_drop, jb_lost);

    if (ctx->csv) {
        fprintf(ctx->csv,
                "%d,%.2f,%.2f,%.2f,%.2f,%u,%" G_GINT64_FORMAT ",%" G_GUINT64_FORMAT
                ",%" G_GUINT64_FORMAT ",%" G_GUINT64_FORMAT ",%" G_GUINT64_FORMAT "\n",
                sec, rx_fps, disp_fps, avg_d, max_d, q_bufs, q_drop, rtp_in,
                rtp_drop, jb_lost, jb_late);
        fflush(ctx->csv);
    }

    return G_SOURCE_CONTINUE;
}

static gboolean quit_now(gpointer data)
{
    struct recv_ctx *ctx = data;

    gst_element_set_state(ctx->pipe, GST_STATE_NULL);
    if (g_main_loop_is_running(ctx->loop))
        g_main_loop_quit(ctx->loop);

    return G_SOURCE_REMOVE;
}

static gboolean stop_recv(gpointer data)
{
    struct recv_ctx *ctx = data;
    guint q_bufs = 0;
    guint64 jb_lost = 0;
    guint64 jb_late = 0;
    gdouble avg_d;
    gdouble avg_rec;
    gint64 q_drop;

    if (ctx->stopping)
        return G_SOURCE_REMOVE;
    ctx->stopping = TRUE;

    g_object_get(ctx->proc_q, "current-level-buffers", &q_bufs, NULL);
    get_jb_stats(ctx->jb, &jb_lost, &jb_late);

    g_mutex_lock(&ctx->lock);
    avg_d = ctx->tot_cnt ? (ctx->tot_sum / (gdouble)ctx->tot_cnt) : 0.0;
    avg_rec = ctx->recoveries ? (ctx->rec_sum / (gdouble)ctx->recoveries) : 0.0;
    q_drop = (gint64)ctx->rx_frames - (gint64)ctx->q_out - (gint64)q_bufs;
    if (q_drop < 0)
        q_drop = 0;

    g_print("[receiver] SUMMARY rx_frames=%" G_GUINT64_FORMAT " disp_frames=%" G_GUINT64_FORMAT
            " avg_delay_ms=%.1f max_delay_ms=%.1f max_q=%u q_drop=%" G_GINT64_FORMAT
            " rtp_in=%" G_GUINT64_FORMAT " sim_drop=%" G_GUINT64_FORMAT " jb_lost=%" G_GUINT64_FORMAT
            " clean_idrs=%" G_GUINT64_FORMAT " recoveries=%" G_GUINT64_FORMAT
            " avg_rec_s=%.2f max_rec_s=%.2f\n",
            ctx->rx_frames, ctx->disp_frames, avg_d, ctx->tot_max, ctx->max_q, q_drop,
            ctx->rtp_in, ctx->rtp_drop, jb_lost, ctx->clean_idrs, ctx->recoveries,
            avg_rec, ctx->rec_max);
    g_mutex_unlock(&ctx->lock);

    if (ctx->record_mp4) {
        gst_element_send_event(ctx->pipe, gst_event_new_eos());
        g_timeout_add(1500, quit_now, ctx);
    } else {
        quit_now(ctx);
    }

    return G_SOURCE_REMOVE;
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data)
{
    GError *err = NULL;

    (void)bus;

    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
        quit_now(data);
        break;
    case GST_MESSAGE_ERROR:
        gst_message_parse_error(msg, &err, NULL);
        g_printerr("[receiver] error: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        quit_now(data);
        break;
    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

static GstElement *build_recv_pipe(const struct recv_ctx *ctx, int port, gboolean display)
{
    const gchar *q_str;
    const gchar *sink;
    gchar *tail;
    gchar *desc;
    GstElement *pipe;
    GError *err = NULL;

    if (ctx->fix == FIX_NONE)
        q_str = "queue name=proc_q max-size-buffers=0 max-size-bytes=0 max-size-time=0 leaky=no";
    else
        q_str = "queue name=proc_q max-size-buffers=2 max-size-bytes=0 max-size-time=0 leaky=downstream";

    sink = display ? "autovideosink name=sink sync=false qos=false"
                   : "fakesink name=sink sync=false qos=false";

    if (ctx->record_mp4) {
        tail = g_strdup_printf(
            "tee name=t t. ! queue ! %s t. ! queue leaky=downstream max-size-buffers=30 ! "
            "videoconvert ! x264enc tune=zerolatency speed-preset=ultrafast bitrate=2500 ! "
            "mp4mux ! filesink async=false location=\"%s\"",
            sink, ctx->record_mp4);
    } else {
        tail = g_strdup(sink);
    }

    desc = g_strdup_printf(
        "udpsrc name=src port=%d buffer-size=2097152 "
        "caps=\"application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96\" ! "
        "rtpjitterbuffer name=jb latency=50 drop-on-latency=true ! "
        "rtph264depay ! h264parse ! avdec_h264 name=dec max-threads=1 output-corrupt=true ! "
        "videoconvert ! video/x-raw,format=BGRA ! %s ! cairooverlay name=osd ! videoconvert ! %s",
        port, q_str, tail);
    g_free(tail);

    pipe = gst_parse_launch(desc, &err);
    g_free(desc);

    if (!pipe || err) {
        g_printerr("[receiver] build failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        if (pipe)
            gst_object_unref(pipe);
        return NULL;
    }

    return pipe;
}

int main(int argc, char *argv[])
{
    int port = 5000;
    int duration = 33;
    guint seed = 42;
    gboolean display = FALSE;
    const gchar *csv_path = NULL;
    struct recv_ctx ctx = { 0 };
    GstElement *osd;
    GstBus *bus;
    int opt;
    int ret = 1;

    while ((opt = getopt(argc, argv, "p:d:l:s:w:f:c:o:r:v")) != -1) {
        switch (opt) {
        case 'p':
            port = atoi(optarg);
            break;
        case 'd':
            duration = atoi(optarg);
            break;
        case 'l':
            ctx.loss_prob = atof(optarg);
            break;
        case 's':
            seed = (guint)atoi(optarg);
            break;
        case 'w':
            ctx.backlog_ms = atof(optarg);
            break;
        case 'f':
            ctx.fix = parse_fix_mode(optarg);
            break;
        case 'c':
            csv_path = optarg;
            break;
        case 'o':
            ctx.snap_dir = optarg;
            break;
        case 'r':
            ctx.record_mp4 = optarg;
            break;
        case 'v':
            display = TRUE;
            break;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (port <= 0) {
        usage(argv[0]);
        return 1;
    }

    srand(seed);
    gst_init(&argc, &argv);

    if (ctx.snap_dir)
        g_mkdir_with_parents(ctx.snap_dir, 0755);

    ctx.pipe = build_recv_pipe(&ctx, port, display);
    if (!ctx.pipe)
        return 1;

    g_mutex_init(&ctx.lock);
    ctx.jb = gst_bin_get_by_name(GST_BIN(ctx.pipe), "jb");
    ctx.proc_q = gst_bin_get_by_name(GST_BIN(ctx.pipe), "proc_q");
    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.last_tick_us = g_get_monotonic_time();

    if (csv_path) {
        ctx.csv = fopen(csv_path, "w");
        if (ctx.csv) {
            fprintf(ctx.csv,
                    "elapsed_s,rx_fps,disp_fps,avg_delay_ms,max_delay_ms,"
                    "q_bufs,q_drop,rtp_in,sim_drop,jb_lost,jb_late\n");
        }
    }

    add_probe(ctx.pipe, "src", "src", on_udp_src, &ctx);
    add_probe(ctx.pipe, "jb", "src", on_jb_src, &ctx);
    add_probe(ctx.pipe, "dec", "sink", on_dec_sink, &ctx);
    add_probe(ctx.pipe, "proc_q", "sink", on_q_sink, &ctx);
    add_probe(ctx.pipe, "proc_q", "src", on_q_src, &ctx);
    add_probe(ctx.pipe, "sink", "sink", on_sink_in, &ctx);

    osd = gst_bin_get_by_name(GST_BIN(ctx.pipe), "osd");
    g_signal_connect(osd, "draw", G_CALLBACK(on_draw), &ctx);
    gst_object_unref(osd);

    bus = gst_pipeline_get_bus(GST_PIPELINE(ctx.pipe));
    gst_bus_add_watch(bus, on_bus, &ctx);
    gst_object_unref(bus);

    g_unix_signal_add(SIGINT, stop_recv, &ctx);
    g_unix_signal_add(SIGTERM, stop_recv, &ctx);
    g_timeout_add_seconds(1, on_tick, &ctx);
    if (duration > 0)
        g_timeout_add_seconds((guint)duration, stop_recv, &ctx);

    if (gst_element_set_state(ctx.pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        goto out;

    gst_element_get_state(ctx.pipe, NULL, NULL, GST_SECOND);
    g_print("[receiver] READY port=%d loss=%.3f backlog_ms=%.1f fix=%d\n",
            port, ctx.loss_prob, ctx.backlog_ms, ctx.fix);

    g_main_loop_run(ctx.loop);
    ret = 0;

out:
    gst_element_set_state(ctx.pipe, GST_STATE_NULL);
    if (ctx.csv)
        fclose(ctx.csv);
    gst_object_unref(ctx.jb);
    gst_object_unref(ctx.proc_q);
    gst_object_unref(ctx.pipe);
    g_main_loop_unref(ctx.loop);
    g_mutex_clear(&ctx.lock);
    return ret;
}
