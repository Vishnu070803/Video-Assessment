/*
 * convert.c - GStreamer conversion pipeline (re-encode & stream-copy), progress & errors.
 *
 * Builds either:
 *   - Re-encode pipeline: decodebin -> scale/I420/x264enc(main) + avenc_aac -> mp4mux(faststart)
 *   - Stream-copy pipeline (--copy): parsebin -> h264parse + aacparse -> mp4mux(faststart)
 * Audio branch is created only when input contains audio so silent clips never stall mp4mux.
 */

#include "app.h"
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    GMainLoop   *loop;
    GstElement  *pipeline;
    GstElement  *vqueue;
    GstElement  *aqueue;                 /* NULL if input has no audio */
    GstClockTime duration_ns;
    gboolean     do_copy;
    gboolean     ok;
    gboolean     interrupted;
} ConvCtx;

/* Links dynamic video/audio pads from decodebin (or parsebin in copy mode) to branch queues. */
static void on_pad_added(GstElement *dec, GstPad *pad, gpointer data) {
    (void)dec;
    ConvCtx *c = (ConvCtx *)data;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, NULL);
    if (!caps) return;

    const gchar *name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
    GstElement *target = NULL;

    if (c->do_copy) {
        if (g_strcmp0(name, "video/x-h264") == 0) target = c->vqueue;
        else if (g_strcmp0(name, "audio/mpeg") == 0) target = c->aqueue;
    } else {
        if (g_str_has_prefix(name, "video/x-raw")) target = c->vqueue;
        else if (g_str_has_prefix(name, "audio/x-raw")) target = c->aqueue;
    }

    if (target) {
        GstPad *sink = gst_element_get_static_pad(target, "sink");
        if (!gst_pad_is_linked(sink)) {
            if (gst_pad_link(pad, sink) != GST_PAD_LINK_OK) {
                g_printerr("[ERROR] Failed to link %s pad.\n", name);
            }
        }
        gst_object_unref(sink);
    }
    gst_caps_unref(caps);
}

/* Queries current pipeline position every 250ms and prints conversion percentage. */
static gboolean on_progress(gpointer data) {
    ConvCtx *c = (ConvCtx *)data;
    gint64 pos = 0, dur = (gint64)c->duration_ns;

    if (gst_element_query_position(c->pipeline, GST_FORMAT_TIME, &pos)) {
        gint64 qdur = 0;
        if (gst_element_query_duration(c->pipeline, GST_FORMAT_TIME, &qdur) && qdur > 0) dur = qdur;

        if (dur > 0) {
            gdouble pct = 100.0 * (gdouble)pos / (gdouble)dur;
            if (pct > 99.9) pct = 99.9;
            g_print("\r[PROGRESS] %5.1f%% (%.2fs / %.2fs)   ",
                    pct, (gdouble)pos / GST_SECOND, (gdouble)dur / GST_SECOND);
        } else {
            g_print("\r[PROGRESS] %.2fs processed...   ", (gdouble)pos / GST_SECOND);
        }
        fflush(stdout);
    }
    return G_SOURCE_CONTINUE;
}

/* Handles EOS (success) and ERROR (failure) on the conversion pipeline bus. */
static gboolean on_bus_msg(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    ConvCtx *c = (ConvCtx *)data;

    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
        g_print("\r[PROGRESS] 100.0%% (completed)               \n");
        c->ok = TRUE;
        g_main_loop_quit(c->loop);
        return G_SOURCE_REMOVE;
    }
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *err = NULL;
        gchar  *dbg = NULL;
        gst_message_parse_error(msg, &err, &dbg);
        g_printerr("\n[ERROR] Conversion failed: %s\n", err ? err->message : "unknown");
        if (dbg) g_printerr("[DEBUG] %s\n", dbg);
        g_clear_error(&err);
        g_free(dbg);
        c->ok = FALSE;
        g_main_loop_quit(c->loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* Cleanly aborts conversion on Ctrl+C / SIGTERM so main() removes partial output. */
static gboolean on_signal(gpointer data) {
    ConvCtx *c = (ConvCtx *)data;
    g_printerr("\n[ERROR] Interrupted by signal.\n");
    c->interrupted = TRUE;
    c->ok = FALSE;
    g_main_loop_quit(c->loop);
    return G_SOURCE_REMOVE;
}

/* Builds and runs the conversion pipeline; deletes partial output file on any failure. */
gboolean run_conversion(const Config *cfg, const MediaInfo *in,
                        guint out_w, guint out_h, gboolean do_copy) {
    /* Ensure output parent directory exists */
    gchar *parent = g_path_get_dirname(cfg->out_path);
    if (g_mkdir_with_parents(parent, 0755) != 0) {
        g_printerr("[ERROR] Cannot create output directory: %s\n", parent);
        g_free(parent);
        return FALSE;
    }
    g_free(parent);

    GString *desc = g_string_new(NULL);
    if (do_copy) {
        g_string_append_printf(desc,
            "filesrc location=\"%s\" ! parsebin name=dec "
            "queue name=vq ! h264parse ! mux.video_0 ",
            cfg->in_path);
        if (in->has_audio) {
            g_string_append(desc, "queue name=aq ! aacparse ! mux.audio_0 ");
        }
        g_string_append_printf(desc,
            "mp4mux name=mux faststart=true ! filesink location=\"%s\"",
            cfg->out_path);
    } else {
        g_string_append_printf(desc,
            "filesrc location=\"%s\" ! decodebin name=dec "
            "queue name=vq ! videoconvert ! videoscale ! "
            "video/x-raw,format=I420,width=%u,height=%u,pixel-aspect-ratio=1/1 ! "
            "x264enc pass=qual quantizer=%u speed-preset=medium ! "
            "video/x-h264,profile=main ! h264parse ! mux.video_0 ",
            cfg->in_path, out_w, out_h, cfg->crf);
        if (in->has_audio) {
            g_string_append_printf(desc,
                "queue name=aq ! audioconvert ! audioresample ! "
                "avenc_aac bitrate=%d ! aacparse ! mux.audio_0 ",
                AUDIO_BITRATE_BPS);
        }
        g_string_append_printf(desc,
            "mp4mux name=mux faststart=true ! filesink location=\"%s\"",
            cfg->out_path);
    }

    GError *err = NULL;
    ConvCtx ctx = {0};
    ctx.pipeline    = gst_parse_launch(desc->str, &err);
    ctx.duration_ns = in->duration_ns;
    ctx.do_copy     = do_copy;
    g_string_free(desc, TRUE);

    if (!ctx.pipeline || err) {
        g_printerr("[ERROR] Pipeline build failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
        if (ctx.pipeline) gst_object_unref(ctx.pipeline);
        return FALSE;
    }

    GstElement *dec = gst_bin_get_by_name(GST_BIN(ctx.pipeline), "dec");
    ctx.vqueue      = gst_bin_get_by_name(GST_BIN(ctx.pipeline), "vq");
    ctx.aqueue      = in->has_audio ? gst_bin_get_by_name(GST_BIN(ctx.pipeline), "aq") : NULL;
    g_signal_connect(dec, "pad-added", G_CALLBACK(on_pad_added), &ctx);
    gst_object_unref(dec);

    ctx.loop = g_main_loop_new(NULL, FALSE);
    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(ctx.pipeline));
    guint bus_id  = gst_bus_add_watch(bus, on_bus_msg, &ctx);
    gst_object_unref(bus);

    guint prog_id = g_timeout_add(PROGRESS_POLL_MS, on_progress, &ctx);
    guint sig1    = g_unix_signal_add(SIGINT,  on_signal, &ctx);
    guint sig2    = g_unix_signal_add(SIGTERM, on_signal, &ctx);

    if (gst_element_set_state(ctx.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        g_printerr("[ERROR] Failed to start conversion pipeline.\n");
    } else {
        g_main_loop_run(ctx.loop);
    }

    g_source_remove(prog_id);
    if (!ctx.interrupted) { g_source_remove(sig1); g_source_remove(sig2); }
    if (!ctx.ok && !ctx.interrupted) { /* bus_id already removed on EOS/ERROR if triggered */ }
    (void)bus_id;

    gst_element_set_state(ctx.pipeline, GST_STATE_NULL);
    if (ctx.vqueue) gst_object_unref(ctx.vqueue);
    if (ctx.aqueue) gst_object_unref(ctx.aqueue);
    gst_object_unref(ctx.pipeline);
    g_main_loop_unref(ctx.loop);

    if (!ctx.ok) {
        unlink(cfg->out_path);                           /* never leave corrupt partial MP4 */
    }
    return ctx.ok;
}
