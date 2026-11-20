/*
 * app.h - Shared config, media info, and module declarations.
 *
 * Re-encode:
 *   filesrc -> decodebin
 *     video -> queue -> videoconvert -> videoscale -> caps(I420, fit WxH, PAR 1:1)
 *              -> x264enc (CRF, profile=main) -> h264parse -> mp4mux (faststart=true) -> filesink
 *     audio -> queue -> audioconvert -> audioresample -> avenc_aac -> aacparse -> mp4mux (if present)
 *
 * Stream copy (--copy when input already fits and is H.264 + AAC or silent):
 *   filesrc -> parsebin
 *     video/x-h264 -> queue -> h264parse -> mp4mux (faststart=true) -> filesink
 *     audio/mpeg   -> queue -> aacparse  -> mp4mux (if present)
 */

#ifndef APP_H
#define APP_H

#include <glib.h>
#include <gst/gst.h>

#define PROGRESS_POLL_MS   250
#define AUDIO_BITRATE_BPS  128000

typedef struct {
    const gchar *in_path;
    const gchar *out_path;
    guint req_w;
    guint req_h;
    gboolean want_copy;
    guint crf;              /* 28=low, 23=medium, 18=high */
    const gchar *quality_name;
} Config;

typedef struct {
    gboolean has_video;
    gboolean has_audio;
    gboolean is_h264;
    gboolean is_aac;
    gchar container[64];
    gchar v_codec[64];
    gchar a_codec[64];
    guint width;
    guint height;
    guint par_num;
    guint par_den;
    guint fps_num;
    guint fps_den;
    GstClockTime duration_ns;
    gint64 file_bytes;
} MediaInfo;

/* probe.c */
gboolean probe_file(const gchar *path, MediaInfo *out, gchar *err_buf, gsize err_sz);
void compute_fit_size(const MediaInfo *in, guint req_w, guint req_h,
                      guint *out_w, guint *out_h);
gboolean can_stream_copy(const MediaInfo *in, guint req_w, guint req_h,
                         gchar *reason, gsize reason_sz);

/* convert.c */
gboolean run_conversion(const Config *cfg, const MediaInfo *in,
                        guint out_w, guint out_h, gboolean do_copy);

#endif /* APP_H */
