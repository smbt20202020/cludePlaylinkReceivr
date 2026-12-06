#include <obs-module.h>
#include <plugin-support.h>
#include <util/threading.h>
#include <util/base.h>
#include <graphics/vec4.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include "config_impl.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

/* ---- tuning (seconds) ---- */
#define TICK_MS 500
#define DT (TICK_MS / 1000.0)
#define RETRY_MIN 2.0     /* first wait before reconnecting after a failure */
#define RETRY_MAX 10.0    /* backoff cap while the server/sender is down    */
#define STALL_BASE 8.0    /* connected but no new data (sender stopped)     */
#define STALL_MAX 60.0
#define OPEN_TIMEOUT 12.0 /* connection attempt hanging                     */

/* ---- keep the server address out of OBS logs (FFmpeg prints it) ---- */
static log_handler_t g_old_handler;
static void *g_old_param;
static char g_host[160];

static void plr_call_old(int level, const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	g_old_handler(level, fmt, a, g_old_param);
	va_end(a);
}

static void plr_replace_all(char *buf, size_t cap, const char *needle, size_t nlen, const char *rep, size_t rlen,
			    bool until_space)
{
	char *p = strstr(buf, needle);
	while (p) {
		char *e = p + nlen;
		if (until_space)
			while (*e && *e != ' ' && *e != '\'' && *e != '"' && *e != '\n' && *e != '\r' && *e != '\t')
				e++;
		size_t rest = strlen(e);
		if ((size_t)(p - buf) + rlen + rest + 1 >= cap)
			break;
		memmove(p + rlen, e, rest + 1);
		memcpy(p, rep, rlen);
		p = strstr(p + rlen, needle);
	}
}

static void plr_log_handler(int level, const char *fmt, va_list args, void *param)
{
	UNUSED_PARAMETER(param);
	char buf[4096];
	vsnprintf(buf, sizeof(buf), fmt, args);
	plr_replace_all(buf, sizeof(buf), "srt://", 6, "[hidden]", 8, true);
	if (g_host[0])
		plr_replace_all(buf, sizeof(buf), g_host, strlen(g_host), "[hidden]", 8, false);
	if (g_old_handler)
		plr_call_old(level, "%s", buf);
}

/* ---- source ---- */
struct plr {
	obs_source_t *self;
	obs_source_t *media; /* private inner source, replaced on every reconnect */
	pthread_mutex_t lock;
	pthread_t thread;
	os_event_t *stop;
	os_event_t *done;
	volatile bool force;
	volatile bool dying;
	volatile bool vis_active;    /* visible in program output */
	volatile bool vis_showing;   /* visible in preview/UI     */
	volatile bool live;          /* set by the watchdog: receiver is playing  */
	volatile uint32_t cw, ch;    /* last known picture size (lock-free reads) */
	volatile long apkts; /* audio packets seen: proof that data is flowing */
	bool thread_started;

	/* last good picture, shown while the sender is offline */
	gs_texrender_t *tr;
	uint32_t tw, th;
	bool have;
};

static const char *plr_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("PlaylinkReceivr");
}

/* Audio of the inner receiver is forwarded to this source. */
static void plr_audio_cb(void *param, obs_source_t *src, const struct audio_data *ad, bool muted)
{
	UNUSED_PARAMETER(src);
	struct plr *s = param;
	if (os_atomic_load_bool(&s->dying))
		return;
	os_atomic_inc_long(&s->apkts);
	if (muted || !ad || !ad->frames || !obs_source_active(s->self))
		return;

	audio_t *oa = obs_get_audio();
	if (!oa)
		return;
	size_t ch = audio_output_get_channels(oa);
	if (ch < 1 || ch > MAX_AV_PLANES)
		return;

	struct obs_source_audio out;
	memset(&out, 0, sizeof(out));
	for (size_t i = 0; i < ch; i++)
		out.data[i] = ad->data[i];
	out.frames = ad->frames;
	out.speakers = (enum speaker_layout)ch;
	out.format = AUDIO_FORMAT_FLOAT_PLANAR;
	out.samples_per_sec = audio_output_get_sample_rate(oa);
	out.timestamp = ad->timestamp;
	obs_source_output_audio(s->self, &out);
}

/* Builds a fresh inner receiver. The URL is decrypted only for this call. */
static obs_source_t *plr_make_media(struct plr *s)
{
	char url[2048];
	if (!plr_load_url(url, sizeof(url))) {
		obs_log(LOG_WARNING, "config could not be loaded/decrypted");
		return NULL;
	}

	{
		const char *h = strstr(url, "srt://");
		if (h) {
			h += 6;
			size_t n = strcspn(h, ":/?");
			if (n > 0 && n < sizeof(g_host)) {
				memcpy(g_host, h, n);
				g_host[n] = 0;
			}
		}
	}

	obs_data_t *d = obs_data_create();
	obs_data_set_bool(d, "is_local_file", false);
	obs_data_set_string(d, "input", url);
	obs_data_set_string(d, "input_format", "");
	obs_data_set_int(d, "buffering_mb", 2);
	obs_data_set_bool(d, "hw_decode", false); /* software decode: no GPU-context churn on reconnect */
	obs_data_set_bool(d, "close_when_inactive", false);
	obs_data_set_bool(d, "restart_on_activate", false);
	obs_data_set_bool(d, "clear_on_media_end", false);
	obs_data_set_bool(d, "looping", false);

	obs_source_t *m = obs_source_create_private("ffmpeg_source", "plr_inner", d);
	obs_data_release(d);
	memset(url, 0, sizeof(url));
	if (!m) {
		obs_log(LOG_WARNING, "receiver could not be created");
		return NULL;
	}
	obs_log(LOG_INFO, "receiver created");

	/* its audio is forwarded by plr_audio_cb, so keep it out of the mixer itself */
	obs_source_set_audio_mixers(m, 0);
	obs_source_add_audio_capture_callback(m, plr_audio_cb, s);

	/* keep receiving even when the source is not currently visible */
	obs_source_inc_showing(m);
	obs_source_inc_active(m);
	return m;
}

static void plr_drop_media(struct plr *s, obs_source_t *m)
{
	if (!m)
		return;
	obs_source_remove_audio_capture_callback(m, plr_audio_cb, s);
	obs_source_dec_active(m);
	obs_source_dec_showing(m);
	obs_source_release(m);
}

/* Create the new receiver first, swap under lock, free the old one outside it. */
static void plr_replace(struct plr *s)
{
	obs_source_t *n = os_atomic_load_bool(&s->dying) ? NULL : plr_make_media(s);

	pthread_mutex_lock(&s->lock);
	bool dying = os_atomic_load_bool(&s->dying);
	obs_source_t *old = s->media;
	s->media = dying ? NULL : n;
	pthread_mutex_unlock(&s->lock);

	plr_drop_media(s, old);
	if (dying)
		plr_drop_media(s, n);
}

static void plr_free(struct plr *s)
{
	os_event_destroy(s->stop);
	os_event_destroy(s->done);
	pthread_mutex_destroy(&s->lock);
	bfree(s);
}

/* Watchdog: guarantees automatic (re)connection with no user action. */
static void *plr_watchdog(void *param)
{
	struct plr *s = param;
	int64_t last_time = -1;
	long last_ap = -1;
	uint64_t last_ts = 0;
	bool have_base = false, armed = false;
	double stall = 0, opening = 0, down = 0, good = 0;
	double retry = RETRY_MIN, stall_to = STALL_BASE;
	int stall_restarts = 0;
	int last_state = -1;
	const char *reason = "";

	while (os_event_timedwait(s->stop, TICK_MS) == ETIMEDOUT) {
		bool bad = false;

		pthread_mutex_lock(&s->lock);
		obs_source_t *m = s->media ? obs_source_get_ref(s->media) : NULL;
		pthread_mutex_unlock(&s->lock);

		if (os_atomic_load_bool(&s->force)) {
			os_atomic_set_bool(&s->force, false);
			bad = true;
			reason = "manual";
		} else if (!m) {
			os_atomic_set_bool(&s->live, false);
			down += DT;
			if (down >= retry) {
				bad = true;
				reason = "no receiver";
				retry = retry * 1.5 > RETRY_MAX ? RETRY_MAX : retry * 1.5;
			}
		} else {
			int st_now = (int)obs_source_media_get_state(m);
			os_atomic_set_bool(&s->live, st_now == OBS_MEDIA_STATE_PLAYING);
			if (st_now != last_state) {
				obs_log(LOG_INFO,
					"state changed: %d (0=none 1=playing 2=opening 3=buffering 4=paused 5=stopped 6=ended 7=error)",
					st_now);
				last_state = st_now;
			}
			switch ((enum obs_media_state)st_now) {
			case OBS_MEDIA_STATE_PLAYING:
			case OBS_MEDIA_STATE_BUFFERING: {
				int64_t t = obs_source_media_get_time(m);
				long ap = os_atomic_load_long(&s->apkts);
				uint64_t ts = 0;
				struct obs_source_frame *f = obs_source_get_frame(m);
				if (f) {
					ts = f->timestamp;
					obs_source_release_frame(m, f);
				}
				opening = 0;
				down = 0;
				if (!have_base) { /* first sample: only a baseline */
					last_time = t;
					last_ap = ap;
					last_ts = ts;
					have_base = true;
					stall = 0;
				} else if (t != last_time || ap != last_ap || ts != last_ts) {
					last_time = t;
					last_ap = ap;
					last_ts = ts;
					armed = true; /* we have seen data really flow */
					stall = 0;
					good += DT;
					if (good >= 5.0) { /* stable: reset backoff */
						retry = RETRY_MIN;
						stall_to = STALL_BASE;
						stall_restarts = 0;
					}
				} else {
					good = 0;
					/* While the source is hidden nobody draws the picture, so the frame
					 * clock stands still. Never treat that as "sender stopped". */
					bool visible = s->vis_active || s->vis_showing;
					if (!visible || stall_restarts >= 3) {
						stall = 0;
					} else if (armed) {
						stall += DT;
						if (stall >= stall_to) {
							bad = true;
							reason = "no data";
							stall_restarts++;
							stall_to = stall_to * 2 > STALL_MAX ? STALL_MAX : stall_to * 2;
						}
					}
				}
				break;
			}
			case OBS_MEDIA_STATE_OPENING:
				good = 0;
				opening += DT;
				if (opening >= OPEN_TIMEOUT) {
					bad = true;
					reason = "open timeout";
				}
				break;
			default: /* none / stopped / ended / error / paused */
				good = 0;
				down += DT;
				if (down >= retry) {
					bad = true;
					reason = "disconnected";
					retry = retry * 1.5 > RETRY_MAX ? RETRY_MAX : retry * 1.5;
				}
				break;
			}
		}
		if (m) {
			uint32_t w = obs_source_get_width(m), h = obs_source_get_height(m);
			if (w > 0 && h > 0) {
				s->cw = w;
				s->ch = h;
			}
			obs_source_release(m);
		}

		if (bad) {
			os_atomic_set_bool(&s->live, false);
			obs_log(LOG_INFO, "reconnecting (%s)", reason);
			last_state = -1;
			plr_replace(s);
			last_time = -1;
			last_ap = -1;
			last_ts = 0;
			have_base = false;
			armed = false;
			stall = opening = down = 0;
		}
	}

	/* wait until the source's destroy has finished touching s, then free it */
	os_event_wait(s->done);
	plr_free(s);
	return NULL;
}

static void *plr_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct plr *s = bzalloc(sizeof(*s));
	s->self = source;
	pthread_mutex_init(&s->lock, NULL);
	os_event_init(&s->stop, OS_EVENT_TYPE_MANUAL);
	os_event_init(&s->done, OS_EVENT_TYPE_MANUAL);

	s->media = plr_make_media(s);
	if (pthread_create(&s->thread, NULL, plr_watchdog, s) == 0)
		s->thread_started = true;
	return s;
}

/* Never waits for the watchdog: destroy may run on the graphics thread. */
static void plr_destroy(void *data)
{
	struct plr *s = data;
	os_atomic_set_bool(&s->dying, true);
	os_event_signal(s->stop);

	pthread_mutex_lock(&s->lock);
	obs_source_t *m = s->media;
	s->media = NULL;
	pthread_mutex_unlock(&s->lock);
	plr_drop_media(s, m);

	obs_enter_graphics();
	if (s->tr)
		gs_texrender_destroy(s->tr);
	s->tr = NULL;
	obs_leave_graphics();

	if (s->thread_started) {
		pthread_detach(s->thread);
		os_event_signal(s->done); /* watchdog frees s */
	} else {
		plr_free(s);
	}
}

static uint32_t plr_w(void *data)
{
	struct plr *s = data;
	return s->cw;
}

static uint32_t plr_h(void *data)
{
	struct plr *s = data;
	return s->ch;
}

/* While live: copy the picture into our own texture. Offline: keep showing the last one.
 * The lock is only held to take a reference, never while drawing. */
static void plr_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct plr *s = data;

	if (os_atomic_load_bool(&s->live)) {
		pthread_mutex_lock(&s->lock);
		obs_source_t *m = s->media ? obs_source_get_ref(s->media) : NULL;
		pthread_mutex_unlock(&s->lock);

		if (m) {
			uint32_t w = obs_source_get_width(m);
			uint32_t h = obs_source_get_height(m);
			if (w > 0 && h > 0) {
				if (!s->tr)
					s->tr = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
				gs_texrender_reset(s->tr);
				if (gs_texrender_begin(s->tr, w, h)) {
					struct vec4 clear;
					vec4_zero(&clear);
					gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
					gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
					gs_blend_state_push();
					gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
					obs_source_video_render(m);
					gs_blend_state_pop();
					gs_texrender_end(s->tr);
					s->tw = w;
					s->th = h;
					s->cw = w;
					s->ch = h;
					s->have = true;
				}
			}
			obs_source_release(m);
		}
	}

	if (!s->have || !s->tr)
		return;
	gs_texture_t *tex = gs_texrender_get_texture(s->tr);
	if (!tex)
		return;

	gs_effect_t *eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(eff, "image");
	gs_effect_set_texture(image, tex);
	while (gs_effect_loop(eff, "Draw"))
		gs_draw_sprite(tex, 0, s->tw, s->th);
}

static void plr_activate(void *data)
{
	((struct plr *)data)->vis_active = true;
}
static void plr_deactivate(void *data)
{
	((struct plr *)data)->vis_active = false;
}
static void plr_show(void *data)
{
	((struct plr *)data)->vis_showing = true;
}
static void plr_hide(void *data)
{
	((struct plr *)data)->vis_showing = false;
}

static bool plr_reconnect_clicked(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	struct plr *s = data;
	os_atomic_set_bool(&s->force, true);
	return false;
}

static obs_properties_t *plr_properties(void *data)
{
	obs_properties_t *p = obs_properties_create();
	obs_properties_add_button2(p, "reconnect", obs_module_text("Reconnect"), plr_reconnect_clicked, data);
	return p;
}

static struct obs_source_info plr_info = {
	.id = "playlinkreceivr_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.get_name = plr_get_name,
	.create = plr_create,
	.destroy = plr_destroy,
	.get_width = plr_w,
	.get_height = plr_h,
	.video_render = plr_render,
	.activate = plr_activate,
	.deactivate = plr_deactivate,
	.show = plr_show,
	.hide = plr_hide,
	.get_properties = plr_properties,
};

bool obs_module_load(void)
{
#ifdef _WIN32
	/* stay loaded: the log hook below must never point to unmapped code */
	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			   (LPCWSTR)&obs_module_load, &self);
#endif
	base_get_log_handler(&g_old_handler, &g_old_param);
	base_set_log_handler(plr_log_handler, NULL);

	obs_register_source(&plr_info);
	obs_log(LOG_INFO, "PlaylinkReceivr loaded (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
}
