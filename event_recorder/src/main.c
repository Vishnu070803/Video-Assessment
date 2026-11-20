/*
 * main.c - Entry point, keyboard watcher, Unix signals, and teardown.
 *
 * Usage: ./event_recorder [rtsp_url] [output_dir]
 * Keys : [e] + Enter = Trigger | [s] + Enter = Status | [q] + Enter = Quit
 */

#include "app.h"
#include <ctype.h>
#include <glib-unix.h>
#include <signal.h>
#include <unistd.h>

static void shutdown_app(App *app, const gchar *reason)
{
    RecState st;

    g_mutex_lock(&app->lock);
    if (app->shutting_down) {
        g_mutex_unlock(&app->lock);
        return;
    }
    app->shutting_down = TRUE;
    st = app->state;
    g_mutex_unlock(&app->lock);

    g_print("[APP] Shutting down (%s)...\n", reason);
    if (st == REC_RECORDING)
        finalize_rec(app, reason);
    else if (st == REC_IDLE)
        g_main_loop_quit(app->loop);
}

static gboolean on_signal(gpointer data)
{
    shutdown_app(data, "signal");
    return G_SOURCE_REMOVE;
}

static void print_status(App *app)
{
    g_mutex_lock(&app->lock);
    g_print("[STATUS] source=%s | state=%d | buffered=%.2fs (%u GOPs, %.2f MB)\n",
            app->source_up ? "UP" : "DOWN", app->state, gop_buffered_sec(app),
            g_queue_get_length(app->gops),
            (gdouble)app->buf_bytes / (1024.0 * 1024.0));
    g_mutex_unlock(&app->lock);
}

static gboolean on_stdin(GIOChannel *ch, GIOCondition cond, gpointer data)
{
    App *app = data;
    gchar buf[32];
    gssize n;

    (void)ch;

    if (!(cond & G_IO_IN)) {
        app->stdin_id = 0;
        return G_SOURCE_REMOVE;
    }

    n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n <= 0) {
        app->stdin_id = 0;
        return G_SOURCE_REMOVE;
    }

    for (gssize i = 0; i < n; i++) {
        switch (tolower((unsigned char)buf[i])) {
        case 'e':
            trigger_event(app);
            break;
        case 's':
            print_status(app);
            break;
        case 'q':
            app->stdin_id = 0;
            shutdown_app(app, "user_quit");
            return G_SOURCE_REMOVE;
        default:
            break;
        }
    }

    return G_SOURCE_CONTINUE;
}

int main(int argc, char *argv[])
{
    App app = { 0 };
    GIOChannel *io;
    int ret = 1;

    gst_init(&argc, &argv);

    app.rtsp_url = (argc > 1) ? argv[1] : DEFAULT_RTSP_URL;
    app.out_dir = (argc > 2) ? argv[2] : DEFAULT_OUT_DIR;
    app.latest_pts = GST_CLOCK_TIME_NONE;
    app.gops = g_queue_new();
    app.loop = g_main_loop_new(NULL, FALSE);
    g_mutex_init(&app.lock);

    g_print("Event Recorder | src=%s | out=%s | pre=%.0fs post=%.0fs (policy=EXTEND)\n"
            "Commands (press key + Enter): [e]=Trigger  [s]=Status  [q]=Quit\n",
            app.rtsp_url, app.out_dir, PRE_EVENT_SEC, POST_EVENT_SEC);

    if (!start_capture(&app))
        goto out;

    io = g_io_channel_unix_new(STDIN_FILENO);
    app.stdin_id = g_io_add_watch(io, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdin, &app);
    g_io_channel_unref(io);

    app.heartbeat_id = g_timeout_add(500, on_heartbeat, &app);
    g_unix_signal_add(SIGINT, on_signal, &app);
    g_unix_signal_add(SIGTERM, on_signal, &app);

    g_main_loop_run(app.loop);
    ret = 0;

out:
    if (app.heartbeat_id)
        g_source_remove(app.heartbeat_id);
    if (app.watchdog_id)
        g_source_remove(app.watchdog_id);
    if (app.stdin_id)
        g_source_remove(app.stdin_id);
    if (app.cap_pipe) {
        gst_element_set_state(app.cap_pipe, GST_STATE_NULL);
        gst_object_unref(app.cap_pipe);
    }
    if (app.depay)
        gst_object_unref(app.depay);
    gop_clear(&app);
    g_queue_free(app.gops);
    g_mutex_clear(&app.lock);
    g_main_loop_unref(app.loop);
    g_print("[APP] Exited cleanly.\n");
    return ret;
}
