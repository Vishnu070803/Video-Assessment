/*
 * gop_buffer.c - Bounded GOP-aligned pre-event ring buffer.
 *
 * Groups encoded H.264 access units into complete GOPs (IDR keyframe + P-frames).
 * Evicts only whole oldest GOPs so every recorded clip starts cleanly on an IDR
 * keyframe, while keeping memory bounded to ~PRE_EVENT_SEC (plus MAX_BUFFER_BYTES).
 * All functions expect the caller to hold app->lock.
 */

#include "app.h"

/* Frees a Gop chunk and unrefs all contained GstBuffers via GPtrArray destroy func. */
static void gop_free(gpointer p) {
    Gop *g = (Gop *)p;
    g_ptr_array_unref(g->buffers);
    g_free(g);
}

/* Empties all buffered GOPs and cached caps (used on PTS reset or shutdown). */
void gop_clear(App *app) {
    while (!g_queue_is_empty(app->gops)) gop_free(g_queue_pop_head(app->gops));
    g_clear_pointer(&app->caps, gst_caps_unref);
    app->buf_bytes  = 0;
    app->latest_pts = GST_CLOCK_TIME_NONE;
}

/* Returns currently buffered history span in seconds (latest_pts - oldest_gop.start_pts). */
gdouble gop_buffered_sec(const App *app) {
    if (g_queue_is_empty(app->gops) || !GST_CLOCK_TIME_IS_VALID(app->latest_pts)) return 0.0;
    Gop *head = g_queue_peek_head(app->gops);
    return (app->latest_pts > head->start_pts)
           ? (gdouble)(app->latest_pts - head->start_pts) / GST_SECOND : 0.0;
}

/* Appends one encoded H.264 buffer, opening a new GOP on IDR keyframes and evicting old GOPs. */
void gop_push(App *app, GstBuffer *buf, GstCaps *caps, gint64 wall_us) {
    GstClockTime pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : GST_BUFFER_DTS(buf);
    if (!GST_CLOCK_TIME_IS_VALID(pts)) return;

    gboolean is_key = !GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
    if (g_queue_is_empty(app->gops) && !is_key) return;  /* never start on a P-frame */

    if (GST_CLOCK_TIME_IS_VALID(app->latest_pts) && pts < app->latest_pts) {
        if (!is_key) return;
        gop_clear(app);                                  /* guard against PTS wrap/reset */
    }
    if (caps && (!app->caps || !gst_caps_is_equal(app->caps, caps))) {
        g_clear_pointer(&app->caps, gst_caps_unref);
        app->caps = gst_caps_ref(caps);
    }

    if (is_key) {
        Gop *g = g_new0(Gop, 1);
        g->start_pts     = pts;
        g->start_wall_us = wall_us;
        g->buffers       = g_ptr_array_new_with_free_func((GDestroyNotify)gst_buffer_unref);
        g_queue_push_tail(app->gops, g);
    }

    Gop *tail = g_queue_peek_tail(app->gops);
    gsize sz  = gst_buffer_get_size(buf);
    g_ptr_array_add(tail->buffers, gst_buffer_ref(buf));
    tail->bytes     += sz;
    app->buf_bytes  += sz;
    app->latest_pts  = pts;

    /* Evict oldest complete GOP while remaining history stays >= PRE_EVENT_SEC */
    GstClockTime pre_ns = (GstClockTime)(PRE_EVENT_SEC * GST_SECOND);
    while (g_queue_get_length(app->gops) > 1) {
        Gop *second = g_queue_peek_nth(app->gops, 1);
        GstClockTime rem = (app->latest_pts > second->start_pts) ? (app->latest_pts - second->start_pts) : 0;
        if (rem >= pre_ns || app->buf_bytes > MAX_BUFFER_BYTES) {
            Gop *old = g_queue_pop_head(app->gops);
            app->buf_bytes -= old->bytes;
            gop_free(old);
        } else {
            break;
        }
    }
}
