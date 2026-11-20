/*
 * capture.c - Static Pipeline 1 (rtspsrc -> decode -> x264enc -> tee -> appsink).
 *
 * Continuously ingests the RTSP stream, normalizes to 30fps CBR H.264 with 1s GOPs
 * and inline SPS/PPS (config-interval=-1), and pushes every frame to gop_buffer.c
 * (and directly to recorder.c whenever REC_RECORDING is active).
 */

#include "app.h"
#include <gst/app/gstappsink.h>

/* Connects rtspsrc's dynamic H.264 video RTP pad to rtph264depay (ignores audio pads). */
static void on_pad_added(GstElement *src, GstPad *pad, gpointer data) {
    (void)src;
    App *app = (App *)data;
    GstPad *sink = gst_element_get_static_pad(app->depay, "sink");
    if (!gst_pad_is_linked(sink)) {
        GstCaps *c = gst_pad_get_current_caps(pad);
        if (!c) c = gst_pad_query_caps(pad, NULL);
        const GstStructure *s = gst_caps_get_structure(c, 0);
        if (g_strcmp0(gst_structure_get_string(s, "media"), "video") == 0 &&
            g_strcmp0(gst_structure_get_string(s, "encoding-name"), "H264") == 0 &&
            gst_pad_link(pad, sink) == GST_PAD_LINK_OK) {
            g_print("[CAPTURE] Linked RTSP H.264 video pad.\n");
        }
        gst_caps_unref(c);
    }
    gst_object_unref(sink);
}

/* Streaming-thread appsink callback: updates heartbeat, GOP buffer, and active recording. */
static GstFlowReturn on_new_sample(GstElement *appsink, gpointer data) {
    App *app = (App *)data;
    GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(appsink));
    if (!sample) return GST_FLOW_OK;

    GstBuffer *buf  = gst_sample_get_buffer(sample);
    GstCaps   *caps = gst_sample_get_caps(sample);
    gint64 wall_us  = g_get_real_time();

    g_mutex_lock(&app->lock);
    if (!app->source_up) {
        app->source_up = TRUE;
        g_print("[CAPTURE] Stream active.\n");
    }
    app->last_frame_mono_us = g_get_monotonic_time();
    gop_push(app, buf, caps, wall_us);
    if (app->state == REC_RECORDING && app->rec) rec_push(app->rec, buf, wall_us);
    g_mutex_unlock(&app->lock);

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

/* Pipeline 1 bus watch: notifies events.c on upstream EOS or error. */
static gboolean on_cap_bus(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    App *app = (App *)data;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        on_source_lost(app, "upstream_eos");
    } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *e = NULL;
        gst_message_parse_error(msg, &e, NULL);
        on_source_lost(app, e ? e->message : "upstream_error");
        g_clear_error(&e);
    }
    return G_SOURCE_CONTINUE;
}

/* Builds and starts Pipeline 1 with static tee branches t1 (fakesink), t2 (fakesink), t3 (appsink). */
gboolean start_capture(App *app) {
    gchar *desc = g_strdup_printf(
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

    GError *err = NULL;
    app->cap_pipe = gst_parse_launch(desc, &err);
    g_free(desc);
    if (!app->cap_pipe || err) {
        g_printerr("[CAPTURE] Build failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        return FALSE;
    }

    GstElement *src  = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "src");
    GstElement *sink = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "sink");
    app->depay       = gst_bin_get_by_name(GST_BIN(app->cap_pipe), "depay");

    g_signal_connect(src,  "pad-added",  G_CALLBACK(on_pad_added),  app);
    g_signal_connect(sink, "new-sample", G_CALLBACK(on_new_sample), app);
    gst_object_unref(src);
    gst_object_unref(sink);

    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(app->cap_pipe));
    gst_bus_add_watch(bus, on_cap_bus, app);
    gst_object_unref(bus);

    return gst_element_set_state(app->cap_pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
}
