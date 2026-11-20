/*
 * recorder.c - Static Pipeline 2 (appsrc -> h264parse -> mp4mux -> filesink).
 *
 * Handles clip creation, shallow-copy timestamp rebasing (PTS = pts - base_pts),
 * EOS-driven MP4 finalization (moov atom flush), and console/JSON timing reports.
 */

#include "app.h"
#include <gst/app/gstappsrc.h>
#include <stdio.h>
#include <string.h>

/* Formats local wall-clock microseconds as ISO-8601 (YYYY-MM-DDTHH:MM:SS.mmm). */
static void fmt_time(gint64 wall_us, gchar *out, gsize sz) {
    GDateTime *dt = g_date_time_new_from_unix_local(wall_us / G_USEC_PER_SEC);
    gchar *s = dt ? g_date_time_format(dt, "%Y-%m-%dT%H:%M:%S") : g_strdup("unknown");
    g_snprintf(out, sz, "%s.%03d", s, (gint)((wall_us % G_USEC_PER_SEC) / 1000));
    g_free(s);
    if (dt) g_date_time_unref(dt);
}

/* Shallow-copies one encoded frame, rebases PTS/DTS to clip start (0.0s), and pushes to appsrc. */
void rec_push(Rec *r, GstBuffer *buf, gint64 wall_us) {
    GstClockTime pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : GST_BUFFER_DTS(buf);
    GstClockTime dts = GST_BUFFER_DTS(buf);
    if (!GST_CLOCK_TIME_IS_VALID(pts)) return;

    GstBuffer *copy = gst_buffer_copy(buf);
    GST_BUFFER_PTS(copy)        = (pts >= r->base_pts) ? (pts - r->base_pts) : 0;
    GST_BUFFER_DTS(copy)        = GST_CLOCK_TIME_IS_VALID(dts)
                                  ? ((dts >= r->base_pts) ? (dts - r->base_pts) : 0)
                                  : GST_CLOCK_TIME_NONE;
    GST_BUFFER_OFFSET(copy)     = GST_BUFFER_OFFSET_NONE;
    GST_BUFFER_OFFSET_END(copy) = GST_BUFFER_OFFSET_NONE;

    r->last_pts     = pts;
    r->last_wall_us = wall_us;
    r->frames++;
    gst_app_src_push_buffer(GST_APP_SRC(r->appsrc), copy);
}

/* Tears down Pipeline 2, prints clip timing/shortfalls, writes companion JSON, and frees Rec. */
static void rec_report_and_free(Rec *r) {
    gst_element_set_state(r->pipeline, GST_STATE_NULL);
    gst_object_unref(r->pipeline);

    gdouble pre  = (gdouble)(r->ev_pts[0] - r->base_pts) / GST_SECOND;
    gdouble post = (gdouble)(r->last_pts - r->ev_pts[r->ev_count - 1]) / GST_SECOND;
    gdouble dur  = (gdouble)(r->last_pts - r->base_pts) / GST_SECOND;
    gdouble pre_sf  = (pre  < PRE_EVENT_SEC)  ? (PRE_EVENT_SEC  - pre)  : 0.0;
    gdouble post_sf = (post < POST_EVENT_SEC) ? (POST_EVENT_SEC - post) : 0.0;

    gchar t0[48], t1[48];
    fmt_time(r->start_wall_us, t0, sizeof(t0));
    fmt_time(r->last_wall_us,  t1, sizeof(t1));

    g_print("\n[SAVED] %s (events=%u, dur=%.2fs, frames=%" G_GUINT64_FORMAT ", reason=%s)\n"
            "  Window : %s -> %s\n"
            "  Timing : pre=%.2fs (shortfall=%.2fs) | post=%.2fs (shortfall=%.2fs)\n\n",
            r->path, r->ev_count, dur, r->frames, r->reason, t0, t1, pre, pre_sf, post, post_sf);

    gchar meta[280];
    g_snprintf(meta, sizeof(meta), "%.*s.json", (int)(strlen(r->path) - 4), r->path);
    FILE *fp = fopen(meta, "w");
    if (fp) {
        fprintf(fp, "{\"clip\":\"%s\",\"reason\":\"%s\",\"start\":\"%s\",\"end\":\"%s\","
                    "\"dur\":%.3f,\"pre\":%.3f,\"pre_shortfall\":%.3f,"
                    "\"post\":%.3f,\"post_shortfall\":%.3f,\"events\":[",
                r->path, r->reason, t0, t1, dur, pre, pre_sf, post, post_sf);
        for (guint i = 0; i < r->ev_count; i++) {
            gchar et[48];
            fmt_time(r->ev_wall_us[i], et, sizeof(et));
            gdouble rs = -((gdouble)(r->ev_pts[i] - r->base_pts) / GST_SECOND);
            gdouble re =  ((gdouble)(r->last_pts  - r->ev_pts[i]) / GST_SECOND);
            fprintf(fp, "%s{\"id\":%u,\"trigger\":\"%s\",\"start_rel\":%.3f,\"end_rel\":%.3f}",
                    i ? "," : "", r->ev_ids[i], et, rs, re);
        }
        fprintf(fp, "]}\n");
        fclose(fp);
    }
    g_free(r);
}

/* Pipeline 2 bus watch: runs on GMainLoop when mp4mux finishes flushing EOS (or errors). */
static gboolean on_rec_bus(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    App *app = (App *)data;
    if (GST_MESSAGE_TYPE(msg) != GST_MESSAGE_EOS && GST_MESSAGE_TYPE(msg) != GST_MESSAGE_ERROR)
        return G_SOURCE_CONTINUE;

    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *e = NULL;
        gst_message_parse_error(msg, &e, NULL);
        g_printerr("[REC] Pipeline error: %s\n", e ? e->message : "unknown");
        g_clear_error(&e);
    }

    g_mutex_lock(&app->lock);
    Rec *r = app->rec;
    app->rec   = NULL;
    app->state = REC_IDLE;
    gboolean quit = app->shutting_down;
    gboolean next = app->pending_next && app->source_up && !quit;
    app->pending_next = FALSE;
    g_mutex_unlock(&app->lock);

    if (r) rec_report_and_free(r);                       /* tear down outside mutex */
    if (quit)      g_main_loop_quit(app->loop);
    else if (next) trigger_event(app);
    return G_SOURCE_REMOVE;
}

/* Creates Pipeline 2, sets output path/caps, and flushes all buffered pre-event GOPs.
 * Caller holds app->lock so pre-event frames precede live post-event frames in strict order. */
Rec *rec_start(App *app, guint ev_id, gint64 wall_us) {
    if (g_mkdir_with_parents(app->out_dir, 0755) != 0) return NULL;

    Gop *oldest = g_queue_peek_head(app->gops);
    Rec *r = g_new0(Rec, 1);
    r->base_pts = r->last_pts = oldest->start_pts;
    r->start_wall_us = r->last_wall_us = oldest->start_wall_us;
    r->ev_ids[0] = ev_id; r->ev_pts[0] = app->latest_pts; r->ev_wall_us[0] = wall_us;
    r->ev_count  = 1;

    GDateTime *dt = g_date_time_new_from_unix_local(wall_us / G_USEC_PER_SEC);
    gchar *ts = dt ? g_date_time_format(dt, "%Y%m%d_%H%M%S") : g_strdup("00000000_000000");
    g_snprintf(r->path, sizeof(r->path), "%s/event_%03u_%s.mp4", app->out_dir, ev_id, ts);
    g_free(ts);
    if (dt) g_date_time_unref(dt);

    r->pipeline = gst_parse_launch(
        "appsrc name=src format=time is-live=false block=false ! h264parse ! mp4mux ! filesink name=sink",
        NULL);
    if (!r->pipeline) { g_free(r); return NULL; }

    r->appsrc = gst_bin_get_by_name(GST_BIN(r->pipeline), "src");
    GstElement *sink = gst_bin_get_by_name(GST_BIN(r->pipeline), "sink");
    gst_app_src_set_caps(GST_APP_SRC(r->appsrc), app->caps);
    g_object_set(sink, "location", r->path, NULL);
    gst_object_unref(sink);
    gst_object_unref(r->appsrc);                         /* pipeline retains ownership */

    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(r->pipeline));
    gst_bus_add_watch(bus, on_rec_bus, app);
    gst_object_unref(bus);

    gst_element_set_state(r->pipeline, GST_STATE_PLAYING);

    for (GList *l = app->gops->head; l; l = l->next) {
        Gop *g = l->data;
        for (guint i = 0; i < g->buffers->len; i++)
            rec_push(r, g_ptr_array_index(g->buffers, i), g->start_wall_us);
    }
    return r;
}
