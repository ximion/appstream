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
#include <locale.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <glib/gprintf.h>

#include "appstream.h"
#include "as-pool-private.h"
#include "as-test-utils.h"
#include "as-stemmer.h"
#include "as-cache.h"
#include "as-file-monitor.h"
#include "as-utils-private.h"
#include "as-component-private.h"

static gchar *datadir = NULL;
static gchar *cache_dummy_dir = NULL;

static GMainLoop *_test_loop = NULL;
static guint _test_loop_timeout_id = 0;

static void
print_cptbox (AsComponentBox *cbox)
{
	g_printf ("----\n");
	for (guint i = 0; i < as_component_box_len (cbox); i++) {
		g_autofree gchar *tmp = NULL;
		AsComponent *cpt = as_component_box_index (cbox, i);

		tmp = as_component_to_string (cpt);
		g_printf ("  - %s\n", tmp);
	}
	g_printf ("----\n");
}

/**
 * _as_get_single_component_by_cid:
 *
 * Internal helper to get a single #AsComponent by its
 * component identifier.
 */
static AsComponent *
_as_get_single_component_by_cid (AsPool *pool, const gchar *cid)
{
	g_autoptr(AsComponentBox) result = NULL;

	result = as_pool_get_components_by_id (pool, cid);
	if (as_component_box_is_empty (result))
		return NULL;
	return g_object_ref (as_component_box_index (result, 0));
}

static gboolean
as_test_hang_check_cb (gpointer user_data)
{
	g_main_loop_quit (_test_loop);
	_test_loop_timeout_id = 0;
	g_clear_pointer (&_test_loop, g_main_loop_unref);
	return G_SOURCE_REMOVE;
}

static void
as_test_loop_run_with_timeout (guint timeout_ms)
{
	g_assert_true (_test_loop_timeout_id == 0);
	g_assert_true (_test_loop == NULL);
	_test_loop = g_main_loop_new (NULL, FALSE);
	_test_loop_timeout_id = g_timeout_add (timeout_ms, as_test_hang_check_cb, NULL);
	g_main_loop_run (_test_loop);
}

static void
as_test_loop_quit (void)
{
	if (_test_loop_timeout_id > 0) {
		g_source_remove (_test_loop_timeout_id);
		_test_loop_timeout_id = 0;
	}
	if (_test_loop != NULL) {
		g_main_loop_quit (_test_loop);
		g_clear_pointer (&_test_loop, g_main_loop_unref);
	}
}

/**
 * test_get_sampledata_pool:
 *
 * Internal helper to get a pool with the sample data locations set.
 */
static AsPool *
test_get_sampledata_pool (gboolean use_caches)
{
	AsPool *pool;
	AsPoolFlags flags;
	g_autofree gchar *mdata_dir = NULL;

	/* sanity check */
	g_assert_nonnull (cache_dummy_dir);

	/* create AsPool and load sample metadata */
	mdata_dir = g_build_filename (datadir, "catalog", NULL);

	pool = as_pool_new ();
	as_pool_add_extra_data_location (pool, mdata_dir, AS_FORMAT_STYLE_CATALOG);
	as_pool_set_locale (pool, "C");

	flags = as_pool_get_flags (pool);
	if (!use_caches)
		as_flags_add (flags, AS_POOL_FLAG_IGNORE_CACHE_AGE);
	as_pool_set_flags (pool, flags);

	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);

	return pool;
}

/**
 * as_assert_component_lists_equal:
 *
 * Check if the components present in the two #GPtrArray are equal.
 */
static void
as_assert_component_lists_equal (GPtrArray *cpts_a, GPtrArray *cpts_b)
{
	guint i;
	g_autofree gchar *cpts_a_xml = NULL;
	g_autofree gchar *cpts_b_xml = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AsMetadata) metad = as_metadata_new ();

	/* sort */
	as_sort_components (cpts_a);
	as_sort_components (cpts_b);

	for (i = 0; i < cpts_a->len; i++) {
		AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (cpts_a, i));
		/* we ignore keywords for now */
		as_component_clear_keywords (cpt, "C");
		/* FIXME: And languages, because their ordering on serialization is random. */
		g_hash_table_remove_all (as_component_get_languages_table (cpt));

		as_metadata_add_component (metad, cpt);
	}

	cpts_a_xml = as_metadata_components_to_catalog (metad, AS_FORMAT_KIND_XML, &error);
	g_assert_no_error (error);

	as_metadata_clear_components (metad);
	for (i = 0; i < cpts_b->len; i++) {
		AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (cpts_b, i));
		/* we ignore keywords for now */
		as_component_clear_keywords (cpt, "C");
		/* FIXME: And languages, because their ordering on serialization is random. */
		g_hash_table_remove_all (as_component_get_languages_table (cpt));

		as_metadata_add_component (metad, cpt);
	}

	cpts_b_xml = as_metadata_components_to_catalog (metad, AS_FORMAT_KIND_XML, &error);
	g_assert_no_error (error);

	g_assert_true (as_test_compare_lines (cpts_a_xml, cpts_b_xml));
}

/**
 * test_cache:
 *
 * Test if cache file (de)serialization works.
 */
static void
test_cache (void)
{
	g_autoptr(GPtrArray) xml_files = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AsMetadata) mdata = NULL;
	g_autoptr(AsCache) cache = NULL;
	g_autoptr(GPtrArray) cpts_pre = NULL;
	g_autoptr(AsComponentBox) cpts_post = NULL;
	gboolean ret;
	g_autofree gchar *mdata_dir = NULL;
	g_autofree gchar *xmldata_precache = NULL;
	g_autofree gchar *xmldata_postcache = NULL;
	g_autofree gchar *cache_testpath = g_build_filename (cache_dummy_dir, "ctest", NULL);

	mdata_dir = g_build_filename (datadir, "catalog", "xml", NULL);

	xml_files = as_utils_find_files_matching (mdata_dir, "*.xml", FALSE, &error);
	g_assert_no_error (error);
	g_assert_nonnull (xml_files);

	mdata = as_metadata_new ();
	as_metadata_set_locale (mdata, "C");
	as_metadata_set_format_style (mdata, AS_FORMAT_STYLE_CATALOG);

	for (guint i = 0; i < xml_files->len; i++) {
		g_autoptr(GFile) file = NULL;
		const gchar *fname = g_ptr_array_index (xml_files, i);

		if (g_str_has_suffix (fname, "merges.xml") ||
		    g_str_has_suffix (fname, "suggestions.xml"))
			continue;

		file = g_file_new_for_path (fname);
		ret = as_metadata_parse_file (mdata, file, AS_FORMAT_KIND_XML, &error);
		g_assert_no_error (error);
		g_assert_true (ret);
	}

	cpts_pre = g_ptr_array_new_with_free_func (g_object_unref);
	for (guint i = 0; i < as_component_box_len (as_metadata_get_components (mdata)); i++) {
		AsComponent *cpt = as_component_box_index (as_metadata_get_components (mdata), i);

		if (g_strcmp0 (as_component_get_id (cpt), "org.example.DeleteMe") == 0)
			continue;

		/* keywords are not cached explicitly, they are stored in the search terms list instead. Therefore, we don't
		 * serialize them here */
		as_component_clear_keywords (cpt, NULL);

		/* FIXME: language lists are not deterministic yet, so we ignore them for now */
		g_hash_table_remove_all (as_component_get_languages_table (cpt));

		g_ptr_array_add (cpts_pre, g_object_ref (cpt));
	}
	g_assert_cmpint (cpts_pre->len, ==, 20);

	/* generate XML of the components added to the cache */
	as_metadata_clear_components (mdata);
	as_sort_components (cpts_pre);
	for (guint i = 0; i < cpts_pre->len; i++) {
		AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (cpts_pre, i));
		as_metadata_add_component (mdata, cpt);
	}
	xmldata_precache = as_metadata_components_to_catalog (mdata, AS_FORMAT_KIND_XML, &error);
	g_assert_no_error (error);

	/* create new cache for writing */
	cache = as_cache_new ();
	as_cache_set_locale (cache, "C");
	as_cache_set_locations (cache, cache_testpath, cache_testpath);

	/* add data */
	ret = as_cache_set_contents_for_path (cache, cpts_pre, mdata_dir, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* new cache for loading */
	g_clear_pointer (&cache, g_object_unref);
	cache = as_cache_new ();
	as_cache_set_locale (cache, "C");
	as_cache_set_locations (cache, cache_testpath, cache_testpath);

	/* ensure we get the same result back that we cached before */
	as_cache_load_section_for_path (cache, mdata_dir, NULL, NULL);

	cpts_post = as_cache_get_components_all (cache, &error);
	g_assert_no_error (error);
	g_assert_cmpint (as_component_box_len (cpts_post), ==, 20);
	as_assert_component_lists_equal (as_component_box_as_array (cpts_post), cpts_pre);

	/* generate XML of the components retrieved from cache */
	as_metadata_clear_components (mdata);
	as_component_box_sort (cpts_post);
	for (guint i = 0; i < as_component_box_len (cpts_post); i++) {
		AsComponent *cpt = as_component_box_index (cpts_post, i);
		as_metadata_add_component (mdata, cpt);
	}

	xmldata_postcache = as_metadata_components_to_catalog (mdata, AS_FORMAT_KIND_XML, &error);
	g_assert_no_error (error);

	g_assert_true (as_test_compare_lines (xmldata_precache, xmldata_postcache));

	/* cleanup */
	as_utils_delete_dir_recursive (cache_testpath);
}

/**
 * test_cache_extends_cycle:
 *
 * Test that components extending each other in a cycle do not send us into
 * infinite recursion when addons are resolved while reading the cache.
 */
static void
test_cache_extends_cycle (void)
{
	g_autoptr(AsCache) cache = NULL;
	g_autoptr(GPtrArray) cpts = NULL;
	g_autoptr(AsComponentBox) results = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ret;
	g_autofree gchar *mdata_dir = g_build_filename (datadir, "catalog", "xml", NULL);
	g_autofree gchar *cache_testpath = g_build_filename (cache_dummy_dir, "cyctest", NULL);
	const gchar *cids[] = { "org.example.CycleA",
				"org.example.CycleB",
				"org.example.CycleSelf",
				"org.example.App",
				"org.example.App.Addon" };

	cpts = g_ptr_array_new_with_free_func (g_object_unref);
	for (guint i = 0; i < G_N_ELEMENTS (cids); i++) {
		AsComponent *cpt = as_component_new ();
		as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
		as_component_set_id (cpt, cids[i]);
		as_component_set_name (cpt, cids[i], "C");
		g_ptr_array_add (cpts, cpt);
	}

	/* The first two components extend each other, the third one extends itself.
	 * None of that is valid metadata - the validator rejects it - but we read
	 * data that nobody has validated, so we must not fall over it. */
	as_component_add_extends (g_ptr_array_index (cpts, 0), cids[1]);
	as_component_add_extends (g_ptr_array_index (cpts, 1), cids[0]);
	as_component_add_extends (g_ptr_array_index (cpts, 2), cids[2]);

	/* the last component is a regular addon of the one before it */
	as_component_set_kind (g_ptr_array_index (cpts, 4), AS_COMPONENT_KIND_ADDON);
	as_component_add_extends (g_ptr_array_index (cpts, 4), cids[3]);

	cache = as_cache_new ();
	as_cache_set_locale (cache, "C");
	as_cache_set_resolve_addons (cache, TRUE);
	as_cache_set_locations (cache, cache_testpath, cache_testpath);

	ret = as_cache_set_contents_for_path (cache, cpts, mdata_dir, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* new cache for loading */
	g_clear_pointer (&cache, g_object_unref);
	cache = as_cache_new ();
	as_cache_set_locale (cache, "C");
	as_cache_set_resolve_addons (cache, TRUE);
	as_cache_set_locations (cache, cache_testpath, cache_testpath);
	as_cache_load_section_for_path (cache, mdata_dir, NULL, NULL);

	results = as_cache_get_components_all (cache, &error);
	g_assert_no_error (error);
	g_assert_cmpint (as_component_box_len (results), ==, G_N_ELEMENTS (cids));

	for (guint i = 0; i < as_component_box_len (results); i++) {
		AsComponent *cpt = as_component_box_index (results, i);
		GPtrArray *addons = as_component_get_addons (cpt);

		if (g_strcmp0 (as_component_get_id (cpt), cids[3]) == 0) {
			/* the regular addon association must still be resolved */
			g_assert_cmpint (addons->len, ==, 1);
			g_assert_cmpstr (as_component_get_id (g_ptr_array_index (addons, 0)),
					 ==,
					 cids[4]);
		} else {
			/* everything else is an extension itself and gets no addons */
			g_assert_cmpint (addons->len, ==, 0);
		}
	}

	/* cleanup */
	as_utils_delete_dir_recursive (cache_testpath);
}

/**
 * test_pool_read:
 *
 * Test reading information from the metadata pool.
 */
static void
test_pool_read (void)
{
	g_autoptr(AsPool) dpool = NULL;
	g_autoptr(AsComponentBox) all_cpts = NULL;
	g_autoptr(AsComponentBox) result = NULL;
	g_autoptr(GPtrArray) categories = NULL;
	g_autoptr(AsComponent) cpt_a = NULL;
	AsComponent *cpt_s = NULL;
	gchar **strv;
	AsReleaseList *rels;
	AsRelease *rel;
	GPtrArray *artifacts;
	AsBundle *bundle;
	g_autoptr(GError) error = NULL;

	/* load sample data */
	dpool = test_get_sampledata_pool (FALSE);

	as_pool_load (dpool, NULL, &error);
	g_assert_no_error (error);

	/* enusre DeleteMe component was removed via its remove-component merge request */
	result = as_pool_get_components_by_id (dpool, "org.example.DeleteMe");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);

	/* check total pool component count */
	all_cpts = as_pool_get_components (dpool);
	g_assert_nonnull (all_cpts);
	g_assert_cmpint (as_component_box_len (all_cpts), ==, 20);

	/* generic tests */
	result = as_pool_search (dpool, "kig");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	cpt_s = as_component_box_index (result, 0);
	g_assert_cmpstr (as_component_get_pkgnames (cpt_s)[0], ==, "kig");
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_search (dpool, "web");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_search (dpool, "logic");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 2);
	g_clear_pointer (&result, g_object_unref);

	/* search for mixed-case strings */
	result = as_pool_search (dpool, "bIoChemistrY");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* test searching for multiple words */
	result = as_pool_search (dpool, "scalable graphics");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* test searching for multiple words, multiple results */
	result = as_pool_search (dpool, "strategy game");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 2);
	g_clear_pointer (&result, g_object_unref);

	/* we return all components if the search string is too short */
	result = as_pool_search (dpool, "s");
	g_assert_cmpint (as_component_box_len (result), ==, 20);
	g_clear_pointer (&result, g_object_unref);

	strv = g_strsplit ("Science", ";", 0);
	result = as_pool_get_components_by_categories (dpool, strv);
	g_strfreev (strv);
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 3);
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_get_components_by_provided_item (dpool,
							  AS_PROVIDED_KIND_BINARY,
							  "inkscape");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	cpt_s = as_component_box_index (result, 0);

	g_assert_cmpstr (as_component_get_name (cpt_s), ==, "Inkscape");
	g_assert_cmpstr (as_component_get_url (cpt_s, AS_URL_KIND_HOMEPAGE),
			 ==,
			 "https://inkscape.org/");
	g_assert_cmpstr (as_component_get_url (cpt_s, AS_URL_KIND_FAQ),
			 ==,
			 "https://inkscape.org/learn/faq/");

	g_clear_pointer (&result, g_object_unref);

	/* modalias provided items support wildcard matching */
	result = as_pool_get_components_by_provided_item (dpool,
							  AS_PROVIDED_KIND_MODALIAS,
							  "usb:v1130p0202d0001");
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	cpt_s = as_component_box_index (result, 0);
	g_assert_cmpstr (as_component_get_id (cpt_s), ==, "org.example.TestApp");
	g_clear_pointer (&result, g_object_unref);

	/* an exact match on the stored pattern itself must work as well */
	result = as_pool_get_components_by_provided_item (dpool,
							  AS_PROVIDED_KIND_MODALIAS,
							  "usb:v1130p0202d*");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* an unrelated modalias must not match */
	result = as_pool_get_components_by_provided_item (dpool,
							  AS_PROVIDED_KIND_MODALIAS,
							  "usb:v9999p0000d0");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);

	/* by bundle ID */
	result = as_pool_get_components_by_bundle_id (dpool,
						      AS_BUNDLE_KIND_FLATPAK,
						      "app/org.neverball.Neverball/",
						      TRUE);
	print_cptbox (result);
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* test a component in a different file, with no package but a bundle instead */
	cpt_a = _as_get_single_component_by_cid (dpool, "org.neverball.Neverball");
	g_assert_nonnull (cpt_a);

	g_assert_cmpstr (as_component_get_name (cpt_a), ==, "Neverball");
	g_assert_cmpstr (as_component_get_url (cpt_a, AS_URL_KIND_HOMEPAGE),
			 ==,
			 "http://neverball.org/");
	bundle = as_component_get_bundle (cpt_a, AS_BUNDLE_KIND_FLATPAK);
	g_assert_nonnull (bundle);
	g_assert_cmpstr (as_bundle_get_id (bundle),
			 ==,
			 "app/org.neverball.Neverball/x86_64/stable");

	rels = as_component_get_releases_plain (cpt_a);
	g_assert_cmpint (as_release_list_len (rels), ==, 2);

	rel = as_release_list_index (rels, 0);
	g_assert_cmpstr (as_release_get_version (rel), ==, "1.6.1");
	g_assert_cmpuint (as_release_get_timestamp (rel), ==, 123465888);
	g_assert_true (as_release_get_urgency (rel) == AS_URGENCY_KIND_LOW);

	artifacts = as_release_get_artifacts (rel);
	g_assert_cmpint (artifacts->len, ==, 2);
	for (guint i = 0; i < artifacts->len; i++) {
		AsArtifact *artifact = AS_ARTIFACT (g_ptr_array_index (artifacts, i));
		if (as_artifact_get_kind (artifact) == AS_ARTIFACT_KIND_BINARY) {
			g_assert_cmpuint (as_artifact_get_size (artifact, AS_SIZE_KIND_DOWNLOAD),
					  ==,
					  112358);
			g_assert_cmpuint (as_artifact_get_size (artifact, AS_SIZE_KIND_INSTALLED),
					  ==,
					  42424242);
		}
	}

	rel = as_release_list_index (rels, 1);
	g_assert_cmpstr (as_release_get_version (rel), ==, "1.6.0");
	g_assert_cmpuint (as_release_get_timestamp (rel), ==, 123456789);

	/* check categorization */
	categories = as_get_default_categories (TRUE);
	as_utils_sort_components_into_categories (as_component_box_as_array (all_cpts),
						  categories,
						  FALSE);
	for (guint i = 0; i < categories->len; i++) {
		const gchar *cat_id;
		gint cpt_count;
		AsCategory *cat = AS_CATEGORY (g_ptr_array_index (categories, i));

		cat_id = as_category_get_id (cat);
		cpt_count = as_category_get_components (cat)->len;

		if (g_strcmp0 (cat_id, "communication") == 0)
			g_assert_cmpint (cpt_count, ==, 3);
		else if (g_strcmp0 (cat_id, "utilities") == 0)
			g_assert_cmpint (cpt_count, ==, 3);
		else if (g_strcmp0 (cat_id, "audio-video") == 0)
			g_assert_cmpint (cpt_count, ==, 0);
		else if (g_strcmp0 (cat_id, "developer-tools") == 0)
			g_assert_cmpint (cpt_count, ==, 2);
		else if (g_strcmp0 (cat_id, "education") == 0)
			g_assert_cmpint (cpt_count, ==, 4);
		else if (g_strcmp0 (cat_id, "games") == 0)
			g_assert_cmpint (cpt_count, ==, 4);
		else if (g_strcmp0 (cat_id, "graphics") == 0)
			g_assert_cmpint (cpt_count, ==, 1);
		else if (g_strcmp0 (cat_id, "office") == 0)
			g_assert_cmpint (cpt_count, ==, 0);
		else if (g_strcmp0 (cat_id, "addons") == 0)
			g_assert_cmpint (cpt_count, ==, 0);
		else if (g_strcmp0 (cat_id, "science") == 0)
			g_assert_cmpint (cpt_count, ==, 3);
		else {
			g_error ("Unhandled category: %s", cat_id);
			g_assert_not_reached ();
		}

		if (g_strcmp0 (cat_id, "graphics") == 0) {
			AsComponent *tmp_cpt = g_ptr_array_index (as_category_get_components (cat),
								  0);
			g_assert_cmpstr (as_component_get_id (tmp_cpt),
					 ==,
					 "org.inkscape.Inkscape");
		}
	}

	/* test fetching components by launchable */
	result = as_pool_get_components_by_launchable (dpool,
						       AS_LAUNCHABLE_KIND_DESKTOP_ID,
						       "linuxdcpp.desktop");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_get_components_by_launchable (dpool,
						       AS_LAUNCHABLE_KIND_DESKTOP_ID,
						       "inkscape.desktop");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	cpt_s = as_component_box_index (result, 0);
	g_assert_cmpstr (as_component_get_id (cpt_s), ==, "org.inkscape.Inkscape");
	g_clear_pointer (&result, g_object_unref);

	g_assert_false (as_pool_is_empty (dpool));
}

/**
 * test_pool_read_async_ready_cb:
 *
 * Callback invoked by test_pool_read_async()
 */
static void
test_pool_read_async_ready_cb (AsPool *pool, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AsComponentBox) all_cpts = NULL;

	g_debug ("AsPool-Async-Load: Received ready callback.");
	as_pool_load_finish (pool, result, &error);
	g_assert_no_error (error);

	g_debug ("AsPool-Async-Load: Checking component count (after ready)");

	/* check total retrieved component count */
	all_cpts = as_pool_get_components (pool);
	g_assert_nonnull (all_cpts);
	g_assert_cmpint (as_component_box_len (all_cpts), ==, 20);

	/* we received the callback, so quit the loop */
	as_test_loop_quit ();
}

/**
 * test_log_allow_warnings:
 *
 * Some warnings emitted when querying the pool while it is being loaded
 * are important, but we specifically want to ignore them for this
 * particular test case.
 */
static gboolean
test_log_allow_warnings (const gchar *log_domain,
			 GLogLevelFlags log_level,
			 const gchar *message,
			 gpointer user_data)
{
	return ((log_level & G_LOG_LEVEL_MASK) <= G_LOG_LEVEL_CRITICAL);
}

/**
 * test_pool_read_async:
 *
 * Test reading information from the metadata pool asynchronously.
 */
static void
test_pool_read_async (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) result = NULL;

	/* load sample data */
	pool = test_get_sampledata_pool (FALSE);
	as_pool_add_flags (pool, AS_POOL_FLAG_RESOLVE_ADDONS);

	g_debug ("AsPool-Async-Load: Requesting pool data loading.");
	_test_loop = g_main_loop_new (NULL, FALSE);
	as_pool_load_async (pool,
			    NULL, /* cancellable */
			    (GAsyncReadyCallback) test_pool_read_async_ready_cb,
			    NULL);

	g_debug ("AsPool-Async-Load: Searching for components (immediately)");

	/* ignore some warnings by the following functions
	 * (they may complain, as the cache isn't loaded yet) */
	g_test_log_set_fatal_handler (test_log_allow_warnings, NULL);

	result = as_pool_search (pool, "web");
	if (as_component_box_len (result) != 0 && as_component_box_len (result) != 1) {
		g_warning ("Invalid number of components retrieved: %i",
			   as_component_box_len (result));
		g_assert_not_reached ();
	}
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_get_components (pool);
	g_assert_nonnull (result);
	if (as_component_box_len (result) != 0 && as_component_box_len (result) != 20) {
		g_warning ("Invalid number of components retrieved: %i",
			   as_component_box_len (result));
		g_assert_not_reached ();
	}
	g_clear_pointer (&result, g_object_unref);

	/* wait for the callback to be run (unless it already has!) */
	if (_test_loop != NULL)
		g_main_loop_run (_test_loop);
	g_clear_pointer (&_test_loop, g_object_unref);

	/* reset handler */
	g_test_log_set_fatal_handler (NULL, NULL);

	g_debug ("AsPool-Async-Load: Checking component count (after loaded)");
	result = as_pool_get_components (pool);
	g_assert_nonnull (result);
	g_assert_cmpint (as_component_box_len (result), ==, 20);
	g_clear_pointer (&result, g_object_unref);
}

static void
test_pool_count_changed_cb (AsPool *pool, guint *count)
{
	(*count)++;
}

static void
test_pool_changed_async_ready_cb (AsPool *pool, GAsyncResult *result, guint *count)
{
	g_autoptr(GError) error = NULL;

	/* ::changed must have been emitted before we are called */
	g_assert_cmpint (*count, ==, 1);

	g_assert_true (as_pool_load_finish (pool, result, &error));
	g_assert_no_error (error);

	as_test_loop_quit ();
}

/**
 * test_pool_changed_signal:
 *
 * Test that the pool emits ::changed whenever its contents were modified.
 */
static void
test_pool_changed_signal (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(GError) error = NULL;
	guint count = 0;
	gboolean ret;

	pool = test_get_sampledata_pool (FALSE);
	g_signal_connect (pool, "changed", G_CALLBACK (test_pool_count_changed_cb), &count);

	/* clearing an empty pool changes nothing */
	as_pool_clear (pool);
	g_assert_cmpint (count, ==, 0);

	/* loading emits exactly once, the internal clear does not emit */
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (count, ==, 1);

	/* clearing a filled pool emits */
	count = 0;
	as_pool_clear (pool);
	g_assert_cmpint (count, ==, 1);
	g_assert_true (as_pool_is_empty (pool));

	/* adding components emits */
	count = 0;
	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.freedesktop.FooBar");
	as_component_set_name (cpt, "A fooish bar", "C");
	as_component_set_summary (cpt, "Foo the bar.", "C");
	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (count, ==, 1);

	/* async loading emits once in our context, before our callback runs */
	count = 0;
	_test_loop = g_main_loop_new (NULL, FALSE);
	as_pool_load_async (pool,
			    NULL, /* cancellable */
			    (GAsyncReadyCallback) test_pool_changed_async_ready_cb,
			    &count);
	g_assert_cmpint (count, ==, 0);
	if (_test_loop != NULL)
		g_main_loop_run (_test_loop);
	g_assert_cmpint (count, ==, 1);
}

/**
 * test_merge_components:
 *
 * Test merging of component data via the "merge" pseudo-component.
 */
static void
test_merge_components (void)
{
	g_autoptr(AsPool) dpool = NULL;
	g_autoptr(AsComponent) cpt = NULL;
	GPtrArray *suggestions;
	AsSuggested *suggested;
	GPtrArray *cpt_ids;
	g_autoptr(GError) error = NULL;

	/* load the data pool with sample data */
	dpool = test_get_sampledata_pool (FALSE);
	as_pool_load (dpool, NULL, &error);
	g_assert_no_error (error);

	/* test injection of suggests tags */
	cpt = _as_get_single_component_by_cid (dpool, "links2.desktop");
	g_assert_nonnull (cpt);

	suggestions = as_component_get_suggested (cpt);
	suggested = AS_SUGGESTED (g_ptr_array_index (suggestions, 0));
	g_assert_cmpint (suggestions->len, ==, 1);
	g_assert_cmpint (as_suggested_get_kind (suggested), ==, AS_SUGGESTED_KIND_HEURISTIC);

	cpt_ids = as_suggested_get_ids (suggested);
	g_assert_cmpint (cpt_ids->len, ==, 2);
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (cpt_ids, 0), ==, "org.example.test1");
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (cpt_ids, 1), ==, "org.example.test2");
	g_clear_pointer (&cpt, g_object_unref);

	cpt = _as_get_single_component_by_cid (dpool, "literki.desktop");
	g_assert_nonnull (cpt);
	suggestions = as_component_get_suggested (cpt);
	suggested = AS_SUGGESTED (g_ptr_array_index (suggestions, 0));
	g_assert_cmpint (suggestions->len, ==, 1);
	g_assert_cmpint (as_suggested_get_kind (suggested), ==, AS_SUGGESTED_KIND_HEURISTIC);

	cpt_ids = as_suggested_get_ids (suggested);
	g_assert_cmpint (cpt_ids->len, ==, 2);
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (cpt_ids, 0), ==, "org.example.test3");
	g_assert_cmpstr ((const gchar *) g_ptr_array_index (cpt_ids, 1), ==, "org.example.test4");
	g_clear_pointer (&cpt, g_object_unref);

	/* test if names get overridden */
	cpt = _as_get_single_component_by_cid (dpool, "kiki.desktop");
	g_assert_nonnull (cpt);
	g_assert_cmpstr (as_component_get_name (cpt), ==, "Kiki (name changed by merge)");
}

#ifdef HAVE_STEMMING
/**
 * test_search_stemming:
 *
 * Test if stemming works as expected.
 */
static void
test_search_stemming (void)
{
	gchar *tmp;
	AsStemmer *stemmer = as_stemmer_get ("en");

	tmp = as_stemmer_stem (stemmer, "calculator");
	g_assert_cmpstr (tmp, ==, "calcul");
	g_free (tmp);

	tmp = as_stemmer_stem (stemmer, "gimping");
	g_assert_cmpstr (tmp, ==, "gimp");
	g_free (tmp);
}

/**
 * test_search_stemming_cache:
 *
 * Test that the stem cache returns the same stems as the stemmer,
 * also when the language changes while the cache is held.
 */
static void
test_search_stemming_cache (void)
{
	AsStemmer *stemmer;
	g_autofree gchar *en_plain = NULL;
	g_autofree gchar *de_plain = NULL;
	g_autofree gchar *en_cached = NULL;
	g_autofree gchar *en_cached_again = NULL;
	g_autofree gchar *de_cached = NULL;

	stemmer = as_stemmer_get ("en");
	en_plain = as_stemmer_stem (stemmer, "spielen");
	stemmer = as_stemmer_get ("de");
	de_plain = as_stemmer_stem (stemmer, "spielen");
	/* we need a word that is stemmed differently in both languages */
	g_assert_cmpstr (en_plain, !=, de_plain);

	stemmer = as_stemmer_get ("en");
	as_stemmer_cache_hold (stemmer);
	as_stemmer_cache_hold (stemmer);
	en_cached = as_stemmer_stem (stemmer, "spielen");
	en_cached_again = as_stemmer_stem (stemmer, "spielen");
	g_assert_cmpstr (en_cached, ==, en_plain);
	g_assert_cmpstr (en_cached_again, ==, en_plain);

	/* the cache is still held once, and must not give us the English stem */
	as_stemmer_cache_release (stemmer);
	stemmer = as_stemmer_get ("de");
	de_cached = as_stemmer_stem (stemmer, "spielen");
	g_assert_cmpstr (de_cached, ==, de_plain);
	as_stemmer_cache_release (stemmer);
}
#endif

/**
 * test_pool_empty:
 *
 * Test if working on a fresh, empty pool works.
 */
static void
test_pool_empty (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) result = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(GError) error = NULL;
	AsComponent *cpt = NULL;
	gboolean ret;

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_reset_extra_data_locations (pool);
	as_pool_set_locale (pool, "C");

	/* test reading from the pool when it wasn't loaded yet */
	result = as_pool_get_components_by_id (pool, "org.example.NotThere");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);

	result = as_pool_search (pool, "web");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);

	/* create dummy app to add */
	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.freedesktop.FooBar");
	as_component_set_name (cpt, "A fooish bar", "C");
	as_component_set_summary (cpt, "Foo the bar.", "C");

	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_object_unref (cpt);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* try to retrieve the dummy component */
	result = as_pool_search (pool, "foo");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	cpt = as_component_box_index (result, 0);
	g_assert_cmpstr (as_component_get_id (cpt), ==, "org.freedesktop.FooBar");
	g_clear_pointer (&result, g_object_unref);
}

/**
 * test_pool_add_cpt_simple:
 *
 * Add a simple component to the pool.
 */
static void
test_pool_add_cpt_simple (AsPool *pool, const gchar *cid, const gchar *name, const gchar *extends)
{
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ret;

	cpt = as_component_new ();
	as_component_set_kind (cpt,
			       extends == NULL ? AS_COMPONENT_KIND_DESKTOP_APP
					       : AS_COMPONENT_KIND_ADDON);
	as_component_set_id (cpt, cid);
	as_component_set_name (cpt, name, "C");
	as_component_set_summary (cpt, "Added by the API user.", "C");
	if (extends != NULL)
		as_component_add_extends (cpt, extends);

	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
}

/**
 * test_pool_add_components_repeated:
 *
 * Test adding components to the pool multiple times, without clearing it in between.
 */
static void
test_pool_add_components_repeated (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	AsComponent *cpt;

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_reset_extra_data_locations (pool);
	as_pool_set_locale (pool, "C");
	as_pool_add_flags (pool, AS_POOL_FLAG_RESOLVE_ADDONS);

	/* components that were added earlier are kept */
	test_pool_add_cpt_simple (pool, "org.example.First", "Wombat", NULL);
	test_pool_add_cpt_simple (pool, "org.example.Second", "Second", NULL);
	test_pool_add_cpt_simple (pool, "org.example.First.addon", "Addon", "org.example.First");

	cbox = as_pool_get_components (pool);
	g_assert_cmpint (as_component_box_len (cbox), ==, 3);
	g_clear_object (&cbox);

	cbox = as_pool_get_components_by_id (pool, "org.example.First");
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);
	cpt = as_component_box_index (cbox, 0);
	g_assert_cmpstr (as_component_get_name (cpt), ==, "Wombat");
	g_assert_cmpint (as_component_get_addons (cpt)->len, ==, 1);
	g_clear_object (&cbox);

	/* adding a component again replaces the previous one, no trace of it must be left */
	test_pool_add_cpt_simple (pool, "org.example.First", "Quokka", NULL);

	cbox = as_pool_get_components (pool);
	g_assert_cmpint (as_component_box_len (cbox), ==, 3);
	g_clear_object (&cbox);
	cbox = as_pool_search (pool, "wombat");
	g_assert_cmpint (as_component_box_len (cbox), ==, 0);
	g_clear_object (&cbox);
	cbox = as_pool_search (pool, "quokka");
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);
	cpt = as_component_box_index (cbox, 0);
	g_assert_cmpstr (as_component_get_name (cpt), ==, "Quokka");
	g_assert_cmpint (as_component_get_addons (cpt)->len, ==, 1);
}

/**
 * test_pool_search_non_ascii:
 *
 * Test searching for keyword and description text with non-ASCII characters.
 */
static void
test_pool_search_non_ascii (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ret;

	/* we expect these to match the same way, independent of case, accents and ligatures */
	const gchar *terms[] = {
		"éditeur", "editeur", "ÉDITEUR", "filtre", "ärger", "arger", NULL,
	};

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_reset_extra_data_locations (pool);
	as_pool_set_locale (pool, "C");

	/* the hyphens are important here, they make us tokenize these values differently */
	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.example.TextTool");
	as_component_set_name (cpt, "Text Tool", "C");
	as_component_set_summary (cpt, "Edit some text", "C");
	as_component_set_description (
	    cpt,
	    "<p>Un éditeur de texte multi-plateforme avec des ﬁltres utiles.</p>",
	    "C");
	as_component_add_keyword (cpt, "Ärger-Werkzeug", "C");

	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	for (guint i = 0; terms[i] != NULL; i++) {
		g_autoptr(AsComponentBox) result = NULL;

		g_test_message ("Searching for: %s", terms[i]);
		result = as_pool_search (pool, terms[i]);
		g_assert_cmpint (as_component_box_len (result), ==, 1);
		g_assert_cmpstr (as_component_get_id (as_component_box_index (result, 0)),
				 ==,
				 "org.example.TextTool");
	}
}

/**
 * test_pool_search_description_words:
 *
 * Test that every word of a description that also contains hyphens can be found,
 * including the first one of a paragraph or list item and words after a line break.
 */
static void
test_pool_search_description_words (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ret;

	const gchar *terms[] = {
		"wonderful", "sketching", "gradients", "drag", "options", NULL,
	};

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_reset_extra_data_locations (pool);
	as_pool_set_locale (pool, "C");

	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.example.PaintTool");
	as_component_set_name (cpt, "Paint Tool", "C");
	as_component_set_summary (cpt, "Paint some pictures", "C");
	as_component_set_description (cpt,
				      "<p>Wonderful all-in-one\nsketching app.</p>"
				      "<ul><li>Gradients with click-and-drag</li>"
				      "<li>Lots of (options)</li></ul>",
				      "C");

	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	for (guint i = 0; terms[i] != NULL; i++) {
		g_autoptr(AsComponentBox) result = NULL;

		g_test_message ("Searching for: %s", terms[i]);
		result = as_pool_search (pool, terms[i]);
		g_assert_cmpint (as_component_box_len (result), ==, 1);
		g_assert_cmpstr (as_component_get_id (as_component_box_index (result, 0)),
				 ==,
				 "org.example.PaintTool");
	}
}

/**
 * test_pool_extra_location_full:
 *
 * Test explicit scope/origin for extra locations, and that an uncompressed
 * duplicate of a compressed catalog file is ignored.
 */
static void
test_pool_extra_location_full (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *src_fname = NULL;
	g_autofree gchar *xml_fname = NULL;
	g_autofree gchar *gz_fname = NULL;
	g_autofree gchar *xml_data = NULL;
	g_autoptr(GFile) gz_file = NULL;
	g_autoptr(GFileOutputStream) fos = NULL;
	g_autoptr(GOutputStream) cos = NULL;
	g_autoptr(GZlibCompressor) compressor = NULL;
	gboolean ret;

	tmpdir = g_dir_make_tmp ("as-pool-extra-XXXXXX", &error);
	g_assert_no_error (error);

	/* valid data, compressed */
	src_fname = g_build_filename (datadir, "catalog", "xml", "foobar-1.xml", NULL);
	g_assert_true (g_file_get_contents (src_fname, &xml_data, NULL, &error));
	g_assert_no_error (error);

	gz_fname = g_build_filename (tmpdir, "data.xml.gz", NULL);
	gz_file = g_file_new_for_path (gz_fname);
	fos = g_file_create (gz_file, G_FILE_CREATE_NONE, NULL, &error);
	g_assert_no_error (error);
	compressor = g_zlib_compressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP, -1);
	cos = g_converter_output_stream_new (G_OUTPUT_STREAM (fos), G_CONVERTER (compressor));
	g_assert_true (
	    g_output_stream_write_all (cos, xml_data, strlen (xml_data), NULL, NULL, &error));
	g_assert_no_error (error);
	g_assert_true (g_output_stream_close (cos, NULL, &error));
	g_assert_no_error (error);

	/* uncompressed "copy" with different content - must be skipped in favor of the compressed file */
	xml_fname = g_build_filename (tmpdir, "data.xml", NULL);
	g_assert_true (g_file_set_contents (
	    xml_fname,
	    "<components version=\"1.0\" origin=\"test\"><component type=\"desktop-application\">"
	    "<id>org.example.Uncompressed</id><name>Uncompressed</name><summary>Nope</summary>"
	    "</component></components>",
	    -1,
	    &error));
	g_assert_no_error (error);

	pool = as_pool_new ();
	as_pool_set_locale (pool, "C");
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_set_flags (pool, AS_POOL_FLAG_IGNORE_CACHE_AGE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_add_extra_data_location_full (pool,
					      tmpdir,
					      AS_FORMAT_STYLE_CATALOG,
					      AS_COMPONENT_SCOPE_USER,
					      "my-remote");

	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	cbox = as_pool_get_components (pool);
	g_assert_cmpint (as_component_box_len (cbox), >, 0);
	for (guint i = 0; i < as_component_box_len (cbox); i++) {
		AsComponent *cpt = as_component_box_index (cbox, i);
		g_assert_cmpstr (as_component_get_origin (cpt), ==, "my-remote");
		g_assert_cmpint (as_component_get_scope (cpt), ==, AS_COMPONENT_SCOPE_USER);
	}
	g_clear_object (&cbox);

	cbox = as_pool_get_components_by_id (pool, "org.example.Uncompressed");
	g_assert_cmpint (as_component_box_len (cbox), ==, 0);

	g_assert_cmpint (g_unlink (xml_fname), ==, 0);
	g_assert_cmpint (g_unlink (gz_fname), ==, 0);
	g_assert_cmpint (g_rmdir (tmpdir), ==, 0);
}

static void
monitor_test_cb (AsFileMonitor *mon, const gchar *filename, guint *cnt)
{
	(*cnt)++;
}

/**
 * test_filemonitor_dir:
 */
static void
test_filemonitor_dir (void)
{
	gboolean ret;
	guint cnt_added = 0;
	guint cnt_removed = 0;
	guint cnt_changed = 0;
	g_autoptr(AsFileMonitor) mon = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *tmpdir = "/tmp/as-monitor-test/usr/share/appstream/xml";
	g_autofree gchar *tmpfile = NULL;
	g_autofree gchar *tmpfile_new = NULL;
	g_autofree gchar *cmd_touch = NULL;

	/* cleanup */
	ret = as_utils_delete_dir_recursive (tmpdir);
	g_assert_true (ret);
	g_assert_true (!g_file_test (tmpdir, G_FILE_TEST_EXISTS));

	/* create directory */
	g_mkdir_with_parents (tmpdir, 0700);

	/* prepare */
	tmpfile = g_build_filename (tmpdir, "test.txt", NULL);
	tmpfile_new = g_build_filename (tmpdir, "newtest.txt", NULL);
	g_remove (tmpfile);
	g_remove (tmpfile_new);

	g_assert_true (!g_file_test (tmpfile, G_FILE_TEST_EXISTS));
	g_assert_true (!g_file_test (tmpfile_new, G_FILE_TEST_EXISTS));

	mon = as_file_monitor_new ();
	g_signal_connect (mon, "added", G_CALLBACK (monitor_test_cb), &cnt_added);
	g_signal_connect (mon, "removed", G_CALLBACK (monitor_test_cb), &cnt_removed);
	g_signal_connect (mon, "changed", G_CALLBACK (monitor_test_cb), &cnt_changed);

	/* add watch */
	ret = as_file_monitor_add_directory (mon, tmpdir, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* touch file */
	cmd_touch = g_strdup_printf ("touch %s", tmpfile);
	ret = g_spawn_command_line_sync (cmd_touch, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 1);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* just change the mtime */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_spawn_command_line_sync (cmd_touch, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 1);

	/* delete it */
	cnt_added = cnt_removed = cnt_changed = 0;
	g_unlink (tmpfile);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 1);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* save a new file with temp copy */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_file_set_contents (tmpfile, "foo", -1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 1);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* modify file with temp copy */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_file_set_contents (tmpfile, "bar", -1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 1);

	/* rename the file */
	cnt_added = cnt_removed = cnt_changed = 0;
	g_assert_cmpint (g_rename (tmpfile, tmpfile_new), ==, 0);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 1);
	g_assert_cmpint (cnt_removed, ==, 1);
	g_assert_cmpint (cnt_changed, ==, 0);

	g_unlink (tmpfile);
	g_unlink (tmpfile_new);

	/* cleanup */
	as_utils_delete_dir_recursive (tmpdir);
}

/**
 * test_filemonitor_file:
 */
static void
test_filemonitor_file (void)
{
	gboolean ret;
	guint cnt_added = 0;
	guint cnt_removed = 0;
	guint cnt_changed = 0;
	g_autoptr(AsFileMonitor) mon = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *tmpfile = "/tmp/one.txt";
	const gchar *tmpfile_new = "/tmp/two.txt";
	g_autofree gchar *cmd_touch = NULL;

	g_remove (tmpfile);
	g_remove (tmpfile_new);
	g_assert_true (!g_file_test (tmpfile, G_FILE_TEST_EXISTS));
	g_assert_true (!g_file_test (tmpfile_new, G_FILE_TEST_EXISTS));

	mon = as_file_monitor_new ();
	g_signal_connect (mon, "added", G_CALLBACK (monitor_test_cb), &cnt_added);
	g_signal_connect (mon, "removed", G_CALLBACK (monitor_test_cb), &cnt_removed);
	g_signal_connect (mon, "changed", G_CALLBACK (monitor_test_cb), &cnt_changed);

	/* add a single file */
	ret = as_file_monitor_add_file (mon, tmpfile, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* touch file */
	cnt_added = cnt_removed = cnt_changed = 0;
	cmd_touch = g_strdup_printf ("touch %s", tmpfile);
	ret = g_spawn_command_line_sync (cmd_touch, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 1);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* just change the mtime */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_spawn_command_line_sync (cmd_touch, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 1);

	/* delete it */
	cnt_added = cnt_removed = cnt_changed = 0;
	g_unlink (tmpfile);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 1);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* save a new file with temp copy */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_file_set_contents (tmpfile, "foo", -1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 1);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 0);

	/* modify file with temp copy */
	cnt_added = cnt_removed = cnt_changed = 0;
	ret = g_file_set_contents (tmpfile, "bar", -1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	as_test_loop_run_with_timeout (2000);
	as_test_loop_quit ();
	g_assert_cmpint (cnt_added, ==, 0);
	g_assert_cmpint (cnt_removed, ==, 0);
	g_assert_cmpint (cnt_changed, ==, 1);
}

static void
pool_changed_cb (AsPool *pool, gboolean *data_changed)
{
	g_autoptr(AsComponentBox) cbox = NULL;

	/* the signal must reach us in the main context, not in the reload thread */
	g_assert_true (g_main_context_is_owner (g_main_context_default ()));

	/* we must be able to query the pool from the handler */
	cbox = as_pool_get_components (pool);
	g_assert_nonnull (cbox);

	as_test_loop_quit ();
	*data_changed = TRUE;
}

/**
 * test_pool_autoreload:
 *
 * Test automatic pool data reloading
 */
static void
test_pool_autoreload (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AsComponentBox) result = NULL;
	g_autofree gchar *src_datafile1 = NULL;
	g_autofree gchar *src_datafile2 = NULL;
	g_autofree gchar *dst_datafile1 = NULL;
	g_autofree gchar *dst_datafile2 = NULL;
	gboolean data_changed = FALSE;
	gboolean ret;
	const gchar *tmpdir = "/tmp/as-monitor-test/pool-data";

	/* create pristine, monitoring pool */
	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_reset_extra_data_locations (pool);
	as_pool_set_locale (pool, "C");
	as_pool_add_flags (pool, AS_POOL_FLAG_MONITOR);

	g_signal_connect (pool, "changed", G_CALLBACK (pool_changed_cb), &data_changed);

	/* create test directory */
	ret = as_utils_delete_dir_recursive (tmpdir);
	g_assert_true (ret);
	g_mkdir_with_parents (tmpdir, 0700);

	/* add new data directory */
	as_pool_add_extra_data_location (pool, tmpdir, AS_FORMAT_STYLE_CATALOG);

	/* ensure cache is empty */
	result = as_pool_get_components_by_id (pool, "org.inkscape.Inkscape");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);

	/* add data and wait for auto-reload */
	data_changed = FALSE;
	src_datafile1 = g_build_filename (datadir, "catalog", "xml", "foobar-1.xml", NULL);
	dst_datafile1 = g_build_filename (tmpdir, "foobar-1.xml", NULL);
	ret = as_copy_file (src_datafile1, dst_datafile1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	if (!data_changed)
		as_test_loop_run_with_timeout (14000);

	/* check again */
	result = as_pool_get_components_by_id (pool, "org.inkscape.Inkscape");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* add more data */
	data_changed = FALSE;
	src_datafile2 = g_build_filename (datadir, "catalog", "xml", "lvfs-gdpr.xml", NULL);
	dst_datafile2 = g_build_filename (tmpdir, "lvfs-gdpr.xml", NULL);
	ret = as_copy_file (src_datafile2, dst_datafile2, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	if (!data_changed)
		as_test_loop_run_with_timeout (14000);

	/* check for more data */
	result = as_pool_get_components_by_id (pool, "org.inkscape.Inkscape");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);
	result = as_pool_get_components_by_id (pool, "org.fwupd.lvfs");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);

	/* check if deleting stuff yields the expected result */
	data_changed = FALSE;
	g_unlink (dst_datafile1);

	if (!data_changed)
		as_test_loop_run_with_timeout (14000);

	result = as_pool_get_components_by_id (pool, "org.inkscape.Inkscape");
	g_assert_cmpint (as_component_box_len (result), ==, 0);
	g_clear_pointer (&result, g_object_unref);
	result = as_pool_get_components_by_id (pool, "org.fwupd.lvfs");
	g_assert_cmpint (as_component_box_len (result), ==, 1);
	g_clear_pointer (&result, g_object_unref);
}

static void
test_pool_monitor_async_ready_cb (AsPool *pool, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	g_assert_true (as_pool_load_finish (pool, result, &error));
	g_assert_no_error (error);
	as_test_loop_quit ();
}

static void
test_pool_count_changes_cb (AsPool *pool, guint *count)
{
	(*count)++;
}

/**
 * test_pool_monitor_async_reload:
 *
 * Test that async loads of a monitored pool don't create or destroy file monitors
 * in a worker thread, and that auto-reloads keep working across async loads.
 */
static void
test_pool_monitor_async_reload (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *src_datafile = NULL;
	g_autofree gchar *dst_datafile = NULL;
	g_autofree gchar *src_datafile2 = NULL;
	g_autofree gchar *dst_datafile2 = NULL;
	g_autoptr(AsComponentBox) result = NULL;
	guint changed_count = 0;
	guint changed_count_loaded;
	gint64 deadline;
	gboolean ret;

	tmpdir = g_dir_make_tmp ("as-pool-monitor-XXXXXX", &error);
	g_assert_no_error (error);
	src_datafile = g_build_filename (datadir, "catalog", "xml", "foobar-1.xml", NULL);
	dst_datafile = g_build_filename (tmpdir, "foobar-1.xml", NULL);
	ret = as_copy_file (src_datafile, dst_datafile, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_set_locale (pool, "C");
	as_pool_add_flags (pool, AS_POOL_FLAG_MONITOR);

	for (guint i = 0; i < 50; i++) {
		/* load a monitored location, so the cache holds on to its location group */
		as_pool_add_extra_data_location (pool, tmpdir, AS_FORMAT_STYLE_CATALOG);
		ret = as_pool_load (pool, NULL, &error);
		g_assert_no_error (error);
		g_assert_true (ret);

		/* create some file events for the location's monitor */
		for (guint j = 0; j < 20; j++) {
			g_autofree gchar *fname = g_strdup_printf ("%s/churn-%u.txt", tmpdir, j);
			g_file_set_contents (fname, "churn", -1, NULL);
			g_unlink (fname);
		}

		/* remove the location again and reload in the background. The cache still holds the
		 * removed location's group, so the worker drops the last reference to it. That must
		 * not tear down a file monitor the main context may still deliver events for. */
		as_pool_reset_extra_data_locations (pool);
		_test_loop = g_main_loop_new (NULL, FALSE);
		as_pool_load_async (pool,
				    NULL,
				    (GAsyncReadyCallback) test_pool_monitor_async_ready_cb,
				    NULL);
		if (_test_loop != NULL)
			g_main_loop_run (_test_loop);
	}

	/* now keep the monitored location registered across an async load, and check that its
	 * monitor still works afterwards */
	as_pool_add_extra_data_location (pool, tmpdir, AS_FORMAT_STYLE_CATALOG);
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_signal_connect (pool, "changed", G_CALLBACK (test_pool_count_changes_cb), &changed_count);

	src_datafile2 = g_build_filename (datadir, "catalog", "xml", "lvfs-gdpr.xml", NULL);
	dst_datafile2 = g_build_filename (tmpdir, "lvfs-gdpr.xml", NULL);

	_test_loop = g_main_loop_new (NULL, FALSE);
	as_pool_load_async (pool,
			    NULL,
			    (GAsyncReadyCallback) test_pool_monitor_async_ready_cb,
			    NULL);
	if (_test_loop != NULL)
		g_main_loop_run (_test_loop);
	changed_count_loaded = changed_count;
	g_assert_cmpint (changed_count_loaded, ==, 1);

	/* add new data, we must get an auto-reload for it */
	ret = as_copy_file (src_datafile2, dst_datafile2, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
	while (changed_count == changed_count_loaded && g_get_monotonic_time () < deadline) {
		if (!g_main_context_iteration (NULL, FALSE))
			g_usleep (10 * 1000);
	}
	g_assert_cmpint (changed_count, >, changed_count_loaded);

	result = as_pool_get_components_by_id (pool, "org.fwupd.lvfs");
	g_assert_cmpint (as_component_box_len (result), ==, 1);

	g_assert_true (as_utils_delete_dir_recursive (tmpdir));
}

typedef struct {
	guint done;
	guint ok;
	guint cancelled;
} TestRefreshState;

static void
test_pool_refresh_ready_cb (AsPool *pool, GAsyncResult *result, TestRefreshState *state)
{
	g_autoptr(GError) error = NULL;

	if (as_pool_load_finish (pool, result, &error))
		state->ok++;
	else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		state->cancelled++;
	else
		g_assert_no_error (error);
	state->done++;
}

/**
 * test_pool_wait_for:
 *
 * Iterate the default main context until @counter has reached @value.
 * If @pool is set, check that it never appears empty meanwhile.
 */
static void
test_pool_wait_for (guint *counter, guint value, AsPool *pool)
{
	gint64 deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;

	while (*counter < value) {
		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		if (pool != NULL)
			g_assert_false (as_pool_is_empty (pool));
		if (!g_main_context_iteration (NULL, FALSE))
			g_usleep (1000);
	}
}

/**
 * test_pool_wait_for_component:
 *
 * Iterate the default main context until the pool has @count components with the given ID.
 */
static void
test_pool_wait_for_component (AsPool *pool, const gchar *cid, guint count)
{
	gint64 deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;

	while (TRUE) {
		g_autoptr(AsComponentBox) cbox = as_pool_get_components_by_id (pool, cid);
		if (as_component_box_len (cbox) == count)
			return;

		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		if (!g_main_context_iteration (NULL, FALSE))
			g_usleep (1000);
	}
}

/**
 * test_pool_refresh:
 *
 * Test that the pool stays usable while it reloads, and how overlapping,
 * cancelled and cleared loads behave.
 */
static void
test_pool_refresh (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GError) error = NULL;
	TestRefreshState state = { 0 };
	guint changed = 0;
	gboolean ret;

	/* the pool ignores the cache age, so every load parses all data again */
	pool = test_get_sampledata_pool (FALSE);
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_signal_connect (pool, "changed", G_CALLBACK (test_pool_count_changes_cb), &changed);

	/* the old data stays available while we reload in the background */
	as_pool_load_async (pool, NULL, (GAsyncReadyCallback) test_pool_refresh_ready_cb, &state);
	test_pool_wait_for (&state.done, 1, pool);
	g_assert_cmpint (state.ok, ==, 1);
	g_assert_cmpint (changed, ==, 1);

	/* overlapping loads may share a refresh, but every caller gets a result and ::changed */
	state = (TestRefreshState){ 0 };
	changed = 0;
	for (guint i = 0; i < 5; i++)
		as_pool_load_async (pool,
				    NULL,
				    (GAsyncReadyCallback) test_pool_refresh_ready_cb,
				    &state);
	test_pool_wait_for (&state.done, 5, pool);
	g_assert_cmpint (state.ok, ==, 5);
	g_assert_cmpint (changed, ==, 5);

	/* a sync load waits for a running async one */
	state = (TestRefreshState){ 0 };
	as_pool_load_async (pool, NULL, (GAsyncReadyCallback) test_pool_refresh_ready_cb, &state);
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	test_pool_wait_for (&state.done, 1, pool);
	g_assert_cmpint (state.ok, ==, 1);

	/* a cancelled load keeps the old data, and changes nothing */
	changed = 0;
	cancellable = g_cancellable_new ();
	g_cancellable_cancel (cancellable);
	ret = as_pool_load (pool, cancellable, &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_false (ret);
	g_clear_error (&error);
	g_assert_false (as_pool_is_empty (pool));
	g_assert_cmpint (changed, ==, 0);

	/* cancelling an async load only fails that caller */
	state = (TestRefreshState){ 0 };
	as_pool_load_async (pool,
			    cancellable,
			    (GAsyncReadyCallback) test_pool_refresh_ready_cb,
			    &state);
	test_pool_wait_for (&state.done, 1, pool);
	g_assert_cmpint (state.cancelled, ==, 1);

	/* clearing the pool while it loads leaves it empty, whether the load finished first or not */
	state = (TestRefreshState){ 0 };
	as_pool_load_async (pool, NULL, (GAsyncReadyCallback) test_pool_refresh_ready_cb, &state);
	as_pool_clear (pool);
	test_pool_wait_for (&state.done, 1, NULL);
	g_assert_cmpint (state.ok + state.cancelled, ==, 1);
	g_assert_true (as_pool_is_empty (pool));
}

/**
 * test_pool_autoreload_keeps_added:
 *
 * Test that an automatic reload only rebuilds what has changed, and keeps
 * components added by the API user, while an explicit load drops them.
 */
static void
test_pool_autoreload_keeps_added (void)
{
	g_autoptr(AsPool) pool = NULL;
	g_autoptr(AsComponent) cpt = NULL;
	g_autoptr(AsComponentBox) cbox = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir_changing = NULL;
	g_autofree gchar *dir_static = NULL;
	g_autofree gchar *src_datafile = NULL;
	g_autofree gchar *dst_datafile = NULL;
	g_autofree gchar *src_datafile2 = NULL;
	g_autofree gchar *dst_datafile2 = NULL;
	gint64 wait_end;
	guint changed = 0;
	gboolean ret;

	dir_changing = g_dir_make_tmp ("as-pool-changing-XXXXXX", &error);
	g_assert_no_error (error);
	dir_static = g_dir_make_tmp ("as-pool-static-XXXXXX", &error);
	g_assert_no_error (error);
	src_datafile = g_build_filename (datadir, "catalog", "xml", "foobar-1.xml", NULL);
	dst_datafile = g_build_filename (dir_changing, "foobar-1.xml", NULL);
	ret = as_copy_file (src_datafile, dst_datafile, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	src_datafile2 = g_build_filename (datadir, "catalog", "xml", "lvfs-gdpr.xml", NULL);
	dst_datafile2 = g_build_filename (dir_static, "lvfs-gdpr.xml", NULL);
	ret = as_copy_file (src_datafile2, dst_datafile2, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	pool = as_pool_new ();
	as_pool_set_load_std_data_locations (pool, FALSE);
	as_pool_override_cache_locations (pool, cache_dummy_dir, NULL);
	as_pool_set_locale (pool, "C");
	as_pool_add_flags (pool, AS_POOL_FLAG_MONITOR);
	as_pool_add_extra_data_location (pool, dir_changing, AS_FORMAT_STYLE_CATALOG);
	as_pool_add_extra_data_location (pool, dir_static, AS_FORMAT_STYLE_CATALOG);
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_signal_connect (pool, "changed", G_CALLBACK (test_pool_count_changes_cb), &changed);

	cpt = as_component_new ();
	as_component_set_kind (cpt, AS_COMPONENT_KIND_DESKTOP_APP);
	as_component_set_id (cpt, "org.example.Added");
	as_component_set_name (cpt, "Added", "C");
	as_component_set_summary (cpt, "Added by the API user.", "C");
	cbox = as_component_box_new_simple ();
	g_assert_true (as_component_box_add (cbox, cpt, NULL));
	ret = as_pool_add_components (pool, cbox, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_clear_object (&cbox);

	/* change one location, and wait for the auto-reload */
	changed = 0;
	g_unlink (dst_datafile);
	test_pool_wait_for (&changed, 1, NULL);

	cbox = as_pool_get_components_by_id (pool, "org.inkscape.Inkscape");
	g_assert_cmpint (as_component_box_len (cbox), ==, 0);
	g_clear_object (&cbox);
	cbox = as_pool_get_components_by_id (pool, "org.fwupd.lvfs");
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);
	g_clear_object (&cbox);
	cbox = as_pool_get_components_by_id (pool, "org.example.Added");
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);
	g_clear_object (&cbox);

	/* an explicit load drops added components */
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	cbox = as_pool_get_components_by_id (pool, "org.example.Added");
	g_assert_cmpint (as_component_box_len (cbox), ==, 0);
	g_clear_object (&cbox);
	cbox = as_pool_get_components_by_id (pool, "org.fwupd.lvfs");
	g_assert_cmpint (as_component_box_len (cbox), ==, 1);
	g_clear_object (&cbox);

	/* if multiple locations change at about the same time, all of them are reloaded */
	ret = as_copy_file (src_datafile, dst_datafile, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_unlink (dst_datafile2);
	test_pool_wait_for_component (pool, "org.inkscape.Inkscape", 1);
	test_pool_wait_for_component (pool, "org.fwupd.lvfs", 0);

	/* Clearing the pool does not make a load forget about a change that was not handled yet.
	 * We overwrite the file in place, so only the monitor can notice that it is different,
	 * and then give the monitor some time, but not enough for the auto-reload to start. */
	ret = as_copy_file (src_datafile2, dst_datafile, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	wait_end = g_get_monotonic_time () + 400 * 1000;
	while (g_get_monotonic_time () < wait_end) {
		if (!g_main_context_iteration (NULL, FALSE))
			g_usleep (1000);
	}
	as_pool_clear (pool);
	ret = as_pool_load (pool, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	test_pool_wait_for_component (pool, "org.fwupd.lvfs", 1);
	test_pool_wait_for_component (pool, "org.inkscape.Inkscape", 0);

	g_assert_true (as_utils_delete_dir_recursive (dir_changing));
	g_assert_true (as_utils_delete_dir_recursive (dir_static));
}

/**
 * main:
 */
int
main (int argc, char **argv)
{
	int ret;

	if (argc == 1) {
		g_error ("No test directory specified!");
		return 1;
	}

	/* ensure locale is reset, to avoid interference when stemming is enabled & tested */
	setlocale (LC_ALL, "");
	if (setlocale (LC_ALL, "C.UTF-8") == NULL)
		g_warning ("Failed to set locale to C.UTF-8");

	datadir = argv[1];
	g_assert_nonnull (datadir);
	datadir = g_build_filename (datadir, "samples", NULL);
	g_assert_true (g_file_test (datadir, G_FILE_TEST_EXISTS));

	cache_dummy_dir = g_build_filename (g_get_tmp_dir (),
					    "as-test-cache-dummy",
					    "XXXXXX",
					    NULL);
	g_mkdtemp (cache_dummy_dir);

	g_setenv ("G_MESSAGES_DEBUG", "all", TRUE);
	g_test_init (&argc, &argv, NULL);

	/* only critical and error are fatal */
	g_log_set_fatal_mask (NULL, G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);

	g_test_add_func ("/AppStream/PoolRead", test_pool_read);
	g_test_add_func ("/AppStream/PoolReadAsync", test_pool_read_async);
	g_test_add_func ("/AppStream/PoolEmpty", test_pool_empty);
	g_test_add_func ("/AppStream/PoolAddComponentsRepeated", test_pool_add_components_repeated);
	g_test_add_func ("/AppStream/PoolSearchNonAscii", test_pool_search_non_ascii);
	g_test_add_func ("/AppStream/PoolSearchDescriptionWords",
			 test_pool_search_description_words);
	g_test_add_func ("/AppStream/PoolExtraLocationFull", test_pool_extra_location_full);
	g_test_add_func ("/AppStream/Cache", test_cache);
	g_test_add_func ("/AppStream/CacheExtendsCycle", test_cache_extends_cycle);
	g_test_add_func ("/AppStream/Merges", test_merge_components);
#ifdef HAVE_STEMMING
	g_test_add_func ("/AppStream/Stemming", test_search_stemming);
	g_test_add_func ("/AppStream/StemmingCache", test_search_stemming_cache);
#endif
	g_test_add_func ("/AppStream/FileMonitorDir", test_filemonitor_dir);
	g_test_add_func ("/AppStream/FileMonitorFile", test_filemonitor_file);
	g_test_add_func ("/AppStream/PoolAutoReload", test_pool_autoreload);
	g_test_add_func ("/AppStream/PoolChangedSignal", test_pool_changed_signal);
	g_test_add_func ("/AppStream/PoolMonitorAsyncReload", test_pool_monitor_async_reload);
	g_test_add_func ("/AppStream/PoolRefresh", test_pool_refresh);
	g_test_add_func ("/AppStream/PoolAutoReloadKeepsAdded", test_pool_autoreload_keeps_added);

	ret = g_test_run ();

	/* cleanup */
	as_utils_delete_dir_recursive (cache_dummy_dir);
	g_free (cache_dummy_dir);
	g_free (datadir);

	return ret;
}
