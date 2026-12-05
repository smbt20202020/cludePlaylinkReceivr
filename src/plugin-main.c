#include <obs-module.h>
#include <plugin-support.h>
#include <util/threading.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <util/base.h>
#include "config_impl.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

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

/* ---- tuning (seconds) ---- */
#define TICK_MS 500
#define DT (TICK_MS / 1000.0)
#define RETRY_DELAY 2.0   /* wait before reconnecting after a failure/end   */
#define STALL_TIMEOUT 6.0 /* connected but no new frames (sender stopped)   */
#define OPEN_TIMEOUT 12.0 /* connection attempt hanging                     */

struct plr {
	obs_source_t *self;
	obs_source_t *media; /* private inner source, replaced on every reconnect */
	pthread_mutex_t lock;
	pthread_t thread;
	os_event_t *stop;
	volatile bool force;
	bool thread_started;
};

static const char *plr_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("PlaylinkReceivr");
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
	obs_data_set_bool(d, "hw_decode", true);
	obs_data_set_bool(d, "close_when_inactive", false);
	obs_data_set_bool(d, "restart_on_activate", false);
	obs_data_set_bool(d, "clear_on_media_end", true);
	obs_data_set_bool(d, "looping", false);

	obs_source_t *m = obs_source_create_private("ffmpeg_source", "plr_inner", d);
	obs_data_release(d);
	memset(url, 0, sizeof(url));
	if (!m) {
		obs_log(LOG_WARNING, "receiver could not be created");
		return NULL;
	}
	obs_log(LOG_INFO, "receiver created");

	obs_source_add_active_child(s->self, m);
	/* keep receiving even when the source is not currently visible */
	obs_source_inc_showing(m);
	obs_source_inc_active(m);
	return m;
}

static void plr_drop_media(struct plr *s, obs_source_t *m)
{
	if (!m)
		return;
	obs_source_dec_active(m);
	obs_source_dec_showing(m);
	obs_source_remove_active_child(s->self, m);
	obs_source_release(m);
}

/* Create the new receiver first, swap under lock, free the old one outside it. */
static void plr_replace(struct plr *s)
{
	obs_source_t *n = plr_make_media(s);
	pthread_mutex_lock(&s->lock);
	obs_source_t *old = s->media;
	s->media = n;
	pthread_mutex_unlock(&s->lock);
	plr_drop_media(s, old);
}

/* Watchdog: guarantees automatic (re)connection with no user action. */
static void *plr_watchdog(void *param)
{
	struct plr *s = param;
	int64_t last_time = -1;
	double stall = 0, opening = 0, down = 0;
	int last_state = -1;
	const char *reason = "";

	while (os_event_timedwait(s->stop, TICK_MS) == ETIMEDOUT) {
		bool bad = false;
		obs_source_t *m = s->media; /* only this thread modifies it */

		if (os_atomic_load_bool(&s->force)) {
			os_atomic_set_bool(&s->force, false);
			bad = true;
			reason = "manual";
		} else if (!m) {
			down += DT;
			if (down >= RETRY_DELAY) {
				bad = true;
				reason = "no receiver";
			}
		} else {
			int st_now = (int)obs_source_media_get_state(m);
			if (st_now != last_state) {
				obs_log(LOG_INFO, "state changed: %d (0=none 1=playing 2=opening 3=buffering 4=paused 5=stopped 6=ended 7=error)", st_now);
				last_state = st_now;
			}
			switch ((enum obs_media_state)st_now) {
			case OBS_MEDIA_STATE_PLAYING:
			case OBS_MEDIA_STATE_BUFFERING: {
				int64_t t = obs_source_media_get_time(m);
				opening = 0;
				down = 0;
				if (t != last_time) {
					last_time = t;
					stall = 0;
				} else {
					stall += DT;
					if (stall >= STALL_TIMEOUT) {
						bad = true; /* link alive but no data */
						reason = "no data";
					}
				}
				break;
			}
			case OBS_MEDIA_STATE_OPENING:
				opening += DT;
				if (opening >= OPEN_TIMEOUT) {
					bad = true;
					reason = "open timeout";
				}
				break;
			default: /* none / stopped / ended / error / paused */
				down += DT;
				if (down >= RETRY_DELAY) {
					bad = true;
					reason = "disconnected";
				}
				break;
			}
		}

		if (bad) {
			obs_log(LOG_INFO, "reconnecting (%s)", reason);
			last_state = -1;
			plr_replace(s);
			last_time = -1;
			stall = opening = down = 0;
		}
	}
	return NULL;
}

static void *plr_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct plr *s = bzalloc(sizeof(*s));
	s->self = source;
	pthread_mutex_init(&s->lock, NULL);
	os_event_init(&s->stop, OS_EVENT_TYPE_MANUAL);

	s->media = plr_make_media(s);
	if (pthread_create(&s->thread, NULL, plr_watchdog, s) == 0)
		s->thread_started = true;
	return s;
}

static void plr_destroy(void *data)
{
	struct plr *s = data;
	if (s->thread_started) {
		os_event_signal(s->stop);
		pthread_join(s->thread, NULL);
	}
	plr_drop_media(s, s->media);
	os_event_destroy(s->stop);
	pthread_mutex_destroy(&s->lock);
	bfree(s);
}

static uint32_t plr_w(void *data)
{
	struct plr *s = data;
	uint32_t v = 0;
	pthread_mutex_lock(&s->lock);
	if (s->media)
		v = obs_source_get_width(s->media);
	pthread_mutex_unlock(&s->lock);
	return v;
}

static uint32_t plr_h(void *data)
{
	struct plr *s = data;
	uint32_t v = 0;
	pthread_mutex_lock(&s->lock);
	if (s->media)
		v = obs_source_get_height(s->media);
	pthread_mutex_unlock(&s->lock);
	return v;
}

static void plr_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct plr *s = data;
	pthread_mutex_lock(&s->lock);
	if (s->media)
		obs_source_video_render(s->media);
	pthread_mutex_unlock(&s->lock);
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

/* Composite sources must tell OBS which children are active and mix their audio. */
static void plr_enum_active(void *data, obs_source_enum_proc_t cb, void *param)
{
	struct plr *s = data;
	pthread_mutex_lock(&s->lock);
	obs_source_t *m = s->media;
	if (m)
		cb(s->self, m, param);
	pthread_mutex_unlock(&s->lock);
}

static bool plr_audio_render(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio_output,
			     uint32_t mixers, size_t channels, size_t sample_rate)
{
	UNUSED_PARAMETER(sample_rate);
	struct plr *s = data;
	bool ok = false;

	pthread_mutex_lock(&s->lock);
	obs_source_t *m = s->media;
	if (m && !obs_source_audio_pending(m)) {
		uint64_t ts = obs_source_get_audio_timestamp(m);
		if (ts) {
			struct obs_source_audio_mix child;
			memset(&child, 0, sizeof(child));
			obs_source_get_audio_mix(m, &child);
			for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
				if (!(mixers & ((uint32_t)1 << mix)))
					continue;
				for (size_t ch = 0; ch < channels; ch++) {
					if (!audio_output->output[mix].data[ch] || !child.output[mix].data[ch])
						continue;
					memcpy(audio_output->output[mix].data[ch], child.output[mix].data[ch],
					       AUDIO_OUTPUT_FRAMES * sizeof(float));
				}
			}
			*ts_out = ts;
			ok = true;
		}
	}
	pthread_mutex_unlock(&s->lock);
	return ok;
}

static struct obs_source_info plr_info = {
	.id = "playlinkreceivr_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_COMPOSITE | OBS_SOURCE_DO_NOT_DUPLICATE,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.get_name = plr_get_name,
	.create = plr_create,
	.destroy = plr_destroy,
	.get_width = plr_w,
	.get_height = plr_h,
	.video_render = plr_render,
	.audio_render = plr_audio_render,
	.enum_active_sources = plr_enum_active,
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
