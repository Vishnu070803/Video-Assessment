/*
 * events.c - Event trigger state machine, 10s watchdog, overlap extension & heartbeat.
 *
 * State transitions (guarded by app->lock):
 *   REC_IDLE       --[trigger_event]--> REC_RECORDING (starts Pipeline 2 + 10s watchdog)
 *   REC_RECORDING  --[trigger_event]--> REC_RECORDING (EXTEND policy: resets 10s watchdog)
 *   REC_RECORDING  --[watchdog/loss]--> REC_FINALIZING (injects EOS into appsrc)
 *   REC_FINALIZING --[rec bus EOS]----> REC_IDLE
 */

#include "app.h"
#include <gst/app/gstappsrc.h>

/* Transitions REC_RECORDING -> REC_FINALIZING and injects EOS so mp4mux writes moov cleanly. */
void finalize_rec(App *app, const gchar *reason) {
    g_mutex_lock(&app->lock);
    if (app->state != REC_RECORDING || !app->rec) { g_mutex_unlock(&app->lock); return; }
    if (app->watchdog_id) { g_source_remove(app->watchdog_id); app->watchdog_id = 0; }
    app->state = REC_FINALIZING;
    Rec *r = app->rec;
    g_strlcpy(r->reason, reason, sizeof(r->reason));
    g_mutex_unlock(&app->lock);

    g_print("[EVENT] Finalizing clip (reason=%s)...\n", reason);
    gst_app_src_end_of_stream(GST_APP_SRC(r->appsrc));
}

/* GLib timeout callback fired POST_EVENT_SEC after the most recent trigger. */
static gboolean on_watchdog(gpointer data) {
    App *app = (App *)data;
    g_mutex_lock(&app->lock);
    app->watchdog_id = 0;
    g_mutex_unlock(&app->lock);
    finalize_rec(app, "watchdog_10s");
    return G_SOURCE_REMOVE;
}

/* Handles a keyboard event trigger: starts a clip, extends active clip, or queues next. */
void trigger_event(App *app) {
    gint64 now = g_get_real_time();
    guint post_ms = (guint)(POST_EVENT_SEC * 1000.0);

    g_mutex_lock(&app->lock);
    if (!app->source_up || g_queue_is_empty(app->gops)) {
        g_print("[EVENT] REJECTED: source unavailable or no keyframes buffered yet.\n");
        g_mutex_unlock(&app->lock);
        return;
    }

    if (app->state == REC_IDLE) {
        guint id = ++app->next_ev_id;
        g_print("[EVENT #%u] Triggered! Buffered=%.2fs -> recording (watchdog=%.0fs)\n",
                id, gop_buffered_sec(app), POST_EVENT_SEC);
        app->rec = rec_start(app, id, now);
        if (app->rec) {
            app->state       = REC_RECORDING;
            app->watchdog_id = g_timeout_add(post_ms, on_watchdog, app);
        }
    } else if (app->state == REC_RECORDING && app->rec) {
        /* Overlap policy: EXTEND active clip's watchdog back to +POST_EVENT_SEC */
        guint id = ++app->next_ev_id;
        if (app->rec->ev_count < MAX_EVENTS) {
            guint k = app->rec->ev_count++;
            app->rec->ev_ids[k]     = id;
            app->rec->ev_pts[k]     = app->latest_pts;
            app->rec->ev_wall_us[k] = now;
        }
        if (app->watchdog_id) g_source_remove(app->watchdog_id);
        app->watchdog_id = g_timeout_add(post_ms, on_watchdog, app);
        g_print("[EVENT #%u] Overlap -> EXTENDED watchdog by %.0fs.\n", id, POST_EVENT_SEC);
    } else {
        app->pending_next = TRUE;
        g_print("[EVENT] Finalizing -> queued next clip immediately after close.\n");
    }
    g_mutex_unlock(&app->lock);
}

/* Marks video source unavailable and flushes EOS if a recording is currently active. */
void on_source_lost(App *app, const gchar *reason) {
    g_mutex_lock(&app->lock);
    gboolean was_up = app->source_up;
    app->source_up  = FALSE;
    gboolean rec_on = (app->state == REC_RECORDING);
    g_mutex_unlock(&app->lock);

    if (was_up) g_print("[CAPTURE] Source lost (%s).\n", reason);
    if (rec_on) finalize_rec(app, reason);
}

/* Periodic 500ms check: catches abrupt RTSP crashes if no frames arrive for HEARTBEAT_MS. */
gboolean on_heartbeat(gpointer data) {
    App *app = (App *)data;
    g_mutex_lock(&app->lock);
    gboolean stale = app->source_up &&
                     (g_get_monotonic_time() - app->last_frame_mono_us > (gint64)HEARTBEAT_MS * 1000);
    g_mutex_unlock(&app->lock);
    if (stale) on_source_lost(app, "heartbeat_timeout");
    return G_SOURCE_CONTINUE;
}
