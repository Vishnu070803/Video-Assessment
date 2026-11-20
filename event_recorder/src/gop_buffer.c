/*
 * gop_buffer.c - Bounded GOP-aligned pre-event ring buffer.
 *
 * Groups encoded H.264 access units into complete GOPs (IDR keyframe + P-frames)
 * and evicts whole oldest GOPs so clips always start on a keyframe while memory
 * stays bounded to ~PRE_EVENT_SEC (capped by MAX_BUFFER_BYTES).
 * Callers must hold app->lock.
 */

#include "app.h"

static void gop_free(gpointer ptr)
{
    Gop *gop = ptr;

    g_ptr_array_unref(gop->buffers);
    g_free(gop);
}

void gop_clear(App *app)
{
    while (!g_queue_is_empty(app->gops))
        gop_free(g_queue_pop_head(app->gops));

    g_clear_pointer(&app->caps, gst_caps_unref);
    app->buf_bytes = 0;
    app->latest_pts = GST_CLOCK_TIME_NONE;
}

gdouble gop_buffered_sec(const App *app)
{
    Gop *head;

    if (g_queue_is_empty(app->gops) || !GST_CLOCK_TIME_IS_VALID(app->latest_pts))
        return 0.0;

    head = g_queue_peek_head(app->gops);
    if (app->latest_pts <= head->start_pts)
        return 0.0;

    return (gdouble)(app->latest_pts - head->start_pts) / GST_SECOND;
}

static void evict_old_gops(App *app)
{
    GstClockTime pre_ns = (GstClockTime)(PRE_EVENT_SEC * GST_SECOND);

    /* Keep at least one GOP; drop older complete GOPs once remaining span >= PRE_EVENT_SEC. */
    while (g_queue_get_length(app->gops) > 1) {
        Gop *second = g_queue_peek_nth(app->gops, 1);
        GstClockTime rem = (app->latest_pts > second->start_pts)
                           ? (app->latest_pts - second->start_pts) : 0;

        if (rem < pre_ns && app->buf_bytes <= MAX_BUFFER_BYTES)
            break;

        Gop *old = g_queue_pop_head(app->gops);
        app->buf_bytes -= old->bytes;
        gop_free(old);
    }
}

void gop_push(App *app, GstBuffer *buf, GstCaps *caps, gint64 wall_us)
{
    GstClockTime pts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : GST_BUFFER_DTS(buf);
    gboolean is_key;
    Gop *tail;
    gsize sz;

    if (!GST_CLOCK_TIME_IS_VALID(pts))
        return;

    is_key = !GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
    if (g_queue_is_empty(app->gops) && !is_key)
        return; /* never start a clip on a P-frame */

    if (GST_CLOCK_TIME_IS_VALID(app->latest_pts) && pts < app->latest_pts) {
        if (!is_key)
            return;
        gop_clear(app); /* guard against PTS wrap or stream reset */
    }

    if (caps && (!app->caps || !gst_caps_is_equal(app->caps, caps))) {
        g_clear_pointer(&app->caps, gst_caps_unref);
        app->caps = gst_caps_ref(caps);
    }

    if (is_key) {
        Gop *gop = g_new0(Gop, 1);

        gop->start_pts = pts;
        gop->start_wall_us = wall_us;
        gop->buffers = g_ptr_array_new_with_free_func((GDestroyNotify)gst_buffer_unref);
        g_queue_push_tail(app->gops, gop);
    }

    tail = g_queue_peek_tail(app->gops);
    sz = gst_buffer_get_size(buf);
    g_ptr_array_add(tail->buffers, gst_buffer_ref(buf));
    tail->bytes += sz;
    app->buf_bytes += sz;
    app->latest_pts = pts;

    evict_old_gops(app);
}
