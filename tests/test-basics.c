/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012-2024 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 2.1
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 2.1 of the license, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>
#include <glib.h>
#include <locale.h>

#include "appstream.h"
#include "as-component-private.h"
#include "as-component-box-private.h"
#include "as-system-info-private.h"
#include "as-utils-private.h"
#include "as-locale-private.h"
#include "as-gcve.h"

#include "as-test-utils.h"

static gchar *datadir = NULL;

/**
 * test_strstripnl:
 *
 * Test our version of strstrip.
 */
static void
test_strstripnl (void)
{
	gchar *tmp;

	tmp = g_strdup ("     MyString      ");
	as_strstripnl (tmp);
	g_assert_cmpstr (tmp, ==, "MyString");
	g_free (tmp);

	tmp = g_strdup ("\n \n    My\nString \n    \n \n");
	as_strstripnl (tmp);
	g_assert_cmpstr (tmp, ==, "My\nString");
	g_free (tmp);

	tmp = g_strdup ("My\nString");
	as_strstripnl (tmp);
	g_assert_cmpstr (tmp, ==, "My\nString");
	g_free (tmp);

	tmp = g_strdup ("");
	as_strstripnl (tmp);
	g_assert_cmpstr (tmp, ==, "");
	g_free (tmp);
}

/**
 * test_random:
 */
static void
test_random (void)
{
	g_autofree gchar *str1 = NULL;
	g_autofree gchar *str2 = NULL;

	str1 = as_random_alnum_string (24);
	g_assert_cmpint (strlen (str1), ==, 24);

	str2 = as_random_alnum_string (24);
	g_assert_cmpint (strlen (str2), ==, 24);

	g_assert_cmpstr (str1, !=, str2);
}

/**
 * test_safe_assign:
 *
 * Test safe variable assignment macros.
 */
static void
test_safe_assign (void)
{
	gchar *tmp;
	g_autofree gchar *member1 = g_strdup ("Test A");
	g_autofree gchar *value1 = g_strdup ("New Value");
	g_autoptr(GPtrArray) member2 = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GPtrArray) value2 = g_ptr_array_new_with_free_func (g_free);

	/* assigning a variable to itself should be safe */
	tmp = member1;
	as_assign_string_safe (member1, member1);
	g_assert_cmpstr (member1, ==, "Test A");
	g_assert_true (tmp == member1);

	/* assign new literal */
	tmp = member1;
	as_assign_string_safe (member1, "Literal");
	g_assert_cmpstr (member1, ==, (const gchar *) "Literal");

	/* assign new value */
	tmp = member1;
	as_assign_string_safe (member1, value1);
	g_assert_cmpstr (member1, ==, "New Value");
	g_assert_true (member1 != value1);
	g_assert_cmpstr (value1, ==, "New Value");

	/* test PtrArray assignments */
	g_ptr_array_add (member2, g_strdup ("Item1"));
	as_assign_ptr_array_safe (member2, member2);
	g_assert_cmpstr (g_ptr_array_index (member2, 0), ==, "Item1");

	g_ptr_array_add (value2, g_strdup ("Very new item"));
	as_assign_ptr_array_safe (member2, value2);
	g_assert_cmpstr (g_ptr_array_index (member2, 0), ==, "Very new item");
}

/**
 * test_verify_int_str:
 */
static void
test_verify_int_str (void)
{
	g_assert_false (as_str_verify_integer ("", G_MININT64, G_MAXINT64));
	g_assert_true (as_str_verify_integer ("64", G_MININT64, G_MAXINT64));
	g_assert_false (as_str_verify_integer ("128Kb", G_MININT64, G_MAXINT64));
	g_assert_false (as_str_verify_integer ("Hello42", G_MININT64, G_MAXINT64));
	g_assert_true (as_str_verify_integer ("-400", G_MININT64, G_MAXINT64));
	g_assert_false (as_str_verify_integer ("-400", 1, G_MAXINT64));
	g_assert_false (as_str_verify_integer ("4800", G_MININT64, 4000));
}

/**
 * test_path_segments:
 */
static void
test_path_segments (void)
{
	g_autofree gchar *tmp = NULL;

	g_assert_true (as_path_segment_verify ("debian-bookworm-main"));
	g_assert_true (as_path_segment_verify ("flathub"));
	g_assert_true (as_path_segment_verify ("ubuntu_noble+extra.1"));
	g_assert_true (as_path_segment_verify ("debian main"));
	g_assert_true (as_path_segment_verify ("image-1_752x423@1.png"));
	g_assert_true (as_path_segment_verify ("文泉驛正黑-regular.png"));
	g_assert_true (as_path_segment_verify ("Grüße_Größe.ttf"));

	g_assert_false (as_path_segment_verify (NULL));
	g_assert_false (as_path_segment_verify (""));
	g_assert_false (as_path_segment_verify ("."));
	g_assert_false (as_path_segment_verify (".."));
	g_assert_false (as_path_segment_verify (".hidden"));
	g_assert_false (as_path_segment_verify ("../../etc/cron.d"));
	g_assert_false (as_path_segment_verify ("/etc/cron.d"));
	g_assert_false (as_path_segment_verify ("debian/../../etc"));
	g_assert_false (as_path_segment_verify (" leading-space"));
	g_assert_false (as_path_segment_verify ("trailing-space "));
	g_assert_false (as_path_segment_verify ("tab\tseparated"));
	g_assert_false (as_path_segment_verify ("new\nline"));
	g_assert_false (as_path_segment_verify ("del\177char"));
	/* no non-breaking space or other exotic whitespace */
	g_assert_false (as_path_segment_verify ("non\302\240breaking"));
	/* no bidirectional text override */
	g_assert_false (as_path_segment_verify ("gnp.\342\200\256exe"));
	/* no invalid UTF-8 */
	g_assert_false (as_path_segment_verify ("inva\377lid"));

	g_assert_null (as_path_segment_sanitize (NULL));
	g_assert_null (as_path_segment_sanitize (""));

	tmp = as_path_segment_sanitize ("debian-bookworm-main");
	g_assert_cmpstr (tmp, ==, "debian-bookworm-main");
	g_free (g_steal_pointer (&tmp));

	tmp = as_path_segment_sanitize ("../../etc/cron.d");
	g_assert_cmpstr (tmp, ==, "_._.._etc_cron.d");
	g_assert_true (as_path_segment_verify (tmp));
	g_free (g_steal_pointer (&tmp));

	tmp = as_path_segment_sanitize ("my <origin>");
	g_assert_cmpstr (tmp, ==, "my__origin_");
	g_assert_true (as_path_segment_verify (tmp));
	g_free (g_steal_pointer (&tmp));

	/* printable Unicode is preserved, invalid UTF-8 is not */
	tmp = as_path_segment_sanitize ("Grüße/文泉驛\377");
	g_assert_cmpstr (tmp, ==, "Grüße_文泉驛_");
	g_assert_true (as_path_segment_verify (tmp));
	g_free (g_steal_pointer (&tmp));
}

/**
 * test_locale_conversion:
 */
static void
test_locale_conversion (void)
{
	g_autofree gchar *tmp = NULL;

	tmp = as_utils_posix_locale_to_bcp47 ("de_DE");
	g_assert_cmpstr (tmp, ==, "de-DE");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("uz_UZ@cyrillic");
	g_assert_cmpstr (tmp, ==, "uz-Cyrl-UZ");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("en_UK@euro");
	g_assert_cmpstr (tmp, ==, "en-UK");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("en");
	g_assert_cmpstr (tmp, ==, "en");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("ca@valencia");
	g_assert_cmpstr (tmp, ==, "ca-valencia");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("sr@latin");
	g_assert_cmpstr (tmp, ==, "sr-Latn");
	g_free (g_steal_pointer (&tmp));

	/* the script goes before the region, and the codeset is dropped in any spelling */
	tmp = as_utils_posix_locale_to_bcp47 ("sr_RS.utf8@latin");
	g_assert_cmpstr (tmp, ==, "sr-Latn-RS");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("de_DE.UTF-8");
	g_assert_cmpstr (tmp, ==, "de-DE");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("C.UTF-8");
	g_assert_cmpstr (tmp, ==, "C");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("en@shaw");
	g_assert_cmpstr (tmp, ==, "en-Shaw");
	g_free (g_steal_pointer (&tmp));

	/* BCP47 tags are brought into their canonical form */
	tmp = as_utils_posix_locale_to_bcp47 ("zh-hans-cn");
	g_assert_cmpstr (tmp, ==, "zh-Hans-CN");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("es-419");
	g_assert_cmpstr (tmp, ==, "es-419");
	g_free (g_steal_pointer (&tmp));

	tmp = as_utils_posix_locale_to_bcp47 ("x-test");
	g_assert_cmpstr (tmp, ==, "x-test");
	g_free (g_steal_pointer (&tmp));

	/* the magic value to read all locales is passed through */
	tmp = as_utils_posix_locale_to_bcp47 ("ALL");
	g_assert_cmpstr (tmp, ==, "ALL");
	g_free (g_steal_pointer (&tmp));

	g_assert_true (as_locale_is_posix ("de_DE"));
	g_assert_true (as_locale_is_posix ("en"));
	g_assert_true (as_locale_is_posix ("ast"));
	g_assert_true (as_locale_is_posix ("ca@valencia"));
	g_assert_true (as_locale_is_posix ("sr_RS.UTF-8@latin"));
	g_assert_true (as_locale_is_posix ("sr@ijekavianlatin"));
	g_assert_true (as_locale_is_posix ("de_DE.ISO-8859-15@euro"));
	g_assert_true (as_locale_is_posix ("zh_Hans"));
	g_assert_true (as_locale_is_posix ("zh_Hans_CN"));
	g_assert_true (as_locale_is_posix ("es_419"));
	g_assert_true (as_locale_is_posix ("C"));
	g_assert_true (as_locale_is_posix ("C.UTF-8"));
	g_assert_true (as_locale_is_posix ("POSIX"));
	g_assert_false (as_locale_is_posix (NULL));
	g_assert_false (as_locale_is_posix (""));
	g_assert_false (as_locale_is_posix ("de-DE"));
	g_assert_false (as_locale_is_posix ("x-test"));
	g_assert_false (as_locale_is_posix ("d"));
	g_assert_false (as_locale_is_posix ("deutsch"));
	g_assert_false (as_locale_is_posix ("de_"));
	g_assert_false (as_locale_is_posix ("de_D"));
	g_assert_false (as_locale_is_posix ("de_DE_DE"));
	g_assert_false (as_locale_is_posix ("de_DE."));
	g_assert_false (as_locale_is_posix ("de@"));
	g_assert_false (as_locale_is_posix ("de@latin.UTF-8"));
	g_assert_false (as_locale_is_posix ("C_DE"));
	g_assert_false (as_locale_is_posix ("LC_MESSAGES"));
	g_assert_false (as_locale_is_posix ("de DE"));
	g_assert_false (as_locale_is_posix ("de/DE"));
	g_assert_false (as_locale_is_posix ("\x82x"));
	g_assert_false (as_locale_is_posix ("de_\x82"));
	g_assert_false (as_locale_is_posix ("@\x82_DE"));
	g_assert_false (as_locale_is_posix ("d\xc3\xa9"));
	g_assert_false (as_locale_is_posix (
	    "de@aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));

	g_assert_true (as_locale_is_bcp47 ("en"));
	g_assert_true (as_locale_is_bcp47 ("de-DE"));
	g_assert_true (as_locale_is_bcp47 ("zh-Hant-TW"));
	g_assert_true (as_locale_is_bcp47 ("es-419"));
	g_assert_true (as_locale_is_bcp47 ("ca-ES-valencia"));
	g_assert_true (as_locale_is_bcp47 ("x-test"));
	g_assert_true (as_locale_is_bcp47 ("i-klingon"));
	g_assert_false (as_locale_is_bcp47 (NULL));
	g_assert_false (as_locale_is_bcp47 (""));
	g_assert_false (as_locale_is_bcp47 ("de_DE"));
	g_assert_false (as_locale_is_bcp47 ("ca@valencia"));
	g_assert_false (as_locale_is_bcp47 ("C"));
	g_assert_false (as_locale_is_bcp47 ("x"));
	g_assert_false (as_locale_is_bcp47 ("abcd"));
	g_assert_false (as_locale_is_bcp47 ("de-"));
	g_assert_false (as_locale_is_bcp47 ("de--DE"));
	g_assert_false (as_locale_is_bcp47 ("de-abcdefghi"));
	g_assert_false (as_locale_is_bcp47 ("de-DE.UTF-8"));
	g_assert_false (as_locale_is_bcp47 ("\x82x"));
	g_assert_false (as_locale_is_bcp47 ("de-\x82"));
}

/**
 * test_categories:
 *
 * Test #AsCategory properties.
 */
static void
test_categories (void)
{
	g_autoptr(GPtrArray) default_cats = NULL;
	default_cats = as_get_default_categories (TRUE);
	g_assert_cmpint (default_cats->len, ==, 10);
}

/**
 * test_simplemarkup:
 *
 * Test as_description_markup_convert_simple()
 */
static void
test_simplemarkup (void)
{
	g_autofree gchar *str = NULL;
	g_autoptr(GError) error = NULL;

	str = as_markup_convert ("<p>Test!</p><p>Blah.</p><ul><li>A</li><li>B</li></ul><p>End.</p>",
				 AS_MARKUP_KIND_TEXT,
				 &error);
	g_assert_no_error (error);
	g_assert_true (g_strcmp0 (str, "Test!\n\nBlah.\n • A\n • B\n\nEnd.") == 0);
	g_free (str);

	str = as_markup_convert ("<p>Paragraph using all allowed markup, "
				 "like an <em>emphasis</em> or <code>some code</code>.</p>"
				 "<p>Second paragraph.</p>"
				 "<ul>"
				 "<li>List item, <em>emphasized</em></li>"
				 "<li>Item with <code>a bit of code</code></li>"
				 "</ul>"
				 "<p>Last paragraph.</p>",
				 AS_MARKUP_KIND_TEXT,
				 &error);
	g_assert_no_error (error);
	g_assert_true (
	    g_strcmp0 (str,
		       "Paragraph using all allowed markup, like an emphasis or some code.\n\n"
		       "Second paragraph.\n"
		       " • List item, emphasized\n"
		       " • Item with a bit of code\n\n"
		       "Last paragraph.") == 0);
	g_free (str);

	/* unlike the plain-text conversion, Markdown retains the inline markup */
	str = as_markup_convert (
	    "<p>Paragraph using all allowed markup, "
	    "like an <em>emphasis</em> or <code>some code</code>.</p>"
	    "<p>An asterisk * on its own needs no escaping, a 2*3 one does.</p>"
	    "<ul>"
	    "<li>List item, <em>emphasized</em></li>"
	    "<li>Item with <code>a bit of code</code></li>"
	    "</ul>"
	    "<p>Last paragraph.</p>",
	    AS_MARKUP_KIND_MARKDOWN,
	    &error);
	g_assert_no_error (error);
	g_assert_true (g_strcmp0 (str,
				  "Paragraph using all allowed markup, like an *emphasis* or "
				  "`some code`.\n\n"
				  "An asterisk * on its own needs no escaping, a 2\\*3 one does.\n"
				  " * List item, *emphasized*\n"
				  " * Item with `a bit of code`\n\n"
				  "Last paragraph.") == 0);
	g_free (str);

	/* A hash that could be read back as an ATX heading has to be escaped no
	 * matter where the line it sits on ends up being broken - the description
	 * markup we are given already carries line breaks of its own. */
	str = as_markup_convert ("<p>A paragraph that we broke up ourselves, so the hash #\n"
				 "ends up at the start of a line.</p>",
				 AS_MARKUP_KIND_MARKDOWN,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str,
			 ==,
			 "A paragraph that we broke up ourselves, so the hash \\# ends up at the "
			 "start of a line.");
	g_free (str);

	/* section headings are rendered as a bare line in text, and as an ATX
	 * heading in Markdown */
	str = as_markup_convert ("<p>Intro paragraph.</p>"
				 "<heading>Advanced features</heading>"
				 "<p>Some text about them.</p>"
				 "<ul><li>Item A</li><li>Item B</li></ul>"
				 "<heading>Heading with <em>flattened</em> markup</heading>"
				 "<p>Last paragraph.</p>",
				 AS_MARKUP_KIND_TEXT,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str,
			 ==,
			 "Intro paragraph.\n\n"
			 "Advanced features\n\n"
			 "Some text about them.\n"
			 " • Item A\n"
			 " • Item B\n\n"
			 "Heading with flattened markup\n\n"
			 "Last paragraph.");
	g_free (str);

	str = as_markup_convert ("<p>Intro paragraph.</p>"
				 "<heading>Advanced features</heading>"
				 "<p>Some text about them.</p>"
				 "<ul><li>Item A</li><li>Item B</li></ul>"
				 "<heading>Heading with <em>flattened</em> markup</heading>"
				 "<p>Last paragraph.</p>",
				 AS_MARKUP_KIND_MARKDOWN,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str,
			 ==,
			 "Intro paragraph.\n\n"
			 "### Advanced features\n\n"
			 "Some text about them.\n"
			 " * Item A\n"
			 " * Item B\n\n"
			 "### Heading with flattened markup\n\n"
			 "Last paragraph.");
	g_free (str);

	/* a list item that holds nothing but whitespace has no words to wrap, so it
	 * is rendered as a bare marker - we must not read past the empty result of
	 * as_markup_strsplit_words() when that happens */
	str = as_markup_convert ("<p>Intro.</p>"
				 "<ul><li>alpha</li><li> </li><li>gamma</li></ul>",
				 AS_MARKUP_KIND_TEXT,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, "Intro.\n • alpha\n •\n • gamma");
	g_free (str);

	str = as_markup_convert ("<p>Intro.</p>"
				 "<ul><li>alpha</li><li> </li><li>gamma</li></ul>",
				 AS_MARKUP_KIND_MARKDOWN,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, "Intro.\n * alpha\n *\n * gamma");
	g_free (str);

	/* an empty item must not throw off the numbering of an ordered list either */
	str = as_markup_convert ("<ol><li> </li><li>second</li></ol>", AS_MARKUP_KIND_TEXT, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, " 1.\n 2. second");
	g_free (str);

	/* A block element that holds nothing but whitespace carries no information,
	 * so it is dropped rather than written out empty. The <b> makes this markup
	 * take the sanitizing path instead of being passed through verbatim. */
	str = as_markup_convert ("<p>  </p>"
				 "<heading>\n</heading>"
				 "<ul><li> </li><li>Item</li></ul>"
				 "<p>Text <b>bold</b></p>",
				 AS_MARKUP_KIND_XML,
				 &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, "<ul>  <li>Item</li></ul><p>Text bold</p>");
	g_free (str);

	/* &nbsp; is an HTML entity, not an XML one: we have no declaration for it, so
	 * markup using it can not be parsed and must not be passed through as valid.
	 * A character reference is the way to write a non-breaking space. */
	str = as_markup_convert ("<p>a&nbsp;b</p>", AS_MARKUP_KIND_XML, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, "&lt;p&gt;a&amp;nbsp;b&lt;/p&gt;");
	g_free (str);

	str = as_markup_convert ("<p>a&#160;b</p>", AS_MARKUP_KIND_XML, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (str, ==, "<p>a&#160;b</p>");
}

/**
 * _get_dummy_strv:
 */
static gchar **
_get_dummy_strv (const gchar *value)
{
	gchar **strv;

	strv = g_new0 (gchar *, 1 + 2);
	strv[0] = g_strdup (value);
	strv[1] = NULL;

	return strv;
}

/**
 * test_component:
 *
 * Test basic properties of an #AsComponent.
 */
static void
test_component (void)
{
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsMetadata) metad = NULL;
	g_autofree gchar *str = NULL;
	g_autofree gchar *str2 = NULL;
	g_auto(GStrv) strv = NULL;

	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);

	as_component_set_id (cpt, "org.example.test.desktop");
	as_component_set_name (cpt, "Test", NULL);
	as_component_set_summary (cpt, "It does things", NULL);

	strv = _get_dummy_strv ("fedex");
	as_component_set_pkgnames (cpt, strv);

	metad = as_metadata_new ();
	as_metadata_add_component (metad, cpt);
	str = as_metadata_component_to_metainfo (metad, AS_FORMAT_KIND_XML, NULL);
	str2 = as_metadata_components_to_catalog (metad, AS_FORMAT_KIND_XML, NULL);
	g_debug ("%s", str2);

	g_assert_cmpstr (str,
			 ==,
			 "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			 "<component type=\"desktop-application\">\n"
			 "  <id>org.example.test.desktop</id>\n"
			 "  <name>Test</name>\n"
			 "  <summary>It does things</summary>\n"
			 "  <pkgname>fedex</pkgname>\n"
			 "</component>\n");
	g_assert_cmpstr (str2,
			 ==,
			 "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			 "<components version=\"1.2\">\n"
			 "  <component type=\"desktop-application\">\n"
			 "    <id>org.example.test.desktop</id>\n"
			 "    <name>Test</name>\n"
			 "    <summary>It does things</summary>\n"
			 "    <pkgname>fedex</pkgname>\n"
			 "  </component>\n"
			 "</components>\n");
}

/**
 * test_component_box:
 *
 * Test container for components.
 */
static void
test_component_box (void)
{
	g_autoptr(GError) error = NULL;
	gboolean ret;
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;

	cbox = as_component_box_new (AS_COMPONENT_BOX_FLAG_NONE);
	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.example.AComponent");

	/* try to add new component */
	ret = as_component_box_add (cbox, cpt, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);

	/* try adding the same component again */
	ret = as_component_box_add (cbox, cpt, &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
	g_assert_false (ret);
	g_clear_error (&error);
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);

	/* test box that can hold duplicates */
	g_clear_pointer (&cbox, g_object_unref);
	cbox = as_component_box_new (AS_COMPONENT_BOX_FLAG_NO_CHECKS);

	ret = as_component_box_add (cbox, cpt, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);

	ret = as_component_box_add (cbox, cpt, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (as_component_box_len (cbox), ==, 2);

	ret = as_component_box_add (cbox, cpt, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (as_component_box_len (cbox), ==, 3);

	/* verify */
	for (guint i = 0; i < as_component_box_len (cbox); i++) {
		AsComponent *c = as_component_box_index (cbox, i);
		g_assert_cmpstr (as_component_get_id (c), ==, "org.example.AComponent");
	}

	/* remove at index */
	g_assert_cmpint (as_component_box_len (cbox), ==, 3);
	as_component_box_remove_at (cbox, 1);
	g_assert_cmpint (as_component_box_len (cbox), ==, 2);
}

/**
 * test_translation_fallback:
 *
 * Test that the AS_VALUE_FLAGS_NO_TRANSLATION_FALLBACK flag works.
 */
static void
test_translation_fallback (void)
{
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsContext) ctx = NULL;
	AsValueFlags flags;

	cpt = as_component_new ();
	ctx = as_context_new ();
	as_component_set_context (cpt, ctx);
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.example.ATargetComponent");
	as_component_set_description (cpt, "<p>It's broken!</p>", "C");
	flags = as_context_get_value_flags (ctx);

	/* there is no de translation */
	as_context_set_locale (ctx, "de");
	g_assert_nonnull (as_component_get_description (cpt));

	/* if the flag is set, we don't fall back to C */
	as_flags_add (flags, AS_VALUE_FLAG_NO_TRANSLATION_FALLBACK);
	as_context_set_value_flags (ctx, flags);
	g_assert_null (as_component_get_description (cpt));

	/* ...but after removing it, again we do */
	as_flags_remove (flags, AS_VALUE_FLAG_NO_TRANSLATION_FALLBACK);
	as_context_set_value_flags (ctx, flags);
	g_assert_nonnull (as_component_get_description (cpt));
}

/**
 * test_locale_compat:
 */
static void
test_locale_compat (void)
{
	g_assert_true (as_utils_locale_is_compatible ("de_DE", "de_DE"));
	g_assert_false (as_utils_locale_is_compatible ("de_DE", "en"));
	g_assert_true (as_utils_locale_is_compatible ("de_DE", "de"));
	g_assert_true (as_utils_locale_is_compatible ("ca_ES@valencia", "ca"));
	g_assert_true (as_utils_locale_is_compatible ("ca@valencia", "ca"));
	g_assert_false (as_utils_locale_is_compatible ("ca@valencia", "de"));
	g_assert_false (as_utils_locale_is_compatible ("de_CH", "de_DE"));
	g_assert_true (as_utils_locale_is_compatible ("de", "de_CH"));
	g_assert_true (as_utils_locale_is_compatible ("C", "C"));
	g_assert_true (as_utils_locale_is_compatible ("de-DE", "de"));
	g_assert_true (as_utils_locale_is_compatible ("sr", "sr@latin"));
	g_assert_false (as_utils_locale_is_compatible ("de", "deu"));
	g_assert_false (as_utils_locale_is_compatible ("de_D", "de_DE"));

	/* POSIX and BCP47 spellings of the same locale */
	g_assert_true (as_utils_locale_is_compatible ("pt_BR", "pt-BR"));
	g_assert_true (as_utils_locale_is_compatible ("de_DE.utf8", "de-DE"));
	g_assert_true (as_utils_locale_is_compatible ("sr_RS@latin", "sr-Latn-RS"));
	g_assert_true (as_utils_locale_is_compatible ("ca_ES@valencia", "ca-valencia"));
	g_assert_true (as_utils_locale_is_compatible ("zh-hans", "zh-Hans"));

	/* scripts, whether spelled out or implied by the region */
	g_assert_true (as_utils_locale_is_compatible ("zh_CN", "zh-Hans"));
	g_assert_true (as_utils_locale_is_compatible ("zh_CN", "zh-Hans-CN"));
	g_assert_true (as_utils_locale_is_compatible ("zh_TW", "zh-Hant"));
	g_assert_true (as_utils_locale_is_compatible ("zh-Hant", "zh_HK"));
	g_assert_false (as_utils_locale_is_compatible ("zh_CN", "zh-Hant"));
	g_assert_false (as_utils_locale_is_compatible ("zh_TW", "zh-Hans"));
	g_assert_true (as_utils_locale_is_compatible ("sr_RS@latin", "sr-Latn"));
	g_assert_false (as_utils_locale_is_compatible ("sr_RS@latin", "sr-Cyrl"));
	g_assert_false (as_utils_locale_is_compatible ("sr_RS", "sr-Latn"));
	g_assert_true (as_utils_locale_is_compatible ("uz_UZ", "uz-Latn"));

	/* like gettext, we still fall back to just the language, even if it is usually
	 * written in a different script */
	g_assert_true (as_utils_locale_is_compatible ("sr_RS@latin", "sr"));
}

/**
 * test_spdx:
 *
 * Test SPDX license description parsing.
 */
static void
test_spdx (void)
{
	gchar **tok;
	gchar *tmp;

	/* simple */
	tok = as_spdx_license_tokenize ("LGPL-2.0+");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@LGPL-2.0+");
	g_strfreev (tok);
	g_free (tmp);

	/* empty */
	tok = as_spdx_license_tokenize ("");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "");
	g_strfreev (tok);
	g_free (tmp);

	/* invalid */
	tok = as_spdx_license_tokenize (NULL);
	g_assert_true (tok == NULL);

	/* random */
	tok = as_spdx_license_tokenize ("Public Domain");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "Public Domain");
	g_strfreev (tok);
	g_free (tmp);

	/* multiple licences */
	tok = as_spdx_license_tokenize ("LGPL-2.0+ AND GPL-2.0 AND LGPL-3.0");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@LGPL-2.0+  &  @GPL-2.0  &  @LGPL-3.0");
	g_strfreev (tok);
	g_free (tmp);

	/* multiple licences, using the new style */
	tok = as_spdx_license_tokenize ("LGPL-2.0-or-later AND GPL-2.0-only");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@LGPL-2.0+  &  @GPL-2.0");
	g_strfreev (tok);
	g_free (tmp);

	/* multiple licences, deprectated 'and' & 'or' */
	tok = as_spdx_license_tokenize ("LGPL-2.0+ and GPL-2.0 or LGPL-3.0");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@LGPL-2.0+  &  @GPL-2.0  |  @LGPL-3.0");
	g_strfreev (tok);
	g_free (tmp);

	/* brackets */
	tok = as_spdx_license_tokenize ("LGPL-2.0+ and (GPL-2.0 or GPL-2.0+) and MIT");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@LGPL-2.0+  &  (  @GPL-2.0  |  @GPL-2.0+  )  &  @MIT");
	g_strfreev (tok);
	g_free (tmp);

	/* detokenisation */
	tok = as_spdx_license_tokenize ("LGPLv2+ and (QPL or GPLv2) and MIT");
	tmp = as_spdx_license_detokenize (tok);
	g_assert_cmpstr (tmp, ==, "LGPLv2+ AND (QPL OR GPLv2) AND MIT");
	g_strfreev (tok);
	g_free (tmp);

	/* "+" operator */
	tok = as_spdx_license_tokenize ("CC-BY-SA-3.0+ AND Zlib");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@CC-BY-SA-3.0  +  &  @Zlib");
	g_free (tmp);
	tmp = as_spdx_license_detokenize (tok);
	g_assert_cmpstr (tmp, ==, "CC-BY-SA-3.0+ AND Zlib");
	g_strfreev (tok);
	g_free (tmp);

	/* detokenisation literals */
	tok = as_spdx_license_tokenize ("Public Domain");
	tmp = as_spdx_license_detokenize (tok);
	g_assert_cmpstr (tmp, ==, "Public Domain");
	g_strfreev (tok);
	g_free (tmp);

	/* invalid tokens */
	tmp = as_spdx_license_detokenize (NULL);
	g_assert_true (tmp == NULL);

	/* leading brackets */
	tok = as_spdx_license_tokenize ("(MPLv1.1 or LGPLv3+) and LGPLv3");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "(  MPLv1.1  |  LGPLv3+  )  &  LGPLv3");
	g_strfreev (tok);
	g_free (tmp);

	/* trailing brackets */
	tok = as_spdx_license_tokenize ("MPLv1.1 and (LGPLv3 or GPLv3)");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "MPLv1.1  &  (  LGPLv3  |  GPLv3  )");
	g_strfreev (tok);
	g_free (tmp);

	/* deprecated names */
	tok = as_spdx_license_tokenize ("CC0 and (CC0 or CC0)");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@CC0-1.0  &  (  @CC0-1.0  |  @CC0-1.0  )");
	g_strfreev (tok);
	g_free (tmp);

	/* WITH operator */
	tok = as_spdx_license_tokenize ("GPL-3.0-or-later WITH GCC-exception-3.1");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@GPL-3.0+  ^  @GCC-exception-3.1");
	g_strfreev (tok);
	g_free (tmp);

	tok = as_spdx_license_tokenize ("OFL-1.1 OR (GPL-3.0-or-later WITH Font-exception-2.0)");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@OFL-1.1  |  (  @GPL-3.0+  ^  @Font-exception-2.0  )");
	g_strfreev (tok);
	g_free (tmp);

	/* all v3 IDs in an expression are converted, not just the first one */
	tok = as_spdx_license_tokenize (
	    "GPL-2.0-only OR GPL-3.0-only OR (LGPL-2.1-or-later AND GFDL-1.3-or-later)");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@GPL-2.0  |  @GPL-3.0  |  (  @LGPL-2.1+  &  @GFDL-1.3  +  )");
	g_strfreev (tok);
	g_free (tmp);

	/* v3 IDs without a previous notation are kept */
	tok = as_spdx_license_tokenize (
	    "GFDL-1.3-no-invariants-only OR GFDL-1.2-invariants-or-later");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (tmp, ==, "@GFDL-1.3-no-invariants-only  |  @GFDL-1.2-invariants-or-later");
	g_strfreev (tok);
	g_free (tmp);

	/* custom licenses are never modified */
	tok = as_spdx_license_tokenize (
	    "LicenseRef-foo-only AND LicenseRef-free=https://example.com/gpl-or-later.html");
	tmp = g_strjoinv ("  ", tok);
	g_assert_cmpstr (
	    tmp,
	    ==,
	    "@LicenseRef-foo-only  &  @LicenseRef-free=https://example.com/gpl-or-later.html");
	g_strfreev (tok);
	g_free (tmp);

	/* SPDX strings */
	g_assert_true (as_is_spdx_license_expression ("CC0-1.0"));
	g_assert_true (as_is_spdx_license_expression ("CC0"));
	g_assert_true (as_is_spdx_license_expression ("LicenseRef-proprietary"));
	g_assert_true (as_is_spdx_license_expression ("CC0-1.0 and GFDL-1.3"));
	g_assert_true (as_is_spdx_license_expression ("CC0-1.0 AND GFDL-1.3"));
	g_assert_true (as_is_spdx_license_expression ("CC-BY-SA-3.0+"));
	g_assert_true (as_is_spdx_license_expression ("CC-BY-SA-3.0+ AND Zlib"));
	g_assert_true (as_is_spdx_license_expression ("GPL-3.0-or-later WITH GCC-exception-3.1"));
	g_assert_true (
	    as_is_spdx_license_expression ("GPL-3.0-or-later WITH Font-exception-2.0 AND OFL-1.1"));
	g_assert_true (as_is_spdx_license_expression ("NOASSERTION"));
	g_assert_false (as_is_spdx_license_expression ("CC0 dave"));
	g_assert_false (as_is_spdx_license_expression (""));
	g_assert_false (as_is_spdx_license_expression (NULL));

	/* importing non-SPDX formats */
	tmp = as_license_to_spdx_id ("CC0 and (Public Domain and GPLv3+ with exceptions)");
	g_assert_cmpstr (tmp, ==, "CC0-1.0 AND (LicenseRef-public-domain AND GPL-3.0+)");
	g_free (tmp);

	/* licenses suitable for metadata licensing */
	g_assert_true (as_license_is_metadata_license ("CC0"));
	g_assert_true (as_license_is_metadata_license ("CC0-1.0"));
	g_assert_true (as_license_is_metadata_license ("0BSD"));
	g_assert_true (as_license_is_metadata_license ("MIT AND FSFAP"));
	g_assert_false (as_license_is_metadata_license ("GPL-2.0 AND FSFAP"));
	g_assert_true (as_license_is_metadata_license ("GPL-2.0+ OR GFDL-1.3-only"));
	g_assert_false (as_license_is_metadata_license (NULL));
	g_assert_false (as_license_is_metadata_license (""));
	g_assert_false (as_license_is_metadata_license ("NONE"));
	g_assert_false (as_license_is_metadata_license ("MIT OR"));
	g_assert_false (as_license_is_metadata_license ("MIT CC0-1.0"));
	g_assert_false (as_license_is_metadata_license ("MIT OR unknown-license"));

	/* check license URL generation */
	tmp = as_get_license_url ("CC0");
	g_assert_cmpstr (tmp, ==, "https://spdx.org/licenses/CC0-1.0.html#page");
	g_free (tmp);

	tmp = as_get_license_url ("LGPL-2.0-or-later");
	g_assert_cmpstr (tmp, ==, "https://spdx.org/licenses/LGPL-2.0-or-later.html#page");
	g_free (tmp);

	tmp = as_get_license_url ("@GPL-2.0+");
	g_assert_cmpstr (tmp, ==, "https://choosealicense.com/licenses/gpl-2.0/");
	g_free (tmp);

	tmp = as_get_license_url ("LicenseRef-proprietary");
	g_assert_cmpstr (tmp, ==, NULL);
	g_free (tmp);

	tmp = as_get_license_url ("LicenseRef-proprietary=https://example.com/mylicense.txt");
	g_assert_cmpstr (tmp, ==, "https://example.com/mylicense.txt");
	g_free (tmp);

	/* licenses are free-as-in-freedom */
	g_assert_true (as_license_is_free_license ("CC0"));
	g_assert_true (as_license_is_free_license ("GPL-2.0 AND FSFAP"));
	g_assert_true (
	    as_license_is_free_license ("OFL-1.1 OR (GPL-3.0-or-later WITH Font-exception-2.0)"));
	g_assert_true (as_is_spdx_license_expression (
	    "OFL-1.1 OR (GPL-3.0-or-later WITH Font-exception-2.0)"));
	g_assert_false (as_license_is_free_license ("NOASSERTION"));
	g_assert_false (as_license_is_free_license (
	    "LicenseRef-proprietary=https://example.com/mylicense.txt"));
	g_assert_false (as_license_is_free_license (
	    "MIT AND LicenseRef-proprietary=https://example.com/lic.txt"));
	g_assert_false (as_license_is_free_license ("ADSL"));
	g_assert_false (as_license_is_free_license ("JSON AND GPL-3.0-or-later"));

	/* license names */
	tmp = as_get_license_name ("GPL-2.0+");
	g_assert_cmpstr (tmp, ==, "GNU General Public License v2.0 or later");
	g_free (tmp);

	tmp = as_get_license_name ("CERN-OHL-W-2.0");
	g_assert_cmpstr (tmp, ==, "CERN Open Hardware Licence Version 2 - Weakly Reciprocal");
	g_free (tmp);
}

/* Test free-license expressions. */
static void
test_spdx_free_license_expression (void)
{
	const struct {
		const gchar *expression;
		gboolean is_free;
	} cases[] = {
		{ "GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL",      TRUE  },
		{ "MIT OR LicenseRef-custom",					      TRUE  },
		{ "LicenseRef-custom OR MIT",					      TRUE  },
		{ "MIT AND LicenseRef-custom",					      FALSE },
		{ "LicenseRef-custom AND MIT",					      FALSE },
		{ "LicenseRef-custom",						      FALSE },
		{ "LicenseRef-proprietary=https://example.com/license OR MIT",	      TRUE  },
		{ "LicenseRef-free",						      TRUE  },
		{ "LicenseRef-free=https://example.com/licenses.html",		      TRUE  },
		{ "MIT AND LicenseRef-free=https://example.com/licenses.html",	      TRUE  },
		{ "JSON OR LicenseRef-free=https://example.com/licenses.html",	      TRUE  },
		{ "JSON AND LicenseRef-free=https://example.com/licenses.html",	      FALSE },
		{ "LicenseRef-freeware",					      FALSE },
		{ "LicenseRef-freeware=https://example.com/license",		      FALSE },
		{ "GFDL-1.3-no-invariants-only",				      FALSE },
		{ "GFDL-1.3-no-invariants-only OR MIT",				      TRUE  },
		{ "MIT OR GFDL-1.3-invariants-or-later",			      TRUE  },
		{ "JSON OR MIT",						      TRUE  },
		{ "MIT OR JSON",						      TRUE  },
		{ "JSON OR ADSL",						      FALSE },
		{ "MIT AND BSD-3-Clause",					      TRUE  },
		{ "MIT OR JSON AND JSON",					      TRUE  },
		{ "JSON AND JSON OR MIT",					      TRUE  },
		{ "JSON OR MIT AND JSON",					      FALSE },
		{ "JSON AND MIT OR JSON",					      FALSE },
		{ "MIT AND BSD-3-Clause OR JSON AND MIT",			      TRUE  },
		{ "(MIT OR JSON) AND JSON",					      FALSE },
		{ "JSON AND (JSON OR MIT)",					      FALSE },
		{ "MIT AND (JSON OR BSD-3-Clause)",				      TRUE  },
		{ "(JSON OR MIT) AND (BSD-3-Clause OR JSON)",			      TRUE  },
		{ "(MIT OR JSON) AND (JSON OR ADSL)",				      FALSE },
		{ "((MIT))",							      TRUE  },
		{ "((JSON))",							      FALSE },
		{ "MIT AND (JSON OR (ADSL OR GPL-2.0+))",			      TRUE  },
		{ "GPL-3.0-or-later WITH GCC-exception-3.1 OR LicenseRef-custom",     TRUE  },
		{ "LicenseRef-custom OR GPL-2.0+ WITH Classpath-exception-2.0",	      TRUE  },
		{ "JSON WITH GCC-exception-3.1 OR MIT",				      TRUE  },
		{ "JSON WITH GCC-exception-3.1 AND MIT",			      FALSE },
		{ NULL,								      FALSE },
		{ "",								      FALSE },
		{ " ",								      FALSE },
		{ "NONE",							      FALSE },
		{ "NOASSERTION",						      FALSE },
		{ "MIT OR NONE",						      FALSE },
		{ "MIT OR NOASSERTION",						      FALSE },
		{ "MIT OR unknown-license",					      FALSE },
		{ "unknown-license OR MIT",					      FALSE },
		{ "()",								      FALSE },
		{ "(MIT",							      FALSE },
		{ "MIT)",							      FALSE },
		{ ")MIT(",							      FALSE },
		{ "MIT OR ()",							      FALSE },
		{ "MIT OR (JSON",						      FALSE },
		{ "(MIT) BSD-3-Clause",						      FALSE },
		{ "(MIT)(BSD-3-Clause)",					      FALSE },
		{ "MIT (BSD-3-Clause)",						      FALSE },
		{ "MIT BSD-3-Clause",						      FALSE },
		{ "OR MIT",							      FALSE },
		{ "MIT OR",							      FALSE },
		{ "MIT OR AND JSON",						      FALSE },
		{ "MIT OR JSON AND",						      FALSE },
		{ "JSON AND (MIT OR)",						      FALSE },
		{ "+",								      FALSE },
		{ "+ MIT",							      FALSE },
		{ "MIT + +",							      FALSE },
		{ "(MIT) +",							      FALSE },
		{ "GCC-exception-3.1",						      FALSE },
		{ "MIT OR GCC-exception-3.1",					      FALSE },
		{ "WITH GCC-exception-3.1",					      FALSE },
		{ "GPL-3.0-only WITH",						      FALSE },
		{ "MIT OR GPL-3.0-only WITH",					      FALSE },
		{ "GPL-3.0-only WITH MIT",					      FALSE },
		{ "MIT OR GPL-3.0-only WITH unknown-exception",			      FALSE },
		{ "GPL-3.0-only WITH GCC-exception-3.1 WITH Classpath-exception-2.0", FALSE },
		{ "(GPL-3.0-only OR MIT) WITH GCC-exception-3.1",		      FALSE },
	};

	for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
		g_test_message ("Expression: %s",
				cases[i].expression != NULL ? cases[i].expression : "(null)");
		g_assert_cmpint (as_license_is_free_license (cases[i].expression),
				 ==,
				 cases[i].is_free);
	}
}

/**
 * test_spdx_expression_syntax:
 */
static void
test_spdx_expression_syntax (void)
{
	const struct {
		const gchar *expression;
		gboolean is_valid;
	} cases[] = {
		{ "MIT",							 TRUE  },
		{ "JSON OR LicenseRef-custom",					 TRUE  },
		{ "((MIT))",							 TRUE  },
		{ "MIT AND (JSON OR (ADSL OR GPL-2.0+))",			 TRUE  },
		{ "GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL", TRUE  },
		{ "GFDL-1.3-no-invariants-only AND GPL-3.0-or-later",		 TRUE  },
		{ "GPL-3.0-or-later WITH GCC-exception-3.1 OR MIT",		 TRUE  },
		{ "LicenseRef-free=https://example.com/licenses.html",		 TRUE  },
		{ "NONE",							 TRUE  },
		{ "NOASSERTION",						 TRUE  },
		{ " ",								 FALSE },
		{ "MIT OR NONE",						 FALSE },
		{ "MIT OR unknown-license",					 FALSE },
		{ "MIT BSD-3-Clause",						 FALSE },
		{ "MIT (BSD-3-Clause)",						 FALSE },
		{ "MIT OR",							 FALSE },
		{ "AND MIT",							 FALSE },
		{ "MIT OR AND JSON",						 FALSE },
		{ "()",								 FALSE },
		{ "(MIT",							 FALSE },
		{ "MIT)",							 FALSE },
		{ ")MIT(",							 FALSE },
		{ "+",								 FALSE },
		{ "GCC-exception-3.1",						 FALSE },
		{ "GPL-3.0-only WITH",						 FALSE },
		{ "GPL-3.0-only WITH MIT",					 FALSE },
		{ "(GPL-3.0-only OR MIT) WITH GCC-exception-3.1",		 FALSE },
	};

	/* Test that only well-formed SPDX expressions are considered valid. */
	for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
		g_test_message ("Expression: %s", cases[i].expression);
		g_assert_cmpint (as_is_spdx_license_expression (cases[i].expression),
				 ==,
				 cases[i].is_valid);
	}
}

/* Test deeply nested license expressions. */
static void
test_spdx_free_license_nested (void)
{
	g_autoptr(GString) expression = g_string_new (NULL);

	for (guint i = 0; i < 10000; i++)
		g_string_append (expression, "JSON OR (");
	g_string_append (expression, "MIT");
	for (guint i = 0; i < 10000; i++)
		g_string_append (expression, ") AND BSD-3-Clause");

	g_assert_true (as_license_is_free_license (expression->str));
	g_string_append (expression, " AND JSON");
	g_assert_false (as_license_is_free_license (expression->str));
}

/**
 * as_assert_issue_urls:
 *
 * Assert that an issue of the given kind and ID synthesizes the
 * expected web and JSON data URLs.
 */
static void
as_assert_issue_urls (AsIssueKind kind,
		      const gchar *id,
		      const gchar *expected_url,
		      const gchar *expected_json_url)
{
	g_autoptr(AsIssue) issue = as_issue_new ();

	as_issue_set_kind (issue, kind);
	as_issue_set_id (issue, id);

	g_assert_cmpstr (as_issue_get_url (issue), ==, expected_url);
	g_assert_cmpstr (as_issue_get_json_url (issue), ==, expected_json_url);
}

/**
 * test_gcve:
 *
 * Test GCVE ID validation, CVE translation and URL generation.
 */
static void
test_gcve (void)
{
	g_autoptr(AsIssue) issue = NULL;
	g_autofree gchar *long_value = NULL;
	g_autofree gchar *id_max_len = NULL;
	g_autofree gchar *id_too_long = NULL;
	gchar *tmp;

	/* ID validation */
	g_assert_true (as_is_gcve_id ("GCVE-0-2023-40224"));
	g_assert_true (as_is_gcve_id ("GCVE-1-2025-0002"));
	g_assert_true (as_is_gcve_id ("GCVE-100-2025-42"));
	g_assert_false (as_is_gcve_id ("CVE-2023-40224"));
	g_assert_false (as_is_gcve_id ("GCVE-x-2023-40224"));
	g_assert_false (as_is_gcve_id ("GCVE-0-23-40224"));
	g_assert_false (as_is_gcve_id ("gcve-1-2025-0002"));
	g_assert_false (as_is_gcve_id ("GCVE-1-2025-0002\n"));

	/* GNAs may use their own scheme */
	g_assert_true (as_is_gcve_id ("GCVE-65535-GHSA-jc7w-c686-c4v9"));
	g_assert_true (as_is_gcve_id ("GCVE-65535-jc7w-c686-c4v9"));
	g_assert_true (as_is_gcve_id ("GCVE-65535-ababcbbe.onion-1"));
	g_assert_true (as_is_gcve_id ("GCVE-1-a_b+c"));
	g_assert_true (as_is_gcve_id ("GCVE-1-7"));

	/* ...but GNA 0 is reserved for CVE IDs, and has only one spelling */
	g_assert_false (as_is_gcve_id ("GCVE-0-GHSA-jc7w-c686-c4v9"));
	g_assert_false (as_is_gcve_id ("GCVE-00-2023-40224"));
	g_assert_false (as_is_gcve_id ("GCVE-01-2025-0002"));

	/* valid according to GCVE-BCP-04, but intentionally rejected by us */
	g_assert_false (as_is_gcve_id ("GCVE-65535-2021-XX-[222]_XX{1}"));
	g_assert_false (as_is_gcve_id ("GCVE-65535-2021-XX-[222]_XX{1}\\1/1\\1"));
	g_assert_false (as_is_gcve_id ("GCVE-65535-Ivanti/Avalanche-1"));
	g_assert_false (as_is_gcve_id ("GCVE-1-a<b"));
	g_assert_false (as_is_gcve_id ("GCVE-1-a*b"));
	g_assert_false (as_is_gcve_id ("GCVE-1-.."));
	g_assert_false (as_is_gcve_id ("GCVE-1-2025-0002."));
	g_assert_false (as_is_gcve_id ("GCVE-1--2025"));

	g_assert_false (as_is_gcve_id ("GCVE-1-"));
	g_assert_false (as_is_gcve_id ("GCVE-1-a b"));
	g_assert_false (as_is_gcve_id ("GCVE-1-\xc3\xa4"));

	/* length limit, the prefix counts as well */
	long_value = g_strnfill (100 - strlen ("GCVE-1-"), '7');
	id_max_len = g_strconcat ("GCVE-1-", long_value, NULL);
	id_too_long = g_strconcat (id_max_len, "7", NULL);
	g_assert_true (as_is_gcve_id (id_max_len));
	g_assert_false (as_is_gcve_id (id_too_long));

	g_assert_false (as_is_gcve_id (""));
	g_assert_false (as_is_gcve_id (NULL));

	/* CVE -> GCVE translation */
	tmp = as_gcve_id_from_cve ("CVE-2023-40224");
	g_assert_cmpstr (tmp, ==, "GCVE-0-2023-40224");
	g_free (tmp);

	tmp = as_gcve_id_from_cve ("GCVE-1-2025-0002");
	g_assert_cmpstr (tmp, ==, NULL);

	tmp = as_gcve_id_from_cve ("no-cve-id");
	g_assert_cmpstr (tmp, ==, NULL);

	/* legacy CVE entries are resolved via the CVE Program database, while their
	 * machine-readable data is fetched from the GCVE database */
	as_assert_issue_urls (AS_ISSUE_KIND_CVE,
			      "CVE-2023-40224",
			      "https://www.cve.org/CVERecord?id=CVE-2023-40224",
			      "https://db.gcve.eu/api/vulnerability/CVE-2023-40224");

	/* GCVE identifiers are resolved via the GCVE database */
	as_assert_issue_urls (AS_ISSUE_KIND_GCVE,
			      "GCVE-1-2025-0002",
			      "https://db.gcve.eu/vuln/GCVE-1-2025-0002",
			      "https://db.gcve.eu/api/vulnerability/GCVE-1-2025-0002");
	as_assert_issue_urls (AS_ISSUE_KIND_GCVE,
			      "GCVE-100-2025-42",
			      "https://db.gcve.eu/vuln/GCVE-100-2025-42",
			      "https://db.gcve.eu/api/vulnerability/GCVE-100-2025-42");

	/* IDs from the reserved GNA 0 namespace are resolved via the GCVE database too */
	as_assert_issue_urls (AS_ISSUE_KIND_GCVE,
			      "GCVE-0-2023-40224",
			      "https://db.gcve.eu/vuln/GCVE-0-2023-40224",
			      "https://db.gcve.eu/api/vulnerability/GCVE-0-2023-40224");
	as_assert_issue_urls (
	    AS_ISSUE_KIND_GCVE,
	    "GCVE-65535-GHSA-jc7w-c686-c4v9",
	    "https://db.gcve.eu/vuln/GCVE-65535-GHSA-jc7w-c686-c4v9",
	    "https://db.gcve.eu/api/vulnerability/GCVE-65535-GHSA-jc7w-c686-c4v9");

	/* no URLs are synthesized for generic issues or malformed identifiers */
	as_assert_issue_urls (AS_ISSUE_KIND_GENERIC, "CVE-2023-40224", NULL, NULL);
	as_assert_issue_urls (AS_ISSUE_KIND_GCVE, "GCVE-x-2023-40224", NULL, NULL);
	as_assert_issue_urls (AS_ISSUE_KIND_CVE, "CVE-23-40224", NULL, NULL);
	as_assert_issue_urls (AS_ISSUE_KIND_CVE, "CVE-2023-40224\n", NULL, NULL);
	as_assert_issue_urls (AS_ISSUE_KIND_CVE, "not-an-id", NULL, NULL);

	/* an explicitly set URL always takes precedence */
	issue = as_issue_new ();
	as_issue_set_kind (issue, AS_ISSUE_KIND_CVE);
	as_issue_set_id (issue, "CVE-2023-40224");
	as_issue_set_url (issue, "https://example.com/security/1");
	g_assert_cmpstr (as_issue_get_url (issue), ==, "https://example.com/security/1");
}

/**
 * test_desktop_env:
 *
 * Test desktop environment and style validation.
 */
static void
test_desktop_env (void)
{
	g_assert_false (as_utils_is_desktop_environment (NULL));
	g_assert_false (as_utils_is_desktop_environment ("Linux"));
	g_assert_true (as_utils_is_desktop_environment ("GNOME"));

	g_assert_false (as_utils_is_gui_environment_style (NULL));
	g_assert_false (as_utils_is_gui_environment_style ("Linux"));
	g_assert_true (as_utils_is_gui_environment_style ("plasma"));
	g_assert_true (as_utils_is_gui_environment_style ("gnome:dark"));
}

/**
 * test_read_desktop_entry_simple:
 *
 * Read XDG desktop-entry file.
 */
static void
test_read_desktop_entry_simple (void)
{
	static const gchar *desktop_entry_data = "[Desktop Entry]\n"
						 "Type=Application\n"
						 "Name=FooBar\n"
						 "Name[de_DE]=FööBär\n"
						 "Comment=A foo-ish bar.\n"
						 "Keywords=Hobbes;Bentham;Locke;\n"
						 "Keywords[de_DE]=Heidegger; Kant;  Hegel ; \n";

	gboolean ret;
	g_autoptr(AsMetadata) metad = NULL;
	g_autoptr(GError) error = NULL;
	AsComponent *cpt;
	AsLaunchable *launch;
	GPtrArray *entries;
	gchar *tmp;

	metad = as_metadata_new ();

	ret = as_metadata_parse_desktop_data (metad,
					      "foobar.desktop",
					      desktop_entry_data,
					      -1,
					      &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	cpt = as_metadata_get_component (metad);
	g_assert_nonnull (cpt);
	as_component_set_context_locale (cpt, "C.UTF-8");
	g_assert_cmpstr (as_component_get_id (cpt), ==, "foobar.desktop");
	g_assert_cmpstr (as_component_get_name (cpt), ==, "FooBar");
	tmp = as_ptr_array_strjoin (as_component_get_keywords (cpt), ", ");
	g_assert_cmpstr (tmp, ==, "Hobbes, Bentham, Locke");
	g_free (tmp);

	as_component_set_context_locale (cpt, "de_DE");
	g_assert_cmpstr (as_component_get_name (cpt), ==, "FööBär");
	tmp = as_ptr_array_strjoin (as_component_get_keywords (cpt), ", ");
	g_assert_cmpstr (tmp, ==, "Heidegger, Kant, Hegel");
	g_free (tmp);

	launch = as_component_get_launchable (cpt, AS_LAUNCHABLE_KIND_DESKTOP_ID);
	g_assert_nonnull (launch);
	g_assert_cmpint (as_launchable_get_kind (launch), ==, AS_LAUNCHABLE_KIND_DESKTOP_ID);
	entries = as_launchable_get_entries (launch);
	g_assert_cmpint (entries->len, ==, 1);
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (entries, 0), ==, "foobar.desktop");

	/* test component-id trimming */
	as_metadata_clear_components (metad);
	ret = as_metadata_parse_desktop_data (metad,
					      "org.example.foobar.desktop",
					      desktop_entry_data,
					      -1,
					      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	cpt = as_metadata_get_component (metad);
	g_assert_nonnull (cpt);

	as_component_set_context_locale (cpt, "C.UTF-8");
	g_assert_cmpstr (as_component_get_id (cpt), ==, "org.example.foobar");

	launch = as_component_get_launchable (cpt, AS_LAUNCHABLE_KIND_DESKTOP_ID);
	g_assert_nonnull (launch);
	g_assert_cmpint (as_launchable_get_kind (launch), ==, AS_LAUNCHABLE_KIND_DESKTOP_ID);
	entries = as_launchable_get_entries (launch);
	g_assert_cmpint (entries->len, ==, 1);
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (entries, 0),
			 ==,
			 "org.example.foobar.desktop");

	/* a desktop-entry name which is not valid UTF-8 must be rejected, so it can
	 * never end up mangled in generated metadata */
	as_metadata_clear_components (metad);
	ret = as_metadata_parse_desktop_data (metad,
					      "foo\xff"
					      "bar.desktop",
					      desktop_entry_data,
					      -1,
					      &error);
	g_assert_error (error, AS_METADATA_ERROR, AS_METADATA_ERROR_PARSE);
	g_assert_false (ret);
	g_clear_error (&error);
	g_assert_cmpint (as_component_box_len (as_metadata_get_components (metad)), ==, 0);
}

/**
 * test_desktop_entry_convert:
 *
 * Test reading a desktop-entry.
 */
static void
test_desktop_entry_convert (void)
{
	g_autoptr(AsMetadata) metad = NULL;
	g_autofree gchar *nautilus_de_fname = NULL;
	g_autofree gchar *ksysguard_de_fname = NULL;
	g_autofree gchar *expected_xml = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GError) error = NULL;
	AsComponent *cpt;
	AsComponentBox *cbox;
	guint i;
	gchar *tmp;

	nautilus_de_fname = g_build_filename (datadir, "org.gnome.Nautilus.desktop", NULL);
	ksysguard_de_fname = g_build_filename (datadir, "org.kde.ksysguard.desktop", NULL);

	/* Nautilus */
	file = g_file_new_for_path (nautilus_de_fname);

	metad = as_metadata_new ();
	as_metadata_parse_file (metad, file, AS_FORMAT_KIND_UNKNOWN, &error);
	g_assert_no_error (error);
	cpt = as_metadata_get_component (metad);

	g_assert_cmpstr (as_component_get_id (cpt), ==, "org.gnome.Nautilus");
	g_assert_cmpint (as_component_get_kind (cpt), ==, AS_COMPONENT_KIND_DESKTOP_APP);

	as_component_set_context_locale (cpt, "C");
	g_assert_cmpstr (as_component_get_name (cpt), ==, "Files");

	as_component_set_context_locale (cpt, "lt");
	g_assert_cmpstr (as_component_get_name (cpt), ==, "Failai");

	/* clear */
	g_object_unref (file);
	file = NULL;
	as_metadata_clear_components (metad);

	/* KSysGuard */
	file = g_file_new_for_path (ksysguard_de_fname);
	as_metadata_parse_file (metad, file, AS_FORMAT_KIND_UNKNOWN, &error);
	g_assert_no_error (error);
	cpt = as_metadata_get_component (metad);

	g_assert_cmpstr (as_component_get_id (cpt), ==, "org.kde.ksysguard");
	g_assert_cmpint (as_component_get_kind (cpt), ==, AS_COMPONENT_KIND_DESKTOP_APP);

	as_component_set_context_locale (cpt, "C");
	g_assert_cmpstr (as_component_get_name (cpt), ==, "KSysGuard");

	/* validate everything */

	/* add nautilus again */
	g_object_unref (file);
	file = g_file_new_for_path (nautilus_de_fname);
	as_metadata_parse_file (metad, file, AS_FORMAT_KIND_DESKTOP_ENTRY, &error);
	g_assert_no_error (error);

	/* adjust the priority */
	cbox = as_metadata_get_components (metad);
	for (i = 0; i < as_component_box_len (cbox); i++) {
		cpt = as_component_box_index (cbox, i);
		as_component_set_priority (cpt, -1);
	}

	/* get expected XML */
	tmp = g_build_filename (datadir, "desktop-converted.xml", NULL);
	g_file_get_contents (tmp, &expected_xml, NULL, &error);
	g_assert_no_error (error);
	g_free (tmp);

	tmp = as_metadata_components_to_catalog (metad, AS_FORMAT_KIND_XML, &error);
	g_assert_no_error (error);
	g_assert_true (as_test_compare_lines (tmp, expected_xml));
	g_free (tmp);
}

/**
 * test_version_compare:
 *
 * Test version comparisons.
 */
static void
test_version_compare (void)
{
	g_assert_cmpint (as_vercmp_simple ("6", "8"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("0.6.12b-d", "0.6.12a"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("7.4", "7.4"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("ab.d", "ab.f"), <, 0);

	g_assert_cmpint (as_vercmp_simple ("0.6.16", "0.6.14"), >, 0);

	g_assert_cmpint (as_vercmp_simple ("5.9.1+dfsg-5pureos1", "5.9.1+dfsg-5"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("2.79", "2.79a"), <, 0);

	g_assert_cmpint (as_vercmp_simple ("3.0.rc2", "3.0.0"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("3.0.0~rc2", "3.0.0"), <, 0);

	g_assert_cmpint (as_vercmp_simple (NULL, NULL), ==, 0);
	g_assert_cmpint (as_vercmp_simple (NULL, "4.0"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("4.0", NULL), >, 0);

	/* issue #288 */
	g_assert_cmpint (as_vercmp_simple ("11.0.9.1+1-0ubuntu1", "11.0.9+11-0ubuntu2"), >, 0);

	/* same */
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.3"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("001.002.003", "001.002.003"), ==, 0);

	/* epochs */
	g_assert_cmpint (as_vercmp_simple ("4:5.6-2", "8.0-6"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("1:1.0-4", "3:0.8-2"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1:1.0-4", "3:0.8-2"), <, 0);
	g_assert_cmpint (as_vercmp ("1:1.0-4", "3:0.8-2", AS_VERCMP_FLAG_IGNORE_EPOCH), >, 0);

	/* upgrade and downgrade */
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.4"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("001.002.000", "001.002.009"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.2"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("001.002.009", "001.002.000"), >, 0);

	/* unequal depth */
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.3.1"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3.1", "1.2.4"), <, 0);

	/* mixed-alpha-numeric */
	g_assert_cmpint (as_vercmp_simple ("1.2.3a", "1.2.3a"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3a", "1.2.3b"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3b", "1.2.3a"), >, 0);

	/* alpha version append */
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.3a"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3a", "1.2.3"), >, 0);

	/* alpha only */
	g_assert_cmpint (as_vercmp_simple ("alpha", "alpha"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("alpha", "beta"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("beta", "alpha"), >, 0);

	/* alpha-compare */
	g_assert_cmpint (as_vercmp_simple ("1.2a.3", "1.2a.3"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2a.3", "1.2b.3"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2b.3", "1.2a.3"), >, 0);

	/* tilde is all-powerful */
	g_assert_cmpint (as_vercmp_simple ("1.2.3~rc1", "1.2.3~rc1"), ==, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3~rc1", "1.2.3"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3", "1.2.3~rc1"), >, 0);
	g_assert_cmpint (as_vercmp_simple ("1.2.3~rc2", "1.2.3~rc1"), >, 0);

	/* more complex */
	g_assert_cmpint (as_vercmp_simple ("0.9", "1"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("9", "9a"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("9a", "10"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("9+", "10"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("9half", "10"), <, 0);
	g_assert_cmpint (as_vercmp_simple ("9.5", "10"), <, 0);

	/* malformed versions, e.g. ones where the revision separator precedes the epoch
	 * separator - these must be parsed into valid ranges and compare consistently,
	 * instead of making the comparison run off the end of the string */
	{
		const gchar *malformed[] = { "1-a:x", "1-b:x", "-:",	  ":-",	   "a-b:c-d",
					     "1-0:0", "0:0-1", "~-:~",	  "-",	   ":",
					     "",      "0-:1",  "1:2-3-4", "1.0:-", NULL };
		for (guint i = 0; malformed[i] != NULL; i++) {
			for (guint j = 0; malformed[j] != NULL; j++) {
				/* the result is arbitrary, but it must be antisymmetric */
				g_assert_cmpint (as_vercmp_simple (malformed[i], malformed[j]),
						 ==,
						 -as_vercmp_simple (malformed[j], malformed[i]));
			}
		}
	}

	/* test match */
	g_assert_true (
	    as_vercmp_test_match ("1", AS_RELATION_COMPARE_LT, "2", AS_VERCMP_FLAG_NONE));
	g_assert_true (
	    as_vercmp_test_match ("2", AS_RELATION_COMPARE_GT, "1", AS_VERCMP_FLAG_NONE));
	g_assert_true (
	    as_vercmp_test_match ("3", AS_RELATION_COMPARE_EQ, "3", AS_VERCMP_FLAG_NONE));
	g_assert_true (
	    as_vercmp_test_match ("4", AS_RELATION_COMPARE_NE, "3", AS_VERCMP_FLAG_NONE));
	g_assert_true (
	    as_vercmp_test_match ("4", AS_RELATION_COMPARE_GE, "3", AS_VERCMP_FLAG_NONE));
	g_assert_false (
	    as_vercmp_test_match ("5", AS_RELATION_COMPARE_GE, "6", AS_VERCMP_FLAG_NONE));
}

/**
 * test_system_info:
 *
 * Test fetching OS details and device info.
 */
static void
test_system_info (void)
{
	g_autoptr(AsSystemInfo) sysinfo_tmpl = NULL;
	g_autoptr(AsSystemInfo) sysinfo = as_system_info_new ();
	g_autofree gchar *osrelease_fname = NULL;
	g_autofree gchar *tmp_dir = NULL;
	g_autofree gchar *tmp_osrelease_fname = NULL;
	g_autofree gchar *dev_name = NULL;
	g_autoptr(GError) error = NULL;
	struct {
		const gchar *id;
		const gchar *expected_cid;
	} os_cid_tests[] = {
		{ "org.freedesktop.platform", "org.freedesktop.platform"	     },
		{ "freedesktop-platform",     "org.freedesktop.freedesktop-platform" },
		{ NULL,			      NULL				     }
	};

	osrelease_fname = g_build_filename (datadir, "os-release-1", NULL);

	as_system_info_load_os_release (sysinfo, osrelease_fname);

	g_assert_cmpstr (as_system_info_get_os_name (sysinfo), ==, "Debian GNU/Linux");
	g_assert_cmpstr (as_system_info_get_os_version (sysinfo), ==, "10.0");
	g_assert_cmpstr (as_system_info_get_os_homepage (sysinfo), ==, "https://www.debian.org/");

	g_assert_cmpstr (as_system_info_get_os_id (sysinfo), ==, "debian");
	g_assert_cmpstr (as_system_info_get_os_cid (sysinfo), ==, "org.debian.debian");

	/* an OS ID that already is rDNS must be used as-is, others get the homepage prefix */
	tmp_dir = g_dir_make_tmp ("as-test-osrelease-XXXXXX", &error);
	g_assert_no_error (error);
	tmp_osrelease_fname = g_build_filename (tmp_dir, "os-release", NULL);
	for (guint i = 0; os_cid_tests[i].id != NULL; i++) {
		g_autoptr(AsSystemInfo) sysinfo_osr = as_system_info_new ();
		g_autofree gchar *osrelease_data = g_strdup_printf (
		    "ID=%s\nHOME_URL=\"https://freedesktop.org\"\n",
		    os_cid_tests[i].id);

		g_file_set_contents (tmp_osrelease_fname, osrelease_data, -1, &error);
		g_assert_no_error (error);

		as_system_info_load_os_release (sysinfo_osr, tmp_osrelease_fname);
		g_assert_cmpstr (as_system_info_get_os_cid (sysinfo_osr),
				 ==,
				 os_cid_tests[i].expected_cid);
	}
	as_utils_delete_dir_recursive (tmp_dir);

#ifndef G_OS_WIN32
	g_assert_nonnull (as_system_info_get_kernel_name (sysinfo));
	g_assert_nonnull (as_system_info_get_kernel_version (sysinfo));
#endif

	g_assert_cmpint (as_system_info_get_memory_total (sysinfo), >=, 128);

	/* We can't properly test this as most build environments lack the udev hardware database.
	 * We still run the code for potential leak detection etc. */
	dev_name = as_system_info_get_device_name_for_modalias (sysinfo,
								"usb:v1130p0202d*",
								FALSE,
								&error);
	if (error != NULL)
		g_error_free (g_steal_pointer (&error));

	/* test creation by chassis template */
	sysinfo_tmpl = as_system_info_new_template_for_chassis (AS_CHASSIS_KIND_DESKTOP, &error);
	g_assert_no_error (error);
	g_assert_cmpint (
	    as_system_info_get_display_length (sysinfo_tmpl, AS_DISPLAY_SIDE_KIND_SHORTEST),
	    ==,
	    800);
	g_assert_cmpint (
	    as_system_info_get_display_length (sysinfo_tmpl, AS_DISPLAY_SIDE_KIND_LONGEST),
	    ==,
	    1280);

	/* We may not be in a Wayland session, so we can not check the values here, but
	 * fetching the display length on a non-template system info triggers the display
	 * size autodetection code, which we run to spot any crashes or leaks. */
	{
		gulong length_shortest;
		gulong length_longest;

		length_shortest = as_system_info_get_display_length (sysinfo,
								     AS_DISPLAY_SIDE_KIND_SHORTEST);
		length_longest = as_system_info_get_display_length (sysinfo,
								    AS_DISPLAY_SIDE_KIND_LONGEST);
		if (length_shortest != 0 || length_longest != 0)
			g_assert_cmpint (length_longest, >=, length_shortest);
	}
}

/**
 * test_rdns_convert:
 *
 * Test URL to component-ID conversion.
 */
static void
test_rdns_convert (void)
{
	gchar *tmp;

	tmp = as_utils_dns_to_rdns ("https://example.com", NULL);
	g_assert_cmpstr (tmp, ==, "com.example");
	g_free (tmp);

	tmp = as_utils_dns_to_rdns ("http://www.example.org/", NULL);
	g_assert_cmpstr (tmp, ==, "org.example");
	g_free (tmp);

	tmp = as_utils_dns_to_rdns ("example.org/blah/blub", NULL);
	g_assert_cmpstr (tmp, ==, "org.example");
	g_free (tmp);

	tmp = as_utils_dns_to_rdns ("www.example..org/u//n", NULL);
	g_assert_cmpstr (tmp, ==, "org..example");
	g_free (tmp);

	tmp = as_utils_dns_to_rdns ("https://example.com", "MyApp");
	g_assert_cmpstr (tmp, ==, "com.example.MyApp");
	g_free (tmp);

	tmp = as_utils_dns_to_rdns ("https://my-example.org", "My-App");
	g_assert_cmpstr (tmp, ==, "org.my_example.My-App");
	g_free (tmp);
}

/**
 * test_filebasename_from_uri:
 */
static void
test_filebasename_from_uri (void)
{
	gchar *tmp;

	tmp = as_filebasename_from_uri ("https://example.org/test/filename.txt");
	g_assert_cmpstr (tmp, ==, "filename.txt");
	g_free (tmp);

	tmp = as_filebasename_from_uri ("https://example.org/test/video.mkv?raw=true");
	g_assert_cmpstr (tmp, ==, "video.mkv");
	g_free (tmp);

	tmp = as_filebasename_from_uri ("https://example.org/test/video.mkv#anchor");
	g_assert_cmpstr (tmp, ==, "video.mkv");
	g_free (tmp);

	tmp = as_filebasename_from_uri ("https://example.org/test/video.mkv?raw=true&aaa=bbb");
	g_assert_cmpstr (tmp, ==, "video.mkv");
	g_free (tmp);

	tmp = as_filebasename_from_uri ("");
	g_assert_cmpstr (tmp, ==, ".");
	g_free (tmp);

	tmp = as_filebasename_from_uri (NULL);
	g_assert_cmpstr (tmp, ==, NULL);
	g_free (tmp);
}

/* Test that the OARS → CSM mapping table in as_content_rating_attribute_to_csm_age()
 * is complete (contains mappings for all known IDs), and that the ages it
 * returns are non-decreasing for increasing values of #AsContentRatingValue in
 * each ID.
 *
 * Also test that unknown values of #AsContentRatingValue return an unknown age,
 * and unknown IDs do similarly. */
static void
test_content_rating_mappings (void)
{
	const AsContentRatingValue values[] = {
		AS_CONTENT_RATING_VALUE_NONE,
		AS_CONTENT_RATING_VALUE_MILD,
		AS_CONTENT_RATING_VALUE_MODERATE,
		AS_CONTENT_RATING_VALUE_INTENSE,
	};
	g_autofree const gchar **ids = as_content_rating_get_all_rating_ids ();

	for (gsize i = 0; ids[i] != NULL; i++) {
		guint max_age = 0;

		for (gsize j = 0; j < G_N_ELEMENTS (values); j++) {
			guint age = as_content_rating_attribute_to_csm_age (ids[i], values[j]);
			g_assert_cmpuint (age, >=, max_age);
			max_age = age;
		}

		g_assert_cmpuint (max_age, >, 0);
		g_assert_cmpuint (
		    as_content_rating_attribute_to_csm_age (ids[i],
							    AS_CONTENT_RATING_VALUE_UNKNOWN),
		    ==,
		    0);
		g_assert_cmpuint (
		    as_content_rating_attribute_to_csm_age (ids[i], AS_CONTENT_RATING_VALUE_LAST),
		    ==,
		    0);

		/* every ID has a title, a group and descriptions for unknown and none values */
		g_assert_nonnull (as_content_rating_attribute_get_title (ids[i]));
		g_assert_nonnull (as_content_rating_group_get_title (
		    as_content_rating_attribute_get_group (ids[i])));
		g_assert_nonnull (
		    as_content_rating_attribute_get_description (ids[i],
								 AS_CONTENT_RATING_VALUE_UNKNOWN));
		g_assert_nonnull (
		    as_content_rating_attribute_get_description (ids[i],
								 AS_CONTENT_RATING_VALUE_NONE));
	}

	g_assert_cmpuint (as_content_rating_attribute_to_csm_age ("not-valid-id",
								  AS_CONTENT_RATING_VALUE_INTENSE),
			  ==,
			  0);

	g_assert_cmpint (as_content_rating_attribute_get_group ("money-gambling"),
			 ==,
			 AS_CONTENT_RATING_GROUP_MONEY);
	g_assert_cmpint (as_content_rating_attribute_get_group ("violence-not-valid"),
			 ==,
			 AS_CONTENT_RATING_GROUP_UNKNOWN);
	g_assert_null (as_content_rating_attribute_get_title ("not-valid-id"));
	g_assert_null (as_content_rating_group_get_title (AS_CONTENT_RATING_GROUP_UNKNOWN));
}

/* Test that gs_utils_content_rating_system_from_locale() returns the correct
 * rating system for various standard locales and various forms of locale name.
 * See `locale -a` for the list of all available locales which some of these
 * test vectors were derived from. */
static void
as_test_content_rating_from_locale (void)
{
	/* clang-format off */
	const struct {
		const gchar *locale;
		AsContentRatingSystem expected_system;
	} vectors[] = {
		/* Simple tests to get coverage of each rating system: */
		{ "es_AR",		  AS_CONTENT_RATING_SYSTEM_INCAA },
		{ "en_AU",		  AS_CONTENT_RATING_SYSTEM_ACB	},
		{ "pt_BR",		  AS_CONTENT_RATING_SYSTEM_DJCTQ },
		{ "zh_TW",		  AS_CONTENT_RATING_SYSTEM_GSRR },
		{ "en_GB",		  AS_CONTENT_RATING_SYSTEM_PEGI },
		{ "hy_AM",		  AS_CONTENT_RATING_SYSTEM_PEGI },
		{ "bg_BG",		  AS_CONTENT_RATING_SYSTEM_PEGI },
		{ "fi_FI",		  AS_CONTENT_RATING_SYSTEM_KAVI },
		{ "de_DE",		  AS_CONTENT_RATING_SYSTEM_USK	},
		{ "az_IR",		  AS_CONTENT_RATING_SYSTEM_ESRA },
		{ "jp_JP",		  AS_CONTENT_RATING_SYSTEM_CERO },
		{ "en_NZ",		  AS_CONTENT_RATING_SYSTEM_OFLCNZ },
		{ "ru_RU",		  AS_CONTENT_RATING_SYSTEM_RUSSIA },
		{ "en_SQ",		  AS_CONTENT_RATING_SYSTEM_MDA	},
		{ "ko_KR",		  AS_CONTENT_RATING_SYSTEM_GRAC },
		{ "en_US",		  AS_CONTENT_RATING_SYSTEM_ESRB },
		{ "en_US",		  AS_CONTENT_RATING_SYSTEM_ESRB },
		{ "en_CA",		  AS_CONTENT_RATING_SYSTEM_ESRB },
		{ "es_MX",		  AS_CONTENT_RATING_SYSTEM_ESRB },
		/* Fallback (arbitrarily chosen Venezuela since it seems to use IARC): */
		{ "es_VE",		  AS_CONTENT_RATING_SYSTEM_IARC },
		/* Locale with a codeset: */
		{ "nl_NL.iso88591",	  AS_CONTENT_RATING_SYSTEM_PEGI },
		/* Locale with a codeset and modifier: */
		{ "nl_NL.iso885915@euro", AS_CONTENT_RATING_SYSTEM_PEGI	},
		/* Locale with a less esoteric codeset: */
		{ "en_GB.UTF-8",	  AS_CONTENT_RATING_SYSTEM_PEGI },
		/* Locale with a modifier but no codeset: */
		{ "fi_FI@euro",		  AS_CONTENT_RATING_SYSTEM_KAVI },
		/* Invalid locale: */
		{ "_invalid",		  AS_CONTENT_RATING_SYSTEM_IARC },
	};
	/* clang-format on */

	for (gsize i = 0; i < G_N_ELEMENTS (vectors); i++) {
		g_test_message ("Test %" G_GSIZE_FORMAT ": %s", i, vectors[i].locale);
		g_assert_cmpint (as_content_rating_system_from_locale (vectors[i].locale),
				 ==,
				 vectors[i].expected_system);
	}
}

/**
 * test_utils_data_id_hash:
 *
 * Shows the data-id globbing functions at work
 */
static void
test_utils_data_id_hash (void)
{
	AsComponent *found;
	g_autoptr(AsComponent) cpt1 = NULL;
	g_autoptr(AsComponent) cpt2 = NULL;
	g_autoptr(GHashTable) hash = NULL;

	/* create new couple of apps */
	cpt1 = as_component_new ();
	as_component_set_id (cpt1, "org.gnome.Software.desktop");
	as_component_set_branch (cpt1, "master");
	g_assert_cmpstr (as_component_get_data_id (cpt1),
			 ==,
			 "*/*/*/org.gnome.Software.desktop/master");
	cpt2 = as_component_new ();
	as_component_set_id (cpt2, "org.gnome.Software.desktop");
	as_component_set_branch (cpt2, "stable");
	g_assert_cmpstr (as_component_get_data_id (cpt2),
			 ==,
			 "*/*/*/org.gnome.Software.desktop/stable");

	/* add to hash table using the data ID as a key */
	hash = g_hash_table_new ((GHashFunc) as_utils_data_id_hash,
				 (GEqualFunc) as_utils_data_id_equal);
	g_hash_table_insert (hash, (gpointer) as_component_get_data_id (cpt1), cpt1);
	g_hash_table_insert (hash, (gpointer) as_component_get_data_id (cpt2), cpt2);

	/* get with exact key */
	found = g_hash_table_lookup (hash, "*/*/*/org.gnome.Software.desktop/master");
	g_assert_true (found != NULL);
	found = g_hash_table_lookup (hash, "*/*/*/org.gnome.Software.desktop/stable");
	g_assert_true (found != NULL);

	/* get with more details specified */
	found = g_hash_table_lookup (hash, "system/*/*/org.gnome.Software.desktop/master");
	g_assert_true (found != NULL);
	found = g_hash_table_lookup (hash, "system/*/*/org.gnome.Software.desktop/stable");
	g_assert_true (found != NULL);

	/* get with less details specified */
	found = g_hash_table_lookup (hash, "*/*/*/org.gnome.Software.desktop/*");
	g_assert_true (found != NULL);

	/* different key */
	found = g_hash_table_lookup (hash, "*/*/*/gimp.desktop/*");
	g_assert_true (found == NULL);

	/* different branch */
	found = g_hash_table_lookup (hash, "*/*/*/org.gnome.Software.desktop/obsolete");
	g_assert_true (found == NULL);

	/* check hash function */
	g_assert_cmpint (as_utils_data_id_hash ("*/*/*/gimp.desktop/master"),
			 ==,
			 as_utils_data_id_hash ("system/*/*/gimp.desktop/stable"));
}

/**
 * test_utils_data_id_hash_str:
 *
 * Shows the as_utils_data_id_* functions are safe with bare text.
 */
static void
test_utils_data_id_hash_str (void)
{
	AsComponent *found;
	g_autoptr(AsComponent) app = NULL;
	g_autoptr(GHashTable) hash = NULL;

	/* create new app */
	app = as_component_new ();
	as_component_set_id (app, "org.gnome.Software");

	/* add to hash table using the data ID as a key */
	hash = g_hash_table_new ((GHashFunc) as_utils_data_id_hash,
				 (GEqualFunc) as_utils_data_id_equal);
	g_hash_table_insert (hash, (gpointer) "dave", app);

	/* get with exact key */
	found = g_hash_table_lookup (hash, "dave");
	g_assert_true (found != NULL);

	/* different key */
	found = g_hash_table_lookup (hash, "frank");
	g_assert_true (found == NULL);
}

/**
 * test_utils_platform_triplet:
 */
static void
test_utils_platform_triplet (void)
{
	g_assert_true (as_utils_is_platform_triplet ("x86_64-linux-gnu"));
	g_assert_true (as_utils_is_platform_triplet ("x86_64-windows-msvc"));
	g_assert_true (as_utils_is_platform_triplet ("x86_64-linux-gnu"));
	g_assert_true (as_utils_is_platform_triplet ("aarch64-linux-gnu_ilp32"));
	g_assert_true (as_utils_is_platform_triplet ("wasm64-any-any"));
	g_assert_true (as_utils_is_platform_triplet ("any-linux-gnu"));
	g_assert_true (as_utils_is_platform_triplet ("any-any-any"));
	g_assert_false (as_utils_is_platform_triplet ("aarch64-any"));
	g_assert_false (as_utils_is_platform_triplet ("---"));
	g_assert_false (as_utils_is_platform_triplet (NULL));
	g_assert_false (as_utils_is_platform_triplet ("x86_64-gnu-windows"));
	g_assert_false (as_utils_is_platform_triplet ("x86-64-linux-gnu"));
	g_assert_false (as_utils_is_platform_triplet ("x86-lunix-gna"));
}

/**
 * test_utils_untar:
 */
static void
test_utils_untar (void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tar_fname = NULL;
	g_autofree gchar *test_fname = NULL;
	gboolean ret;
	const gchar *tar_target;
	gchar tmpdir_tmpl[] = "/tmp/tartarus.XXXXXX";

	tar_fname = g_build_filename (datadir, "dummy.tar.zst", NULL);
	tar_target = g_mkdtemp (tmpdir_tmpl);
	g_assert_nonnull (tar_target);

	ret = as_utils_extract_tarball (tar_fname, tar_target, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	test_fname = g_build_filename (tar_target, "org.example.pomidaq.metainfo.xml", NULL);
	g_assert_true (g_file_test (test_fname, G_FILE_TEST_EXISTS));

	/* cleanup */
	as_utils_delete_dir_recursive (tar_target);
}

int
main (int argc, char **argv)
{
	int ret;

	setlocale (LC_ALL, "");

	if (argc == 0) {
		g_error ("No test directory specified!");
		return 1;
	}

	g_assert_nonnull (argv[1]);
	datadir = g_build_filename (argv[1], "samples", NULL);
	g_assert_true (g_file_test (datadir, G_FILE_TEST_EXISTS));

	g_setenv ("G_MESSAGES_DEBUG", "all", TRUE);
	g_test_init (&argc, &argv, NULL);

	/* only critical and error are fatal */
	g_log_set_fatal_mask (NULL, G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);

	g_test_add_func ("/AppStream/Strstrip", test_strstripnl);
	g_test_add_func ("/AppStream/Random", test_random);
	g_test_add_func ("/AppStream/SafeAssign", test_safe_assign);
	g_test_add_func ("/AppStream/VerifyIntStr", test_verify_int_str);
	g_test_add_func ("/AppStream/PathSegments", test_path_segments);
	g_test_add_func ("/AppStream/LocaleConvert", test_locale_conversion);
	g_test_add_func ("/AppStream/Categories", test_categories);
	g_test_add_func ("/AppStream/SimpleMarkupConvert", test_simplemarkup);
	g_test_add_func ("/AppStream/Component", test_component);
	g_test_add_func ("/AppStream/ComponentBox", test_component_box);
	g_test_add_func ("/AppStream/SPDX", test_spdx);
	g_test_add_func ("/AppStream/SPDX/ExpressionSyntax", test_spdx_expression_syntax);
	g_test_add_func ("/AppStream/SPDX/FreeLicenseExpression",
			 test_spdx_free_license_expression);
	g_test_add_func ("/AppStream/SPDX/FreeLicenseNested", test_spdx_free_license_nested);
	g_test_add_func ("/AppStream/GCVE", test_gcve);
	g_test_add_func ("/AppStream/DesktopEnv", test_desktop_env);
	g_test_add_func ("/AppStream/TranslationFallback", test_translation_fallback);
	g_test_add_func ("/AppStream/LocaleCompat", test_locale_compat);
	g_test_add_func ("/AppStream/ReadDesktopEntry", test_read_desktop_entry_simple);
	g_test_add_func ("/AppStream/ConvertDesktopEntry", test_desktop_entry_convert);
	g_test_add_func ("/AppStream/VersionCompare", test_version_compare);
	g_test_add_func ("/AppStream/SystemInfo", test_system_info);
	g_test_add_func ("/AppStream/rDNSConvert", test_rdns_convert);
	g_test_add_func ("/AppStream/URIToBasename", test_filebasename_from_uri);
	g_test_add_func ("/AppStream/ContentRating/Mapings", test_content_rating_mappings);
	g_test_add_func ("/AppStream/ContentRating/from-locale",
			 as_test_content_rating_from_locale);

	g_test_add_func ("/AppStream/DataID/hash", test_utils_data_id_hash);
	g_test_add_func ("/AppStream/DataID/hash-str", test_utils_data_id_hash_str);

	g_test_add_func ("/AppStream/PlatformTriplets", test_utils_platform_triplet);
	g_test_add_func ("/AppStream/TarExtract", test_utils_untar);

	ret = g_test_run ();
	g_free (datadir);
	return ret;
}
