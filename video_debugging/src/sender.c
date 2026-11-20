/*
 * sender.c - Live-paced H.264 over RTP/UDP sender from a local MP4 file.
 *
 * Usage: ./udp_sender [-i file] [-h host] [-p port] [-g gop] [-b kbps] [-d secs]
 */

#include <glib-unix.h>
#include <gst/gst.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct {
    GstElement *pipe;
    GMainLoop  *loop;
    guint64     pkts, bytes;
    gboolean    stopping;
} Sender;

/* Counts outgoing RTP packets/bytes on rtph264pay src pad. */
static gboolean count_item(GstBuffer **buf, guint idx, gpointer data) {
    (void)idx;
    Sender *s = (Sender *)data;
    if (buf && *buf) { s->pkts++; s->bytes += gst_buffer_get_size(*buf); }
    return TRUE;
}

static GstPadProbeReturn on_rtp_out(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad;
    Sender *s = (Sender *)data;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
        if (list) gst_buffer_list_foreach(list, count_item, s);
    } else {
        GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
        if (b) { s->pkts++; s->bytes += gst_buffer_get_size(b); }
    }
    return GST_PAD_PROBE_OK;
}

/* Cleanly stops the sender pipeline and exits GMainLoop. */
static gboolean stop_sender(gpointer data) {
    Sender *s = (Sender *)data;
    if (s->stopping) return G_SOURCE_REMOVE;
    s->stopping = TRUE;
    g_print("[sender] done | rtp_pkts=%" G_GUINT64_FORMAT " bytes=%" G_GUINT64_FORMAT "\n",
            s->pkts, s->bytes);
    gst_element_set_state(s->pipe, GST_STATE_NULL);
    if (g_main_loop_is_running(s->loop)) g_main_loop_quit(s->loop);
    return G_SOURCE_REMOVE;
}

/* Bus watch for EOS or pipeline errors. */
static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        stop_sender(data);
    } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *e = NULL;
        gst_message_parse_error(msg, &e, NULL);
        g_printerr("[sender] error: %s\n", e ? e->message : "unknown");
        g_clear_error(&e);
        stop_sender(data);
    }
    return G_SOURCE_CONTINUE;
}

int main(int argc, char *argv[]) {
    const gchar *input = "assets/sample_source.mp4";
    const gchar *host  = "127.0.0.1";
    int port = 5000, gop = 150, bitrate = 2000, duration = 30, opt;

    while ((opt = getopt(argc, argv, "i:h:p:g:b:d:")) != -1) {
        if      (opt == 'i') input    = optarg;
        else if (opt == 'h') host     = optarg;
        else if (opt == 'p') port     = atoi(optarg);
        else if (opt == 'g') gop      = atoi(optarg);
        else if (opt == 'b') bitrate  = atoi(optarg);
        else if (opt == 'd') duration = atoi(optarg);
        else { g_printerr("Usage: %s [-i file] [-h host] [-p port] [-g gop] [-b kbps] [-d secs]\n", argv[0]); return 1; }
    }
    if (access(input, R_OK) != 0) { g_printerr("[sender] cannot read: %s\n", input); return 1; }

    gst_init(&argc, &argv);

    /* Real-time paced via identity sync=true; byte-stream forces inline SPS/PPS on every IDR. */
    gchar *desc = g_strdup_printf(
        "filesrc location=\"%s\" ! qtdemux ! h264parse ! avdec_h264 ! videoconvert ! "
        "videorate ! video/x-raw,framerate=30/1 ! "
        "clockoverlay time-format=\"SEND %%H:%%M:%%S\" halignment=right valignment=top shaded-background=true ! "
        "videoconvert ! video/x-raw,format=I420 ! identity sync=true ! "
        "x264enc tune=zerolatency speed-preset=ultrafast bitrate=%d key-int-max=%d bframes=0 byte-stream=true ! "
        "h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! "
        "rtph264pay name=pay pt=96 config-interval=-1 mtu=1400 ! "
        "udpsink host=%s port=%d sync=false async=false",
        input, bitrate, gop, host, port);

    GError *err = NULL;
    Sender s = {0};
    s.pipe = gst_parse_launch(desc, &err);
    g_free(desc);
    if (!s.pipe || err) { g_printerr("[sender] build failed: %s\n", err ? err->message : "unknown"); g_clear_error(&err); return 1; }
    s.loop = g_main_loop_new(NULL, FALSE);

    GstElement *pay = gst_bin_get_by_name(GST_BIN(s.pipe), "pay");
    GstPad *pad = gst_element_get_static_pad(pay, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST, on_rtp_out, &s, NULL);
    gst_object_unref(pad);
    gst_object_unref(pay);

    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(s.pipe));
    gst_bus_add_watch(bus, on_bus, &s);
    gst_object_unref(bus);

    g_unix_signal_add(SIGINT,  stop_sender, &s);
    g_unix_signal_add(SIGTERM, stop_sender, &s);
    if (duration > 0) g_timeout_add_seconds((guint)duration, stop_sender, &s);

    g_print("[sender] %s -> udp://%s:%d (gop=%d bitrate=%dkbps duration=%ds)\n",
            input, host, port, gop, bitrate, duration);
    if (gst_element_set_state(s.pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) return 1;

    g_main_loop_run(s.loop);

    gst_element_set_state(s.pipe, GST_STATE_NULL);
    gst_object_unref(s.pipe);
    g_main_loop_unref(s.loop);
    return 0;
}
