/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Text helpers for the Spiel output module: splitting SSML at marks,
 * stripping SSML, parameter scaling.
 */
#include "segment.h"

#include <string.h>

void
spiel_segment_free (SpielSegment *seg)
{
  if (!seg)
    return;
  g_free (seg->text);
  g_ptr_array_unref (seg->marks);
  g_free (seg);
}

/* Decode the five predefined entities and numeric references. */
static void
append_unescaped (GString *out, const char *s, gsize len)
{
  const char *end = s + len;
  while (s < end)
    {
      if (*s != '&')
        {
          g_string_append_c (out, *s++);
          continue;
        }
      const char *semi = memchr (s, ';', end - s);
      if (!semi || semi - s > 10)
        {
          g_string_append_c (out, *s++);
          continue;
        }
      gsize n = semi - s - 1;
      const char *name = s + 1;
      gunichar c = 0;
      if (n == 3 && !strncmp (name, "amp", 3))
        c = '&';
      else if (n == 2 && !strncmp (name, "lt", 2))
        c = '<';
      else if (n == 2 && !strncmp (name, "gt", 2))
        c = '>';
      else if (n == 4 && !strncmp (name, "quot", 4))
        c = '"';
      else if (n == 4 && !strncmp (name, "apos", 4))
        c = '\'';
      else if (n > 1 && name[0] == '#')
        {
          g_autofree char *num = g_strndup (name + 1, n - 1);
          if (num[0] == 'x' || num[0] == 'X')
            c = (gunichar) g_ascii_strtoull (num + 1, NULL, 16);
          else
            c = (gunichar) g_ascii_strtoull (num, NULL, 10);
          if (!g_unichar_validate (c))
            c = 0;
        }
      if (c)
        {
          g_string_append_unichar (out, c);
          s = semi + 1;
        }
      else
        g_string_append_c (out, *s++);
    }
}

char *
spiel_ssml_escape (const char *text)
{
  return g_markup_escape_text (text, -1);
}

/* Name of a tag: "<say-as ...>" -> "say-as", "</s>" -> "s" */
static char *
tag_name (const char *tag, gsize len)
{
  const char *p = tag + 1;
  const char *end = tag + len;
  if (p < end && *p == '/')
    p++;
  const char *start = p;
  while (p < end && !g_ascii_isspace (*p) && *p != '/' && *p != '>')
    p++;
  /* drop a namespace prefix */
  const char *colon = memchr (start, ':', p - start);
  if (colon)
    start = colon + 1;
  return g_strndup (start, p - start);
}

/* Value of attribute `attr` in a tag, entities decoded. */
static char *
tag_attr (const char *tag, gsize len, const char *attr)
{
  g_autofree char *t = g_strndup (tag, len);
  gsize alen = strlen (attr);
  for (char *p = t; (p = strstr (p, attr)); p += alen)
    {
      if (p > t && !g_ascii_isspace (p[-1]))
        continue;
      char *q = p + alen;
      while (g_ascii_isspace (*q))
        q++;
      if (*q != '=')
        continue;
      q++;
      while (g_ascii_isspace (*q))
        q++;
      if (*q != '"' && *q != '\'')
        continue;
      char quote = *q++;
      char *e = strchr (q, quote);
      if (!e)
        return NULL;
      GString *v = g_string_new (NULL);
      append_unescaped (v, q, e - q);
      return g_string_free (v, FALSE);
    }
  return NULL;
}

typedef struct
{
  gboolean keep_markup;
  GPtrArray *segments;
  GPtrArray *pending_marks;
  GPtrArray *open;  /* raw start tags currently open (excluding <speak>) */
  GString *cur;
  gboolean has_text;
  int skip;  /* inside <sub alias> without markup: drop the content */
} Splitter;

static void
start_segment (Splitter *s)
{
  s->cur = g_string_new (NULL);
  s->has_text = FALSE;
  if (s->keep_markup)
    for (guint i = 0; i < s->open->len; i++)
      g_string_append (s->cur, g_ptr_array_index (s->open, i));
}

static void
finish_segment (Splitter *s)
{
  if (s->keep_markup)
    for (guint i = s->open->len; i > 0; i--)
      {
        const char *raw = g_ptr_array_index (s->open, i - 1);
        g_autofree char *name = tag_name (raw, strlen (raw));
        g_string_append_printf (s->cur, "</%s>", name);
      }

  if (s->has_text)
    {
      SpielSegment *seg = g_new0 (SpielSegment, 1);
      if (s->keep_markup)
        seg->text = g_strdup_printf ("<speak>%s</speak>", s->cur->str);
      else
        seg->text = g_strdup (g_strstrip (s->cur->str));
      seg->marks = g_steal_pointer (&s->pending_marks);
      s->pending_marks = g_ptr_array_new_with_free_func (g_free);
      g_ptr_array_add (s->segments, seg);
    }
  g_string_free (s->cur, TRUE);
  s->cur = NULL;
}

static void
splitter_text (Splitter *s, const char *text, gsize len)
{
  if (s->skip > 0)
    return;
  for (gsize i = 0; i < len; i++)
    if (!g_ascii_isspace (text[i]))
      {
        s->has_text = TRUE;
        break;
      }
  if (s->keep_markup)
    g_string_append_len (s->cur, text, len);
  else
    append_unescaped (s->cur, text, len);
}

GPtrArray *
spiel_segment_ssml (const char *ssml,
                    gboolean keep_markup,
                    GPtrArray **trailing_marks)
{
  Splitter s = { 0 };
  s.keep_markup = keep_markup;
  s.segments = g_ptr_array_new_with_free_func ((GDestroyNotify) spiel_segment_free);
  s.pending_marks = g_ptr_array_new_with_free_func (g_free);
  s.open = g_ptr_array_new_with_free_func (g_free);
  start_segment (&s);

  const char *p = ssml;
  while (*p)
    {
      if (*p != '<')
        {
          const char *lt = strchr (p, '<');
          gsize len = lt ? (gsize) (lt - p) : strlen (p);
          splitter_text (&s, p, len);
          p += len;
          continue;
        }

      /* comments, CDATA, processing instructions, doctype */
      if (g_str_has_prefix (p, "<!--"))
        {
          const char *e = strstr (p, "-->");
          p = e ? e + 3 : p + strlen (p);
          continue;
        }
      if (g_str_has_prefix (p, "<![CDATA["))
        {
          const char *e = strstr (p, "]]>");
          const char *body = p + 9;
          gsize len = e ? (gsize) (e - body) : strlen (body);
          if (keep_markup)
            {
              g_autofree char *esc = g_markup_escape_text (body, len);
              splitter_text (&s, esc, strlen (esc));
            }
          else
            {
              /* already literal: bypass entity decoding */
              g_string_append_len (s.cur, body, len);
              for (gsize i = 0; i < len; i++)
                if (!g_ascii_isspace (body[i]))
                  s.has_text = TRUE;
            }
          p = e ? e + 3 : body + len;
          continue;
        }
      if (p[1] == '?' || p[1] == '!')
        {
          const char *e = strchr (p, '>');
          p = e ? e + 1 : p + strlen (p);
          continue;
        }

      /* find the end of the tag, honouring quoted attribute values */
      const char *q = p + 1;
      char quote = 0;
      for (; *q; q++)
        {
          if (quote)
            {
              if (*q == quote)
                quote = 0;
            }
          else if (*q == '"' || *q == '\'')
            quote = *q;
          else if (*q == '>')
            break;
        }
      if (!*q)
        {
          /* unterminated: treat the rest as text */
          splitter_text (&s, p, strlen (p));
          break;
        }
      gsize len = q - p + 1;
      g_autofree char *name = tag_name (p, len);
      gboolean closing = p[1] == '/';
      gboolean empty = q[-1] == '/';

      if (g_str_equal (name, "speak"))
        ; /* we add our own root */
      else if (g_str_equal (name, "mark"))
        {
          char *mark = tag_attr (p, len, "name");
          if (mark)
            {
              finish_segment (&s);
              g_ptr_array_add (s.pending_marks, mark);
              start_segment (&s);
            }
        }
      else if (closing)
        {
          /* pop the matching start tag (tolerate mismatches) */
          for (guint i = s.open->len; i > 0; i--)
            {
              const char *raw = g_ptr_array_index (s.open, i - 1);
              g_autofree char *open_name = tag_name (raw, strlen (raw));
              if (g_str_equal (open_name, name))
                {
                  g_ptr_array_set_size (s.open, i - 1);
                  break;
                }
            }
          if (keep_markup)
            g_string_append_len (s.cur, p, len);
          else if (g_str_equal (name, "s") || g_str_equal (name, "p"))
            g_string_append_c (s.cur, ' ');
          else if (g_str_equal (name, "sub") && s.skip > 0)
            s.skip--;
        }
      else
        {
          if (keep_markup)
            g_string_append_len (s.cur, p, len);
          else if (g_str_equal (name, "sub"))
            {
              /* <sub alias="x">y</sub>: without markup say the alias */
              g_autofree char *alias = tag_attr (p, len, "alias");
              if (alias)
                {
                  g_string_append_c (s.cur, ' ');
                  splitter_text (&s, alias, strlen (alias));
                  g_string_append_c (s.cur, ' ');
                  if (!empty)
                    s.skip++;
                }
            }
          if (!empty)
            g_ptr_array_add (s.open, g_strndup (p, len));
          if (!keep_markup && (g_str_equal (name, "break") ||
                               g_str_equal (name, "s") ||
                               g_str_equal (name, "p")))
            g_string_append_c (s.cur, ' ');
        }
      p = q + 1;
    }

  finish_segment (&s);

  if (trailing_marks)
    *trailing_marks = g_steal_pointer (&s.pending_marks);
  else
    g_ptr_array_unref (s.pending_marks);
  g_ptr_array_unref (s.open);
  return s.segments;
}

char *
spiel_ssml_to_text (const char *ssml)
{
  g_autoptr (GPtrArray) segs = spiel_segment_ssml (ssml, FALSE, NULL);
  GString *out = g_string_new (NULL);
  for (guint i = 0; i < segs->len; i++)
    {
      SpielSegment *seg = g_ptr_array_index (segs, i);
      if (out->len)
        g_string_append_c (out, ' ');
      g_string_append (out, seg->text);
    }
  return g_string_free (out, FALSE);
}

char *
spiel_spell_out (const char *text)
{
  GString *out = g_string_new (NULL);
  for (const char *p = text; *p; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);
      if (g_unichar_isspace (c))
        continue;
      if (out->len)
        g_string_append_c (out, ' ');
      g_string_append_unichar (out, c);
    }
  return g_string_free (out, FALSE);
}

double
spiel_map_scale (int value, double min, double max)
{
  value = CLAMP (value, -100, 100);
  if (value < 0)
    return 1.0 + (1.0 - min) * value / 100.0;
  return 1.0 + (max - 1.0) * value / 100.0;
}

double
spiel_map_volume (int value)
{
  value = CLAMP (value, -100, 100);
  return (value + 100) / 200.0;
}

char *
spiel_key_to_text (const char *key)
{
  if (g_str_equal (key, "space"))
    return g_strdup (" ");
  if (g_str_equal (key, "underscore"))
    return g_strdup ("_");
  if (g_str_equal (key, "double-quote"))
    return g_strdup ("\"");
  /* "shift_a" -> "shift a", "kp-enter" -> "kp enter" */
  char *t = g_strdup (key);
  if (g_utf8_strlen (t, -1) > 1)
    g_strdelimit (t, "_-", ' ');
  return t;
}
