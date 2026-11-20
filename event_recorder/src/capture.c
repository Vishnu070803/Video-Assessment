/*
 * capture.c - Always-on RTSP capture pipeline (rtspsrc -> x264enc -> tee -> appsink).
 */

#include "app.h"
#include <gst/app/gstappsink.h>

/* Link only the H.264 video RTP pad from rtspsrc; audio pads are ignored. */
static void on_pad_added(GstElement *src, GstPad *pad, gpointer data)
{
    App *app = data;
    GstPad *sink = gst_element_get_static_pad(app->depay, "sink");
    GstCaps *caps;
    const GstStructure *st;

    (void)src;

    if (gst_pad_is_linked(sink))
        goto out_unref_sink;

    caps = gst_pad_get_current_caps(pad);
    if (!caps)
        caps = gst_pad_query_caps(pad, NULL);
    if (!caps)
        goto out_unref_sink;

    st = gst_caps_get_structure(caps, 0);
    if (g_strcmp0(gst_structure_get_string(st, "media"), "video") == 0 &&
        g_strcmp0(gst_structure_get_string(st, "encoding-name"), "H264") == 0 &&
        gst_pad_link(pad, sink) == GST_PAD_LINK_OK) {
        g_print("[CAPTURE] Linked RTSP H.264 video pad.\n");
    }

    gst_caps_unref(caps);

out_unref_sink:
    gst_object_unref(sink);
}

static GstFlowReturn on_new_sample(GstElement *appsink, gpointer data)
{
    App *app = data;
    GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(appsink));
    GstBuffer *buf;
    GstCaps *caps;
    gint64 wall_us;

    if (!sample)
        return GST_FLOW_OK;

    buf = gst_sample_get_buffer(sample);
    caps = gst_sample_get_caps(sample);
    wall_us = g_get_real_time();

    g_mutex_lock(&app->lock);
    if (!app->source_up) {
        app->source_up = TRUE;
        g_print("[CAPTURE] Stream active.\n");
    }
    app->last_frame_mono_us = g_get_monotonic_time();
    gop_push(app, buf, caps, wall_us);
    if (app->state == REC_RECORDING && app->rec)
        rec_push(app->rec, buf, wall_us);
    g_mutex_unlock(&app->lock);

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static gboolean on_cap_bus(GstBus *bus, GstMessage *msg, gpointer data)
{
    App *app = data;
    GError *err = NULL;

    (void)bus;

    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
        on_source_lost(app, "upstream_eos");
        break;
    case GST_MESSAGE_ERROR:
        gst_message_parse_error(msg, &err, NULL);
        on_source_lost(app, err ? err->message : "upstream_error");
        g_clear_error(&err);
        break;
    default:
        break;
    }

    return G_SOURCE_CONTINUE;
}

gboolean start_capture(App *app)
{
    gchar *desc;
    GError *err = NULL;
    GstElement *src;
    GstElement *sink;
    GstBus *bus;

    desc = g_strdup_printf(
        "rtspsrc name=src location=\"%s\" latency=200 protocols=tcp tcp-timeout=3000000 timeout=3000000 "
        "rtph264depay name=depay ! h264parse ! avdec_h264 ! videoconvert ! "
        "video/x-raw,format=I420 ! videorate ! video/x-raw,framerate=%d/1 ! "
        "x264enc tune=zerolatency speed-preset=veryfast bitrate=%d vbv-buf-capacity=600 key-int-max=%d bframes=0 ! "
        "h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! "
        "tee name=t "
        "t. ! queue max-size-buffers=30 leaky=downstream ! fakesink sync=false "
        "t. ! queue max-size-buffers=30 leaky=downstream ! fakesink sync=false "
        "t. ! queue max-size-buffers=60 ! appsink name=sink emit-signals=true sync=false drop=false max-buffers=60",
        app->rtsp_url, TARGET_FPS, BITRATE_KBPS, GOP_FRAMES);

    app->cap_pipe = gst_parse_launch(desc, &err);
    g_free(desc);

    if (!app->cap_pipe || err) {
        g_printerr("[CAPTURE] Build failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        if (app->cap_pipe) {
            gst_object_unref(app->cap_pipe);
            app->cap_pipe = NULL;
        }
        return FALSE;
    }

    src = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "src");
    sink = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "sink");
    app->depay = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "depay");

    g_signal_connect(src, "pad-added", G_CALLBACK(on_pad_added), app);
    g_signal_connect(sink, "new-sample", G_CALLBACK(on_new_sample), app);
    gst_object_unref(src);
    gst_object_unref(sink);

    bus = gst_pipeline_get_bus(GST_PIPELINE(app->cap_pipe));
    gst_bus_add_watch(bus, on_cap_bus, app);
    gst_object_unref(bus);

    return gst_element_set_state(app->cap_pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
}
