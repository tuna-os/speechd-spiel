/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <glib.h>

/* A piece of an utterance between two SSML marks. */
typedef struct
{
  char *text;            /* SSML (wrapped in <speak>) or plain text */
  GPtrArray *marks;      /* names of marks reached just before this text */
} SpielSegment;

void spiel_segment_free (SpielSegment *seg);

/* Split speech-dispatcher's SSML at <mark/> elements so that a voice without
 * EVENTS_SSML_MARK can still report index marks: each segment becomes its own
 * Spiel utterance and its marks are reported when its audio starts.
 *
 * keep_markup: keep the other SSML elements (balanced per segment, wrapped in
 *   <speak>), or reduce everything to plain text with entities decoded.
 * trailing_marks: (out) marks after the last spoken text.
 *
 * Returns: (element-type SpielSegment) non-empty segments, in order. */
GPtrArray *spiel_segment_ssml (const char *ssml,
                               gboolean keep_markup,
                               GPtrArray **trailing_marks);

/* SSML -> plain text, entities decoded, tags dropped. */
char *spiel_ssml_to_text (const char *ssml);

/* Escape text for inclusion in SSML. */
char *spiel_ssml_escape (const char *text);

/* "abc" -> "a b c", for spelling without SSML support. */
char *spiel_spell_out (const char *text);

/* speech-dispatcher's -100..100 scale to a factor around 1.0:
 * -100 -> min, 0 -> 1.0, +100 -> max, linear on each side. */
double spiel_map_scale (int value, double min, double max);

/* speech-dispatcher volume -100..100 -> libspiel 0..1 */
double spiel_map_volume (int value);

/* A speech-dispatcher KEY name ("shift_a", "kp-enter", "space") to the text
 * to speak. */
char *spiel_key_to_text (const char *key);
