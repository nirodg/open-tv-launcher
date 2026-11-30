/* ui/media.c — FFmpeg/libav decode for the Video app player.
 * Decodes forward from the last timestamp; a backward or >2 s forward jump
 * seeks to the previous keyframe first. Frames convert straight to BGRA
 * (little-endian XRGB8888, the surface layout) so no per-pixel repacking.
 * Audio: the audio stream decodes alongside video and is pumped to the
 * gateway (gw_audio_*, 48 kHz stereo S16) with the video position as the
 * clock — each pulled video frame advances audio up to pos + lead. */
#include "media.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include "gateway/gateway.h"

#define AUDIO_RATE 48000
#define AUDIO_LEAD 0.6      /* seconds of audio kept ahead of the video */
#define AUDIO_LATE 0.15     /* frames older than this vs the video are dropped */
/* the DSP ring holds seconds, not milliseconds: keep a deep cushion so a
 * descheduled UI thread cannot starve the decoder */
#define OFFLOAD_LEAD 2.0

double media_probe_duration(const char *path)
{
	AVFormatContext *ctx = NULL;
	AVDictionary *opts = NULL;
	/* bounded probing: keep app-entry listing snappy on slow media */
	av_dict_set(&opts, "probesize", "512000", 0);
	av_dict_set(&opts, "analyzeduration", "500000", 0);
	if (avformat_open_input(&ctx, path, NULL, &opts) != 0)
		return 0;
	av_dict_free(&opts);
	double d = 0;
	/* MP4/MP3 containers carry the duration in the header — no need for
	 * the expensive find_stream_info decode probe */
	if (ctx->duration > 0)
		d = ctx->duration / (double)AV_TIME_BASE;
	else if (avformat_find_stream_info(ctx, NULL) >= 0 && ctx->duration > 0)
		d = ctx->duration / (double)AV_TIME_BASE;
	avformat_close_input(&ctx);
	return d;
}

/* ID3/container title+artist (parsed at open — no decode). Falls back to
 * the stream metadata when the global tags are empty. */
void media_meta(const char *path, char *title, size_t tsz,
		char *artist, size_t asz)
{
	if (title)
		title[0] = 0;
	if (artist)
		artist[0] = 0;
	AVFormatContext *ctx = NULL;
	AVDictionary *opts = NULL;
	av_dict_set(&opts, "probesize", "512000", 0);
	av_dict_set(&opts, "analyzeduration", "500000", 0);
	if (avformat_open_input(&ctx, path, NULL, &opts) != 0)
		return;
	av_dict_free(&opts);
	AVDictionaryEntry *e;
	if (title && (e = av_dict_get(ctx->metadata, "title", NULL, 0)))
		snprintf(title, tsz, "%s", e->value);
	if (artist && (e = av_dict_get(ctx->metadata, "artist", NULL, 0)))
		snprintf(artist, asz, "%s", e->value);
	for (unsigned i = 0; i < ctx->nb_streams; i++) {
		if (!ctx->streams[i])
			continue;
		if (title && !title[0] &&
		    (e = av_dict_get(ctx->streams[i]->metadata, "title", NULL, 0)))
			snprintf(title, tsz, "%s", e->value);
		if (artist && !artist[0] &&
		    (e = av_dict_get(ctx->streams[i]->metadata, "artist", NULL, 0)))
			snprintf(artist, asz, "%s", e->value);
	}
	avformat_close_input(&ctx);
}

struct Media {
	AVFormatContext *ic;
	const AVCodec *codec;
	AVCodecContext *cdc;
	AVFrame *frame;
	AVFrame *rgb;
	AVPacket *pkt;
	struct SwsContext *sws;
	int vstream;
	double last_ts;   /* timestamp of the returned frame */
	bool have_frame;
	bool eof;
	uint32_t *pack;   /* fallback buffer when linesize ≠ w*4 */
	long pack_n;

	/* audio */
	const AVCodec *acodec;
	AVCodecContext *acdc;
	AVFrame *aframe;
	struct SwrContext *swr;
	int astream;
	int64_t a_layout;
	int a_rate;
	int a_fmt;
	bool gw_audio;     /* gateway audio opened */
	bool no_audio;     /* give up on audio entirely */
	double a_pos;      /* last pumped audio position */
	int16_t *abuf;     /* swr output staging */
	int abuf_n;
	bool fast;         /* decode video at half resolution (TV: smoother) */

	/* DSP compressed passthrough (MP3 straight to the audio decoder) */
	bool offload;      /* this session feeds the DSP, not the PCM device */
	bool offload_dead; /* tried, stalled/failed: stay in software */
	int offl_rate, offl_ch, offl_br; /* params, kept for pause/resume */
};

/* ── DSP passthrough (MP3 frames straight to the Novatek decoder) ──────── */

/* the DSP has no mixer of its own: when the user wants attenuation we stay
 * on the decode+PCM path, whose software gain is audible */
static int offload_vol_ok(void)
{
	/* explicit full-scale test: prove the DSP path regardless of volume */
	if (!strcmp(otv_device_str("audio", "offload_ignore_volume", "off"),
		    "on"))
		return 1;
	int v = gw_audio_volume_get();
	if (v < 0)
		v = gw_audio_volume_gain();  /* software path: the stored volume */
	return v >= 100;
}

static void offload_disable(Media *m, const char *why)
{
	gw_audio_offload_close();
	m->offload = false;
	m->offload_dead = true;
	fprintf(stderr, "otv: music: offload off (%s); software decode\n", why);
}

static int offload_start(Media *m)
{
	if (m->offload_dead || !m->acdc || !m->acodec)
		return -1;
	if (!gw_audio_offload_enabled())
		return -1;
	if (m->acodec->id != AV_CODEC_ID_MP3)
		return -1;   /* only self-framing MP3 for now (no ADTS packing) */
	if (!offload_vol_ok())
		return -1;
	m->offl_ch = m->acdc->channels > 2 ? 2 : m->acdc->channels;
	if (m->offl_ch < 1)
		m->offl_ch = 2;
	m->offl_rate = m->acdc->sample_rate > 0 ? m->acdc->sample_rate : 48000;
	m->offl_br = m->acdc->bit_rate > 0 ? (int)m->acdc->bit_rate : 192000;
	if (gw_audio_offload_open(GW_AUDIO_MP3, m->offl_rate, m->offl_ch,
				  m->offl_br) != 0)
		return -1;
	m->offload = true;
	m->a_pos = 0;   /* packet-relative position from here on */
	return 0;
}

/* (re)acquire the DSP after a pause closed it */
static int offload_reopen(Media *m)
{
	if (m->offload_dead)
		return -1;
	if (gw_audio_offload_open(GW_AUDIO_MP3, m->offl_rate, m->offl_ch,
				  m->offl_br) != 0)
		return -1;
	return 0;
}

static Media *media_open_mode(const char *path, int video_required)
{
	Media *m = calloc(1, sizeof *m);
	if (!m)
		return NULL;
	AVDictionary *opts = NULL;
	av_dict_set(&opts, "probesize", "3000000", 0);
	av_dict_set(&opts, "analyzeduration", "1200000", 0);
	if (avformat_open_input(&m->ic, path, NULL, &opts) != 0)
		goto fail;
	av_dict_free(&opts);
	if (avformat_find_stream_info(m->ic, NULL) < 0)
		goto fail;

	/* video stream (required by the video app, skipped for music) */
	m->vstream = av_find_best_stream(m->ic, AVMEDIA_TYPE_VIDEO, -1, -1,
					 &m->codec, 0);
	if (m->vstream >= 0 && m->codec) {
		m->cdc = avcodec_alloc_context3(m->codec);
		if (m->cdc &&
		    avcodec_parameters_to_context(m->cdc,
				m->ic->streams[m->vstream]->codecpar) >= 0) {
			m->cdc->pkt_timebase =
				m->ic->streams[m->vstream]->time_base;
			if (avcodec_open2(m->cdc, m->codec, NULL) < 0)
				avcodec_free_context(&m->cdc);
		} else {
			avcodec_free_context(&m->cdc);
		}
	}
	if (!m->cdc) {
		if (video_required)
			goto fail;
		m->vstream = -1;
	}
	m->fast = !strcmp(otv_device_str("video", "decode", "full"), "half");

	m->frame = av_frame_alloc();
	m->rgb = av_frame_alloc();
	m->pkt = av_packet_alloc();
	m->aframe = av_frame_alloc();
	if (!m->frame || !m->rgb || !m->pkt || !m->aframe)
		goto fail;
	m->last_ts = -1;
	m->a_pos = -1;

	/* audio stream (optional; the player runs video-only without it) */
	m->astream = av_find_best_stream(m->ic, AVMEDIA_TYPE_AUDIO, -1,
					 m->vstream, &m->acodec, 0);
	if (m->astream >= 0 && m->acodec) {
		m->acdc = avcodec_alloc_context3(m->acodec);
		if (m->acdc &&
		    avcodec_parameters_to_context(m->acdc,
				m->ic->streams[m->astream]->codecpar) >= 0) {
			m->acdc->pkt_timebase =
				m->ic->streams[m->astream]->time_base;
			if (avcodec_open2(m->acdc, m->acodec, NULL) < 0) {
				avcodec_free_context(&m->acdc);
			}
		} else {
			avcodec_free_context(&m->acdc);
		}
	}
	if (!m->acdc) {
		m->astream = -1;
		m->no_audio = true;
	}
	return m;
fail:
	media_close(m);
	return NULL;
}

Media *media_open(const char *path)
{
	return media_open_mode(path, 1);
}

/* audio-only session (the Music app): no video decoder at all */
Media *media_open_audio(const char *path)
{
	Media *m = media_open_mode(path, 0);
	if (!m)
		return NULL;
	/* native path: the DSP decodes, the A7 only demuxes */
	if (offload_start(m) == 0)
		fprintf(stderr, "otv: music: DSP offload active\n");
	return m;
}

void media_close(Media *m)
{
	if (!m)
		return;
	gw_audio_offload_close();
	gw_audio_close();
	if (m->swr)
		swr_free(&m->swr);
	free(m->abuf);
	if (m->aframe)
		av_frame_free(&m->aframe);
	if (m->acdc)
		avcodec_free_context(&m->acdc);
	if (m->sws)
		sws_freeContext(m->sws);
	if (m->pkt)
		av_packet_free(&m->pkt);
	if (m->rgb)
		av_frame_free(&m->rgb);
	if (m->frame)
		av_frame_free(&m->frame);
	if (m->cdc)
		avcodec_free_context(&m->cdc);
	if (m->ic)
		avformat_close_input(&m->ic);
	free(m->pack);
	free(m);
}

int media_w(const Media *m) { return m && m->rgb ? m->rgb->width : 0; }
int media_h(const Media *m) { return m && m->rgb ? m->rgb->height : 0; }

/* convert the decoded frame into BGRA (the surface's XRGB8888 layout).
 * fast mode decodes at half resolution; the player blits scaled anyway. */
static int to_rgb(Media *m)
{
	int w = m->frame->width, h = m->frame->height;
	if (m->fast) {
		w = (w + 1) / 2;
		h = (h + 1) / 2;
	}
	if (!m->rgb->data[0] || m->rgb->width != w || m->rgb->height != h) {
		av_frame_unref(m->rgb);
		m->rgb->format = AV_PIX_FMT_BGRA;
		m->rgb->width = w;
		m->rgb->height = h;
		if (av_frame_get_buffer(m->rgb, 0) < 0)
			return -1;
	}
	m->sws = sws_getCachedContext(m->sws, m->frame->width, m->frame->height,
				      m->frame->format, w, h,
				      AV_PIX_FMT_BGRA,
				      SWS_BILINEAR, NULL, NULL, NULL);
	if (!m->sws)
		return -1;
	sws_scale(m->sws, (const uint8_t *const *)m->frame->data,
		  m->frame->linesize, 0, m->frame->height,
		  m->rgb->data, m->rgb->linesize);
	return 0;
}

/* ── audio ──────────────────────────────────────────────────────────────── */

/* (re)build the swr context when the codec's output format changes */
static int audio_swr(Media *m)
{
	int64_t lay = m->acdc->channel_layout;
	if (!lay)
		lay = m->acdc->channels == 1 ? AV_CH_LAYOUT_MONO
					     : AV_CH_LAYOUT_STEREO;
	if (m->swr && lay == m->a_layout && m->acdc->sample_rate == m->a_rate &&
	    m->acdc->sample_fmt == m->a_fmt)
		return 0;
	swr_free(&m->swr);
	m->a_layout = lay;
	m->a_rate = m->acdc->sample_rate;
	m->a_fmt = m->acdc->sample_fmt;
	m->swr = swr_alloc_set_opts(NULL,
			AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, AUDIO_RATE,
			lay, m->a_fmt, m->a_rate, 0, NULL);
	if (!m->swr)
		return -1;
	if (swr_init(m->swr) < 0) {
		swr_free(&m->swr);
		return -1;
	}
	return 0;
}

/* Drain decoded audio frames; resample to 48 kHz stereo S16 and push to the
 * gateway. gw_audio_write blocks when the device buffer is full, which
 * throttles the whole decode loop to roughly realtime (audio-clock sync).
 * Frames clearly older than the video position are dropped (seek residue). */
static void audio_pump(Media *m, double ts)
{
	if (m->no_audio || !m->acdc)
		return;
	if (!m->gw_audio) {
		if (gw_audio_open(AUDIO_RATE, 2) != 0) {
			m->no_audio = true;
			fprintf(stderr, "otv: no audio device; video-only\n");
			return;
		}
		m->gw_audio = true;
	}
	for (;;) {
		int rc = avcodec_receive_frame(m->acdc, m->aframe);
		if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
			break;
		if (rc < 0) {
			m->no_audio = true;
			break;
		}
		double pts;
		if (m->aframe->pts == AV_NOPTS_VALUE) {
			pts = m->a_pos >= 0
				? m->a_pos + (double)m->aframe->nb_samples / AUDIO_RATE
				: ts;
		} else {
			pts = m->aframe->pts * av_q2d(m->acdc->pkt_timebase);
		}
		if (m->a_pos >= 0 && pts < m->a_pos - AUDIO_LATE) {
			av_frame_unref(m->aframe); /* stale (seek residue) */
			continue;
		}
		if (audio_swr(m) < 0) {
			av_frame_unref(m->aframe);
			continue;
		}
		int out_n = (int)av_rescale_rnd(
			swr_get_delay(m->swr, m->a_rate) + m->aframe->nb_samples,
			AUDIO_RATE, m->a_rate, AV_ROUND_UP);
		int need = out_n * 2; /* samples: interleaved stereo */
		if (need > m->abuf_n) {
			free(m->abuf);
			m->abuf = malloc((size_t)need * sizeof(int16_t));
			m->abuf_n = m->abuf ? need : 0;
		}
		if (!m->abuf || m->abuf_n < need) {
			av_frame_unref(m->aframe);
			m->no_audio = true;
			break;
		}
		uint8_t *out8 = (uint8_t *)m->abuf;
		int got = swr_convert(m->swr, &out8, out_n,
				      (const uint8_t **)m->aframe->data,
				      m->aframe->nb_samples);
		if (got > 0)
			gw_audio_write(m->abuf, got);
		m->a_pos = pts + (double)m->aframe->nb_samples / m->a_rate;
		av_frame_unref(m->aframe);
	}
}

/* decode packets until a frame with pts ≥ ts is ready (or EOF) */
static bool decode_to(Media *m, double ts)
{
	while (!m->eof) {
		int rc = avcodec_receive_frame(m->cdc, m->frame);
		if (rc == 0) {
			double pts = m->frame->pts *
				av_q2d(m->cdc->pkt_timebase);
			if (pts >= ts - 0.02) {
				if (to_rgb(m) == 0) {
					m->last_ts = pts;
					m->have_frame = true;
					return true;
				}
			}
			av_frame_unref(m->frame);
			continue;
		}
		if (rc != AVERROR(EAGAIN))
			return m->have_frame; /* error or fully drained */
		/* feed the decoder */
		while (true) {
			int pr = av_read_frame(m->ic, m->pkt);
			if (pr < 0) {
				avcodec_send_packet(m->cdc, NULL); /* flush */
				if (m->acdc)
					avcodec_send_packet(m->acdc, NULL);
				m->eof = true;
				break;
			}
			if (m->pkt->stream_index == m->vstream) {
				avcodec_send_packet(m->cdc, m->pkt);
				av_packet_unref(m->pkt);
				break;
			}
			if (m->pkt->stream_index == m->astream && m->acdc) {
				int sr = avcodec_send_packet(m->acdc, m->pkt);
				av_packet_unref(m->pkt);
				if (sr == AVERROR(EAGAIN))
					audio_pump(m, ts);
				continue;
			}
			av_packet_unref(m->pkt);
		}
	}
	return m->have_frame;
}

const uint32_t *media_frame(Media *m, double ts)
{
	if (!m)
		return NULL;
	if (m->last_ts >= 0 && (ts < m->last_ts || ts > m->last_ts + 2.0)) {
		/* seek to the keyframe before the target */
		avcodec_flush_buffers(m->cdc);
		if (m->acdc) {
			avcodec_flush_buffers(m->acdc);
			m->a_pos = -1;
		}
		int64_t target = AV_TIME_BASE * (ts - 0.25);
		if (target < 0)
			target = 0;
		if (av_seek_frame(m->ic, -1, target,
				  AVSEEK_FLAG_BACKWARD) < 0)
			return NULL;
		m->eof = false;
		m->have_frame = false;
		m->last_ts = -1;
	}
	if (!decode_to(m, ts))
		return NULL;
	audio_pump(m, ts);
	int w = m->rgb->width;
	if (m->rgb->linesize[0] == w * 4)
		return (const uint32_t *)m->rgb->data[0];
	/* repack only when the buffer has padding */
	long need = (long)w * m->rgb->height;
	if (m->pack_n < need) {
		free(m->pack);
		m->pack = malloc(need * 4);
		m->pack_n = need;
		if (!m->pack)
			return NULL;
	}
	for (int y = 0; y < m->rgb->height; y++)
		memcpy(m->pack + (long)y * w,
		       m->rgb->data[0] + (long)y * m->rgb->linesize[0],
		       (size_t)w * 4);
	return m->pack;
}

/* ── audio-only playback (the Music app) ────────────────────────────────── */

/* DSP passthrough pull: demux MP3 frames and hand them to the decoder.
 * Pacing comes from the device ring (write blocks while it is full) and the
 * position from the packet timestamps, so the screen keeps its wall clock. */
static int audio_pull_offload(Media *m, double pos)
{
	/* pause closed the device: take it back before judging its health */
	if (!gw_audio_offload_active()) {
		if (offload_reopen(m) != 0) {
			offload_disable(m, "reopen");
			m->a_pos = -1;
			return 1;
		}
	}
	/* the watchdog noticed the DSP is not consuming: hand the rest of the
	 * session to the software decoder, from where we actually are */
	if (!gw_audio_offload_healthy()) {
		offload_disable(m, "DSP stalled");
		avcodec_flush_buffers(m->acdc);
		m->eof = false;
		m->a_pos = -1;
		int64_t t = (int64_t)(AV_TIME_BASE * (pos - 0.25));
		av_seek_frame(m->ic, -1, t < 0 ? 0 : t, AVSEEK_FLAG_BACKWARD);
		return 1;
	}
	/* keep the mixer path when the user dims the volume */
	if (!offload_vol_ok()) {
		offload_disable(m, "volume < 100");
		m->a_pos = -1;
		m->eof = false;
		int64_t t = (int64_t)(AV_TIME_BASE * (pos - 0.25));
		av_seek_frame(m->ic, -1, t < 0 ? 0 : t, AVSEEK_FLAG_BACKWARD);
		return 1;
	}

	AVRational tb = m->ic->streams[m->astream]->time_base;
	if (m->a_pos >= 0 && (pos < m->a_pos - 0.5 || pos > m->a_pos + 4.0)) {
		int64_t t = (int64_t)(AV_TIME_BASE * (pos - 0.25));
		if (av_seek_frame(m->ic, -1, t < 0 ? 0 : t,
				  AVSEEK_FLAG_BACKWARD) >= 0) {
			m->eof = false;
			m->a_pos = -1;
			if (gw_audio_offload_reset() != 0) {
				offload_disable(m, "reopen after seek");
				return 1;
			}
		}
	}

	double lim = pos + OFFLOAD_LEAD;
	while (!m->eof) {
		if (av_read_frame(m->ic, m->pkt) < 0) {
			m->eof = true;
			break;
		}
		if (m->pkt->stream_index != m->astream) {
			av_packet_unref(m->pkt);
			continue;
		}
		double pts = m->pkt->pts != AV_NOPTS_VALUE
			? m->pkt->pts * av_q2d(tb) : m->a_pos;
		if (pts > lim) { /* enough buffered: let the DSP catch up */
			av_packet_unref(m->pkt);
			break;
		}
		if (gw_audio_offload_write(m->pkt->data,
					   (size_t)m->pkt->size) < 0) {
			av_packet_unref(m->pkt);
			offload_disable(m, "write failed");
			m->a_pos = -1;
			return 1;
		}
		if (m->a_pos < 0 || pts > m->a_pos)
			m->a_pos = pts + 0.026; /* one MPEG frame */
		av_packet_unref(m->pkt);
	}
	if (m->eof)
		return gw_audio_offload_pending() > 0 ? 1 : 0;
	return 1;
}

/* feed + drain the audio decoder up to (and a little beyond) pos.
 * Returns 1 while there is more to play, 0 at the end of the file.
 * gw_audio_write blocks when the device buffer is full, which paces
 * this to realtime; call from the screen tick (~10 Hz is plenty). */
int media_audio_pull(Media *m, double pos)
{
	if (!m || m->no_audio || !m->acdc)
		return 0;

	if (m->offload)
		return audio_pull_offload(m, pos);

	/* seek backwards (or forward jump): restart the audio stream */
	if (m->a_pos >= 0 && (pos < m->a_pos - 0.5 || pos > m->a_pos + 4.0)) {
		avcodec_flush_buffers(m->acdc);
		m->a_pos = -1;
		m->eof = false;
		int64_t target = AV_TIME_BASE * (pos - 0.1);
		if (target < 0)
			target = 0;
		av_seek_frame(m->ic, -1, target, AVSEEK_FLAG_BACKWARD);
	}

	double lim = pos + AUDIO_LEAD;
	int fed = 0;
	while (!m->eof) {
		int rc = av_read_frame(m->ic, m->pkt);
		if (rc < 0) {
			avcodec_send_packet(m->acdc, NULL);
			m->eof = true;
			break;
		}
		if (m->pkt->stream_index != m->astream) {
			av_packet_unref(m->pkt);
			continue;
		}
		int sr = avcodec_send_packet(m->acdc, m->pkt);
		av_packet_unref(m->pkt);
		if (sr == AVERROR(EAGAIN))
			break;
		fed++;
		if (m->a_pos >= 0 && m->a_pos >= lim)
			break;
	}
	audio_pump(m, lim);
	if (!m->eof || m->a_pos >= 0)
		return 1;
	return 0;
}

/* silence the device immediately (pause / stop); the decode session and
 * position are kept, and the next pull re-opens the device */
void media_audio_stop(Media *m)
{
	if (!m)
		return;
	gw_audio_offload_close();
	gw_audio_close();
	m->gw_audio = false;
}

/* current playback position in seconds (pumped-ahead estimate) */
double media_audio_pos(const Media *m)
{
	return m ? m->a_pos : 0;
}
