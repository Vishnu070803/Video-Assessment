/*
 * sender.c - Live-paced H.264 over RTP/UDP sender from a local MP4 file.
 *
 * Usage: ./udp_sender [-i file] [-h host] [-p port] [-g gop] [-b kbps] [-d secs]
 */

#include <glib-unix.h>
#include <gst/gst.h>
#include <stdlib.h>
#include <unistd.h>

struct sender_ctx {
    GstElement *pipe;
    GMainLoop *loop;
    guint64 pkts;
    guint64 bytes;
    gboolean stopping;
};

static void usage(const char *prog)
{
    g_printerr("Usage: %s [-i file] [-h host] [-p port] [-g gop] [-b kbps] [-d secs]\n",
               prog);
}

static gboolean count_buf_item(GstBuffer **buf, guint idx, gpointer data)
{
    struct sender_ctx *ctx = data;

    (void)idx;

    if (buf && *buf) {
        ctx->pkts++;
        ctx->bytes += gst_buffer_get_size(*buf);
    }

    return TRUE;
}

static GstPadProbeReturn on_rtp_out(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    struct sender_ctx *ctx = data;

    (void)pad;

    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);

        if (list)
            gst_buffer_list_foreach(list, count_buf_item, ctx);
    } else {
        GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);

        if (buf) {
            ctx->pkts++;
            ctx->bytes += gst_buffer_get_size(buf);
        }
    }

    return GST_PAD_PROBE_OK;
}

static gboolean stop_sender(gpointer data)
{
    struct sender_ctx *ctx = data;

    if (ctx->stopping)
        return G_SOURCE_REMOVE;

    ctx->stopping = TRUE;
    g_print("[sender] done | rtp_pkts=%" G_GUINT64_FORMAT " bytes=%" G_GUINT64_FORMAT "\n",
            ctx->pkts, ctx->bytes);

    gst_element_set_state(ctx->pipe, GST_STATE_NULL);
    if (g_main_loop_is_running(ctx->loop))
        g_main_loop_quit(ctx->loop);

    return G_SOURCE_REMOVE;
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data)
{
    GError *err = NULL;

    (void)bus;

    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
        stop_sender(data);
        break;
    case GST_MESSAGE_ERROR:
        gst_message_parse_error(msg, &err, NULL);
        g_printerr("[sender] error: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        stop_sender(data);
        break;
    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

static GstElement *build_sender_pipe(const char *input, const char *host,
                                     int port, int gop, int bitrate)
{
    gchar *desc;
    GstElement *pipe;
    GError *err = NULL;

    /*
     * identity sync=true paces frames in real time; byte-stream + config-interval=-1
     * keeps SPS/PPS inline on every IDR frame.
     */
    desc = g_strdup_printf(
        "filesrc location=\"%s\" ! qtdemux ! h264parse ! avdec_h264 ! videoconvert ! "
        "videorate ! video/x-raw,framerate=30/1 ! "
        "clockoverlay time-format=\"SEND %%H:%%M:%%S\" halignment=right valignment=top shaded-background=true ! "
        "videoconvert ! video/x-raw,format=I420 ! identity sync=true ! "
        "x264enc tune=zerolatency speed-preset=ultrafast bitrate=%d key-int-max=%d bframes=0 byte-stream=true ! "
        "h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! "
        "rtph264pay name=pay pt=96 config-interval=-1 mtu=1400 ! "
        "udpsink host=%s port=%d sync=false async=false",
        input, bitrate, gop, host, port);

    pipe = gst_parse_launch(desc, &err);
    g_free(desc);

    if (!pipe || err) {
        g_printerr("[sender] build failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        if (pipe)
            gst_object_unref(pipe);
        return NULL;
    }

    return pipe;
}

int main(int argc, char *argv[])
{
    const char *input = "assets/sample_source.mp4";
    const char *host = "127.0.0.1";
    int port = 5000;
    int gop = 150;
    int bitrate = 2000;
    int duration = 30;
    struct sender_ctx ctx = { 0 };
    GstElement *pay;
    GstPad *pad;
    GstBus *bus;
    int opt;
    int ret = 1;

    while ((opt = getopt(argc, argv, "i:h:p:g:b:d:")) != -1) {
        switch (opt) {
        case 'i':
            input = optarg;
            break;
        case 'h':
            host = optarg;
            break;
        case 'p':
            port = atoi(optarg);
            break;
        case 'g':
            gop = atoi(optarg);
            break;
        case 'b':
            bitrate = atoi(optarg);
            break;
        case 'd':
            duration = atoi(optarg);
            break;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (port <= 0 || gop <= 0 || bitrate <= 0) {
        usage(argv[0]);
        return 1;
    }

    if (access(input, R_OK) != 0) {
        g_printerr("[sender] cannot read: %s\n", input);
        return 1;
    }

    gst_init(&argc, &argv);

    ctx.pipe = build_sender_pipe(input, host, port, gop, bitrate);
    if (!ctx.pipe)
        return 1;

    ctx.loop = g_main_loop_new(NULL, FALSE);

    pay = gst_bin_get_by_name(GST_BIN(ctx.pipe), "pay");
    pad = gst_element_get_static_pad(pay, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
                      on_rtp_out, &ctx, NULL);
    gst_object_unref(pad);
    gst_object_unref(pay);

    bus = gst_pipeline_get_bus(GST_PIPELINE(ctx.pipe));
    gst_bus_add_watch(bus, on_bus, &ctx);
    gst_object_unref(bus);

    g_unix_signal_add(SIGINT, stop_sender, &ctx);
    g_unix_signal_add(SIGTERM, stop_sender, &ctx);
    if (duration > 0)
        g_timeout_add_seconds((guint)duration, stop_sender, &ctx);

    g_print("[sender] %s -> udp://%s:%d (gop=%d bitrate=%dkbps duration=%ds)\n",
            input, host, port, gop, bitrate, duration);

    if (gst_element_set_state(ctx.pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        goto out;

    g_main_loop_run(ctx.loop);
    ret = 0;

out:
    gst_element_set_state(ctx.pipe, GST_STATE_NULL);
    gst_object_unref(ctx.pipe);
    g_main_loop_unref(ctx.loop);
    return ret;
}
