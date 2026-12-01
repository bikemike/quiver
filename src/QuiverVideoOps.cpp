#include <config.h>

#include "QuiverVideoOps.h"
#include "QuiverAvio.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/display.h>
#include <libavutil/log.h>
#include <libswscale/swscale.h>
}

#include <string.h>
#include <atomic>
#include <string>
#include <utility>
#include <memory>
#include <algorithm>
#include <mutex>

#include <libquiver/quiver-pixbuf-utils.h>
#include "QuiverUtils.h"
#include "QuiverFile.h"
#include "QuiverGps.h"
#include <exiv2/exiv2.hpp>
#include <cmath>
#include <ctime>

namespace QuiverVideoOps
{

/* Videos may carry a rotation (e.g. portrait phones record a rotated frame
 * into a landscape container).  The rotation is conveyed either as a
 * "rotate" stream metadata tag, or - for modern files - as a display-matrix
 * side data present on the decoded frame.  Detect it and return the angle in
 * degrees (0/90/180/270). */
/* Prefer the codec's pixel aspect ratio (from the bitstream); fall back to
 * the container stream SAR and only then to square pixels.  Some files (e.g.
 * .3gp with an H.263 stream) leave the stream SAR unset while the decoder
 * reports a real, non-square PAR (12/11) that video sinks honor at play time. */
static AVRational quiver_video_stream_aspect_ratio(AVStream* st)
{
	if (st->codecpar->sample_aspect_ratio.num > 0)
		return st->codecpar->sample_aspect_ratio;
	if (st->sample_aspect_ratio.num != 0)
		return st->sample_aspect_ratio;
	return (AVRational){1, 1};
}

static int normalize_rotation_deg(double deg)
{
	if (deg < 0) deg += 360.0;
	while (deg >= 360.0) deg -= 360.0;
	int d = (int)(deg + 0.5) % 360;
	if (d == 0) return 0;
	if (d == 90) return 90;
	if (d == 180) return 180;
	if (d == 270) return 270;
	return 0;
}

static int frame_rotation_deg(AVFrame* frame, AVDictionary* metadata, AVStream* st = NULL)
{
	AVDictionaryEntry* e = av_dict_get(metadata, "rotate", NULL, 0);
	if (e != NULL)
	{
		double deg = g_ascii_strtod(e->value, NULL);
		return normalize_rotation_deg(deg);
	}

	if (frame != NULL)
	{
		AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
		if (sd != NULL && sd->size >= 36)
		{
			// av_display_rotation_get() returns counter-clockwise degrees.
			// Negate it to get clockwise degrees (matching "rotate" metadata).
			double deg = -av_display_rotation_get((int32_t*)sd->data);
			return normalize_rotation_deg(deg);
		}
	}

	if (st != NULL && st->codecpar != NULL)
	{
		for (int s = 0; s < st->codecpar->nb_coded_side_data; s++)
		{
			if (st->codecpar->coded_side_data[s].type == AV_PKT_DATA_DISPLAYMATRIX &&
			    st->codecpar->coded_side_data[s].size >= 36)
			{
				double deg = -av_display_rotation_get((int32_t*)st->codecpar->coded_side_data[s].data);
				return normalize_rotation_deg(deg);
			}
		}
	}

	return 0;
}


/* Open the file, find its first video stream and open a decoder for it.
 * On failure all members are reset and ok is FALSE. */
struct VideoSession {
	/* Borrowed alias of the container's format context - never free it here. */
	AVFormatContext* fmt = NULL;
	int video_stream = -1;
	AVStream* st = NULL;
	AVCodecContext* ctx = NULL;
	bool ok = false;
};

static std::once_flag s_avInitOnce;
static void init_av_logging()
{
	std::call_once(s_avInitOnce, []() {
		av_log_set_level(AV_LOG_ERROR);
	});
}

static std::atomic<bool> s_forceStreamIO{false};
static std::once_flag s_forceStreamInitFlag;

static bool get_force_stream_io()
{
	std::call_once(s_forceStreamInitFlag, []() {
		const char* force_stream = g_getenv("QUIVER_FORCE_STREAM_IO");
		if (force_stream != nullptr && *force_stream != '\0' &&
		    g_ascii_strtoll(force_stream, nullptr, 10) != 0)
		{
			s_forceStreamIO.store(true, std::memory_order_relaxed);
		}
	});
	return s_forceStreamIO.load(std::memory_order_relaxed);
}




static int probe_rotation(VideoSession& s)
{
	int r = frame_rotation_deg(NULL, s.st->metadata, s.st);
	if (r != 0) return r;
	if (s.fmt->metadata != NULL)
	{
		r = frame_rotation_deg(NULL, s.fmt->metadata, s.st);
		if (r != 0) return r;
	}

	AVPacket* pkt = av_packet_alloc();
	AVFrame* fr = av_frame_alloc();
	int rotation = 0;
	int packet_count = 0;

	while (packet_count++ < 50 && av_read_frame(s.fmt, pkt) >= 0)
	{
		if (pkt->stream_index != s.video_stream)
		{
			av_packet_unref(pkt);
			continue;
		}
		avcodec_send_packet(s.ctx, pkt);
		av_packet_unref(pkt);
		while (avcodec_receive_frame(s.ctx, fr) == 0)
		{
			rotation = frame_rotation_deg(fr, s.st->metadata, s.st);
			av_frame_unref(fr);
			goto out;
		}
	}
out:
	av_packet_free(&pkt);
	av_frame_free(&fr);
	return rotation;
}

static void configure_sws_colorspace(struct SwsContext* sws, AVFrame* frame)
{
	int in_full, out_full, brightness, contrast, saturation;
	const int* inv_table;
	const int* table;

	if (sws_getColorspaceDetails(sws, (int**)&inv_table, &in_full,
	                             (int**)&table, &out_full,
	                             &brightness, &contrast, &saturation) < 0)
	{
		return;
	}

	const int* in_table = inv_table;
	if (frame->colorspace == AVCOL_SPC_BT709)
		in_table = sws_getCoefficients(SWS_CS_ITU709);
	else if (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL)
		in_table = sws_getCoefficients(SWS_CS_BT2020);
	else if (frame->colorspace == AVCOL_SPC_SMPTE170M || frame->colorspace == AVCOL_SPC_BT470BG)
		in_table = sws_getCoefficients(SWS_CS_ITU601);
	else if (frame->width >= 1280 || frame->height >= 720)
		in_table = sws_getCoefficients(SWS_CS_ITU709);
	else
		in_table = sws_getCoefficients(SWS_CS_ITU601);

	in_full = (frame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
	out_full = 1; // RGB target is full-range

	sws_setColorspaceDetails(sws, in_table, in_full,
	                         table, out_full,
	                         brightness, contrast, saturation);
}

static GdkTexture* frame_to_texture(AVFrame* frame, int width, int height,
                                    gint n, gint d,
                                    gint target_width, gint target_height,
                                    int rotation)
{
	if (frame == NULL || frame->data[0] == NULL || width < 1 || height < 1)
		return NULL;

	int out_w = width;
	int out_h = height;
	/* Apply the pixel aspect ratio to the texture itself so the pixels carry
	 * the display aspect ratio.  Video sinks render the stream PAR-corrected
	 * at play time, so grabbed frames (thumbnails, previews, first frames)
	 * must match: e.g. a 176x144 H.263 stream with PAR 12/11 shows 192 wide. */
	if (n > d)
		out_w = (gint)((out_w * n) / (double)d + .5);
	else if (d > n)
		out_h = (gint)((out_h * d) / (double)n + .5);

	if (target_width > 0 && target_height > 0 &&
	    (out_w > target_width || out_h > target_height))
	{
		guint new_w = out_w, new_h = out_h;
		quiver_rect_get_bound_size(target_width, target_height,
		                           &new_w, &new_h, FALSE);
		out_w = (int)new_w;
		out_h = (int)new_h;
	}

	struct SwsContext* sws = sws_getContext(
		width, height, (AVPixelFormat)frame->format,
		out_w, out_h, AV_PIX_FMT_RGBA,
		SWS_BILINEAR, NULL, NULL, NULL);
	if (sws == NULL)
		return NULL;

	configure_sws_colorspace(sws, frame);

	uint8_t* dst_data[4] = { NULL, NULL, NULL, NULL };
	int dst_linesize[4] = { 0, 0, 0, 0 };
	int ret = av_image_alloc(dst_data, dst_linesize, out_w, out_h, AV_PIX_FMT_RGBA, 32);
	if (ret < 0 || dst_data[0] == NULL)
	{
		sws_freeContext(sws);
		return NULL;
	}

	sws_scale(sws, (const uint8_t* const*)frame->data, frame->linesize,
	          0, height, dst_data, dst_linesize);
	sws_freeContext(sws);

	if (rotation != 0)
	{
		int rot_w = (rotation == 90 || rotation == 270) ? out_h : out_w;
		int rot_h = (rotation == 90 || rotation == 270) ? out_w : out_h;
		gsize rot_stride = (gsize)rot_w * 4;
		uint32_t *src_pixels = (uint32_t*)dst_data[0];
		uint32_t *rot_pixels = (uint32_t*)g_malloc0((size_t)rot_w * rot_h * 4);

		for (int y = 0; y < rot_h; ++y)
		{
			for (int x = 0; x < rot_w; ++x)
			{
				int sx = 0, sy = 0;
				if (rotation == 90)
				{
					sx = y;
					sy = out_h - 1 - x;
				}
				else if (rotation == 180)
				{
					sx = out_w - 1 - x;
					sy = out_h - 1 - y;
				}
				else if (rotation == 270)
				{
					sx = out_w - 1 - y;
					sy = x;
				}
				if (sx >= 0 && sx < out_w && sy >= 0 && sy < out_h)
				{
					rot_pixels[y * rot_w + x] = src_pixels[sy * (dst_linesize[0] / 4) + sx];
				}
			}
		}
		av_free(dst_data[0]);

		GBytes *bytes = g_bytes_new_take(rot_pixels, (gsize)rot_w * rot_h * 4);
		GdkTexture *tex = gdk_memory_texture_new(rot_w, rot_h, GDK_MEMORY_R8G8B8A8, bytes, rot_stride);
		g_bytes_unref(bytes);
		return tex;
	}
	else
	{
		GBytes *bytes = g_bytes_new_with_free_func(dst_data[0], (gsize)dst_linesize[0] * out_h, (GDestroyNotify)av_free, dst_data[0]);
		GdkTexture *tex = gdk_memory_texture_new(out_w, out_h, GDK_MEMORY_R8G8B8A8, bytes, dst_linesize[0]);
		g_bytes_unref(bytes);
		return tex;
	}
}

static void compute_natural_dimensions(int frame_w, int frame_h, int rotation,
                                      AVRational par_ratio,
                                      gint* natural_width, gint* natural_height)
{
	if (natural_width == NULL && natural_height == NULL)
		return;

	int nat_w = frame_w;
	int nat_h = frame_h;
	if (par_ratio.num > par_ratio.den)
		nat_w = (gint)((nat_w * par_ratio.num) / (double)par_ratio.den + .5);
	else if (par_ratio.den > par_ratio.num)
		nat_h = (gint)((nat_h * par_ratio.den) / (double)par_ratio.num + .5);

	if (rotation == 90 || rotation == 270)
		std::swap(nat_w, nat_h);

	if (natural_width) *natural_width = nat_w;
	if (natural_height) *natural_height = nat_h;
}

static void close_session(VideoSession& s)
{
	if (s.ctx != NULL) avcodec_free_context(&s.ctx);
	/* s.fmt only aliases the container's AVFormatContext - the Container owns
	 * it and closes it in its destructor.  Closing it here as well would be
	 * a double free. */
	s.fmt = NULL;
	s = VideoSession();
}

/* The caller-supplied VideoAbortFn carries its own abort_data, but
 * QuiverAvio::Container::SetAbort wants a plain gpointer plus a gboolean
 * callback - so hold the pair somewhere the trampoline can reach. */
struct VideoAbortBridge
{
	VideoAbortFn fn;
	gpointer data;
};

/* Pairs the shared container handle with the decode session built on top of it.
 * VideoSession owns the ffmpeg decoder objects; the Container owns the
 * AVIOContext/stream and must outlive it.
 *
 * abort_bridge is declared first so it is destroyed *after* the container: the
 * container keeps a raw pointer to it and its interrupt callback can fire at
 * any point during decoding, including long after open_source() returned. */
struct VideoSource
{
	std::shared_ptr<VideoAbortBridge> abort_bridge;
	std::shared_ptr<QuiverAvio::Container> container;
	VideoSession session;
};

static gboolean video_abort_trampoline(gpointer opaque)
{
	auto* bridge = static_cast<VideoAbortBridge*>(opaque);
	if (bridge == nullptr || bridge->fn == nullptr) return FALSE;
	return bridge->fn(bridge->data) ? TRUE : FALSE;
}

static void close_source(VideoSource& vs);

static VideoSource open_source(const gchar* uri, VideoAbortFn abort_fn, gpointer abort_data)
{
	init_av_logging();

	VideoSource vs;
	vs.container = std::make_shared<QuiverAvio::Container>();
	vs.container->SetDeadlineUs(g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND);

	/* Cancellation rides along on the container's interrupt callback, so a
	 * scroll or folder change can interrupt a decode stuck on a slow mount. */
	if (abort_fn != nullptr)
	{
		vs.abort_bridge = std::make_shared<VideoAbortBridge>(VideoAbortBridge{ abort_fn, abort_data });
		vs.container->SetAbort(video_abort_trampoline, vs.abort_bridge.get());
	}

	/* QUIVER_FORCE_STREAM_IO makes every URI take the stream route, even ones
	 * with a local path.  There is no gvfs trash to test against on an ordinary
	 * machine, and this is the only way to cover the AVIOContext path - the one
	 * trashed media actually takes - in CI. */
	if (get_force_stream_io())
		vs.container->ForceStreaming(true);

	if (!vs.container->Open(uri))
	{
		vs.container.reset();
		return vs;
	}

	VideoSession& s = vs.session;
	s.fmt = vs.container->fmt();

	for (unsigned i = 0; i < s.fmt->nb_streams; ++i)
	{
		if (s.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
		{
			s.video_stream = (int)i;
			break;
		}
	}
	if (s.video_stream < 0)
	{
		close_source(vs);
		return vs;
	}

	s.st = s.fmt->streams[s.video_stream];
	const AVCodec* dec = avcodec_find_decoder(s.st->codecpar->codec_id);
	if (dec == nullptr)
	{
		close_source(vs);
		return vs;
	}

	s.ctx = avcodec_alloc_context3(dec);
	if (s.ctx == nullptr ||
	    avcodec_parameters_to_context(s.ctx, s.st->codecpar) < 0)
	{
		if (s.ctx != nullptr) avcodec_free_context(&s.ctx);
		s.ctx = nullptr;
		close_source(vs);
		return vs;
	}

	/* Two threads: decoding happens on the thumbnail worker alongside
	 * main-thread UI work, so leave headroom. */
	s.ctx->thread_count = 2;
	if (avcodec_open2(s.ctx, dec, nullptr) < 0)
	{
		avcodec_free_context(&s.ctx);
		s.ctx = nullptr;
		close_source(vs);
		return vs;
	}

	s.ok = true;
	return vs;
}

static void close_source(VideoSource& vs)
{
	close_session(vs.session);
	/* The container owns the AVFormatContext and closes it in its destructor
	 * when the last shared_ptr is released. */
	vs.container.reset();
	vs.abort_bridge.reset();
}

static GdkTexture* grab_frame_texture(const gchar* uri,
	gint64 position_ns, gint target_width, gint target_height,
	gint* aspect_n, gint* aspect_d,
	VideoAbortFn abort_fn, gpointer abort_data,
	gint* natural_width = NULL, gint* natural_height = NULL)
{
	GdkTexture* result = NULL;

	VideoSource vs = open_source(uri, abort_fn, abort_data);
	VideoSession& s = vs.session;   /* alias, so the body reads unchanged */
	if (!s.ok)
		return NULL;
	if (abort_fn != NULL && abort_fn(abort_data))
	{
		close_source(vs);
		return NULL;
	}
	AVStream* st = s.st;
	AVCodecContext* ctx = s.ctx;
	AVFormatContext* fmt = s.fmt;
	int video_stream = s.video_stream;

	if (aspect_n != NULL && aspect_d != NULL)
	{
		AVRational par = quiver_video_stream_aspect_ratio(st);
		*aspect_n = par.num;
		*aspect_d = par.den;
	}

	AVRational par_ratio = quiver_video_stream_aspect_ratio(st);

	if (position_ns >= 0)
	{
		AVRational ns_base = {1, 1000000000};
		int64_t seek_pts = av_rescale_q(position_ns, ns_base, st->time_base);
		av_seek_frame(fmt, video_stream, seek_pts, AVSEEK_FLAG_BACKWARD);
		avcodec_flush_buffers(ctx);
	}

	AVFrame* frame = av_frame_alloc();
	AVFrame* last_frame = (position_ns >= 0) ? av_frame_alloc() : NULL;
	AVPacket* pkt = av_packet_alloc();
	if (frame == NULL || pkt == NULL || (position_ns >= 0 && last_frame == NULL))
	{
		av_packet_free(&pkt);
		av_frame_free(&frame);
		if (last_frame != NULL)
			av_frame_free(&last_frame);
		close_source(vs);
		return NULL;
	}

	while (av_read_frame(fmt, pkt) >= 0)
	{
		if (pkt->stream_index != video_stream)
		{
			av_packet_unref(pkt);
			continue;
		}

		avcodec_send_packet(ctx, pkt);
		av_packet_unref(pkt);

		while (avcodec_receive_frame(ctx, frame) == 0)
		{
			if (abort_fn != NULL && abort_fn(abort_data))
			{
				av_frame_unref(frame);
				result = NULL;
				goto done;
			}

			int frame_w = frame->width;
			int frame_h = frame->height;
			int rotation = frame_rotation_deg(frame, st->metadata, st);

			if (position_ns < 0)
			{
				result = frame_to_texture(frame, frame_w, frame_h,
				                          par_ratio.num, par_ratio.den,
				                          target_width, target_height, rotation);
				compute_natural_dimensions(frame_w, frame_h, rotation, par_ratio, natural_width, natural_height);
				av_frame_unref(frame);
				goto done;
			}
			else
			{
				AVRational ns_base = {1, 1000000000};
				int64_t pts_ns = (frame->pts != AV_NOPTS_VALUE)
					? av_rescale_q(frame->pts, st->time_base, ns_base)
					: 0;
				if (pts_ns >= position_ns)
				{
					result = frame_to_texture(frame, frame_w, frame_h,
					                          par_ratio.num, par_ratio.den,
					                          target_width, target_height, rotation);
					compute_natural_dimensions(frame_w, frame_h, rotation, par_ratio, natural_width, natural_height);
					av_frame_unref(frame);
					goto done;
				}
				if (last_frame != NULL)
				{
					av_frame_unref(last_frame);
					av_frame_ref(last_frame, frame);
				}
				av_frame_unref(frame);
			}
		}
	}

done:
	if (result == NULL && last_frame != NULL && last_frame->width > 0)
	{
		int last_w = last_frame->width;
		int last_h = last_frame->height;
		int last_rotation = frame_rotation_deg(last_frame, st->metadata, st);
		result = frame_to_texture(last_frame, last_w, last_h,
		                          par_ratio.num, par_ratio.den,
		                          target_width, target_height, last_rotation);
		compute_natural_dimensions(last_w, last_h, last_rotation, par_ratio, natural_width, natural_height);
	}
	av_packet_free(&pkt);
	av_frame_free(&frame);
	if (last_frame != NULL)
		av_frame_free(&last_frame);
	close_source(vs);
	return result;
}

#if HAVE_GDK_PIXBUF
static GdkPixbuf* frame_to_pixbuf(AVFrame* frame, int width, int height,
                                  gint target_width, gint target_height,
                                  int rotation)
{
	if (frame == NULL || frame->data[0] == NULL || width < 1 || height < 1)
		return NULL;

	int out_w = width;
	int out_h = height;
	if (target_width > 0 && target_height > 0 &&
	    (width > target_width || height > target_height))
	{
		guint new_w = width, new_h = height;
		quiver_rect_get_bound_size(target_width, target_height,
		                           &new_w, &new_h, FALSE);
		out_w = (int)new_w;
		out_h = (int)new_h;
	}

	struct SwsContext* sws = sws_getContext(
		width, height, (AVPixelFormat)frame->format,
		out_w, out_h, AV_PIX_FMT_RGB24,
		SWS_BILINEAR, NULL, NULL, NULL);
	if (sws == NULL)
		return NULL;

	configure_sws_colorspace(sws, frame);

	uint8_t* dst_data[4] = { NULL, NULL, NULL, NULL };
	int dst_linesize[4] = { 0, 0, 0, 0 };
	int ret = av_image_alloc(dst_data, dst_linesize, out_w, out_h, AV_PIX_FMT_RGB24, 32);
	if (ret < 0 || dst_data[0] == NULL)
	{
		sws_freeContext(sws);
		return NULL;
	}

	sws_scale(sws, (const uint8_t* const*)frame->data, frame->linesize,
	          0, height, dst_data, dst_linesize);
	sws_freeContext(sws);

	GdkPixbuf* out = gdk_pixbuf_new_from_data(
		dst_data[0], GDK_COLORSPACE_RGB, FALSE, 8,
		out_w, out_h, dst_linesize[0],
		[](guchar* pixels, gpointer data) {
			(void)data;
			av_free(pixels);
		}, NULL);

	if (out == NULL)
	{
		av_free(dst_data[0]);
		return NULL;
	}

	if (rotation != 0)
	{
		GdkPixbufRotation rot =
			(rotation == 90)  ? GDK_PIXBUF_ROTATE_CLOCKWISE :
			(rotation == 270) ? GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE :
			GDK_PIXBUF_ROTATE_UPSIDEDOWN;
		GdkPixbuf* rotated = gdk_pixbuf_rotate_simple(out, rot);
		g_object_unref(out);
		if (rotated != NULL)
			out = rotated;
	}

	return out;
}

static GdkPixbuf* grab_frame_pixbuf(const gchar* uri,
	gint64 position_ns, gint target_width, gint target_height,
	gint* aspect_n, gint* aspect_d,
	VideoAbortFn abort_fn, gpointer abort_data,
	gint* natural_width = NULL, gint* natural_height = NULL)
{
	GdkPixbuf* result = NULL;

	VideoSource vs = open_source(uri, abort_fn, abort_data);
	VideoSession& s = vs.session;   /* alias, so the body reads unchanged */
	if (!s.ok)
		return NULL;
	if (abort_fn != NULL && abort_fn(abort_data))
	{
		close_source(vs);
		return NULL;
	}
	AVStream* st = s.st;
	AVCodecContext* ctx = s.ctx;
	AVFormatContext* fmt = s.fmt;
	int video_stream = s.video_stream;

	if (aspect_n != NULL && aspect_d != NULL)
	{
		AVRational par = quiver_video_stream_aspect_ratio(st);
		*aspect_n = par.num;
		*aspect_d = par.den;
	}

	AVRational par_ratio = quiver_video_stream_aspect_ratio(st);

	if (position_ns >= 0)
	{
		AVRational ns_base = {1, 1000000000};
		int64_t seek_pts = av_rescale_q(position_ns, ns_base, st->time_base);
		av_seek_frame(fmt, video_stream, seek_pts, AVSEEK_FLAG_BACKWARD);
		avcodec_flush_buffers(ctx);
	}

	AVFrame* frame = av_frame_alloc();
	AVFrame* last_frame = (position_ns >= 0) ? av_frame_alloc() : NULL;
	AVPacket* pkt = av_packet_alloc();
	if (frame == NULL || pkt == NULL || (position_ns >= 0 && last_frame == NULL))
	{
		av_packet_free(&pkt);
		av_frame_free(&frame);
		if (last_frame != NULL)
			av_frame_free(&last_frame);
		close_source(vs);
		return NULL;
	}

	while (av_read_frame(fmt, pkt) >= 0)
	{
		if (pkt->stream_index != video_stream)
		{
			av_packet_unref(pkt);
			continue;
		}

		avcodec_send_packet(ctx, pkt);
		av_packet_unref(pkt);

		while (avcodec_receive_frame(ctx, frame) == 0)
		{
			if (abort_fn != NULL && abort_fn(abort_data))
			{
				av_frame_unref(frame);
				result = NULL;
				goto done_pixbuf;
			}

			int frame_w = frame->width;
			int frame_h = frame->height;
			int rotation = frame_rotation_deg(frame, st->metadata, st);

			if (position_ns < 0)
			{
				result = frame_to_pixbuf(frame, frame_w, frame_h,
				                         target_width, target_height, rotation);
				compute_natural_dimensions(frame_w, frame_h, rotation, par_ratio, natural_width, natural_height);
				av_frame_unref(frame);
				goto done_pixbuf;
			}
			else
			{
				AVRational ns_base = {1, 1000000000};
				int64_t pts_ns = (frame->pts != AV_NOPTS_VALUE)
					? av_rescale_q(frame->pts, st->time_base, ns_base)
					: 0;
				if (pts_ns >= position_ns)
				{
					result = frame_to_pixbuf(frame, frame_w, frame_h,
					                         target_width, target_height, rotation);
					compute_natural_dimensions(frame_w, frame_h, rotation, par_ratio, natural_width, natural_height);
					av_frame_unref(frame);
					goto done_pixbuf;
				}
				if (last_frame != NULL)
				{
					av_frame_unref(last_frame);
					av_frame_ref(last_frame, frame);
				}
				av_frame_unref(frame);
			}
		}
	}

done_pixbuf:
	if (result == NULL && last_frame != NULL && last_frame->width > 0)
	{
		int last_w = last_frame->width;
		int last_h = last_frame->height;
		int last_rotation = frame_rotation_deg(last_frame, st->metadata, st);
		result = frame_to_pixbuf(last_frame, last_w, last_h,
		                         target_width, target_height, last_rotation);
		compute_natural_dimensions(last_w, last_h, last_rotation, par_ratio, natural_width, natural_height);
	}
	av_packet_free(&pkt);
	av_frame_free(&frame);
	if (last_frame != NULL)
		av_frame_free(&last_frame);
	close_source(vs);
	return result;
}

GdkPixbuf* LoadPixbuf(const gchar *uri,
	gint* pixel_aspect_ratio_numerator,
	gint* pixel_aspect_ratio_denominator,
	gint64 position_ns,
	gint target_width,
	gint target_height,
	VideoAbortFn abort_fn,
	gpointer abort_data,
	gint* natural_width,
	gint* natural_height)
{
	return grab_frame_pixbuf(uri, position_ns, target_width, target_height,
	                         pixel_aspect_ratio_numerator, pixel_aspect_ratio_denominator,
	                         abort_fn, abort_data, natural_width, natural_height);
}
#endif

GdkTexture* LoadTexture(const gchar *uri,
	gint* pixel_aspect_ratio_numerator,
	gint* pixel_aspect_ratio_denominator,
	gint64 position_ns,
	gint target_width,
	gint target_height,
	VideoAbortFn abort_fn,
	gpointer abort_data,
	gint* natural_width,
	gint* natural_height)
{
	return grab_frame_texture(uri, position_ns, target_width, target_height,
	                          pixel_aspect_ratio_numerator, pixel_aspect_ratio_denominator,
	                          abort_fn, abort_data, natural_width, natural_height);
}

gboolean Probe(const gchar *uri,
	gint64* duration_ns,
	gint* width,
	gint* height,
	gint* pixel_aspect_ratio_numerator,
	gint* pixel_aspect_ratio_denominator,
	VideoAbortFn abort_fn,
	gpointer abort_data)
{
	VideoSource vs = open_source(uri, abort_fn, abort_data);
	VideoSession& s = vs.session;   /* alias, so the body reads unchanged */
	if (!s.ok)
		return FALSE;

	if (duration_ns != NULL)
	{
		AVRational ns_base = {1, 1000000000};
		*duration_ns = (s.fmt->duration > 0)
			? av_rescale_q(s.fmt->duration, AV_TIME_BASE_Q, ns_base)
			: 0;
	}

	AVRational par = quiver_video_stream_aspect_ratio(s.st);
	int w = s.st->codecpar->width;
	int h = s.st->codecpar->height;

	/* the display size is the coded size, plus pixel aspect ratio, plus any
	 * rotation.  rotation can only be known by decoding a frame (it lives in
	 * the display-matrix side data), so decode the first frame for it. */
	int rotation = probe_rotation(s);
	if (rotation == 90 || rotation == 270)
		std::swap(w, h);

	if (width != NULL) *width = w;
	if (height != NULL) *height = h;
	if (pixel_aspect_ratio_numerator != NULL && pixel_aspect_ratio_denominator != NULL)
	{
		*pixel_aspect_ratio_numerator = par.num;
		*pixel_aspect_ratio_denominator = par.den;
	}

	close_source(vs);
	return TRUE;
}

std::string SnapshotPathForOffset(const std::string& video_path, gint64 position_ns,
	const std::string& unique_suffix)
{
	gchar* dir_raw = g_path_get_dirname(video_path.c_str());
	gchar* base_raw = g_path_get_basename(video_path.c_str());
	const std::string dir = (NULL != dir_raw) ? dir_raw : ".";
	std::string stem = (NULL != base_raw) ? base_raw : "snapshot";
	const std::string::size_type dot = stem.rfind('.');
	if (std::string::npos != dot && 0 != dot)
		stem.erase(dot);

	if (position_ns < 0)
		position_ns = 0;
	gchar* stamp_raw = g_strdup_printf("%012" G_GINT64_FORMAT, position_ns);
	const std::string stamp = (NULL != stamp_raw) ? stamp_raw : "000000000000";
	if (NULL != stamp_raw)
		g_free(stamp_raw);

	const std::string prefix = dir + G_DIR_SEPARATOR_S + stem + "_snapshot_" + stamp +
		(unique_suffix.empty() ? std::string() : "_" + unique_suffix);
	std::string candidate = prefix + ".png";
	for (int i = 1; i < 10000 && g_file_test(candidate.c_str(), G_FILE_TEST_EXISTS); ++i)
		candidate = prefix + "-" + std::to_string(i) + ".png";
	if (g_file_test(candidate.c_str(), G_FILE_TEST_EXISTS))
		candidate = prefix + "-" + std::to_string(g_get_monotonic_time()) + ".png";

	if (NULL != dir_raw)
		g_free(dir_raw);
	if (NULL != base_raw)
		g_free(base_raw);
	return candidate;
}

bool WriteSnapshotExif(const gchar* snap_path,
	const gchar* video_uri,
	const gchar* video_filename,
	gint64 current_pos_ns,
	gint64 duration_ns)
{
	if (NULL == snap_path || NULL == video_uri)
		return false;

	if (duration_ns <= 0)
	{
		Probe(video_uri, &duration_ns);
	}

	double duration_sec = (duration_ns > 0) ? ((double)duration_ns / 1e9) : 0.0;
	double offset_sec = (current_pos_ns > 0) ? ((double)current_pos_ns / 1e9) : 0.0;

	QuiverFile videoFile(video_uri);
	time_t createDate = 0;
	bool bHasCreateDate = videoFile.HasDateMetadata();
	if (bHasCreateDate)
	{
		createDate = videoFile.GetTimeT(true);
		if (createDate <= 0)
			bHasCreateDate = false;
	}

	std::string make, model, software, artist, copyright, title, comment, location;
	QuiverAvio::Container container;
	if (container.Open(video_uri))
	{
		AVFormatContext* pFmt = container.fmt();
		if (NULL != pFmt)
		{
			auto get_tag = [&](const char* key) -> const char*
			{
				AVDictionaryEntry* pTag = av_dict_get(pFmt->metadata, key, NULL, 0);
				if (NULL == pTag)
				{
					for (unsigned int i = 0; i < pFmt->nb_streams; i++)
					{
						pTag = av_dict_get(pFmt->streams[i]->metadata, key, NULL, 0);
						if (NULL != pTag) break;
					}
				}
				return (NULL != pTag) ? pTag->value : NULL;
			};

			const char* pVal = get_tag("make");
			if (NULL == pVal) pVal = get_tag("com.android.manufacturer");
			if (NULL != pVal) make = pVal;

			pVal = get_tag("model");
			if (NULL == pVal) pVal = get_tag("com.android.model");
			if (NULL != pVal) model = pVal;

			pVal = get_tag("encoder");
			if (NULL == pVal) pVal = get_tag("software");
			if (NULL != pVal) software = pVal;

			pVal = get_tag("artist");
			if (NULL == pVal) pVal = get_tag("author");
			if (NULL != pVal) artist = pVal;

			pVal = get_tag("copyright");
			if (NULL != pVal) copyright = pVal;

			pVal = get_tag("title");
			if (NULL != pVal) title = pVal;

			pVal = get_tag("comment");
			if (NULL == pVal) pVal = get_tag("description");
			if (NULL != pVal) comment = pVal;

			static const char* const kLocationTags[] = {
				"location",
				"location-eng",
				"com.apple.quicktime.location.ISO6709",
				"com.apple.quicktime.location.iso6709",
				"location.ISO6709",
			};
			for (const char* locKey : kLocationTags)
			{
				pVal = get_tag(locKey);
				if (NULL != pVal)
				{
					location = pVal;
					break;
				}
			}
		}
	}

	try
	{
		auto image = Exiv2::ImageFactory::open(snap_path);
		if (!image.get())
			return false;

		image->readMetadata();
		Exiv2::ExifData& exifData = image->exifData();

		if (bHasCreateDate)
		{
			// The container creation_time typically represents the END of recording
			// (when the file was finalized). For Pixel/Android this is confirmed;
			// for other devices it's often the same. So frame time = end - duration + offset.
			double frame_timestamp = (double)createDate - duration_sec + offset_sec;
			time_t frame_time_t = (time_t)std::round(frame_timestamp);

			struct tm tmDate = {};
			localtime_r(&frame_time_t, &tmDate);
			char szDate[64];
			snprintf(szDate, sizeof(szDate), "%04d:%02d:%02d %02d:%02d:%02d",
				tmDate.tm_year + 1900, tmDate.tm_mon + 1, tmDate.tm_mday,
				tmDate.tm_hour, tmDate.tm_min, tmDate.tm_sec);

			exifData["Exif.Image.DateTime"] = szDate;
			exifData["Exif.Photo.DateTimeOriginal"] = szDate;
			exifData["Exif.Photo.DateTimeDigitized"] = szDate;

			double subsecond = frame_timestamp - std::floor(frame_timestamp);
			if (subsecond < 0.0) subsecond = 0.0;
			int millisec = (int)(subsecond * 1000.0 + 0.5);
			if (millisec > 999) millisec = 999;
			char szSubSec[16];
			snprintf(szSubSec, sizeof(szSubSec), "%03d", millisec);
			exifData["Exif.Photo.SubSecTimeOriginal"] = szSubSec;
			exifData["Exif.Photo.SubSecTimeDigitized"] = szSubSec;
			exifData["Exif.Photo.SubSecTime"] = szSubSec;
		}

		if (!make.empty()) exifData["Exif.Image.Make"] = make;
		if (!model.empty()) exifData["Exif.Image.Model"] = model;
		if (!software.empty()) exifData["Exif.Image.Software"] = software;
		if (!artist.empty()) exifData["Exif.Image.Artist"] = artist;
		if (!copyright.empty()) exifData["Exif.Image.Copyright"] = copyright;

		int total_sec = (int)offset_sec;
		int hrs = total_sec / 3600;
		int mins = (total_sec % 3600) / 60;
		int secs = total_sec % 60;
		char szOffset[32];
		if (hrs > 0)
			snprintf(szOffset, sizeof(szOffset), "%02d:%02d:%02d", hrs, mins, secs);
		else
			snprintf(szOffset, sizeof(szOffset), "%02d:%02d", mins, secs);

		std::string vName = (video_filename != NULL && video_filename[0] != '\0')
			? video_filename : "";
		if (vName.empty())
		{
			gchar* uri_base = g_filename_from_uri(video_uri, NULL, NULL);
			if (NULL != uri_base)
			{
				gchar* b = g_path_get_basename(uri_base);
				if (NULL != b) { vName = b; g_free(b); }
				g_free(uri_base);
			}
		}

		if (!vName.empty())
			exifData["Exif.Image.DocumentName"] = vName;

		std::string userComment = "Captured from " + (!vName.empty() ? vName : "video") + " at " + szOffset;
		if (!comment.empty())
		{
			userComment += " (" + comment + ")";
		}
		exifData["Exif.Photo.UserComment"] = "charset=Ascii " + userComment;

		std::string imgDesc;
		if (!title.empty())
		{
			imgDesc = title + " - captured from " + (!vName.empty() ? vName : "video") + " at " + szOffset;
		}
		else
		{
			imgDesc = "Frame captured from " + (!vName.empty() ? vName : "video") + " at " + szOffset;
		}
		exifData["Exif.Image.ImageDescription"] = imgDesc;

		if (!location.empty())
		{
			double dLat = 0.0, dLon = 0.0, dAlt = 0.0;
			bool bHasAlt = false;
			if (QuiverGps::ParseIso6709(location, dLat, dLon, bHasAlt, dAlt))
			{
				QuiverGps::SetExifGps(exifData, dLat, dLon, bHasAlt, dAlt);
			}
		}

		image->writeMetadata();
		return true;
	}
	catch (...)
	{
		return false;
	}
}

}
