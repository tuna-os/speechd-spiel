/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * sd_spiel: a speech-dispatcher output module that speaks through Spiel.
 *
 * Every Spiel speech provider on the session bus (eSpeak NG, Piper, ...)
 * shows up as voices of this one module, so speech-dispatcher clients get
 * the same voices as Orca's Spiel backend.
 *
 * Design:
 *  - The module protocol (stdin/stdout) is handled by speech-dispatcher's
 *    BSD-licensed module helper (src/vendor/speechd). module_loop() runs a
 *    GLib main loop and feeds stdin to module_process() when it is readable,
 *    so libspiel's signals and the protocol share one thread.
 *  - Audio goes to speech-dispatcher's server ("server" audio output
 *    method), like the built-in modules: libspiel's sink is replaced with an
 *    appsink, and every buffer is sent as a 705 AUDIO frame from GStreamer's
 *    streaming thread, unsynchronised, so the server always has audio queued
 *    and plays it with the user's speech-dispatcher audio settings. The
 *    server also synchronises index marks with playback and implements PAUSE
 *    at the last mark.
 *  - Index marks: if the voice reports SSML marks itself
 *    (SPIEL_VOICE_FEATURE_EVENTS_SSML_MARK), the whole SSML message is one
 *    utterance and its marks are reported from the streaming thread, in order
 *    with the audio (GstBus sync-message). Otherwise the message is split at
 *    its marks and the pieces are spoken one after the other; each mark is
 *    reported after all audio before it has been sent.
 *  - STOP/PAUSE cancel the Spiel speaker, which closes the provider's pipe;
 *    nothing is sent to the server after 703/704.
 */
#include <glib-unix.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <spiel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "segment.h"
#include "spd_module_main.h"

#define MODULE_NAME "spiel"
/* SpeechProviderEventType from libspeechprovider */
#define EVENT_TYPE_MARK 4

/* ---- configuration (spiel.conf) ---- */

static struct
{
  double min_rate, max_rate;   /* rate factor at speechd rate -100 / +100 */
  double min_pitch, max_pitch; /* Spiel pitch at speechd pitch -100 / +100 */
  int max_languages;           /* list voices with more languages as "mul" */
  char **providers;            /* only these providers (NULL: all) */
  char **exclude_providers;    /* never these providers */
  gboolean debug;
} cfg = { 80.0 / 170.0, 2.5, 0.5, 1.5, 4, NULL, NULL, FALSE };

static FILE *debug_file;

#define DBG(...)                                                              \
  do                                                                          \
    {                                                                         \
      if (debug_file)                                                         \
        {                                                                     \
          g_autoptr (GDateTime) _now = g_date_time_new_now_local ();          \
          g_autofree char *_ts = g_date_time_format (_now, "%T.%f");          \
          fprintf (debug_file, "[%s sd_spiel] ", _ts);                        \
          fprintf (debug_file, __VA_ARGS__);                                  \
          fputc ('\n', debug_file);                                           \
          fflush (debug_file);                                                \
        }                                                                     \
    }                                                                         \
  while (0)

/* ---- state, main thread unless noted ---- */

static SpielSpeaker *speaker;
static GMainLoop *loop;

static struct
{
  int rate, pitch, volume;
  char *language;
  char *synthesis_voice;
  gboolean spelling;
} params = { 0, 0, 0, NULL, NULL, FALSE };

typedef struct
{
  GPtrArray *segments; /* SpielSegment */
  guint next;
  GPtrArray *trailing_marks;
  SpielVoice *voice;
  char *language;
  gboolean is_ssml;
  gboolean provider_marks;
  char *icon;
  SpielUtterance *current;
} Job;

static Job *job;     /* being spoken */
static Job *pending; /* prepared by module_speak, started from the main loop */
static guint start_idle;

/* read from the streaming thread */
static gint stream_active;  /* audio and marks are forwarded only while set */
static gint provider_marks; /* the current voice reports SSML marks itself */

/* ---- helpers ---- */

static gboolean
provider_allowed (SpielProvider *provider)
{
  const char *name = spiel_provider_get_well_known_name (provider);
  if (cfg.exclude_providers && g_strv_contains ((const char *const *) cfg.exclude_providers, name))
    return FALSE;
  if (cfg.providers && !g_strv_contains ((const char *const *) cfg.providers, name))
    return FALSE;
  return TRUE;
}

static char *
voice_display_name (SpielVoice *voice)
{
  g_autoptr (SpielProvider) provider = spiel_voice_get_provider (voice);
  char *name = g_strdup_printf ("%s: %s", spiel_provider_get_name (provider),
                                spiel_voice_get_name (voice));
  /* the protocol is tab separated */
  g_strdelimit (name, "\t\n\r", ' ');
  return name;
}

static gboolean
lang_matches (const char *voice_lang, const char *want, gboolean exact)
{
  if (!voice_lang || !want)
    return FALSE;
  if (g_ascii_strcasecmp (voice_lang, want) == 0)
    return TRUE;
  if (exact)
    return FALSE;
  /* "en" matches "en-US" and vice versa */
  gsize a = strcspn (voice_lang, "-_"), b = strcspn (want, "-_");
  return a == b && g_ascii_strncasecmp (voice_lang, want, a) == 0;
}

static gboolean
voice_speaks (SpielVoice *voice, const char *language, gboolean exact)
{
  const char *const *langs = spiel_voice_get_languages (voice);
  for (; langs && *langs; langs++)
    if (lang_matches (*langs, language, exact))
      return TRUE;
  return FALSE;
}

static SpielVoice *
voice_by_provider_and_id (const char *provider_name, const char *voice_id)
{
  GListModel *voices = spiel_speaker_get_voices (speaker);
  for (guint i = 0; i < g_list_model_get_n_items (voices); i++)
    {
      g_autoptr (SpielVoice) v = g_list_model_get_item (voices, i);
      g_autoptr (SpielProvider) p = spiel_voice_get_provider (v);
      if (g_str_equal (spiel_voice_get_identifier (v), voice_id) &&
          g_str_equal (spiel_provider_get_well_known_name (p), provider_name) &&
          provider_allowed (p))
        return g_steal_pointer (&v);
    }
  return NULL;
}

/* libspiel's own choice (GSettings org.monotonous.libspiel), if any.
 * libspiel does not expose its voice selection, so this mirrors
 * spiel_registry_get_voice_for_utterance(). */
static SpielVoice *
voice_from_spiel_settings (const char *language)
{
  GSettingsSchemaSource *src = g_settings_schema_source_get_default ();
  g_autoptr (GSettingsSchema) schema =
      src ? g_settings_schema_source_lookup (src, "org.monotonous.libspiel", TRUE) : NULL;
  if (!schema)
    return NULL;
  g_autoptr (GSettings) settings = g_settings_new ("org.monotonous.libspiel");
  g_autofree char *provider = NULL, *voice_id = NULL;

  if (language)
    {
      g_autoptr (GVariant) mapping = g_settings_get_value (settings, "language-voice-mapping");
      g_autofree char *lang = g_strdup (language);
      while (!provider)
        {
          g_variant_lookup (mapping, lang, "(ss)", &provider, &voice_id);
          char *dash = strrchr (lang, '-');
          if (!dash)
            break;
          *dash = 0;
        }
    }
  if (!provider)
    g_settings_get (settings, "default-voice", "m(ss)", NULL, &provider, &voice_id);
  if (!provider)
    return NULL;
  SpielVoice *v = voice_by_provider_and_id (provider, voice_id);
  if (v && language && !voice_speaks (v, language, FALSE))
    g_clear_object (&v);
  return v;
}

/* Pick the voice for the current parameters. Returns a new reference or NULL,
 * and the language to ask for in *language. */
static SpielVoice *
choose_voice (char **language)
{
  GListModel *voices = spiel_speaker_get_voices (speaker);
  guint n = g_list_model_get_n_items (voices);
  const char *want = params.language;

  if (params.synthesis_voice)
    {
      SpielVoice *fallback = NULL;
      for (guint i = 0; i < n; i++)
        {
          g_autoptr (SpielVoice) v = g_list_model_get_item (voices, i);
          g_autoptr (SpielProvider) p = spiel_voice_get_provider (v);
          if (!provider_allowed (p))
            continue;
          g_autofree char *name = voice_display_name (v);
          if (!g_str_equal (name, params.synthesis_voice))
            continue;
          if (!want || voice_speaks (v, want, FALSE))
            {
              g_clear_object (&fallback);
              *language = g_strdup (want);
              return g_steal_pointer (&v);
            }
          if (!fallback)
            fallback = g_steal_pointer (&v);
        }
      if (fallback)
        {
          const char *const *langs = spiel_voice_get_languages (fallback);
          *language = g_strdup (langs && langs[0] ? langs[0] : want);
          return fallback;
        }
      DBG ("synthesis_voice '%s' not found, choosing by language", params.synthesis_voice);
    }

  *language = g_strdup (want);
  SpielVoice *v = voice_from_spiel_settings (want);
  if (v)
    return v;

  /* exact language first, then same primary language; prefer voices made
   * for few languages (a real voice over a multilingual variant) */
  for (int pass = 0; pass < 2 && want; pass++)
    {
      SpielVoice *best = NULL;
      guint best_count = G_MAXUINT;
      for (guint i = 0; i < n; i++)
        {
          g_autoptr (SpielVoice) cand = g_list_model_get_item (voices, i);
          g_autoptr (SpielProvider) p = spiel_voice_get_provider (cand);
          if (!provider_allowed (p) || !voice_speaks (cand, want, pass == 0))
            continue;
          guint count = g_strv_length ((char **) spiel_voice_get_languages (cand));
          if (count < best_count)
            {
              g_clear_object (&best);
              best = g_steal_pointer (&cand);
              best_count = count;
            }
        }
      if (best)
        return best;
    }
  for (guint i = 0; i < n; i++)
    {
      g_autoptr (SpielVoice) cand = g_list_model_get_item (voices, i);
      g_autoptr (SpielProvider) p = spiel_voice_get_provider (cand);
      if (provider_allowed (p))
        return g_steal_pointer (&cand);
    }
  return NULL;
}

/* ---- audio to the server (streaming thread) ---- */

/* Same framing as module_tts_output_server() in speechd's module_process.c,
 * which we cannot call from this thread because it also reads stdin. */
static void
send_audio (const gint16 *samples, gsize n, int rate)
{
  const char escape = 0x7d, invert = 1 << 5;
  const char *p = (const char *) samples, *end = p + n * 2;

  pthread_mutex_lock (&module_stdout_mutex);
  printf ("705-bits=16\n705-num_channels=1\n705-sample_rate=%d\n"
          "705-num_samples=%zu\n705-big_endian=%d\n705-AUDIO",
          rate, n, G_BYTE_ORDER == G_BIG_ENDIAN);
  putc (0, stdout);
  while (p < end)
    {
      const char *stop = memchr (p, escape, end - p);
      const char *nl = memchr (p, '\n', end - p);
      if (nl && (!stop || nl < stop))
        stop = nl;
      const char *next;
      if (stop)
        next = stop + 1;
      else
        next = stop = end;
      fwrite (p, 1, stop - p, stdout);
      if (stop < end)
        {
          putc (escape, stdout);
          putc ((*stop) ^ invert, stdout);
        }
      p = next;
    }
  putc ('\n', stdout);
  printf ("705 AUDIO\n");
  fflush (stdout);
  pthread_mutex_unlock (&module_stdout_mutex);
}

static GstFlowReturn
on_new_sample (GstAppSink *sink, gpointer data)
{
  g_autoptr (GstSample) sample = gst_app_sink_pull_sample (sink);
  if (!sample || !g_atomic_int_get (&stream_active))
    return GST_FLOW_OK;

  GstCaps *caps = gst_sample_get_caps (sample);
  int rate = 22050;
  if (caps)
    gst_structure_get_int (gst_caps_get_structure (caps, 0), "rate", &rate);

  GstBuffer *buf = gst_sample_get_buffer (sample);
  GstMapInfo map;
  if (buf && gst_buffer_map (buf, &map, GST_MAP_READ))
    {
      /* at most ~10 kB per frame, as speechd's helper does, so a STOP
       * between frames is honoured quickly */
      const gsize max = 5000;
      const gint16 *s = (const gint16 *) map.data;
      gsize n = map.size / 2;
      for (gsize off = 0; off < n && g_atomic_int_get (&stream_active); off += max)
        send_audio (s + off, MIN (max, n - off), rate);
      gst_buffer_unmap (buf, &map);
    }
  return GST_FLOW_OK;
}

/* Provider-reported SSML marks, in the streaming thread, before the audio
 * that follows them. */
static void
on_sync_message (GstBus *bus, GstMessage *msg, gpointer data)
{
  const GstStructure *s = gst_message_get_structure (msg);
  guint type = 0;
  if (!s || !gst_structure_has_name (s, "SpielGoingToSpeak"))
    return;
  if (!gst_structure_get_uint (s, "event_type", &type) || type != EVENT_TYPE_MARK)
    return;
  /* libspiel posts the name as "mark_name" */
  const char *name = gst_structure_get_string (s, "mark_name");
  if (name && g_atomic_int_get (&stream_active) && g_atomic_int_get (&provider_marks))
    module_report_index_mark (name);
}

/* ---- jobs (main thread) ---- */

static void
job_free (Job *j)
{
  if (!j)
    return;
  g_ptr_array_unref (j->segments);
  g_ptr_array_unref (j->trailing_marks);
  g_clear_object (&j->voice);
  g_clear_object (&j->current);
  g_free (j->language);
  g_free (j->icon);
  g_free (j);
}

static void
report_marks (GPtrArray *marks)
{
  for (guint i = 0; marks && i < marks->len; i++)
    module_report_index_mark (g_ptr_array_index (marks, i));
}

static void
job_speak_next (void)
{
  if (!job)
    return;
  g_clear_object (&job->current);
  if (job->next >= job->segments->len)
    {
      report_marks (job->trailing_marks);
      g_atomic_int_set (&stream_active, 0);
      g_clear_pointer (&job, job_free);
      DBG ("end");
      module_report_event_end ();
      return;
    }

  SpielSegment *seg = g_ptr_array_index (job->segments, job->next++);
  report_marks (seg->marks);

  SpielUtterance *u = spiel_utterance_new (seg->text);
  spiel_utterance_set_voice (u, job->voice);
  if (job->language)
    spiel_utterance_set_language (u, job->language);
  spiel_utterance_set_is_ssml (u, job->is_ssml);
  spiel_utterance_set_rate (u, spiel_map_scale (params.rate, cfg.min_rate, cfg.max_rate));
  spiel_utterance_set_pitch (u, CLAMP (spiel_map_scale (params.pitch, cfg.min_pitch, cfg.max_pitch), 0.0, 2.0));
  spiel_utterance_set_volume (u, spiel_map_volume (params.volume));
  job->current = u;
  DBG ("speak %s: %s", job->is_ssml ? "ssml" : "text", seg->text);
  spiel_speaker_speak (speaker, u);
}

static void
on_utterance_done (SpielSpeaker *s, SpielUtterance *u, gpointer data)
{
  if (job && u == job->current)
    job_speak_next ();
}

static void
on_utterance_error (SpielSpeaker *s, SpielUtterance *u, GError *error, gpointer data)
{
  DBG ("utterance error: %s", error ? error->message : "?");
  if (job && u == job->current)
    job_speak_next ();
}

/* Stop what is being spoken, without reporting anything. */
static gboolean
cancel_running (void)
{
  if (!job)
    return FALSE;
  g_atomic_int_set (&stream_active, 0);
  gboolean started = job->current != NULL;
  g_clear_pointer (&job, job_free);
  /* waits for the streaming thread, so no audio follows this */
  if (started)
    spiel_speaker_cancel (speaker);
  return TRUE;
}

static gboolean
start_job (gpointer data)
{
  start_idle = 0;
  if (!pending)
    return G_SOURCE_REMOVE;
  /* the server normally stops us first; if not, the new message wins */
  cancel_running ();
  job = g_steal_pointer (&pending);
  g_atomic_int_set (&provider_marks, job->provider_marks);
  g_atomic_int_set (&stream_active, 1);
  module_report_event_begin ();
  if (job->icon)
    module_report_icon (job->icon);
  job_speak_next ();
  return G_SOURCE_REMOVE;
}

/* Cancel the current or pending job. Returns TRUE if there was one. */
static gboolean
cancel_job (void)
{
  gboolean had = pending != NULL;
  g_clear_handle_id (&start_idle, g_source_remove);
  g_clear_pointer (&pending, job_free);
  return cancel_running () || had;
}

static void
on_voices_changed (GListModel *voices, guint pos, guint removed, guint added, gpointer data)
{
  DBG ("voices changed: -%u +%u, now %u", removed, added, g_list_model_get_n_items (voices));
}

/* ---- module API ---- */

static char *
strip_quotes (char *v)
{
  v = g_strstrip (v);
  gsize n = strlen (v);
  if (n >= 2 && v[0] == '"' && v[n - 1] == '"')
    {
      v[n - 1] = 0;
      v++;
    }
  return v;
}

int
module_config (const char *configfile)
{
  if (!configfile)
    return 0;
  g_autofree char *contents = NULL;
  if (!g_file_get_contents (configfile, &contents, NULL, NULL))
    return 0; /* no config is fine */
  g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
  for (char **l = lines; *l; l++)
    {
      char *line = g_strstrip (*l);
      if (!*line || *line == '#')
        continue;
      char *sp = line + strcspn (line, " \t");
      if (!*sp)
        continue;
      *sp = 0;
      char *val = strip_quotes (sp + 1);
      if (!g_ascii_strcasecmp (line, "SpielMinRate"))
        cfg.min_rate = g_ascii_strtod (val, NULL);
      else if (!g_ascii_strcasecmp (line, "SpielMaxRate"))
        cfg.max_rate = g_ascii_strtod (val, NULL);
      else if (!g_ascii_strcasecmp (line, "SpielMinPitch"))
        cfg.min_pitch = g_ascii_strtod (val, NULL);
      else if (!g_ascii_strcasecmp (line, "SpielMaxPitch"))
        cfg.max_pitch = g_ascii_strtod (val, NULL);
      else if (!g_ascii_strcasecmp (line, "SpielMaxLanguagesPerVoice"))
        cfg.max_languages = atoi (val);
      else if (!g_ascii_strcasecmp (line, "SpielProviders") && *val)
        cfg.providers = g_strsplit_set (val, " ,", -1);
      else if (!g_ascii_strcasecmp (line, "SpielExcludeProviders") && *val)
        cfg.exclude_providers = g_strsplit_set (val, " ,", -1);
      else if (!g_ascii_strcasecmp (line, "Debug"))
        cfg.debug = atoi (val) != 0;
    }
  return 0;
}

int
module_init (char **msg)
{
  g_autoptr (GError) error = NULL;

  if (cfg.debug && !debug_file)
    debug_file = stderr;

  gst_init (NULL, NULL);
  speaker = spiel_speaker_new_sync (NULL, &error);
  if (!speaker)
    {
      *msg = g_strdup_printf ("Could not connect to Spiel: %s",
                              error ? error->message : "unknown error");
      return -1;
    }

  /* Replace libspiel's audio sink with an appsink that feeds the server. */
  GstElement *bin = gst_parse_bin_from_description (
      "capsfilter caps=audio/x-raw,format=S16LE,channels=1,layout=interleaved"
      " ! appsink name=sink sync=false max-buffers=0 drop=false",
      TRUE, &error);
  if (!bin)
    {
      *msg = g_strdup_printf ("Could not create the audio sink: %s", error->message);
      return -1;
    }
  g_autoptr (GstElement) appsink = gst_bin_get_by_name (GST_BIN (bin), "sink");
  GstAppSinkCallbacks callbacks = { .new_sample = on_new_sample };
  gst_app_sink_set_callbacks (GST_APP_SINK (appsink), &callbacks, NULL, NULL);
  g_object_set (speaker, "sink", bin, NULL);

  g_autoptr (GstObject) pipeline = gst_object_get_parent (GST_OBJECT (bin));
  if (!pipeline)
    {
      *msg = g_strdup ("Could not find libspiel's pipeline");
      return -1;
    }
  g_autoptr (GstBus) bus = gst_element_get_bus (GST_ELEMENT (pipeline));
  gst_bus_enable_sync_message_emission (bus);
  g_signal_connect (bus, "sync-message::element", G_CALLBACK (on_sync_message), NULL);

  g_signal_connect (speaker, "utterance-finished", G_CALLBACK (on_utterance_done), NULL);
  g_signal_connect (speaker, "utterance-error", G_CALLBACK (on_utterance_error), NULL);

  g_signal_connect (spiel_speaker_get_voices (speaker), "items-changed",
                    G_CALLBACK (on_voices_changed), NULL);

  module_audio_set_server ();

  guint n = g_list_model_get_n_items (spiel_speaker_get_voices (speaker));
  /* no trailing newline: module_main adds one, and an empty line is a
   * protocol error */
  *msg = g_strdup_printf ("Spiel: %u voices", n);
  DBG ("initialized with %u voices", n);
  return 0;
}

static SPDVoice **voice_list;

static void
free_voice_list (void)
{
  for (SPDVoice **v = voice_list; v && *v; v++)
    {
      g_free ((*v)->name);
      g_free ((*v)->language);
      g_free ((*v)->variant);
      g_free (*v);
    }
  g_clear_pointer (&voice_list, g_free);
}

static void
add_voice (GPtrArray *out, const char *name, const char *language)
{
  SPDVoice *v = g_new0 (SPDVoice, 1);
  v->name = g_strdup (name);
  v->language = g_strdup (language);
  v->variant = g_strdup ("none");
  g_ptr_array_add (out, v);
}

static SPDVoice **list_voices (const char *language);

SPDVoice **
module_list_voices (void)
{
  return list_voices (NULL);
}

/* Called by our module helper with the LIST VOICES filter (see
 * src/vendor/speechd/SOURCE); the helper still applies the filter. */
SPDVoice **
module_list_voices_for (const char *language, const char *variant)
{
  return list_voices (language);
}

static SPDVoice **
list_voices (const char *requested)
{
  GListModel *voices = spiel_speaker_get_voices (speaker);
  GPtrArray *out = g_ptr_array_new ();

  for (guint i = 0; i < g_list_model_get_n_items (voices); i++)
    {
      g_autoptr (SpielVoice) v = g_list_model_get_item (voices, i);
      g_autoptr (SpielProvider) p = spiel_voice_get_provider (v);
      if (!provider_allowed (p))
        continue;
      g_autofree char *name = voice_display_name (v);
      const char *const *langs = spiel_voice_get_languages (v);
      guint count = langs ? g_strv_length ((char **) langs) : 0;
      if (count == 0)
        add_voice (out, name, "none");
      else if ((int) count > cfg.max_languages)
        {
          /* A multilingual voice (an eSpeak NG variant speaks ~130
           * languages) is listed once: under the requested language if it
           * speaks it, so language filters find it, else as "mul" (ISO 639
           * "multiple languages"). */
          if (requested && voice_speaks (v, requested, FALSE))
            add_voice (out, name, requested);
          else
            add_voice (out, name, "mul");
        }
      else
        for (guint l = 0; l < count; l++)
          add_voice (out, name, langs[l]);
    }
  g_ptr_array_add (out, NULL);

  free_voice_list ();
  voice_list = (SPDVoice **) g_ptr_array_free (out, FALSE);
  return voice_list;
}

int
module_set (const char *var, const char *val)
{
  gboolean unset = g_str_equal (val, "NULL");
  DBG ("set %s=%s", var, val);
  if (g_str_equal (var, "rate"))
    params.rate = atoi (val);
  else if (g_str_equal (var, "pitch"))
    params.pitch = atoi (val);
  else if (g_str_equal (var, "volume"))
    params.volume = atoi (val);
  else if (g_str_equal (var, "language"))
    {
      g_free (params.language);
      params.language = unset ? NULL : g_strdup (val);
    }
  else if (g_str_equal (var, "synthesis_voice"))
    {
      g_free (params.synthesis_voice);
      params.synthesis_voice = unset ? NULL : g_strdup (val);
    }
  else if (g_str_equal (var, "spelling_mode"))
    params.spelling = g_str_equal (val, "1") || g_str_equal (val, "on");
  /* voice (male1...), punctuation_mode, cap_let_recogn, pitch_range:
   * the server handles punctuation and capitals; Spiel has no voice types. */
  return 0;
}

int
module_audio_set (const char *var, const char *val)
{
  /* only server-side audio */
  if (g_str_equal (var, "audio_output_method") && !g_str_equal (val, "server"))
    return -1;
  return 0;
}

int
module_audio_init (char **status_info)
{
  return 0;
}

int
module_loglevel_set (const char *var, const char *val)
{
  return 0;
}

int
module_debug (int enable, const char *file)
{
  if (debug_file && debug_file != stderr)
    fclose (debug_file);
  debug_file = NULL;
  if (enable && file)
    debug_file = fopen (file, "a");
  else if (cfg.debug)
    debug_file = stderr;
  return enable && file && !debug_file ? -1 : 0;
}

/* Called with module_stdout_mutex held: nothing may be printed here, and
 * the running pipeline must not be touched (its streaming thread may be
 * waiting for that mutex). Only prepare the job; start_job() runs it from the
 * main loop once the server has its reply. */
int
module_speak (char *data, size_t bytes, SPDMessageType msgtype)
{
  g_clear_handle_id (&start_idle, g_source_remove);
  g_clear_pointer (&pending, job_free);

  g_autofree char *language = NULL;
  g_autoptr (SpielVoice) voice = choose_voice (&language);
  if (!voice)
    {
      DBG ("no voice");
      return 0;
    }
  SpielVoiceFeature features = spiel_voice_get_features (voice);
  gboolean ssml_ok = (features & (SPIEL_VOICE_FEATURE_SSML_SAY_AS_CHARACTERS |
                                  SPIEL_VOICE_FEATURE_SSML_SUB |
                                  SPIEL_VOICE_FEATURE_SSML_SENTENCE_PARAGRAPH |
                                  SPIEL_VOICE_FEATURE_SSML_BREAK)) != 0;
  gboolean marks_ok = (features & SPIEL_VOICE_FEATURE_EVENTS_SSML_MARK) != 0;
  gboolean say_as_chars = (features & SPIEL_VOICE_FEATURE_SSML_SAY_AS_CHARACTERS) != 0;

  Job *j = g_new0 (Job, 1);
  j->segments = g_ptr_array_new_with_free_func ((GDestroyNotify) spiel_segment_free);
  j->trailing_marks = g_ptr_array_new_with_free_func (g_free);
  j->voice = g_object_ref (voice);
  j->language = g_steal_pointer (&language);

  g_autofree char *text = g_strndup (data, bytes);
  SpielSegment *one = NULL;

  switch (msgtype)
    {
    case SPD_MSGTYPE_TEXT:
      if (params.spelling)
        {
          g_autofree char *plain = spiel_ssml_to_text (text);
          one = g_new0 (SpielSegment, 1);
          if (say_as_chars)
            {
              g_autofree char *esc = spiel_ssml_escape (plain);
              one->text = g_strdup_printf ("<speak><say-as interpret-as=\"characters\">%s</say-as></speak>", esc);
              j->is_ssml = TRUE;
            }
          else
            one->text = spiel_spell_out (plain);
        }
      else if (marks_ok)
        {
          /* the provider reports the marks itself, in stream */
          one = g_new0 (SpielSegment, 1);
          one->text = g_strdup (text);
          j->is_ssml = TRUE;
        }
      else
        {
          g_autoptr (GPtrArray) trailing = NULL;
          g_ptr_array_unref (j->segments);
          j->segments = spiel_segment_ssml (text, ssml_ok, &trailing);
          g_ptr_array_unref (j->trailing_marks);
          j->trailing_marks = g_steal_pointer (&trailing);
          j->is_ssml = ssml_ok;
        }
      break;
    case SPD_MSGTYPE_CHAR:
    case SPD_MSGTYPE_KEY:
      {
        g_autofree char *t = msgtype == SPD_MSGTYPE_KEY ? spiel_key_to_text (text) : g_strdup (text);
        one = g_new0 (SpielSegment, 1);
        if (g_utf8_strlen (t, -1) == 1 && say_as_chars)
          {
            g_autofree char *esc = spiel_ssml_escape (t);
            one->text = g_strdup_printf ("<speak><say-as interpret-as=\"characters\">%s</say-as></speak>", esc);
            j->is_ssml = TRUE;
          }
        else
          one->text = g_steal_pointer (&t);
      }
      break;
    case SPD_MSGTYPE_SOUND_ICON:
      /* the server plays sound icons; report it in place of audio */
      j->icon = g_strdup (text);
      break;
    default:
      one = g_new0 (SpielSegment, 1);
      one->text = spiel_ssml_to_text (text);
      break;
    }
  if (one)
    {
      one->marks = g_ptr_array_new_with_free_func (g_free);
      g_ptr_array_add (j->segments, one);
    }

  j->provider_marks = j->is_ssml && marks_ok && !params.spelling && msgtype == SPD_MSGTYPE_TEXT;
  pending = j;
  start_idle = g_idle_add_full (G_PRIORITY_HIGH, start_job, NULL, NULL);
  return 1;
}

int
module_stop (void)
{
  DBG ("stop");
  if (cancel_job ())
    module_report_event_stop ();
  return 0;
}

size_t
module_pause (void)
{
  DBG ("pause");
  if (cancel_job ())
    module_report_event_pause ();
  return 0;
}

static gboolean
on_stdin (gint fd, GIOCondition cond, gpointer data)
{
  if (cond & G_IO_IN)
    {
      /* processes every complete command line that is buffered; 0 is QUIT */
      if (module_process (fd, 0) == 0)
        {
          g_main_loop_quit (loop);
          return G_SOURCE_REMOVE;
        }
    }
  if (cond & (G_IO_HUP | G_IO_ERR))
    {
      g_main_loop_quit (loop);
      return G_SOURCE_REMOVE;
    }
  return G_SOURCE_CONTINUE;
}

int
module_loop (void)
{
  loop = g_main_loop_new (NULL, FALSE);
  g_unix_fd_add (STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdin, NULL);
  g_main_loop_run (loop);
  return 0;
}

int
module_close (void)
{
  cancel_job ();
  g_clear_object (&speaker);
  free_voice_list ();
  return 0;
}
