/*
 * events.c - Event trigger state machine, 10s watchdog, overlap extend, and heartbeat.
 *
 * State transitions (guarded by app->lock):
 *   REC_IDLE       --[trigger_event]--> REC_RECORDING (starts Pipeline 2 + 10s watchdog)
 *   REC_RECORDING  --[trigger_event]--> REC_RECORDING (EXTEND policy: resets 10s watchdog)
 *   REC_RECORDING  --[watchdog/loss]--> REC_FINALIZING (injects EOS into appsrc)
 *   REC_FINALIZING --[rec bus EOS]----> REC_IDLE
 */

#include "app.h"
#include <gst/app/gstappsrc.h>

/* Inject EOS so mp4mux writes the moov atom before teardown. */
void finalize_rec(App *app, const gchar *reason)
{
    Rec *rec;

    g_mutex_lock(&app->lock);
    if (app->state != REC_RECORDING || !app->rec) {
        g_mutex_unlock(&app->lock);
        return;
    }
    if (app->watchdog_id) {
        g_source_remove(app->watchdog_id);
        app->watchdog_id = 0;
    }
    app->state = REC_FINALIZING;
    rec = app->rec;
    g_strlcpy(rec->reason, reason, sizeof(rec->reason));
    g_mutex_unlock(&app->lock);

    g_print("[EVENT] Finalizing clip (reason=%s)...\n", reason);
    gst_app_src_end_of_stream(GST_APP_SRC(rec->appsrc));
}

static gboolean on_watchdog(gpointer data)
{
    App *app = data;

    g_mutex_lock(&app->lock);
    app->watchdog_id = 0;
    g_mutex_unlock(&app->lock);

    finalize_rec(app, "watchdog_10s");
    return G_SOURCE_REMOVE;
}

void trigger_event(App *app)
{
    gint64 now = g_get_real_time();
    guint post_ms = (guint)(POST_EVENT_SEC * 1000.0);
    guint id;

    g_mutex_lock(&app->lock);
    if (!app->source_up || g_queue_is_empty(app->gops)) {
        g_print("[EVENT] REJECTED: source unavailable or no keyframes buffered yet.\n");
        goto out;
    }

    switch (app->state) {
    case REC_IDLE:
        id = ++app->next_ev_id;
        g_print("[EVENT #%u] Triggered! Buffered=%.2fs -> recording (watchdog=%.0fs)\n",
                id, gop_buffered_sec(app), POST_EVENT_SEC);
        app->rec = rec_start(app, id, now);
        if (app->rec) {
            app->state = REC_RECORDING;
            app->watchdog_id = g_timeout_add(post_ms, on_watchdog, app);
        }
        break;
    case REC_RECORDING:
        if (!app->rec)
            break;
        id = ++app->next_ev_id;
        if (app->rec->ev_count < MAX_EVENTS) {
            guint idx = app->rec->ev_count++;

            app->rec->ev_ids[idx] = id;
            app->rec->ev_pts[idx] = app->latest_pts;
            app->rec->ev_wall_us[idx] = now;
        }
        if (app->watchdog_id)
            g_source_remove(app->watchdog_id);
        app->watchdog_id = g_timeout_add(post_ms, on_watchdog, app);
        g_print("[EVENT #%u] Overlap -> EXTENDED watchdog by %.0fs.\n", id, POST_EVENT_SEC);
        break;
    case REC_FINALIZING:
        app->pending_next = TRUE;
        g_print("[EVENT] Finalizing -> queued next clip immediately after close.\n");
        break;
    }

out:
    g_mutex_unlock(&app->lock);
}

void on_source_lost(App *app, const gchar *reason)
{
    gboolean was_up;
    gboolean rec_on;

    g_mutex_lock(&app->lock);
    was_up = app->source_up;
    app->source_up = FALSE;
    rec_on = (app->state == REC_RECORDING);
    g_mutex_unlock(&app->lock);

    if (was_up)
        g_print("[CAPTURE] Source lost (%s).\n", reason);
    if (rec_on)
        finalize_rec(app, reason);
}

/* Catch abrupt RTSP drops when no frames arrive within HEARTBEAT_MS. */
gboolean on_heartbeat(gpointer data)
{
    App *app = data;
    gboolean stale;

    g_mutex_lock(&app->lock);
    stale = app->source_up &&
            (g_get_monotonic_time() - app->last_frame_mono_us > (gint64)HEARTBEAT_MS * 1000);
    g_mutex_unlock(&app->lock);

    if (stale)
        on_source_lost(app, "heartbeat_timeout");

    return G_SOURCE_CONTINUE;
}
