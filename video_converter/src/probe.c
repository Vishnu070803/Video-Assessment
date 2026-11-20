/*
 * probe.c - Media inspection (GstDiscoverer) and aspect-ratio fit calculation.
 *
 * Inspects container/streams before conversion (and verifies the output MP4
 * afterward), computes even-rounded fit dimensions preserving display aspect
 * ratio without stretching, and checks stream-copy eligibility.
 */

#include "app.h"
#include <gst/pbutils/pbutils.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>

/* Extracts codec name, dimensions, PAR, FPS, audio presence, and duration via GstDiscoverer. */
gboolean probe_file(const gchar *path, MediaInfo *out, gchar *err_buf, gsize err_sz) {
    memset(out, 0, sizeof(*out));
    out->par_num = out->par_den = 1;

    struct stat st;
    if (stat(path, &st) != 0) {
        g_snprintf(err_buf, err_sz, "Cannot access file: %s", path);
        return FALSE;
    }
    out->file_bytes = (gint64)st.st_size;

    GError *err = NULL;
    gchar *abs_path = g_canonicalize_filename(path, NULL);
    gchar *uri      = g_filename_to_uri(abs_path, NULL, &err);
    g_free(abs_path);
    if (!uri) {
        g_snprintf(err_buf, err_sz, "Invalid path URI: %s", err ? err->message : path);
        g_clear_error(&err);
        return FALSE;
    }

    GstDiscoverer *disc = gst_discoverer_new(10 * GST_SECOND, &err);
    if (!disc) {
        g_snprintf(err_buf, err_sz, "Failed to init GstDiscoverer: %s", err ? err->message : "unknown");
        g_clear_error(&err);
        g_free(uri);
        return FALSE;
    }

    GstDiscovererInfo *info = gst_discoverer_discover_uri(disc, uri, &err);
    g_free(uri);

    if (!info || gst_discoverer_info_get_result(info) != GST_DISCOVERER_OK) {
        g_snprintf(err_buf, err_sz, "Unsupported or unreadable media (%s)",
                   err ? err->message : "discoverer failed");
        g_clear_error(&err);
        if (info) gst_discoverer_info_unref(info);
        g_object_unref(disc);
        return FALSE;
    }

    out->duration_ns = gst_discoverer_info_get_duration(info);

    GstDiscovererStreamInfo *root = gst_discoverer_info_get_stream_info(info);
    if (root) {
        GstCaps *ccaps = gst_discoverer_stream_info_get_caps(root);
        if (ccaps) {
            const gchar *cname = gst_structure_get_name(gst_caps_get_structure(ccaps, 0));
            g_strlcpy(out->container, cname ? cname : "unknown", sizeof(out->container));
            gst_caps_unref(ccaps);
        }
        gst_discoverer_stream_info_unref(root);
    }

    GList *vlist = gst_discoverer_info_get_video_streams(info);
    if (vlist) {
        GstDiscovererVideoInfo *vi = (GstDiscovererVideoInfo *)vlist->data;
        out->has_video = TRUE;
        out->width     = gst_discoverer_video_info_get_width(vi);
        out->height    = gst_discoverer_video_info_get_height(vi);
        out->par_num   = gst_discoverer_video_info_get_par_num(vi);
        out->par_den   = gst_discoverer_video_info_get_par_denom(vi);
        out->fps_num   = gst_discoverer_video_info_get_framerate_num(vi);
        out->fps_den   = gst_discoverer_video_info_get_framerate_denom(vi);
        if (out->par_num == 0 || out->par_den == 0) { out->par_num = out->par_den = 1; }

        GstCaps *caps = gst_discoverer_stream_info_get_caps(GST_DISCOVERER_STREAM_INFO(vi));
        if (caps) {
            const gchar *name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
            g_strlcpy(out->v_codec, name ? name : "unknown", sizeof(out->v_codec));
            out->is_h264 = (g_strcmp0(name, "video/x-h264") == 0);
            gst_caps_unref(caps);
        }
        gst_discoverer_stream_info_list_free(vlist);
    }

    GList *alist = gst_discoverer_info_get_audio_streams(info);
    if (alist) {
        GstDiscovererStreamInfo *ai = (GstDiscovererStreamInfo *)alist->data;
        out->has_audio = TRUE;
        GstCaps *caps  = gst_discoverer_stream_info_get_caps(ai);
        if (caps) {
            const GstStructure *s = gst_caps_get_structure(caps, 0);
            const gchar *name = gst_structure_get_name(s);
            gint mpegver = 0;
            gst_structure_get_int(s, "mpegversion", &mpegver);
            g_strlcpy(out->a_codec, name ? name : "unknown", sizeof(out->a_codec));
            out->is_aac = (g_strcmp0(name, "audio/mpeg") == 0 && (mpegver == 2 || mpegver == 4));
            gst_caps_unref(caps);
        }
        gst_discoverer_stream_info_list_free(alist);
    }

    gst_discoverer_info_unref(info);
    g_object_unref(disc);

    if (!out->has_video || out->width == 0 || out->height == 0) {
        g_snprintf(err_buf, err_sz, "Input contains no valid video stream.");
        return FALSE;
    }
    return TRUE;
}

/* Computes largest even (WxH) inside [req_w, req_h] preserving Display Aspect Ratio (no padding). */
void compute_fit_size(const MediaInfo *in, guint req_w, guint req_h,
                      guint *out_w, guint *out_h) {
    /* Clamp target bounds to even values (required by H.264 YUV 4:2:0 / I420) */
    guint max_w = (req_w >= 2) ? (req_w & ~1u) : 2;
    guint max_h = (req_h >= 2) ? (req_h & ~1u) : 2;

    gdouble dar = ((gdouble)in->width * (gdouble)in->par_num) /
                  ((gdouble)in->height * (gdouble)in->par_den);
    gdouble target_ar = (gdouble)max_w / (gdouble)max_h;

    guint w, h;
    if (dar >= target_ar) {
        /* Width-limited: fill max_w, scale height proportionally */
        w = max_w;
        h = (guint)(llround((gdouble)max_w / dar));
    } else {
        /* Height-limited: fill max_h, scale width proportionally */
        h = max_h;
        w = (guint)(llround((gdouble)max_h * dar));
    }

    /* Round to nearest even integer and clamp inside [2, max_w/max_h] */
    w = (w + 1u) & ~1u;
    h = (h + 1u) & ~1u;
    if (w > max_w) w = max_w;
    if (h > max_h) h = max_h;
    if (w < 2)     w = 2;
    if (h < 2)     h = 2;

    *out_w = w;
    *out_h = h;
}

/* Checks whether input can be remuxed without re-encoding for the requested target box. */
gboolean can_stream_copy(const MediaInfo *in, guint req_w, guint req_h,
                         gchar *reason, gsize reason_sz) {
    /* Only remux containers that carry explicit DTS (Matroska omits DTS for B-frames) */
    gboolean dts_safe = (g_strcmp0(in->container, "video/quicktime") == 0 ||
                         g_strcmp0(in->container, "video/mpegts") == 0 ||
                         g_strcmp0(in->container, "video/x-flv") == 0);
    if (!dts_safe) {
        g_snprintf(reason, reason_sz, "container %s lacks explicit DTS for safe MP4 remux",
                   in->container[0] ? in->container : "unknown");
        return FALSE;
    }
    if (!in->is_h264) {
        g_snprintf(reason, reason_sz, "video codec is %s (not H.264)", in->v_codec);
        return FALSE;
    }
    if (in->width > req_w || in->height > req_h) {
        g_snprintf(reason, reason_sz, "input %ux%u exceeds target %ux%u",
                   in->width, in->height, req_w, req_h);
        return FALSE;
    }
    if ((in->width % 2) != 0 || (in->height % 2) != 0 || in->par_num != in->par_den) {
        g_snprintf(reason, reason_sz, "input dimensions/PAR (%ux%u, PAR %u:%u) require normalization",
                   in->width, in->height, in->par_num, in->par_den);
        return FALSE;
    }
    if (in->has_audio && !in->is_aac) {
        g_snprintf(reason, reason_sz, "audio codec is %s (not AAC)", in->a_codec);
        return FALSE;
    }
    g_snprintf(reason, reason_sz, "eligible (H.264 + %s, fits inside %ux%u)",
               in->has_audio ? "AAC" : "no audio", req_w, req_h);
    return TRUE;
}
