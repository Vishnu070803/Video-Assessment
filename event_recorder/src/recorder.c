/*
 * recorder.c - Per-clip recording pipeline (appsrc -> h264parse -> mp4mux -> filesink).
 */

#include "app.h"
#include <gst/app/gstappsrc.h>
#include <stdio.h>
#include <string.h>

static void fmt_time(gint64 wall_us, gchar *out, gsize sz)
{
    GDateTime *dt = g_date_time_new_from_unix_local(wall_us / G_USEC_PER_SEC);
    gchar *ts = dt ? g_date_time_format(dt, "%Y-%m-%dT%H:%M:%S") : g_strdup("unknown");

    g_snprintf(out, sz, "%s.%03d", ts, (gint)((wall_us % G_USEC_PER_SEC) / 1000));
    g_free(ts);
    if (dt)
        g_date_time_unref(dt);
}

/* Shallow-copy buffer and rebase PTS/DTS to 0.0s before pushing to appsrc. */
void rec_push(Rec *rec, GstBuffer *buf, gint64 wall_us)
{
    GstClockTime pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : GST_BUFFER_DTS(buf);
    GstClockTime dts = GST_BUFFER_DTS(buf);
    GstBuffer *copy;

    if (!GST_CLOCK_TIME_IS_VALID(pts))
        return;

    copy = gst_buffer_copy(buf);
    GST_BUFFER_PTS(copy) = (pts >= rec->base_pts) ? (pts - rec->base_pts) : 0;
    if (GST_CLOCK_TIME_IS_VALID(dts))
        GST_BUFFER_DTS(copy) = (dts >= rec->base_pts) ? (dts - rec->base_pts) : 0;
    else
        GST_BUFFER_DTS(copy) = GST_CLOCK_TIME_NONE;

    GST_BUFFER_OFFSET(copy) = GST_BUFFER_OFFSET_NONE;
    GST_BUFFER_OFFSET_END(copy) = GST_BUFFER_OFFSET_NONE;

    rec->last_pts = pts;
    rec->last_wall_us = wall_us;
    rec->frames++;
    gst_app_src_push_buffer(GST_APP_SRC(rec->appsrc), copy);
}

static void write_clip_json(const Rec *rec, const gchar *t0, const gchar *t1,
                            gdouble dur, gdouble pre, gdouble pre_sf,
                            gdouble post, gdouble post_sf)
{
    size_t plen = strlen(rec->path);
    gchar meta[280];
    FILE *fp;

    if (plen < 4)
        return;

    g_snprintf(meta, sizeof(meta), "%.*s.json", (int)(plen - 4), rec->path);
    fp = fopen(meta, "w");
    if (!fp)
        return;

    fprintf(fp,
            "{\"clip\":\"%s\",\"reason\":\"%s\",\"start\":\"%s\",\"end\":\"%s\","
            "\"dur\":%.3f,\"pre\":%.3f,\"pre_shortfall\":%.3f,"
            "\"post\":%.3f,\"post_shortfall\":%.3f,\"events\":[",
            rec->path, rec->reason, t0, t1, dur, pre, pre_sf, post, post_sf);

    for (guint i = 0; i < rec->ev_count; i++) {
        gchar et[48];
        gdouble rs = -((gdouble)(rec->ev_pts[i] - rec->base_pts) / GST_SECOND);
        gdouble re = (gdouble)(rec->last_pts - rec->ev_pts[i]) / GST_SECOND;

        fmt_time(rec->ev_wall_us[i], et, sizeof(et));
        fprintf(fp, "%s{\"id\":%u,\"trigger\":\"%s\",\"start_rel\":%.3f,\"end_rel\":%.3f}",
                i ? "," : "", rec->ev_ids[i], et, rs, re);
    }

    fprintf(fp, "]}\n");
    fclose(fp);
}

static void rec_report_and_free(Rec *rec)
{
    gdouble pre;
    gdouble post;
    gdouble dur;
    gdouble pre_sf;
    gdouble post_sf;
    gchar t0[48];
    gchar t1[48];

    gst_element_set_state(rec->pipeline, GST_STATE_NULL);
    gst_object_unref(rec->appsrc);
    gst_object_unref(rec->pipeline);

    pre = (gdouble)(rec->ev_pts[0] - rec->base_pts) / GST_SECOND;
    post = (gdouble)(rec->last_pts - rec->ev_pts[rec->ev_count - 1]) / GST_SECOND;
    dur = (gdouble)(rec->last_pts - rec->base_pts) / GST_SECOND;
    pre_sf = (pre < PRE_EVENT_SEC) ? (PRE_EVENT_SEC - pre) : 0.0;
    post_sf = (post < POST_EVENT_SEC) ? (POST_EVENT_SEC - post) : 0.0;

    fmt_time(rec->start_wall_us, t0, sizeof(t0));
    fmt_time(rec->last_wall_us, t1, sizeof(t1));

    g_print("\n[SAVED] %s (events=%u, dur=%.2fs, frames=%" G_GUINT64_FORMAT ", reason=%s)\n"
            "  Window : %s -> %s\n"
            "  Timing : pre=%.2fs (shortfall=%.2fs) | post=%.2fs (shortfall=%.2fs)\n\n",
            rec->path, rec->ev_count, dur, rec->frames, rec->reason,
            t0, t1, pre, pre_sf, post, post_sf);

    write_clip_json(rec, t0, t1, dur, pre, pre_sf, post, post_sf);
    g_free(rec);
}

static gboolean on_rec_bus(GstBus *bus, GstMessage *msg, gpointer data)
{
    App *app = data;
    Rec *rec;
    gboolean quit;
    gboolean next;

    (void)bus;

    if (GST_MESSAGE_TYPE(msg) != GST_MESSAGE_EOS &&
        GST_MESSAGE_TYPE(msg) != GST_MESSAGE_ERROR)
        return G_SOURCE_CONTINUE;

    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *err = NULL;

        gst_message_parse_error(msg, &err, NULL);
        g_printerr("[REC] Pipeline error: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
    }

    g_mutex_lock(&app->lock);
    rec = app->rec;
    app->rec = NULL;
    app->state = REC_IDLE;
    quit = app->shutting_down;
    next = app->pending_next && app->source_up && !quit;
    app->pending_next = FALSE;
    g_mutex_unlock(&app->lock);

    if (rec)
        rec_report_and_free(rec); /* tear down outside app->lock */

    if (quit)
        g_main_loop_quit(app->loop);
    else if (next)
        trigger_event(app);

    return G_SOURCE_REMOVE;
}

/* Caller must hold app->lock so pre-event GOPs precede live frames in order. */
Rec *rec_start(App *app, guint ev_id, gint64 wall_us)
{
    Gop *oldest;
    Rec *rec;
    GDateTime *dt;
    gchar *ts;
    GstElement *sink;
    GstBus *bus;

    if (g_mkdir_with_parents(app->out_dir, 0755) != 0)
        return NULL;

    oldest = g_queue_peek_head(app->gops);
    rec = g_new0(Rec, 1);
    rec->base_pts = oldest->start_pts;
    rec->last_pts = oldest->start_pts;
    rec->start_wall_us = oldest->start_wall_us;
    rec->last_wall_us = oldest->start_wall_us;
    rec->ev_ids[0] = ev_id;
    rec->ev_pts[0] = app->latest_pts;
    rec->ev_wall_us[0] = wall_us;
    rec->ev_count = 1;

    dt = g_date_time_new_from_unix_local(wall_us / G_USEC_PER_SEC);
    ts = dt ? g_date_time_format(dt, "%Y%m%d_%H%M%S") : g_strdup("00000000_000000");
    g_snprintf(rec->path, sizeof(rec->path), "%s/event_%03u_%s.mp4", app->out_dir, ev_id, ts);
    g_free(ts);
    if (dt)
        g_date_time_unref(dt);

    rec->pipeline = gst_parse_launch(
        "appsrc name=src format=time is-live=false block=false ! "
        "h264parse ! mp4mux ! filesink name=sink",
        NULL);
    if (!rec->pipeline) {
        g_free(rec);
        return NULL;
    }

    rec->appsrc = gst_bin_get_by_name(GST_BIN(rec->pipeline), "src");
    sink = gst_bin_get_by_name(GST_BIN(rec->pipeline), "sink");
    gst_app_src_set_caps(GST_APP_SRC(rec->appsrc), app->caps);
    g_object_set(sink, "location", rec->path, NULL);
    gst_object_unref(sink);

    bus = gst_pipeline_get_bus(GST_PIPELINE(rec->pipeline));
    gst_bus_add_watch(bus, on_rec_bus, app);
    gst_object_unref(bus);

    gst_element_set_state(rec->pipeline, GST_STATE_PLAYING);

    for (GList *l = app->gops->head; l; l = l->next) {
        Gop *gop = l->data;

        for (guint i = 0; i < gop->buffers->len; i++)
            rec_push(rec, g_ptr_array_index(gop->buffers, i), gop->start_wall_us);
    }

    return rec;
}
