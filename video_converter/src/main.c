/*
 * main.c - CLI parsing, input/output inspection, and comparison table.
 *
 * Usage:
 *   ./video_converter <input> <output.mp4> <WxH> [--copy] [--quality low|medium|high]
 */

#include "app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_usage(const gchar *prog)
{
    g_printerr("Usage: %s <input> <output.mp4> <WxH> [--copy] [--quality low|medium|high]\n"
               "Example: %s sample.mkv out.mp4 1280x720 --quality medium\n",
               prog, prog);
}

static gboolean parse_resolution(const gchar *s, guint *w, guint *h)
{
    unsigned int pw = 0;
    unsigned int ph = 0;
    char extra = 0;

    if (sscanf(s, "%u%*1[xX]%u%c", &pw, &ph, &extra) != 2 || pw < 16 || ph < 16)
        return FALSE;

    *w = (guint)pw;
    *h = (guint)ph;
    return TRUE;
}

static gboolean parse_quality(const gchar *q, Config *cfg)
{
    if (strcmp(q, "low") == 0) {
        cfg->crf = 28;
        cfg->quality_name = "low";
        return TRUE;
    }
    if (strcmp(q, "medium") == 0) {
        cfg->crf = 23;
        cfg->quality_name = "medium";
        return TRUE;
    }
    if (strcmp(q, "high") == 0) {
        cfg->crf = 18;
        cfg->quality_name = "high";
        return TRUE;
    }
    return FALSE;
}

static gboolean parse_args(int argc, char *argv[], Config *cfg)
{
    if (argc < 4) {
        print_usage(argv[0]);
        return FALSE;
    }

    cfg->in_path = argv[1];
    cfg->out_path = argv[2];
    cfg->want_copy = FALSE;
    cfg->crf = 23;
    cfg->quality_name = "medium";

    if (!parse_resolution(argv[3], &cfg->req_w, &cfg->req_h)) {
        g_printerr("[ERROR] Invalid resolution '%s' (expected WxH with W,H >= 16, e.g. 1280x720).\n",
                   argv[3]);
        return FALSE;
    }

    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--copy") == 0) {
            cfg->want_copy = TRUE;
        } else if (strcmp(argv[i], "--quality") == 0 && i + 1 < argc) {
            const gchar *q = argv[++i];

            if (!parse_quality(q, cfg)) {
                g_printerr("[ERROR] Invalid quality '%s' (choose low, medium, or high).\n", q);
                return FALSE;
            }
        } else {
            g_printerr("[ERROR] Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return FALSE;
        }
    }

    return TRUE;
}

static void print_media_row(const gchar *label, const MediaInfo *m)
{
    gdouble fps = (m->fps_den > 0) ? ((gdouble)m->fps_num / m->fps_den) : 0.0;
    gdouble dur = (gdouble)m->duration_ns / GST_SECOND;
    gdouble kb = (gdouble)m->file_bytes / 1024.0;

    g_print("  %-7s | %-12s | %-10s | %4ux%-4u | %6.2f fps | %6.2fs | %8.1f KB\n",
            label, m->v_codec, m->has_audio ? m->a_codec : "none",
            m->width, m->height, fps, dur, kb);
}

int main(int argc, char *argv[])
{
    Config cfg = { 0 };
    MediaInfo in = { 0 };
    MediaInfo out = { 0 };
    gchar err_buf[256] = { 0 };
    guint out_w = 0;
    guint out_h = 0;
    gboolean do_copy = FALSE;
    gint64 t0;
    gdouble elapsed;

    gst_init(&argc, &argv);

    if (!parse_args(argc, argv, &cfg))
        return 1;

    if (access(cfg.in_path, R_OK) != 0) {
        g_printerr("[ERROR] Input file not found or unreadable: %s\n", cfg.in_path);
        return 1;
    }

    if (!probe_file(cfg.in_path, &in, err_buf, sizeof(err_buf))) {
        g_printerr("[ERROR] %s\n", err_buf);
        return 1;
    }

    compute_fit_size(&in, cfg.req_w, cfg.req_h, &out_w, &out_h);

    if (cfg.want_copy) {
        gchar reason[128] = { 0 };

        if (can_stream_copy(&in, cfg.req_w, cfg.req_h, reason, sizeof(reason))) {
            do_copy = TRUE;
            out_w = in.width;
            out_h = in.height;
            g_print("[MODE] Stream copy enabled: %s\n", reason);
        } else {
            g_print("[MODE] Stream copy skipped (%s) -> re-encoding.\n", reason);
        }
    }

    g_print("[INFO] Input   : %s (%ux%u, %s, audio=%s)\n",
            cfg.in_path, in.width, in.height, in.v_codec,
            in.has_audio ? in.a_codec : "none");
    g_print("[INFO] Target  : %s (box=%ux%u -> fit=%ux%u, mode=%s, quality=%s/CRF%u)\n",
            cfg.out_path, cfg.req_w, cfg.req_h, out_w, out_h,
            do_copy ? "stream-copy" : "re-encode", cfg.quality_name, cfg.crf);

    t0 = g_get_monotonic_time();
    if (!run_conversion(&cfg, &in, out_w, out_h, do_copy))
        return 1;
    elapsed = (gdouble)(g_get_monotonic_time() - t0) / G_USEC_PER_SEC;

    if (!probe_file(cfg.out_path, &out, err_buf, sizeof(err_buf))) {
        g_printerr("[ERROR] Output verification failed: %s\n", err_buf);
        return 1;
    }

    g_print("[DONE] Converted in %.2fs -> %s\n", elapsed, cfg.out_path);
    g_print("  Stream  | Video Codec  | Audio      | Resolution | Frame Rate | Dur     | Size\n");
    g_print("  --------+--------------+------------+------------+------------+---------+-----------\n");
    print_media_row("Input", &in);
    print_media_row("Output", &out);

    return 0;
}
