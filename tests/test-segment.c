/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../src/segment.h"

#include <glib.h>

static const char *
mark (SpielSegment *seg, guint i)
{
  return g_ptr_array_index (seg->marks, i);
}

/* What speech-dispatcher sends a module: sentence marks it inserted. */
static void
test_speechd_marks_plain (void)
{
  g_autoptr (GPtrArray) trailing = NULL;
  g_autoptr (GPtrArray) segs = spiel_segment_ssml (
      "<speak>Hello world.<mark name=\"__spd_0\"/> How are you?<mark name=\"__spd_1\"/></speak>",
      FALSE, &trailing);
  g_assert_cmpuint (segs->len, ==, 2);
  SpielSegment *a = g_ptr_array_index (segs, 0), *b = g_ptr_array_index (segs, 1);
  g_assert_cmpstr (a->text, ==, "Hello world.");
  g_assert_cmpuint (a->marks->len, ==, 0);
  g_assert_cmpstr (b->text, ==, "How are you?");
  g_assert_cmpuint (b->marks->len, ==, 1);
  g_assert_cmpstr (mark (b, 0), ==, "__spd_0");
  g_assert_cmpuint (trailing->len, ==, 1);
  g_assert_cmpstr (g_ptr_array_index (trailing, 0), ==, "__spd_1");
}

/* Splitting inside an element keeps every segment well formed. */
static void
test_marks_keep_markup_balanced (void)
{
  g_autoptr (GPtrArray) trailing = NULL;
  g_autoptr (GPtrArray) segs = spiel_segment_ssml (
      "<speak><prosody rate=\"fast\">One <mark name='a'/>two</prosody> three</speak>",
      TRUE, &trailing);
  g_assert_cmpuint (segs->len, ==, 2);
  g_assert_cmpstr (((SpielSegment *) g_ptr_array_index (segs, 0))->text, ==,
                   "<speak><prosody rate=\"fast\">One </prosody></speak>");
  g_assert_cmpstr (((SpielSegment *) g_ptr_array_index (segs, 1))->text, ==,
                   "<speak><prosody rate=\"fast\">two</prosody> three</speak>");
  g_assert_cmpstr (mark (g_ptr_array_index (segs, 1), 0), ==, "a");
  g_assert_cmpuint (trailing->len, ==, 0);
}

/* Marks before any text, and consecutive marks, attach to the next text. */
static void
test_leading_and_adjacent_marks (void)
{
  g_autoptr (GPtrArray) trailing = NULL;
  g_autoptr (GPtrArray) segs = spiel_segment_ssml (
      "<speak><mark name=\"x\"/> <mark name=\"y\"/>Text<mark name=\"z\"/>  </speak>",
      FALSE, &trailing);
  g_assert_cmpuint (segs->len, ==, 1);
  SpielSegment *s = g_ptr_array_index (segs, 0);
  g_assert_cmpstr (s->text, ==, "Text");
  g_assert_cmpuint (s->marks->len, ==, 2);
  g_assert_cmpstr (mark (s, 0), ==, "x");
  g_assert_cmpstr (mark (s, 1), ==, "y");
  g_assert_cmpuint (trailing->len, ==, 1);
}

static void
test_plain_text_entities_and_sub (void)
{
  g_autofree char *t = spiel_ssml_to_text (
      "<speak>Tom &amp; Jerry &lt;3 &#233;t&#xE9; <sub alias=\"World Wide Web\">WWW</sub>.</speak>");
  g_assert_cmpstr (t, ==, "Tom & Jerry <3 été  World Wide Web .");
}

static void
test_cdata_and_comments (void)
{
  g_autofree char *t = spiel_ssml_to_text ("<speak><!-- x -->a <![CDATA[<b> & c]]></speak>");
  g_assert_cmpstr (t, ==, "a <b> & c");
}

static void
test_scales (void)
{
  g_assert_cmpfloat_with_epsilon (spiel_map_scale (0, 0.5, 3.0), 1.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_scale (-100, 0.5, 3.0), 0.5, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_scale (100, 0.5, 3.0), 3.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_scale (50, 0.5, 3.0), 2.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_scale (500, 0.5, 3.0), 3.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_volume (100), 1.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_volume (-100), 0.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (spiel_map_volume (0), 0.5, 1e-9);
}

static void
test_keys_and_spelling (void)
{
  g_autofree char *a = spiel_key_to_text ("shift_a");
  g_autofree char *b = spiel_key_to_text ("space");
  g_autofree char *c = spiel_key_to_text ("_");
  g_autofree char *d = spiel_spell_out ("ab c");
  g_assert_cmpstr (a, ==, "shift a");
  g_assert_cmpstr (b, ==, " ");
  g_assert_cmpstr (c, ==, "_");
  g_assert_cmpstr (d, ==, "a b c");
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/segment/speechd-marks-plain", test_speechd_marks_plain);
  g_test_add_func ("/segment/marks-keep-markup-balanced", test_marks_keep_markup_balanced);
  g_test_add_func ("/segment/leading-and-adjacent-marks", test_leading_and_adjacent_marks);
  g_test_add_func ("/segment/plain-text-entities-and-sub", test_plain_text_entities_and_sub);
  g_test_add_func ("/segment/cdata-and-comments", test_cdata_and_comments);
  g_test_add_func ("/params/scales", test_scales);
  g_test_add_func ("/params/keys-and-spelling", test_keys_and_spelling);
  return g_test_run ();
}
