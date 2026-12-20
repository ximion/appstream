/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012-2026 Matthias Klumpp <matthias@tenstral.net>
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

/**
 * SECTION:as-pool
 * @short_description: Access the AppStream metadata pool.
 *
 * This class loads AppStream metadata from various sources and refines it with existing
 * knowledge about the system (e.g. by setting absolute paths for cached icons).
 * An #AsPool will use an on-disk cache to store metadata is has read and refined to
 * speed up the loading time when the same data is requested a second time.
 *
 * You can find AppStream metadata matching various user-defined criteria, and also add new
 * metadata to the pool.
 * The caching behavior can be controlled by the application using #AsCacheFlags.
 *
 * An AppStream cache object can also be created and read using the appstreamcli(1) utility.
 *
 * This class is threadsafe.
 *
 * See also: #AsComponent
 */

#include "config.h"
#include "as-pool.h"
#include "as-pool-private.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <glib/gi18n-lib.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#ifdef HAVE_MALLOC_TRIM
#include <malloc.h>
#endif

#include "as-utils.h"
#include "as-utils-private.h"
#include "as-locale-private.h"
#include "as-component-private.h"
#include "as-component-box-private.h"
#include "as-macros-private.h"
#include "as-distro-extras.h"
#include "as-stemmer.h"
#include "as-cache.h"
#include "as-file-monitor.h"
#include "as-profile.h"

#include "as-metadata.h"

typedef struct {
	gchar *locale_bcp47;
	gchar *locale_posix;
	gchar *current_arch;
	AsProfile *profile;

	GHashTable *std_data_locations;
	GHashTable *extra_data_locations;

	AsCache *cache;
	gchar *cache_dir_sys; /* overridden cache locations, or %NULL */
	gchar *cache_dir_user;
	GHashTable *monitors; /* cache key -> AsPoolMonitor */

	gchar **term_greylist;
	AsPoolFlags flags;

	GRWLock rw_lock;

	/* Only one refresh runs at a time. Requests that arrive while it is running are
	 * collected, and one follow-up refresh then takes care of all of them. */
	GMutex refresh_lock;		   /* protects the fields below */
	GCond refresh_cond;		   /* signalled when a refresh has finished */
	GCancellable *refresh_cancellable; /* set while a refresh is running */
	GPtrArray *pending_tasks;	   /* tasks waiting for the next refresh */
	GHashTable *pending_keys;	   /* cache keys of locations that need to be rebuilt */
	GSource *pending_source;	   /* timer for the next automatic reload */
} AsPoolPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (AsPool, as_pool, G_TYPE_OBJECT)

enum {
	SIGNAL_CHANGED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

#define GET_PRIVATE(o) (as_pool_get_instance_private (o))

/* TRANSLATORS: List of "grey-listed" words sperated with ";"
   Do not translate this list directly. Instead,
   provide a list of words in your language that people are likely
   to include in a search but that should normally be ignored in
   the search. */
#define AS_SEARCH_GREYLIST_STR _("app;application;package;program;programme;suite;tool")

/* Prefixes of locations where system-wide AppStream catalog metadata can be found.
 * TODO: We should really parse $XDG_DATA_DIRS for the /usr location in a safe way,
 * instead of hardcoding one canonical path here. */
static const gchar *SYSTEM_CATALOG_METADATA_PREFIXES[] = { "/usr/share",
							   "/var/lib",
							   "/var/cache",
							   NULL };

/* where .desktop files are installed to by packages to be registered with the system */
static gchar *APPLICATIONS_DIR = "/usr/share/applications";

/* where metainfo files can be found */
static gchar *METAINFO_DIR = "/usr/share/metainfo";

/* cache key used for local metainfo / desktop-entry data */
static gchar *LOCAL_METAINFO_CACHE_KEY = "local-metainfo";

/* cache key used for AppStream catalog metadata provided by the OS */
static gchar *OS_CATALOG_CACHE_KEY = "os-catalog";

typedef struct {
	AsFormatKind format_kind;
	GRefString *location;
} AsLocationEntry;

typedef struct {
	gatomicrefcount ref_count;

	AsPool *owner;
	AsComponentScope scope;
	AsFormatStyle format_style;
	gboolean is_os_data;
	GPtrArray *locations;
	GPtrArray *icon_dirs;
	GRefString *cache_key;
	/* overrides the origin of loaded components, e.g. with a Flatpak remote name */
	GRefString *origin;
} AsLocationGroup;

/* Watches the directories of one location group. Monitors are owned by the pool
 * and not by the location groups, as they must be created and destroyed in the
 * context that dispatches their events, while location groups are created and
 * released on worker threads during async loads. */
typedef struct {
	AsPool *owner;
	GRefString *cache_key;
	GMainContext *context; /* thread-default context the monitor was created in */
	AsFileMonitor *monitor;
} AsPoolMonitor;

/**
 * AsPoolLoader:
 *
 * Helper to build a new cache during refresh().
 * We copy this from the pool when the refresh starts, so we don't
 * have to hold the pool lock while loading data.
 */
typedef struct {
	AsPool *pool;
	AsCache *cache; /* the new cache */
	AsPoolFlags flags;
} AsPoolLoader;

static void as_pool_monitor_free (AsPoolMonitor *pmon);
static void as_pool_monitor_location_group (AsPool *pool, AsLocationGroup *lgroup);

static AsLocationEntry *
as_location_entry_new (AsFormatKind format_kind, const gchar *location)
{
	AsLocationEntry *entry;
	entry = g_new0 (AsLocationEntry, 1);

	entry->format_kind = format_kind;
	as_ref_string_assign_safe (&entry->location, location);

	return entry;
}

static void
as_location_entry_free (AsLocationEntry *entry)
{
	as_ref_string_release (entry->location);
	g_free (entry);
}

static void
as_pool_cache_refine_component_cb (AsComponent *cpt, gboolean is_serialization, gpointer user_data);

static AsLocationGroup *
as_location_group_new (AsPool *owner,
		       AsComponentScope scope,
		       AsFormatStyle format_style,
		       gboolean is_os_data,
		       const gchar *cache_key)
{
	AsLocationGroup *lgroup;
	lgroup = g_new0 (AsLocationGroup, 1);
	g_atomic_ref_count_init (&lgroup->ref_count);

	lgroup->owner = owner;
	lgroup->scope = scope;
	lgroup->format_style = format_style;
	lgroup->is_os_data = is_os_data;

	lgroup->locations = g_ptr_array_new_with_free_func (
	    (GDestroyNotify) as_location_entry_free);
	lgroup->icon_dirs = g_ptr_array_new_with_free_func ((GDestroyNotify) as_ref_string_release);
	as_ref_string_assign_safe (&lgroup->cache_key, cache_key);

	return lgroup;
}

static AsLocationGroup *
as_location_group_ref (AsLocationGroup *lgroup)
{
	g_atomic_ref_count_inc (&lgroup->ref_count);
	return lgroup;
}

static void
as_location_group_unref (AsLocationGroup *lgroup)
{
	if (!g_atomic_ref_count_dec (&lgroup->ref_count))
		return;

	g_ptr_array_unref (lgroup->locations);
	g_ptr_array_unref (lgroup->icon_dirs);
	as_ref_string_release (lgroup->cache_key);
	as_ref_string_release (lgroup->origin);

	g_free (lgroup);
}

static AsLocationEntry *
as_location_group_add_dir (AsLocationGroup *lgroup,
			   const gchar *dir,
			   const gchar *icon_dir,
			   AsFormatKind format_kind)
{
	AsLocationEntry *entry;
	g_return_val_if_fail (dir != NULL, NULL);

	/* NOTE: The directory is monitored later, if needed, by as_pool_monitor_location_group() */
	entry = as_location_entry_new (format_kind, dir);
	g_ptr_array_add (lgroup->locations, entry);
	if (icon_dir != NULL)
		g_ptr_array_add (lgroup->icon_dirs, g_ref_string_new_intern (icon_dir));

	return entry;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (AsLocationGroup, as_location_group_unref)

/**
 * AsComponentRegistry:
 *
 * A helper object to refine partitions of
 * AppStream metadata properly.
 */
typedef struct {
	GHashTable *data_id_map;
	GHashTable *id_map;
} AsComponentRegistry;

/**
 * as_component_registry_ref_sealed:
 *
 * Take a reference on @cpt for storage in the registry, and seal it, so the
 * identifiers we use as keys can not change or vanish while it is registered.
 */
static gpointer
as_component_registry_ref_sealed (AsComponent *cpt)
{
	as_component_seal (cpt);
	return g_object_ref (cpt);
}

/**
 * as_component_registry_release_cpt:
 *
 * Counterpart to %as_component_registry_ref_sealed, used as destroy function
 * for all component references the registry holds.
 */
static void
as_component_registry_release_cpt (gpointer data)
{
	AsComponent *cpt = AS_COMPONENT (data);
	as_component_unseal (cpt);
	g_object_unref (cpt);
}

static AsComponentRegistry *
as_component_registry_new (void)
{
	AsComponentRegistry *registry;
	registry = g_new0 (AsComponentRegistry, 1);

	/* NOTE: Both tables use string keys that are owned by the components they refer
	 * to, so we deliberately have no key destroy function here. This is safe because
	 * every component reference the registry holds is sealed, which keeps its ID and
	 * data-ID alive and unchanged for as long as it is registered. */
	registry->data_id_map = g_hash_table_new_full ((GHashFunc) as_utils_data_id_hash,
						       (GEqualFunc) as_utils_data_id_equal,
						       NULL,
						       as_component_registry_release_cpt);
	registry->id_map = g_hash_table_new_full (g_str_hash,
						  g_str_equal,
						  NULL,
						  (GDestroyNotify) g_ptr_array_unref);

	return registry;
}

static void
as_component_registry_free (AsComponentRegistry *registry)
{
	g_hash_table_unref (registry->data_id_map);
	g_hash_table_unref (registry->id_map);

	g_free (registry);
}

static void
as_component_registry_add (AsComponentRegistry *registry, AsComponent *cpt)
{
	GPtrArray *list;
	const gchar *data_id = as_component_get_data_id (cpt);

	/* NOTE: We must replace here instead of just inserting: A plain insert would keep
	 * the key of a component that we are about to drop, and that key is freed as soon
	 * as the old component is unsealed. */
	g_hash_table_replace (registry->data_id_map,
			      (gchar *) data_id,
			      as_component_registry_ref_sealed (cpt));

	list = g_hash_table_lookup (registry->id_map, as_component_get_id (cpt));
	if (list == NULL) {
		list = g_ptr_array_new_with_free_func (as_component_registry_release_cpt);
		g_hash_table_insert (registry->id_map, (gchar *) as_component_get_id (cpt), list);
	}
	g_ptr_array_add (list, as_component_registry_ref_sealed (cpt));
}

static AsComponent *
as_component_registry_lookup (AsComponentRegistry *registry, const gchar *data_id)
{
	return g_hash_table_lookup (registry->data_id_map, data_id);
}

static void
as_component_registry_remove (AsComponentRegistry *registry, const gchar *data_id)
{
	g_hash_table_remove (registry->data_id_map, data_id);
}

static gboolean
as_component_registry_has_cid (AsComponentRegistry *registry, const gchar *cid)
{
	return g_hash_table_contains (registry->id_map, cid);
}

static GPtrArray *
as_component_registry_get_components_by_id (AsComponentRegistry *registry, const gchar *cid)
{
	return g_hash_table_lookup (registry->id_map, cid);
}

static GPtrArray *
as_component_registry_get_contents (AsComponentRegistry *registry)
{
	GPtrArray *cpt_array;
	GHashTableIter iter;
	gpointer value;

	cpt_array = g_ptr_array_new_with_free_func (g_object_unref);
	g_hash_table_iter_init (&iter, registry->data_id_map);
	while (g_hash_table_iter_next (&iter, NULL, &value))
		g_ptr_array_add (cpt_array, g_object_ref (value));

	return cpt_array;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (AsComponentRegistry, as_component_registry_free)

/**
 * as_pool_apply_cache_settings:
 *
 * Apply the current pool settings to a cache. The pool lock must be held.
 */
static void
as_pool_apply_cache_settings (AsPool *pool, AsCache *cache)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);

	as_cache_set_locale (cache, priv->locale_bcp47);
	as_cache_set_resolve_addons (cache,
				     as_flags_contains (priv->flags, AS_POOL_FLAG_RESOLVE_ADDONS));
	if (priv->cache_dir_sys != NULL)
		as_cache_set_locations (cache, priv->cache_dir_sys, priv->cache_dir_user);
}

/**
 * as_pool_create_cache:
 *
 * Create a new, empty cache that is set up for this pool. The pool lock must be held.
 */
static AsCache *
as_pool_create_cache (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsCache *cache = as_cache_new ();

	/* set callback to refine components after deserialization */
	as_cache_set_refine_func (cache,
				  as_pool_cache_refine_component_cb,
				  (GBoxedCopyFunc) as_location_group_ref,
				  (GDestroyNotify) as_location_group_unref);
	as_cache_set_prefer_os_metainfo (
	    cache,
	    as_flags_contains (priv->flags, AS_POOL_FLAG_PREFER_OS_METAINFO));
	as_pool_apply_cache_settings (pool, cache);

	return cache;
}

/**
 * as_pool_init:
 **/
static void
as_pool_init (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autofree gchar *cache_root = NULL;
	g_autoptr(GError) tmp_error = NULL;

	g_rw_lock_init (&priv->rw_lock);
	g_mutex_init (&priv->refresh_lock);
	g_cond_init (&priv->refresh_cond);
	priv->pending_tasks = g_ptr_array_new_with_free_func (g_object_unref);
	priv->pending_keys = g_hash_table_new_full (g_str_hash,
						    g_str_equal,
						    (GDestroyNotify) g_ref_string_release,
						    NULL);

	priv->profile = as_profile_new ();

	/* set active locale */
	priv->locale_posix = as_locale_get_current_posix ();
	priv->locale_bcp47 = as_utils_posix_locale_to_bcp47 (priv->locale_posix);

	/* well-known default metadata directories */
	priv->std_data_locations = g_hash_table_new_full (g_str_hash,
							  g_str_equal,
							  g_free,
							  (GDestroyNotify) as_location_group_unref);

	/* user-defined catalog metadata locations */
	priv->extra_data_locations = g_hash_table_new_full (
	    g_str_hash,
	    g_str_equal,
	    g_free,
	    (GDestroyNotify) as_location_group_unref);

	/* file monitors of location groups, keyed by the group's cache key */
	priv->monitors = g_hash_table_new_full (g_str_hash,
						g_str_equal,
						NULL,
						(GDestroyNotify) as_pool_monitor_free);

	/* set the current architecture */
	priv->current_arch = as_get_current_arch ();

	/* set up our localized search-term greylist */
	priv->term_greylist = g_strsplit (AS_SEARCH_GREYLIST_STR, ";", -1);

	/* set default pool flags */
	priv->flags = AS_POOL_FLAG_LOAD_OS_CATALOG | AS_POOL_FLAG_LOAD_OS_METAINFO |
		      AS_POOL_FLAG_LOAD_FLATPAK;

	/* create the initial, empty cache */
	priv->cache = as_pool_create_cache (pool);
}

/**
 * as_pool_finalize:
 **/
static void
as_pool_finalize (GObject *object)
{
	AsPool *pool = AS_POOL (object);
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_rw_lock_writer_lock (&priv->rw_lock);

	if (priv->pending_source != NULL) {
		g_source_destroy (priv->pending_source);
		g_source_unref (priv->pending_source);
	}

	/* no refresh can be running or pending here, as those keep a reference on the pool */
	g_ptr_array_unref (priv->pending_tasks);
	g_hash_table_unref (priv->pending_keys);
	g_mutex_clear (&priv->refresh_lock);
	g_cond_clear (&priv->refresh_cond);

	g_hash_table_unref (priv->monitors);
	g_hash_table_unref (priv->std_data_locations);
	g_hash_table_unref (priv->extra_data_locations);

	g_object_unref (priv->cache);

	g_free (priv->cache_dir_sys);
	g_free (priv->cache_dir_user);
	g_free (priv->locale_posix);
	g_free (priv->locale_bcp47);
	g_free (priv->current_arch);
	g_strfreev (priv->term_greylist);

	g_object_unref (priv->profile);

	g_rw_lock_writer_unlock (&priv->rw_lock);
	g_rw_lock_clear (&priv->rw_lock);

	G_OBJECT_CLASS (as_pool_parent_class)->finalize (object);
}

/**
 * as_pool_class_init:
 **/
static void
as_pool_class_init (AsPoolClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	/**
	 * AsPool::changed:
	 * @pool: the #AsPool instance that emitted the signal
	 *
	 * The ::changed signal is emitted when components may have been added to
	 * or removed from the metadata pool.
	 * If %AS_POOL_FLAG_MONITOR is set, it is also emitted after the pool has
	 * reloaded data automatically because metadata in a monitored location changed.
	 *
	 * The signal is emitted on the thread that called the respective function,
	 * and for as_pool_load_async() in the main context it was called from, right
	 * before its callback runs. Automatic reloads emit it in the thread-default
	 * main context of the thread that set up monitoring by calling as_pool_load(),
	 * as_pool_load_async() or as_pool_add_extra_data_location(), so a monitored
	 * pool should always be used from the same main context.
	 *
	 * Since: 0.15.0
	 **/
	signals[SIGNAL_CHANGED] = g_signal_new ("changed",
						G_TYPE_FROM_CLASS (object_class),
						G_SIGNAL_RUN_LAST,
						G_STRUCT_OFFSET (AsPoolClass, changed),
						NULL,
						NULL,
						g_cclosure_marshal_VOID__VOID,
						G_TYPE_NONE,
						0);

	object_class->finalize = as_pool_finalize;
}

/**
 * as_pool_add_catalog_metadata_dir_internal:
 * @pool: An instance of #AsPool.
 * @lgroup: The location grouping to add to.
 * @directory: An existing filesystem location.
 * @add_root: Whether to add the root directory if necessary.
 * @with_legacy_support: Whether some legacy support should be enabled.
 *
 * See %as_pool_add_extra_data_location()
 */
static void
as_pool_add_catalog_metadata_dir_internal (AsPool *pool,
					   AsLocationGroup *lgroup,
					   const gchar *directory,
					   gboolean add_root,
					   gboolean with_legacy_support)
{
	gboolean dir_added = FALSE;
	g_autofree gchar *icon_dir = NULL;
	gchar *path;

	if (!g_file_test (directory, G_FILE_TEST_IS_DIR)) {
		g_debug ("Not adding metadata catalog location '%s': Not a directory, or does not "
			 "exist.",
			 directory);
		return;
	}

	/* icons */
	icon_dir = g_build_filename (directory, "icons", NULL);
	if (!g_file_test (icon_dir, G_FILE_TEST_IS_DIR))
		g_free (g_steal_pointer (&icon_dir));

	/* metadata locations */
	path = g_build_filename (directory, "xml", NULL);
	if (g_file_test (path, G_FILE_TEST_IS_DIR)) {
		as_location_group_add_dir (lgroup, path, icon_dir, AS_FORMAT_KIND_XML);
		dir_added = TRUE;
	}
	g_free (path);

	if (with_legacy_support) {
		path = g_build_filename (directory, "xmls", NULL);
		if (g_file_test (path, G_FILE_TEST_IS_DIR)) {
			as_location_group_add_dir (lgroup, path, icon_dir, AS_FORMAT_KIND_XML);
			dir_added = TRUE;
		}
		g_free (path);
	}

	path = g_build_filename (directory, "yaml", NULL);
	if (g_file_test (path, G_FILE_TEST_IS_DIR)) {
		as_location_group_add_dir (lgroup, path, icon_dir, AS_FORMAT_KIND_YAML);
		dir_added = TRUE;
	}
	g_free (path);

	if ((add_root) && (!dir_added)) {
		/* we didn't find metadata-specific directories, so let's watch to root path for both YAML and XML */
		as_location_group_add_dir (lgroup, directory, icon_dir, AS_FORMAT_KIND_XML);
		as_location_group_add_dir (lgroup, directory, icon_dir, AS_FORMAT_KIND_YAML);
		g_debug ("Added %s to YAML and XML metadata watch locations.", directory);
	}
}

/**
 * as_pool_register_flatpak_dir:
 *
 * Find Flatpak metadata in the given directory and add it to the
 * standard metadata set.
 */
static void
as_pool_register_flatpak_dir (AsPool *pool, const gchar *flatpak_root_dir, AsComponentScope scope)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GFileEnumerator) fpr_direnum = NULL;
	g_autoptr(GFile) fpr_dir = NULL;
	g_autoptr(GError) error = NULL;

	if (!g_file_test (flatpak_root_dir, G_FILE_TEST_EXISTS))
		return;

	fpr_dir = g_file_new_for_path (flatpak_root_dir);
	fpr_direnum = g_file_enumerate_children (fpr_dir,
						 G_FILE_ATTRIBUTE_STANDARD_NAME,
						 G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
						 NULL,
						 &error);
	if (error != NULL) {
		g_warning ("Unable to read Flatpak directory '%s': %s",
			   flatpak_root_dir,
			   error->message);
		return;
	}

	while (TRUE) {
		GFileInfo *repo_finfo = NULL;
		const gchar *repo_name;
		g_autofree gchar *repo_fname = NULL;

		if (!g_file_enumerator_iterate (fpr_direnum, &repo_finfo, NULL, NULL, &error)) {
			g_warning ("Unable to iterate Flatpak directory '%s': %s",
				   flatpak_root_dir,
				   error->message);
			return;
		}
		if (repo_finfo == NULL)
			break;

		/* generate full repo filename */
		repo_name = g_file_info_get_name (repo_finfo);
		repo_fname = g_build_filename (flatpak_root_dir, repo_name, NULL);

		/* jump one directory deeper */
		if (g_file_info_get_file_type (repo_finfo) == G_FILE_TYPE_DIRECTORY ||
		    (g_file_info_get_file_type (repo_finfo) == G_FILE_TYPE_SYMBOLIC_LINK &&
		     g_file_test (repo_fname, G_FILE_TEST_IS_DIR))) {
			g_autoptr(GFileEnumerator) repo_direnum = NULL;
			g_autoptr(GFile) repo_dir = NULL;

			repo_dir = g_file_new_for_path (repo_fname);
			repo_direnum = g_file_enumerate_children (
			    repo_dir,
			    G_FILE_ATTRIBUTE_STANDARD_NAME,
			    G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
			    NULL,
			    &error);
			if (repo_direnum == NULL) {
				g_warning ("Unable to scan Flatpak repository directory '%s': %s",
					   repo_fname,
					   error->message);
				g_error_free (g_steal_pointer (&error));
				continue;
			}

			while (TRUE) {
				GFileInfo *repo_arch_finfo = NULL;
				g_autofree gchar *fp_appstream_dir = NULL;
				g_autofree gchar *fp_appstream_icons_dir = NULL;
				g_autofree gchar *cache_key = NULL;
				g_autoptr(AsLocationGroup) lgroup = NULL;
				AsLocationEntry *lentry;
				const gchar *arch_name;

				if (!g_file_enumerator_iterate (repo_direnum,
								&repo_arch_finfo,
								NULL,
								NULL,
								&error)) {
					g_warning ("Unable to iterate Flatpak repository directory "
						   "'%s': %s",
						   repo_fname,
						   error->message);
					g_error_free (g_steal_pointer (&error));
					break;
				}
				if (repo_arch_finfo == NULL)
					break;

				arch_name = g_file_info_get_name (repo_arch_finfo);
				fp_appstream_dir = g_build_filename (repo_fname,
								     arch_name,
								     "active",
								     NULL);

				if (g_file_info_get_file_type (repo_arch_finfo) !=
					G_FILE_TYPE_DIRECTORY &&
				    (g_file_info_get_file_type (repo_arch_finfo) !=
					 G_FILE_TYPE_SYMBOLIC_LINK &&
				     !g_file_test (fp_appstream_dir, G_FILE_TEST_IS_DIR)))
					continue;

				/* add the Flatpak AppStream metadata dir */
				fp_appstream_icons_dir = g_build_filename (fp_appstream_dir,
									   "icons",
									   NULL);
				cache_key = g_strconcat ("flatpak-",
							 as_component_scope_to_string (scope),
							 "-",
							 repo_name,
							 "-",
							 arch_name,
							 NULL);
				lgroup = as_location_group_new (
				    pool,
				    scope,
				    AS_FORMAT_STYLE_CATALOG,
				    FALSE, /* no OS data, external from Flatpak */
				    cache_key);
				lentry = as_location_group_add_dir (lgroup,
								    fp_appstream_dir,
								    fp_appstream_icons_dir,
								    AS_FORMAT_KIND_XML);
				if (lentry == NULL) {
					g_critical ("Unable to watch possibly invalid Flatpak "
						    "metadata directory %s",
						    fp_appstream_dir);
					continue;
				}

				/* all Flatpak catalogs use "flatpak" as origin, so we use the remote name instead */
				as_ref_string_assign_safe (&lgroup->origin, repo_name);

				g_hash_table_insert (priv->std_data_locations,
						     g_strdup (cache_key),
						     g_steal_pointer (&lgroup));
			}
		} else {
			g_warning ("Flatpak metadata repository at '%s' is not a directory.",
				   repo_fname);
			continue;
		}
	}
}

/**
 * as_pool_detect_std_metadata_dirs:
 *
 * Find common AppStream metadata directories.
 */
static void
as_pool_detect_std_metadata_dirs (AsPool *pool, gboolean include_user_data)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsLocationGroup *lgroup_catalog;
	AsLocationGroup *lgroup_metainfo;

	/* NOTE: Data must be write-locked by the calling function. */

	/* clear existing entries */
	g_hash_table_remove_all (priv->std_data_locations);

	/* create location groups and register them */
	lgroup_catalog = as_location_group_new (pool,
						AS_COMPONENT_SCOPE_SYSTEM,
						AS_FORMAT_STYLE_CATALOG,
						TRUE, /* is OS data */
						OS_CATALOG_CACHE_KEY);
	g_hash_table_insert (priv->std_data_locations,
			     g_strdup (lgroup_catalog->cache_key),
			     lgroup_catalog);
	lgroup_metainfo = as_location_group_new (pool,
						 AS_COMPONENT_SCOPE_SYSTEM,
						 AS_FORMAT_STYLE_METAINFO,
						 TRUE, /* is OS data */
						 LOCAL_METAINFO_CACHE_KEY);
	g_hash_table_insert (priv->std_data_locations,
			     g_strdup (lgroup_metainfo->cache_key),
			     lgroup_metainfo);

	/* we always need to look at both if either Metainfo loading or desktop-entry loading is enabled.
	 * the fine sorting can happen later. */
	if (as_flags_contains (priv->flags, AS_POOL_FLAG_LOAD_OS_DESKTOP_FILES) ||
	    as_flags_contains (priv->flags, AS_POOL_FLAG_LOAD_OS_METAINFO)) {
		/* desktop-entry */
		if (g_file_test (APPLICATIONS_DIR, G_FILE_TEST_IS_DIR)) {
			as_location_group_add_dir (lgroup_metainfo,
						   APPLICATIONS_DIR,
						   NULL, /* no icon dir */
						   AS_FORMAT_KIND_DESKTOP_ENTRY);
		} else {
			g_debug ("System applications desktop-entry directory was not found!");
		}

		/* metainfo files */
		if (g_file_test (METAINFO_DIR, G_FILE_TEST_IS_DIR)) {
			as_location_group_add_dir (lgroup_metainfo,
						   METAINFO_DIR,
						   NULL, /* no icon dir */
						   AS_FORMAT_KIND_XML);
		} else {
			g_debug ("System installed MetaInfo directory was not found!");
		}
	}

	/* add catalog XML directories for the OS */
	/* check if we are permitted to load this */
	if (as_flags_contains (priv->flags, AS_POOL_FLAG_LOAD_OS_CATALOG)) {
		for (guint i = 0; SYSTEM_CATALOG_METADATA_PREFIXES[i] != NULL; i++) {
			g_autofree gchar *catalog_path = NULL;

			catalog_path = g_build_filename (SYSTEM_CATALOG_METADATA_PREFIXES[i],
							 "swcatalog",
							 NULL);
			as_pool_add_catalog_metadata_dir_internal (pool,
								   lgroup_catalog,
								   catalog_path,
								   FALSE, /* add root */
								   FALSE /* no legacy support */);
		}
	}

	/* Add directories belonging to the Flatpak bundling system */
	if (as_flags_contains (priv->flags, AS_POOL_FLAG_LOAD_FLATPAK)) {
		as_pool_register_flatpak_dir (pool,
					      "/var/lib/flatpak/appstream/",
					      AS_COMPONENT_SCOPE_SYSTEM);
		if (include_user_data) {
			g_autofree gchar *flatpak_user_dir = g_build_filename (
			    g_get_user_data_dir (),
			    "flatpak",
			    "appstream",
			    NULL);
			as_pool_register_flatpak_dir (pool,
						      flatpak_user_dir,
						      AS_COMPONENT_SCOPE_USER);
		}
	}
}

/**
 * as_pool_add_component_internal:
 * @ld: The loader state
 * @registry: Hash table for the results / known components
 * @cpt: The #AsComponent to add to the pool.
 * @pedantic_noadd: If %TRUE, always emit an error if component couldn't be added.
 * @error: A #GError or %NULL
 *
 * Internal.
 */
static gboolean
as_pool_add_component_internal (AsPoolLoader *ld,
				AsComponentRegistry *registry,
				AsComponent *cpt,
				gboolean pedantic_noadd,
				GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (ld->pool);
	const gchar *cdid = NULL;
	AsComponent *existing_cpt;
	gint pool_priority;
	AsOriginKind new_cpt_orig_kind;
	AsOriginKind existing_cpt_orig_kind;
	AsMergeKind new_cpt_merge_kind;

	cdid = as_component_get_data_id (cpt);
	if (as_component_is_ignored (cpt)) {
		if (pedantic_noadd)
			g_set_error (
			    error,
			    AS_POOL_ERROR,
			    AS_POOL_ERROR_FAILED,
			    "Skipping '%s' from inclusion into the pool: Component is ignored.",
			    cdid);
		return FALSE;
	}

	existing_cpt = as_component_registry_lookup (registry, cdid);
	if (as_component_get_origin_kind (cpt) == AS_ORIGIN_KIND_DESKTOP_ENTRY) {
		/* .desktop entries might map to existing metadata data with or without .desktop suffix, we need to check for that.
		 * (the .desktop suffix is optional for desktop-application metainfo files, and the desktop-entry parser will automatically
		 * omit it if the desktop-entry-id is following the reverse DNS scheme)
		 */
		if (existing_cpt == NULL) {
			g_autofree gchar *tmp_cdid = NULL;
			tmp_cdid = g_strdup_printf ("%s.desktop", cdid);
			existing_cpt = as_component_registry_lookup (registry, tmp_cdid);
		}

		if (existing_cpt != NULL) {
			if (as_component_get_origin_kind (existing_cpt) !=
			    AS_ORIGIN_KIND_DESKTOP_ENTRY) {
				/* discard this component if we have better data already in the pool,
				 * which is basically anything *but* data from a .desktop file */
				g_debug ("Ignored .desktop metadata for '%s': We already have "
					 "better data.",
					 cdid);
				return FALSE;
			}
		}
	}

	/* perform metadata merges if necessary */
	new_cpt_merge_kind = as_component_get_merge_kind (cpt);
	if (new_cpt_merge_kind != AS_MERGE_KIND_NONE) {
		GPtrArray *matches;

		/* we merge the data into all components with matching IDs at time */
		matches = as_component_registry_get_components_by_id (registry,
								      as_component_get_id (cpt));
		if (matches == NULL)
			return TRUE;

		for (guint i = 0; i < matches->len; i++) {
			AsComponent *match = AS_COMPONENT (g_ptr_array_index (matches, i));
			if (new_cpt_merge_kind == AS_MERGE_KIND_REMOVE_COMPONENT) {
				/* remove matching component from pool if its priority is lower */
				if (as_component_get_priority (match) <
				    as_component_get_priority (cpt)) {
					const gchar *match_cdid = as_component_get_data_id (match);
					g_debug ("Removed via merge component: %s", match_cdid);
					as_component_registry_remove (registry, match_cdid);
				}
			} else {
				as_component_merge (match, cpt);
			}
		}

		return TRUE;
	}

	if (existing_cpt == NULL) {
		as_component_registry_add (registry, cpt);
		return TRUE;
	}

	/* safety check so we don't ignore a good component because we added a bad one first */
	if (!as_component_is_valid (existing_cpt)) {
		g_debug ("Replacing invalid component '%s' with new one.", cdid);
		as_component_registry_add (registry, cpt);
		return TRUE;
	}

	new_cpt_orig_kind = as_component_get_origin_kind (cpt);
	existing_cpt_orig_kind = as_component_get_origin_kind (existing_cpt);

	/* always replace data from .desktop entries */
	if (existing_cpt_orig_kind == AS_ORIGIN_KIND_DESKTOP_ENTRY) {
		if (new_cpt_orig_kind == AS_ORIGIN_KIND_METAINFO) {
			/* do an append-merge to ensure the data from an existing metainfo file has an icon */
			as_component_merge_with_mode (cpt, existing_cpt, AS_MERGE_KIND_APPEND);

			as_component_registry_add (registry, cpt);
			g_debug ("Replaced '%s' with data from metainfo and desktop-entry file.",
				 cdid);
			return TRUE;
		} else {
			as_component_set_priority (existing_cpt, -G_MAXINT);
		}
	}

	/* merge desktop-entry data in, if we already have existing data from a metainfo file */
	if (new_cpt_orig_kind == AS_ORIGIN_KIND_DESKTOP_ENTRY) {
		if (existing_cpt_orig_kind == AS_ORIGIN_KIND_METAINFO) {
			/* do an append-merge to ensure the metainfo file has an icon */
			as_component_merge_with_mode (existing_cpt, cpt, AS_MERGE_KIND_APPEND);
			g_debug ("Merged desktop-entry data into metainfo data for '%s'.", cdid);
			return TRUE;
		}
		if (existing_cpt_orig_kind == AS_ORIGIN_KIND_CATALOG) {
			g_debug (
			    "Ignored desktop-entry component '%s': We already have better data.",
			    cdid);
			return FALSE;
		}
	}

	/* check whether we should prefer data from metainfo files over preexisting data */
	if (as_flags_contains (ld->flags, AS_POOL_FLAG_PREFER_OS_METAINFO) &&
	    (new_cpt_orig_kind == AS_ORIGIN_KIND_METAINFO)) {
		/* update package info, metainfo files do never have this data.
		 * (we hope that catalog data was loaded first here, so the existing_cpt already contains
		 *  the information we want - if that's not the case, no harm is done here) */
		as_component_set_pkgnames (cpt, as_component_get_pkgnames (existing_cpt));
		as_component_set_bundles_array (cpt, as_component_get_bundles (existing_cpt));

		as_component_registry_add (registry, cpt);
		g_debug ("Replaced '%s' with data from metainfo file.", cdid);
		return TRUE;
	}

	/* if we are here, we might have duplicates and no merges, so check if we should replace a component
	 * with data of higher priority, or if we have an actual error in the metadata */
	pool_priority = as_component_get_priority (existing_cpt);
	if (pool_priority < as_component_get_priority (cpt)) {
		as_component_registry_add (registry, cpt);
		g_debug ("Replaced '%s' with data of higher priority.", cdid);
	} else {
		/* bundles are treated specially here */
		if ((!as_component_has_bundle (existing_cpt)) && (as_component_has_bundle (cpt))) {
			GPtrArray *bundles;
			/* propagate bundle information to existing component */
			bundles = as_component_get_bundles (cpt);
			as_component_set_bundles_array (existing_cpt, bundles);
			return TRUE;
		}

		/* experimental multiarch support */
		if (as_component_get_architecture (cpt) != NULL) {
			if (as_arch_compatible (as_component_get_architecture (cpt),
						priv->current_arch)) {
				const gchar *earch;
				/* this component is compatible with our current architecture */

				earch = as_component_get_architecture (existing_cpt);
				if (earch != NULL) {
					if (as_arch_compatible (earch, priv->current_arch)) {
						as_component_registry_add (registry, cpt);
						g_debug ("Preferred component for native "
							 "architecture for %s (was %s)",
							 cdid,
							 earch);
						return TRUE;
					} else {
						g_debug ("Ignored additional entry for '%s' on "
							 "architecture %s.",
							 cdid,
							 earch);
						return FALSE;
					}
				}
			}
		}

		if (pool_priority == as_component_get_priority (cpt)) {
			g_set_error (
			    error,
			    AS_POOL_ERROR,
			    AS_POOL_ERROR_COLLISION,
			    "Detected colliding IDs: %s was already added with the same priority.",
			    cdid);
			return FALSE;
		} else {
			if (pedantic_noadd)
				g_set_error (error,
					     AS_POOL_ERROR,
					     AS_POOL_ERROR_COLLISION,
					     "Detected colliding IDs: %s was already added with a "
					     "higher priority.",
					     cdid);
			return FALSE;
		}
	}

	return TRUE;
}

/**
 * as_pool_ref_cache:
 *
 * Get a reference to the current cache, so it can be queried without
 * holding the pool lock for the duration of the query.
 */
static AsCache *
as_pool_ref_cache (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockReaderLocker) locker = g_rw_lock_reader_locker_new (&priv->rw_lock);
	return g_object_ref (priv->cache);
}

/**
 * as_pool_add_components:
 * @pool: An instance of #AsPool
 * @cbox: Components to add to the pool.
 * @error: A #GError or %NULL
 *
 * Register a set of components with the pool temporarily.
 * Data from components added like this will not be cached.
 *
 * This function can be called multiple times. Adding a component with the same data-ID
 * again replaces the one that was added before.
 *
 * The components stay in the pool when it reloads changed metadata automatically, but
 * are dropped by an explicit %as_pool_clear() and whenever an explicit load completes.
 * So if you use %as_pool_load_async(), wait for it to finish before adding any components.
 *
 * Returns: %TRUE if the new components were successfully added to the pool.
 *
 * Since: 0.15.0
 */
gboolean
as_pool_add_components (AsPool *pool, AsComponentBox *cbox, GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	gboolean ret;

	/* hold the lock while adding, so a refresh can not replace the cache under us */
	g_rw_lock_reader_lock (&priv->rw_lock);
	ret = as_cache_add_masking_components (priv->cache,
					       as_component_box_as_array (cbox),
					       error);
	g_rw_lock_reader_unlock (&priv->rw_lock);

	/* even on failure, previously added components may have been dropped */
	g_signal_emit (pool, signals[SIGNAL_CHANGED], 0);

	return ret;
}

/**
 * as_pool_clear:
 * @pool: An #AsPool.
 *
 * Remove all metadata from the pool, data will be reloaded
 * once %as_pool_load is called again.
 * A load that is still running is cancelled.
 */
void
as_pool_clear (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GPtrArray) tasks = NULL;
	g_autoptr(AsCache) old_cache = NULL;

	/* stop the running refresh and drop all waiting ones, otherwise they would
	 * fill the pool with data again right after we cleared it */
	g_mutex_lock (&priv->refresh_lock);
	if (priv->refresh_cancellable != NULL)
		g_cancellable_cancel (priv->refresh_cancellable);
	tasks = g_steal_pointer (&priv->pending_tasks);
	priv->pending_tasks = g_ptr_array_new_with_free_func (g_object_unref);

	/* A scheduled automatic reload must not fill the pool again either. We keep the list of
	 * changed locations though: The next load only compares the ctime of directories, so it
	 * would not notice files that were modified in place and use their outdated cache. */
	if (priv->pending_source != NULL) {
		g_source_destroy (priv->pending_source);
		g_clear_pointer (&priv->pending_source, g_source_unref);
	}
	g_mutex_unlock (&priv->refresh_lock);

	g_rw_lock_writer_lock (&priv->rw_lock);
	old_cache = priv->cache;
	priv->cache = as_pool_create_cache (pool);
	g_rw_lock_writer_unlock (&priv->rw_lock);

	for (guint i = 0; i < tasks->len; i++)
		g_task_return_new_error (g_ptr_array_index (tasks, i),
					 G_IO_ERROR,
					 G_IO_ERROR_CANCELLED,
					 "The pool was cleared.");

	if (!as_cache_is_empty (old_cache))
		g_signal_emit (pool, signals[SIGNAL_CHANGED], 0);
}

/**
 * as_pool_is_empty:
 * @pool: An instance of #AsPool.
 *
 * Check if this pool contains any data.
 *
 * Returns: %TRUE if the pool is empty.
 */
gboolean
as_pool_is_empty (AsPool *pool)
{
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);
	return as_cache_is_empty (cache);
}

/**
 * as_pool_drop_uncompressed_duplicates:
 *
 * Some data providers (e.g. Flatpak) keep an uncompressed copy of a catalog
 * file next to the compressed one. Loading both is pointless, so we keep only
 * the compressed file in that case (it was also faster to load in all tests).
 */
static void
as_pool_drop_uncompressed_duplicates (GPtrArray *files)
{
	const gchar *compressed_exts[] = { ".gz", ".zst", NULL };
	g_autoptr(GHashTable) names = g_hash_table_new (g_str_hash, g_str_equal);

	for (guint i = 0; i < files->len; i++)
		g_hash_table_add (names, g_ptr_array_index (files, i));

	for (guint i = 0; i < files->len;) {
		const gchar *fname = g_ptr_array_index (files, i);
		gboolean dropped = FALSE;

		for (guint j = 0; compressed_exts[j] != NULL; j++) {
			g_autofree gchar *cname = g_strconcat (fname, compressed_exts[j], NULL);
			if (g_hash_table_contains (names, cname)) {
				g_debug ("Skipping '%s': compressed copy is present.", fname);
				g_ptr_array_remove_index (files, i);
				dropped = TRUE;
				break;
			}
		}
		if (!dropped)
			i++;
	}
}

/**
 * as_pool_load_catalog_data:
 *
 * Load metadata from AppStream catalog data directories,
 * which are usually provided by some kind of software repository.
 */
static gboolean
as_pool_load_catalog_data (AsPoolLoader *ld,
			   AsComponentRegistry *registry,
			   AsLocationGroup *lgroup,
			   GCancellable *cancellable,
			   GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (ld->pool);
	AsComponentBox *cbox;
	g_autoptr(GPtrArray) merge_cpts = NULL;
	gboolean ret;
	g_autoptr(AsMetadata) metad = NULL;
	g_autoptr(GPtrArray) mdata_files = NULL;
	g_autoptr(GError) tmp_error = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;

	/* do nothing if the group has the wrong format */
	if (lgroup->format_style != AS_FORMAT_STYLE_CATALOG)
		return TRUE;

	ptask = as_profile_start_literal (priv->profile, "AsPool:load_catalog_data");

	/* prepare metadata parser */
	metad = as_metadata_new ();
	as_metadata_set_format_style (metad, AS_FORMAT_STYLE_CATALOG);
	as_metadata_set_locale (metad, as_cache_get_locale (ld->cache));

	/* find AppStream metadata */
	ret = TRUE;
	mdata_files = g_ptr_array_new_with_free_func (g_free);

	for (guint i = 0; i < lgroup->locations->len; i++) {
		AsLocationEntry *lentry = g_ptr_array_index (lgroup->locations, i);

		/* skip things we can't handle */
		if (lentry->format_kind == AS_FORMAT_KIND_DESKTOP_ENTRY)
			continue;

		/* find XML data */
		if (lentry->format_kind == AS_FORMAT_KIND_XML) {
			g_autoptr(GPtrArray) xmls = NULL;
			g_debug ("Searching for XML data in: %s", lentry->location);
			xmls = as_utils_find_files_matching (lentry->location,
							     "*.xml*",
							     FALSE,
							     NULL);
			if (xmls != NULL) {
				for (guint j = 0; j < xmls->len; j++) {
					const gchar *val;
					val = (const gchar *) g_ptr_array_index (xmls, j);
					g_ptr_array_add (mdata_files, g_strdup (val));
				}
			}
		}

		/* find YAML metadata */
		if (lentry->format_kind == AS_FORMAT_KIND_YAML) {
			g_autoptr(GPtrArray) yamls = NULL;

			g_debug ("Searching for YAML data in: %s", lentry->location);
			yamls = as_utils_find_files_matching (lentry->location,
							      "*.yml*",
							      FALSE,
							      NULL);
			if (yamls != NULL) {
				for (guint j = 0; j < yamls->len; j++) {
					const gchar *val;
					val = (const gchar *) g_ptr_array_index (yamls, j);
					g_ptr_array_add (mdata_files, g_strdup (val));
				}
			}
		}
	}

	as_pool_drop_uncompressed_duplicates (mdata_files);

	/* parse the found data */
	for (guint i = 0; i < mdata_files->len; i++) {
		g_autoptr(GFile) infile = NULL;
		const gchar *fname;

		if (g_cancellable_set_error_if_cancelled (cancellable, error))
			return FALSE;

		fname = (const gchar *) g_ptr_array_index (mdata_files, i);
		g_debug ("Reading: %s", fname);

		infile = g_file_new_for_path (fname);
		if (!g_file_query_exists (infile, NULL)) {
			g_warning ("Metadata file '%s' does not exist.", fname);
			continue;
		}

		as_metadata_parse_file (metad, infile, AS_FORMAT_KIND_UNKNOWN, &tmp_error);
		if (tmp_error != NULL) {
			g_debug ("WARNING: %s", tmp_error->message);
			g_clear_pointer (&tmp_error, g_error_free);
			ret = FALSE;

			if (error != NULL) {
				if (*error == NULL)
					g_set_error_literal (error,
							     AS_POOL_ERROR,
							     AS_POOL_ERROR_FAILED,
							     fname);
				else
					g_prefix_error (error, "%s, ", fname);
			}
		}
	}

	/* finalize error message, if we had errors */
	if ((error != NULL) && (*error != NULL))
		g_prefix_error (error, "%s ", _("Metadata files have errors:"));

	/* add found components to the metadata pool */
	cbox = as_metadata_get_components (metad);
	merge_cpts = g_ptr_array_new ();
	for (guint i = 0; i < as_component_box_len (cbox); i++) {
		AsComponent *cpt = as_component_box_index (cbox, i);

		as_component_set_scope (cpt, lgroup->scope);
		if (lgroup->origin != NULL) {
			/* resolve icon paths first, as they are found via the original origin */
			as_component_complete (cpt, lgroup->icon_dirs);
			as_component_set_origin (cpt, lgroup->origin);
		}

		/* deal with merge-components later */
		if (as_component_get_merge_kind (cpt) != AS_MERGE_KIND_NONE) {
			g_ptr_array_add (merge_cpts, cpt);
			continue;
		}

		as_pool_add_component_internal (ld, registry, cpt, TRUE, &tmp_error);
		if (tmp_error != NULL) {
			g_debug ("Metadata ignored: %s", tmp_error->message);
			g_clear_pointer (&tmp_error, g_error_free);
		}
	}

	/* we need to merge the merge-components into the pool last, so the merge process can fetch
	 * all components with matching IDs from the pool */
	for (guint i = 0; i < merge_cpts->len; i++) {
		AsComponent *mcpt = AS_COMPONENT (g_ptr_array_index (merge_cpts, i));

		as_pool_add_component_internal (ld, registry, mcpt, TRUE, &tmp_error);
		if (tmp_error != NULL) {
			g_debug ("Merge component ignored: %s", tmp_error->message);
			g_clear_pointer (&tmp_error, g_error_free);
		}
	}

	return ret;
}

/**
 * as_pool_cache_refine_component_cb:
 *
 * Callback function run on components before they are
 * (de)serialized.
 */
static void
as_pool_cache_refine_component_cb (AsComponent *cpt, gboolean is_serialization, gpointer user_data)
{
	AsLocationGroup *lgroup = user_data;

	/* NOTE: This may run in any thread. We don't need a lock to read the location group,
	 * because groups are never modified after they were registered with the pool. */

	if (is_serialization) {
		/* we refine everything except for the icon paths, as that is expensive on many components,
		 * and needs to be done partially again on deserialization anyway */
		/* FIXME: We *do* resolve icon paths here, as not doing so currently causes issues for some apps.
		 * There's a test case for this, so we can address the issue later. */
		as_component_complete (cpt, lgroup->icon_dirs);
	} else {
		/* add additional data to the component, e.g. external screenshots. Also refines
		 * the component's icon paths */
		as_component_complete (cpt, lgroup->icon_dirs);
	}
}

/**
 * as_pool_update_desktop_entries_table:
 *
 * Load metadata from desktop-entry files.
 */
static void
as_pool_update_desktop_entries_table (AsPoolLoader *ld,
				      GHashTable *de_cpt_table,
				      const gchar *apps_dir,
				      GCancellable *cancellable)
{
	AsPoolPrivate *priv = GET_PRIVATE (ld->pool);
	g_autoptr(AsMetadata) metad = NULL;
	g_autoptr(GPtrArray) de_files = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;
	GError *error = NULL;

	ptask = as_profile_start_literal (priv->profile, "AsPool:get_desktop_entries_table");

	/* prepare metadata parser */
	metad = as_metadata_new ();
	as_metadata_set_locale (metad, as_cache_get_locale (ld->cache));

	/* find .desktop files */
	g_debug ("Searching for data in: %s", apps_dir);
	de_files = as_utils_find_files_matching (apps_dir, "*.desktop", FALSE, NULL);
	if (de_files == NULL) {
		g_debug ("Unable find desktop-entry files in '%s'.", apps_dir);
		return;
	}

	/* parse the found data */
	for (guint i = 0; i < de_files->len; i++) {
		g_autoptr(GFile) infile = NULL;
		AsComponent *cpt;
		const gchar *fname = (const gchar *) g_ptr_array_index (de_files, i);

		if (g_cancellable_is_cancelled (cancellable))
			return;

		g_debug ("Reading: %s", fname);
		infile = g_file_new_for_path (fname);
		if (!g_file_query_exists (infile, NULL)) {
			g_warning ("Metadata file '%s' does not exist.", fname);
			continue;
		}

		as_metadata_clear_components (metad);
		as_metadata_parse_file (metad, infile, AS_FORMAT_KIND_DESKTOP_ENTRY, &error);
		if (error != NULL) {
			g_debug ("Error reading .desktop file '%s': %s", fname, error->message);
			g_error_free (error);
			error = NULL;
			continue;
		}

		cpt = as_metadata_get_component (metad);
		if (cpt != NULL) {
			/* we only read metainfo files from system directories */
			as_component_set_scope (cpt, AS_COMPONENT_SCOPE_SYSTEM);

			g_hash_table_insert (de_cpt_table,
					     g_path_get_basename (fname),
					     g_object_ref (cpt));
		}
	}
}

/**
 * as_pool_load_metainfo_data:
 *
 * Load metadata from locally installed metainfo files.
 */
static void
as_pool_load_metainfo_data (AsPoolLoader *ld,
			    AsComponentRegistry *registry,
			    GHashTable *desktop_entry_cpts,
			    AsComponentScope scope,
			    const gchar *metainfo_dir,
			    const gchar *cache_key,
			    GCancellable *cancellable)
{
	AsPoolPrivate *priv = GET_PRIVATE (ld->pool);
	g_autoptr(AsMetadata) metad = NULL;
	g_autoptr(GPtrArray) mi_files = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;
	GError *error = NULL;

	ptask = as_profile_start (priv->profile, "AsPool:load_metainfo_data:%s", cache_key);

	/* prepare metadata parser */
	metad = as_metadata_new ();
	as_metadata_set_locale (metad, as_cache_get_locale (ld->cache));

	/* find metainfo files */
	g_debug ("Searching for data in: %s", metainfo_dir);
	mi_files = as_utils_find_files_matching (metainfo_dir, "*.xml", FALSE, NULL);
	if (mi_files == NULL) {
		g_debug ("Unable find metainfo files.");
		return;
	}

	/* parse the found data */
	for (guint i = 0; i < mi_files->len; i++) {
		AsComponent *cpt;
		AsLaunchable *launchable;
		g_autoptr(GFile) infile = NULL;
		g_autofree gchar *desktop_id = NULL;
		const gchar *fname = (const gchar *) g_ptr_array_index (mi_files, i);

		if (g_cancellable_is_cancelled (cancellable))
			return;

		if (!as_flags_contains (ld->flags, AS_POOL_FLAG_PREFER_OS_METAINFO)) {
			g_autofree gchar *mi_cid = NULL;

			mi_cid = g_path_get_basename (fname);
			if (g_str_has_suffix (mi_cid, ".metainfo.xml"))
				mi_cid[strlen (mi_cid) - 13] = '\0';
			if (g_str_has_suffix (mi_cid, ".appdata.xml")) {
				g_autofree gchar *mi_cid_desktop = NULL;
				mi_cid[strlen (mi_cid) - 12] = '\0';

				mi_cid_desktop = g_strdup_printf ("%s.desktop", mi_cid);
				/* check with .desktop suffix too */
				if (as_component_registry_has_cid (registry, mi_cid_desktop)) {
					g_debug ("Skipped: %s (already known)", fname);
					continue;
				}
			}

			/* quickly check if we know the component already */
			if (as_component_registry_has_cid (registry, mi_cid)) {
				g_debug ("Skipped: %s (already known)", fname);
				continue;
			}
		}

		g_debug ("Reading: %s", fname);
		infile = g_file_new_for_path (fname);
		if (!g_file_query_exists (infile, NULL)) {
			g_warning ("Metadata file '%s' does not exist.", fname);
			continue;
		}

		as_metadata_clear_components (metad);
		as_metadata_parse_file (metad, infile, AS_FORMAT_KIND_UNKNOWN, &error);
		if (error != NULL) {
			g_debug ("Errors in '%s': %s", fname, error->message);
			g_error_free (error);
			error = NULL;
		}

		cpt = as_metadata_get_component (metad);
		if (cpt == NULL)
			continue;

		/* set scope of these metainfo files */
		as_component_set_scope (cpt, scope);

		/* if we are at system scope, we just assume an "os" origin for metainfo files */
		if (scope == AS_COMPONENT_SCOPE_SYSTEM)
			as_component_set_origin (cpt, "os");

		launchable = as_component_get_launchable (cpt, AS_LAUNCHABLE_KIND_DESKTOP_ID);
		if ((launchable != NULL) && (as_launchable_get_entries (launchable)->len > 0)) {
			/* find matching .desktop component to merge with via launchable */
			desktop_id = g_strdup (
			    g_ptr_array_index (as_launchable_get_entries (launchable), 0));
		} else {
			/* try to guess the matching .desktop ID from the component-id */
			if (g_str_has_suffix (as_component_get_id (cpt), ".desktop"))
				desktop_id = g_strdup (as_component_get_id (cpt));
			else
				desktop_id = g_strdup_printf ("%s.desktop",
							      as_component_get_id (cpt));
		}

		/* merge .desktop data into component if possible */
		if (desktop_id != NULL) {
			AsComponent *de_cpt;
			de_cpt = g_hash_table_lookup (desktop_entry_cpts, desktop_id);
			if (de_cpt != NULL) {
				as_component_merge_with_mode (cpt, de_cpt, AS_MERGE_KIND_APPEND);
				g_hash_table_remove (desktop_entry_cpts, desktop_id);
			}
		}

		as_pool_add_component_internal (ld, registry, cpt, FALSE, &error);
		if (error != NULL) {
			g_debug ("Component '%s' ignored: %s",
				 as_component_get_data_id (cpt),
				 error->message);
			g_error_free (error);
			error = NULL;
		}
	}
}

/**
 * as_pool_process_metainfo_desktop_data:
 *
 * Load metadata from metainfo files and .desktop files that
 * were made available by locally installed applications.
 */
static void
as_pool_process_metainfo_desktop_data (AsPoolLoader *ld,
				       AsComponentRegistry *registry,
				       AsLocationGroup *lgroup,
				       const gchar *cache_key,
				       GCancellable *cancellable)
{
	AsPoolPrivate *priv = GET_PRIVATE (ld->pool);
	g_autoptr(GHashTable) de_cpts = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;

	/* check if we actually need to load anything */
	if (!as_flags_contains (ld->flags, AS_POOL_FLAG_LOAD_OS_DESKTOP_FILES) &&
	    !as_flags_contains (ld->flags, AS_POOL_FLAG_LOAD_OS_METAINFO))
		return;

	/* check if the group has the right format */
	if (lgroup->format_style != AS_FORMAT_STYLE_METAINFO)
		return;

	ptask = as_profile_start (priv->profile, "AsPool:load_metainfo_desktop_data:%s", cache_key);

	/* create a hashmap of all desktop-entry components we know of */
	de_cpts = g_hash_table_new_full (g_str_hash,
					 g_str_equal,
					 g_free,
					 (GDestroyNotify) g_object_unref);
	for (guint i = 0; i < lgroup->locations->len; i++) {
		AsLocationEntry *lentry = (AsLocationEntry *) g_ptr_array_index (lgroup->locations,
										 i);
		if (lentry->format_kind != AS_FORMAT_KIND_DESKTOP_ENTRY)
			continue;
		as_pool_update_desktop_entries_table (ld, de_cpts, lentry->location, cancellable);
	}

	if (as_flags_contains (ld->flags, AS_POOL_FLAG_LOAD_OS_METAINFO)) {
		for (guint i = 0; i < lgroup->locations->len; i++) {
			AsLocationEntry *lentry = (AsLocationEntry *) g_ptr_array_index (
			    lgroup->locations,
			    i);
			if (lentry->format_kind != AS_FORMAT_KIND_XML)
				continue;

			/* load metainfo components, absorb desktop-entry components into them */
			as_pool_load_metainfo_data (ld,
						    registry,
						    de_cpts,
						    lgroup->scope,
						    lentry->location,
						    cache_key,
						    cancellable);
		}
	}

	/* read all remaining .desktop file components, if needed */
	if (as_flags_contains (ld->flags, AS_POOL_FLAG_LOAD_OS_DESKTOP_FILES)) {
		GHashTableIter iter;
		gpointer value;
		GError *error = NULL;

		g_debug ("Adding components from desktop-entry files to the metadata pool.");
		g_hash_table_iter_init (&iter, de_cpts);
		while (g_hash_table_iter_next (&iter, NULL, &value)) {
			AsComponent *cpt = AS_COMPONENT (value);

			as_pool_add_component_internal (ld, registry, cpt, FALSE, &error);
			if (error != NULL) {
				g_debug ("Ignored component '%s': %s",
					 as_component_get_data_id (cpt),
					 error->message);
				g_error_free (error);
				error = NULL;
			}
		}
	}
}

/**
 * as_pool_get_ctime:
 *
 * Returns: The changed time of a location.
 */
static time_t
as_get_location_ctime (const gchar *location)
{
	struct stat sb;
	if (stat (location, &sb) < 0)
		return 0;
	return sb.st_ctime;
}

/**
 * as_pool_loader_process_group:
 *
 * Process a location group and load all data from the source files
 * or a suitable cache section.
 */
static gboolean
as_pool_loader_process_group (AsPoolLoader *ld,
			      AsLocationGroup *lgroup,
			      gboolean force_cache_refresh,
			      gboolean *caches_updated,
			      GCancellable *cancellable,
			      GError **error)
{
	g_autoptr(AsComponentRegistry) registry = NULL;
	g_autoptr(GPtrArray) final_results = NULL;
	time_t cache_time;
	gboolean cache_outdated = FALSE;
	gboolean ret;

	if (lgroup->locations->len == 0)
		return TRUE;

	/* first check if we can load cache data */
	if (!force_cache_refresh && !as_flags_contains (ld->flags, AS_POOL_FLAG_IGNORE_CACHE_AGE)) {
		cache_time = as_cache_get_ctime (ld->cache, lgroup->scope, lgroup->cache_key, NULL);
		for (guint i = 0; i < lgroup->locations->len; i++) {
			AsLocationEntry *lentry = (AsLocationEntry *) g_ptr_array_index (
			    lgroup->locations,
			    i);
			if (as_get_location_ctime (lentry->location) > cache_time) {
				cache_outdated = TRUE;
				break;
			}
		}

		if (!cache_outdated) {
			/* cache is not out of data, let's use it! */
			g_debug ("Using cached metadata: %s", lgroup->cache_key);
			as_cache_load_section_for_key (ld->cache,
						       lgroup->scope,
						       lgroup->format_style,
						       lgroup->is_os_data,
						       lgroup->cache_key,
						       &cache_outdated,
						       lgroup);
			if (!cache_outdated) {
				/* cache was fine and is now loaded, we are done here */
				return TRUE;
			}
			/* if we are here, the cache either went out of date (e.g. by being removed)
			* or loading failed, in which case we will just regenerate it */
			g_debug ("Failed to load cache metadata for '%s' or cache suddenly went "
				 "out of data. Regenerating cache.",
				 lgroup->cache_key);
		}
	}

	/* container for the generated components */
	registry = as_component_registry_new ();

	/* process any MetaInfo and desktop-entry files */
	as_pool_process_metainfo_desktop_data (ld,
					       registry,
					       lgroup,
					       lgroup->cache_key,
					       cancellable);

	/* process catalog data - we intentionally ignore errors here, and just skip any broken metadata*/
	as_pool_load_catalog_data (ld, registry, lgroup, cancellable, NULL);

	/* never write incomplete data to the cache if we were cancelled mid-load */
	if (g_cancellable_set_error_if_cancelled (cancellable, error))
		return FALSE;

	/* save cache section */
	final_results = as_component_registry_get_contents (registry);
	ret = as_cache_set_contents_for_section (ld->cache,
						 lgroup->scope,
						 lgroup->format_style,
						 lgroup->is_os_data,
						 final_results,
						 lgroup->cache_key,
						 lgroup,
						 error);
	if (!ret)
		return FALSE;

	/* we updated caches */
	if (caches_updated != NULL)
		*caches_updated = TRUE;

	return TRUE;
}

/**
 * as_pool_refresh_run:
 * @reload_all: %TRUE to load all data anew, %FALSE to only rebuild the locations in @force_keys.
 * @force_all: %TRUE to rebuild the caches of all locations.
 * @force_keys: Cache keys of locations whose cache must be rebuilt.
 *
 * Load metadata into a new cache, and replace the pool's current cache with it once
 * everything is loaded. Until then, all queries are answered from the current cache.
 * If anything fails, the new cache is thrown away and the pool stays as it was.
 *
 * The caller must ensure that no other refresh is running, and must not hold any locks.
 *
 * Returns: %TRUE if the cache was replaced, %FALSE on error.
 */
static gboolean
as_pool_refresh_run (AsPool *pool,
		     gboolean reload_all,
		     gboolean force_all,
		     GHashTable *force_keys,
		     gboolean *caches_updated,
		     GCancellable *cancellable,
		     GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsPoolLoader ld = { .pool = pool };
	g_autoptr(AsCache) cache = NULL;
	g_autoptr(AsCache) old_cache = NULL;
	g_autoptr(GPtrArray) groups = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;
	GHashTable *locations[] = { priv->std_data_locations, priv->extra_data_locations };

	ptask = as_profile_start_literal (priv->profile, "AsPool:load");
	if (caches_updated != NULL)
		*caches_updated = FALSE;

	/* copy what we need from the pool, so we can release the lock before loading data */
	groups = g_ptr_array_new_with_free_func ((GDestroyNotify) as_location_group_unref);
	g_rw_lock_reader_lock (&priv->rw_lock);
	cache = as_pool_create_cache (pool);
	ld.flags = priv->flags;
	for (guint i = 0; i < G_N_ELEMENTS (locations); i++) {
		GHashTableIter iter;
		gpointer value;

		g_hash_table_iter_init (&iter, locations[i]);
		while (g_hash_table_iter_next (&iter, NULL, &value)) {
			AsLocationGroup *lgroup = value;
			if (reload_all || g_hash_table_contains (force_keys, lgroup->cache_key))
				g_ptr_array_add (groups, as_location_group_ref (lgroup));
		}
	}
	g_rw_lock_reader_unlock (&priv->rw_lock);
	ld.cache = cache;

	/* prune any ancient caches from the cache directory (if it is the default location that we own) */
	if (reload_all)
		as_cache_prune_data (cache);

	for (guint i = 0; i < groups->len; i++) {
		AsLocationGroup *lgroup = g_ptr_array_index (groups, i);
		gboolean force = force_all || g_hash_table_contains (force_keys, lgroup->cache_key);

		if (g_cancellable_set_error_if_cancelled (cancellable, error))
			return FALSE;
		/* cache writing errors or other fatal stuff will cause us to stop loading anything */
		if (!as_pool_loader_process_group (&ld,
						   lgroup,
						   force,
						   caches_updated,
						   cancellable,
						   error))
			return FALSE;
	}

	/* Replace the current cache with the new one. We have to check for cancellation again
	 * while holding the lock, as the pool may have been cleared in the meantime. */
	g_rw_lock_writer_lock (&priv->rw_lock);
	if (g_cancellable_set_error_if_cancelled (cancellable, error)) {
		g_rw_lock_writer_unlock (&priv->rw_lock);
		return FALSE;
	}

	/* we only loaded the changed locations, so keep the existing data of all others */
	if (!reload_all)
		as_cache_inherit_data (cache, priv->cache);

	/* settings may have been changed while we were loading data */
	as_pool_apply_cache_settings (pool, cache);

	old_cache = g_steal_pointer (&priv->cache);
	priv->cache = g_steal_pointer (&cache);
	g_rw_lock_writer_unlock (&priv->rw_lock);

	return TRUE;
}

static gpointer as_pool_refresh_thread (gpointer data);

/**
 * as_pool_refresh_kick:
 *
 * Start a refresh for the pending tasks in a new thread, unless one is running already.
 * The refresh lock must be held.
 */
static void
as_pool_refresh_kick (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	GPtrArray *tasks;

	if (priv->refresh_cancellable != NULL || priv->pending_tasks->len == 0)
		return;

	tasks = g_steal_pointer (&priv->pending_tasks);
	priv->pending_tasks = g_ptr_array_new_with_free_func (g_object_unref);
	priv->refresh_cancellable = g_cancellable_new ();
	g_thread_unref (g_thread_new ("as-pool-refresh", as_pool_refresh_thread, tasks));
}

/**
 * as_pool_refresh_execute:
 *
 * Run a refresh, and start the next one afterwards if new requests have arrived.
 * The caller must have set the refresh cancellable to mark a refresh as running.
 * See as_pool_refresh_run() for the parameters.
 */
static gboolean
as_pool_refresh_execute (AsPool *pool,
			 gboolean reload_all,
			 gboolean force_all,
			 gboolean *caches_updated,
			 GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GHashTable) force_keys = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	gboolean ret;

	g_mutex_lock (&priv->refresh_lock);
	force_keys = g_steal_pointer (&priv->pending_keys);
	priv->pending_keys = g_hash_table_new_full (g_str_hash,
						    g_str_equal,
						    (GDestroyNotify) g_ref_string_release,
						    NULL);
	cancellable = g_object_ref (priv->refresh_cancellable);
	g_mutex_unlock (&priv->refresh_lock);

	ret = as_pool_refresh_run (pool,
				   reload_all,
				   force_all,
				   force_keys,
				   caches_updated,
				   cancellable,
				   error);

#ifdef HAVE_MALLOC_TRIM
	malloc_trim (0);
#endif

	g_mutex_lock (&priv->refresh_lock);
	if (!ret) {
		GHashTableIter iter;
		gpointer key;

		/* the changed locations were not rebuilt, so the next refresh has to do it */
		g_hash_table_iter_init (&iter, force_keys);
		while (g_hash_table_iter_next (&iter, &key, NULL)) {
			g_hash_table_iter_steal (&iter);
			g_hash_table_add (priv->pending_keys, key);
		}
	}
	g_clear_object (&priv->refresh_cancellable);
	g_cond_broadcast (&priv->refresh_cond);
	as_pool_refresh_kick (pool);
	g_mutex_unlock (&priv->refresh_lock);

	return ret;
}

/**
 * as_pool_refresh_thread:
 * @data: (transfer full): The #GTask instances waiting for this refresh.
 *
 * Run a background refresh. The pool is kept alive by the waiting tasks.
 */
static gpointer
as_pool_refresh_thread (gpointer data)
{
	g_autoptr(GPtrArray) tasks = data;
	AsPool *pool = g_task_get_source_object (g_ptr_array_index (tasks, 0));
	g_autoptr(GError) error = NULL;
	gboolean reload_all = FALSE;

	/* explicit loads reload everything, automatic reloads only what has changed */
	for (guint i = 0; i < tasks->len; i++) {
		if (g_task_get_source_tag (g_ptr_array_index (tasks, i)) == as_pool_load_async)
			reload_all = TRUE;
	}

	as_pool_refresh_execute (pool, reload_all, FALSE, NULL, &error);

	/* the tasks keep the pool alive, so don't use it anymore once they have returned */
	for (guint i = 0; i < tasks->len; i++) {
		GTask *task = g_ptr_array_index (tasks, i);
		if (error != NULL)
			g_task_return_error (task, g_error_copy (error));
		else
			g_task_return_boolean (task, TRUE);
	}

	return NULL;
}

/**
 * as_pool_refresh_cancel_cb:
 */
static void
as_pool_refresh_cancel_cb (GCancellable *cancellable, GCancellable *refresh_cancellable)
{
	g_cancellable_cancel (refresh_cancellable);
}

/**
 * as_pool_refresh_sync:
 *
 * Run a refresh that reloads all data in the calling thread, once the
 * running refresh, if any, has finished.
 */
static gboolean
as_pool_refresh_sync (AsPool *pool,
		      gboolean force,
		      gboolean *caches_updated,
		      GCancellable *cancellable,
		      GError **error)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GCancellable) refresh_cancellable = g_cancellable_new ();
	gulong handler_id = 0;
	gboolean ret;

	g_mutex_lock (&priv->refresh_lock);
	while (priv->refresh_cancellable != NULL)
		g_cond_wait (&priv->refresh_cond, &priv->refresh_lock);
	priv->refresh_cancellable = g_object_ref (refresh_cancellable);
	g_mutex_unlock (&priv->refresh_lock);

	/* Nobody else is waiting for this refresh, so the caller is allowed to cancel it.
	 * We need our own cancellable, as as_pool_clear() must not cancel the caller's one. */
	if (cancellable != NULL)
		handler_id = g_cancellable_connect (cancellable,
						    G_CALLBACK (as_pool_refresh_cancel_cb),
						    refresh_cancellable,
						    NULL);
	ret = as_pool_refresh_execute (pool, TRUE /* reload all */, force, caches_updated, error);
	g_cancellable_disconnect (cancellable, handler_id);

	return ret;
}

/**
 * as_pool_refresh_request:
 * @task: (transfer full): A #GTask to return to once the refresh is done.
 *
 * Request a background refresh. If one is running already, a follow-up refresh
 * is started for all requests that arrive in the meantime.
 */
static void
as_pool_refresh_request (AsPool *pool, GTask *task)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);

	g_mutex_lock (&priv->refresh_lock);
	g_ptr_array_add (priv->pending_tasks, task);
	as_pool_refresh_kick (pool);
	g_mutex_unlock (&priv->refresh_lock);
}

/**
 * as_pool_refresh_done_cb:
 * @user_data: (nullable): The caller's #GTask to complete.
 *
 * Called in the context of the refresh requester, once a background refresh is done.
 */
static void
as_pool_refresh_done_cb (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;

	/* We emit the signal here and not in the refresh thread, so its handlers run in the
	 * main context of whoever requested the refresh. */
	if (g_task_propagate_boolean (G_TASK (result), &error))
		g_signal_emit (AS_POOL (source_object), signals[SIGNAL_CHANGED], 0);

	if (task == NULL) {
		if (error != NULL && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("Failed to reload metadata automatically: %s", error->message);
		return;
	}

	if (error != NULL)
		g_task_return_error (task, g_steal_pointer (&error));
	else
		g_task_return_boolean (task, TRUE);
}

/**
 * as_pool_prepare_load:
 *
 * Find the standard metadata locations and start watching them for changes, if needed.
 * This must run in the caller's context and before any data is read, so we will not
 * miss changes made while we are loading.
 */
static void
as_pool_prepare_load (AsPool *pool, gboolean include_user_data)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	gboolean monitor;
	GHashTableIter iter;
	gpointer key, value;
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	as_pool_detect_std_metadata_dirs (pool, include_user_data);

	/* Standard locations are detected anew on every load, so we recreate their monitors.
	 * Monitors of extra locations stay for as long as the location is registered. */
	monitor = as_flags_contains (priv->flags, AS_POOL_FLAG_MONITOR);
	g_hash_table_iter_init (&iter, priv->monitors);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		if (!monitor || !g_hash_table_contains (priv->extra_data_locations, key))
			g_hash_table_iter_remove (&iter);
	}
	if (!monitor)
		return;

	g_hash_table_iter_init (&iter, priv->std_data_locations);
	while (g_hash_table_iter_next (&iter, NULL, &value))
		as_pool_monitor_location_group (pool, value);

	/* the monitor flag may have been set after extra locations were added */
	g_hash_table_iter_init (&iter, priv->extra_data_locations);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		if (!g_hash_table_contains (priv->monitors, key))
			as_pool_monitor_location_group (pool, value);
	}
}

/**
 * as_pool_load:
 * @pool: An instance of #AsPool.
 * @cancellable: a #GCancellable.
 * @error: A #GError or %NULL.
 *
 * Builds an index of all found components in the watched locations.
 * The function will load from all possible data sources, preferring caches if they
 * are up to date. Components added with as_pool_add_components() are dropped.
 *
 * If a load is already running, this function waits for it to finish first.
 * The pool can be queried while it is loading. If loading fails or is cancelled,
 * the pool keeps the data it had before. This means it stays empty if the first
 * load fails, it will never contain only a part of the data.
 *
 * Returns: %TRUE if update completed without error.
 **/
gboolean
as_pool_load (AsPool *pool, GCancellable *cancellable, GError **error)
{
	as_pool_prepare_load (pool, TRUE /* also load user-specific data */);
	if (!as_pool_refresh_sync (pool, FALSE, NULL, cancellable, error))
		return FALSE;

	g_signal_emit (pool, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/**
 * as_pool_load_async:
 * @pool: An instance of #AsPool.
 * @cancellable: a #GCancellable.
 * @callback: A #GAsyncReadyCallback
 * @user_data: Data to pass to @callback
 *
 * Asynchronously loads data from all registered locations.
 * Equivalent to as_pool_load() (but asynchronous)
 *
 * If a load is already running, another one is started once it has finished,
 * which may also serve other callers of this function. Cancelling @cancellable
 * makes this call fail, but does not stop a load that others may be waiting for.
 *
 * #AsPool::changed is emitted right before @callback is invoked, if the pool was loaded.
 *
 * Since: 0.12.10
 **/
void
as_pool_load_async (AsPool *pool,
		    GCancellable *cancellable,
		    GAsyncReadyCallback callback,
		    gpointer user_data)
{
	GTask *task = g_task_new (pool, cancellable, callback, user_data);
	GTask *refresh_task;

	as_pool_prepare_load (pool, TRUE /* also load user-specific data */);

	/* the caller's cancellable must not be set on the refresh task: The refresh continues even
	 * if the caller has lost interest, and we need its real result to emit ::changed. */
	refresh_task = g_task_new (pool, NULL, as_pool_refresh_done_cb, task);
	g_task_set_source_tag (refresh_task, as_pool_load_async);
	as_pool_refresh_request (pool, refresh_task);
}

/**
 * as_pool_load_finish:
 * @pool: An instance of #AsPool.
 * @result: A #GAsyncResult
 * @error: A #GError or %NULL.
 *
 * Retrieve the result of as_pool_load_async().
 *
 * Returns: %TRUE for success
 *
 * Since: 0.12.10
 **/
gboolean
as_pool_load_finish (AsPool *pool, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail (g_task_is_valid (result, pool), FALSE);
	return g_task_propagate_boolean (G_TASK (result), error);
}

/**
 * as_pool_process_pending_reload_cb:
 *
 * Refresh the locations that have changed.
 */
static gboolean
as_pool_process_pending_reload_cb (gpointer user_data)
{
	AsPool *pool = AS_POOL (user_data);
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	gboolean have_changes;

	g_mutex_lock (&priv->refresh_lock);
	/* as_pool_clear() may have stopped this timer from another thread just now */
	if (g_source_is_destroyed (g_main_current_source ())) {
		g_mutex_unlock (&priv->refresh_lock);
		return G_SOURCE_REMOVE;
	}
	g_clear_pointer (&priv->pending_source, g_source_unref);
	have_changes = g_hash_table_size (priv->pending_keys) > 0;
	g_mutex_unlock (&priv->refresh_lock);

	/* an explicit load may have taken care of the changes already */
	if (!have_changes)
		return G_SOURCE_REMOVE;

	g_debug ("Auto-reloading metadata, as source data has changed.");
	as_pool_refresh_request (pool, g_task_new (pool, NULL, as_pool_refresh_done_cb, NULL));
	return G_SOURCE_REMOVE;
}

/**
 * as_pool_trigger_reload_pending:
 *
 * Schedule a cache section reload.
 */
static void
as_pool_trigger_reload_pending (AsPool *pool, AsPoolMonitor *pmon, guint timeout_ms)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);

	g_mutex_lock (&priv->refresh_lock);
	g_hash_table_add (priv->pending_keys, g_ref_string_acquire (pmon->cache_key));

	if (priv->pending_source != NULL) {
		g_source_destroy (priv->pending_source);
		g_source_unref (priv->pending_source);
	} else {
		g_debug ("Reload for %s pending in ~%i ms", pmon->cache_key, timeout_ms);
	}

	/* run the reload from the context the monitor delivers its events in */
	priv->pending_source = g_timeout_source_new (timeout_ms);
	g_source_set_callback (priv->pending_source, as_pool_process_pending_reload_cb, pool, NULL);
	g_source_attach (priv->pending_source, pmon->context);
	g_mutex_unlock (&priv->refresh_lock);
}

/**
 * as_pool_monitor_changed_cb:
 *
 * Called when any interesting file in a watched location group is added, removed
 * or changed.
 */
static void
as_pool_monitor_changed_cb (AsFileMonitor *monitor, const gchar *filename, AsPoolMonitor *pmon)
{
	as_pool_trigger_reload_pending (pmon->owner, pmon, 800);
}

static void
as_pool_monitor_free (AsPoolMonitor *pmon)
{
	g_signal_handlers_disconnect_by_data (pmon->monitor, pmon);
	g_object_unref (pmon->monitor);
	g_main_context_unref (pmon->context);
	as_ref_string_release (pmon->cache_key);
	g_free (pmon);
}

/**
 * as_pool_monitor_location_group:
 *
 * Start watching the directories of a location group.
 *
 * File monitors deliver their events in the thread-default main context they were
 * created in, and must not be destroyed while that context may dispatch them.
 * So monitors must only be created and dropped in the context the pool is used from,
 * never in a worker thread. Their debounce timers and the resulting reloads run in
 * that context as well. The pool must be write-locked.
 */
static void
as_pool_monitor_location_group (AsPool *pool, AsLocationGroup *lgroup)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsPoolMonitor *pmon;
	g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);

	pmon = g_new0 (AsPoolMonitor, 1);
	pmon->owner = pool;
	as_ref_string_assign_safe (&pmon->cache_key, lgroup->cache_key);
	pmon->context = g_main_context_ref_thread_default ();
	pmon->monitor = as_file_monitor_new ();

	for (guint i = 0; i < lgroup->locations->len; i++) {
		AsLocationEntry *entry = g_ptr_array_index (lgroup->locations, i);
		g_autoptr(GError) error = NULL;

		/* the same directory may be registered for multiple formats, watch it only once */
		if (!g_hash_table_add (seen, entry->location))
			continue;

		if (!as_file_monitor_add_directory (pmon->monitor, entry->location, NULL, &error))
			g_warning ("Unable to register directory '%s' for monitoring: %s",
				   entry->location,
				   error->message);
	}

	g_signal_connect (pmon->monitor, "changed", G_CALLBACK (as_pool_monitor_changed_cb), pmon);
	g_signal_connect (pmon->monitor, "added", G_CALLBACK (as_pool_monitor_changed_cb), pmon);
	g_signal_connect (pmon->monitor, "removed", G_CALLBACK (as_pool_monitor_changed_cb), pmon);

	/* replace, not insert: the key belongs to the value, so the old key must not stay */
	g_hash_table_replace (priv->monitors, pmon->cache_key, pmon);
}

/**
 * as_pool_get_components:
 * @pool: An instance of #AsPool.
 *
 * Get a list of found components.
 *
 * Returns: (transfer full): an #AsComponentBox.
 */
AsComponentBox *
as_pool_get_components (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(AsProfileTask) ptask = NULL;
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	ptask = as_profile_start_literal (priv->profile, "AsPool:get_components");

	result = as_cache_get_components_all (cache, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable to retrieve all components from session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_id:
 * @pool: An instance of #AsPool.
 * @cid: The AppStream-ID to look for.
 *
 * Get a specific component by its ID.
 * This function may contain multiple results if we have
 * data describing this component from multiple scopes/origin types.
 *
 * Returns: (transfer full): an #AsComponentBox.
 */
AsComponentBox *
as_pool_get_components_by_id (AsPool *pool, const gchar *cid)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsComponentBox *result;
	g_autoptr(GError) tmp_error = NULL;
	g_autoptr(AsProfileTask) ptask = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	ptask = as_profile_start_literal (priv->profile, "AsPool:get_components_by_id");
	result = as_cache_get_components_by_id (cache, cid, &tmp_error);
	if (result == NULL) {
		g_warning ("Error while trying to get components by ID: %s", tmp_error->message);
		return as_component_box_new_simple ();
	}
	return result;
}

/**
 * as_pool_get_components_by_provided_item:
 * @pool: An instance of #AsPool.
 * @kind: An #AsProvidesKind
 * @item: The value of the provided item.
 *
 * Find components in the AppStream data pool which provide a certain item.
 * Provided items of type %AS_PROVIDED_KIND_MODALIAS may contain wildcards,
 * which are matched against the searched item as well.
 *
 * Returns: (transfer full): an #AsComponentBox of found components.
 */
AsComponentBox *
as_pool_get_components_by_provided_item (AsPool *pool, AsProvidedKind kind, const gchar *item)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	result = as_cache_get_components_by_provided_item (cache, kind, item, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find components by provided item in session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_kind:
 * @pool: An instance of #AsDatabase.
 * @kind: An #AsComponentKind.
 *
 * Return a list of all components in the pool which are of a certain kind.
 *
 * Returns: (transfer full): an #AsComponentBox of found components.
 */
AsComponentBox *
as_pool_get_components_by_kind (AsPool *pool, AsComponentKind kind)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	result = as_cache_get_components_by_kind (cache, kind, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find components by kind in session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_categories:
 * @pool: An instance of #AsDatabase.
 * @categories: (array zero-terminated=1): An array of XDG categories to include.
 *
 * Return a list of components which are in all of the categories.
 *
 * Returns: (transfer full): an #AsComponentBox of found components.
 */
AsComponentBox *
as_pool_get_components_by_categories (AsPool *pool, gchar **categories)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	/* sanity check */
	for (guint i = 0; categories[i] != NULL; i++) {
		if (!as_utils_is_category_name (categories[i])) {
			g_warning ("'%s' is not a valid XDG category name, search results might be "
				   "invalid or empty.",
				   categories[i]);
		}
	}

	result = as_cache_get_components_by_categories (cache, categories, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find components by categories in session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_launchable:
 * @pool: An instance of #AsPool.
 * @kind: An #AsLaunchableKind
 * @id: The ID of the launchable.
 *
 * Find components in the AppStream data pool which provide a specific launchable.
 * See #AsLaunchable for details on launchables, or refer to the AppStream specification.
 *
 * Returns: (transfer full): an #AsComponentBox of found components.
 *
 * Since: 0.11.4
 */
AsComponentBox *
as_pool_get_components_by_launchable (AsPool *pool, AsLaunchableKind kind, const gchar *id)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	result = as_cache_get_components_by_launchable (cache, kind, id, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find components by launchable in session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_extends:
 * @pool: An instance of #AsPool.
 * @extended_id: The ID of the component to search extensions for.
 *
 * Find components extending the component with the given ID. They can then be registered to the
 * #AsComponent they extend via %as_component_add_addon.
 * If the %AS_POOL_FLAG_RESOLVE_ADDONS pool flag is set, addons are automatically resolved and
 * this explicit function is not needed, but overall query time will be increased (so only use
 * this flag if you will be resolving addon information later anyway).
 *
 * Returns: (transfer full): an #AsComponentBox.
 *
 * Since: 0.15.0
 */
AsComponentBox *
as_pool_get_components_by_extends (AsPool *pool, const gchar *extended_id)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	result = as_cache_get_components_by_extends (cache, extended_id, &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find addon components in session cache: %s", tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_get_components_by_bundle_id:
 * @pool: An instance of #AsPool.
 * @kind: The kind of the bundle we are looking for
 * @bundle_id: The bundle ID to match, as specified in #AsBundle
 * @match_prefix: %TRUE to match the ID by prefix, %FALSE to perform an absolute match.
 *
 * Find components that are provided by a bundle with a specific ID by its prefix.
 * For example, given a AS_BUNDLE_KIND_FLATPAK and a bundle_id "org.kde.dolphin/",
 * it will list all the components that bundle dolphin. If the bundle_id is
 * "org.kde.dolphin/x86_64" it will give those with also the architecture.
 *
 * Returns: (transfer full): an #AsComponentBox.
 *
 * Since: 0.16.0
 */
AsComponentBox *
as_pool_get_components_by_bundle_id (AsPool *pool,
				     AsBundleKind kind,
				     const gchar *bundle_id,
				     gboolean match_prefix)
{
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_autoptr(AsCache) cache = as_pool_ref_cache (pool);

	result = as_cache_get_components_by_bundle_id (cache,
						       kind,
						       bundle_id,
						       match_prefix,
						       &tmp_error);
	if (result == NULL) {
		g_warning ("Unable find components by bundle ID in session cache: %s",
			   tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_user_search_term_valid:
 *
 * Test for search term validity (filter out any markup).
 *
 * Returns: %TRUE is the search term was valid.
 **/
static gboolean
as_user_search_term_valid (const gchar *term)
{
	guint i;
	for (i = 0; term[i] != '\0'; i++) {
		if (term[i] == '<' || term[i] == '>' || term[i] == '(' || term[i] == ')')
			return FALSE;
	}
	if (i == 1)
		return FALSE;
	return TRUE;
}

/**
 * as_pool_build_search_tokens:
 * @pool: An instance of #AsPool.
 * @search: the (user-provided) search phrase.
 *
 * Splits up a string into an array of tokens that are suitable for searching.
 * This includes stripping whitespaces, casefolding the terms and removing greylist words.
 *
 * This function is usually called automatically when needed, you will only need to
 * run it explicitly when you need to check which search tokens the pool will actually
 * use internally for a given phrase.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): Valid tokens to search for, or %NULL for error
 */
gchar **
as_pool_build_search_tokens (AsPool *pool, const gchar *search)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(AsStemmer) stemmer = NULL;
	g_autofree gchar *search_norm = NULL;
	g_auto(GStrv) words = NULL;
	g_auto(GStrv) strv = NULL;
	gchar **terms;
	guint idx;

	if (search == NULL)
		return NULL;
	search_norm = g_utf8_casefold (search, -1);

	/* filter query by greylist (to avoid overly generic search terms) */
	words = g_strsplit (search_norm, " ", -1);
	for (guint i = 0; words[i] != NULL; i++) {
		as_strstripnl (words[i]);
		for (guint j = 0; priv->term_greylist[j] != NULL; j++) {
			if (g_strcmp0 (words[i], priv->term_greylist[j]) == 0) {
				g_free (words[i]);
				words[i] = g_strdup ("");
			}
		}
	}
	g_free (search_norm);
	search_norm = g_strjoinv (" ", words);

	/* restore query if it was just greylist words */
	g_strstrip (search_norm);
	if (g_strcmp0 (search_norm, "") == 0) {
		g_debug ("grey-list replaced all terms, restoring");
		g_free (search_norm);
		search_norm = g_utf8_casefold (search, -1);
	}

	/* This splits on "+" and "-" as well, so "half-life" becomes "half" and "life". That is what
	 * we want, as components have tokens for the parts of words with hyphens too, and this way
	 * we still find "Half Life". */
	strv = g_str_tokenize_and_fold (search_norm, priv->locale_posix, NULL);

	terms = g_new0 (gchar *, g_strv_length (strv) + 1);
	idx = 0;
	stemmer = g_object_ref (as_stemmer_get (priv->locale_posix));
	for (guint i = 0; strv[i] != NULL; i++) {
		gchar *token;
		if (!as_user_search_term_valid (strv[i]))
			continue;
		/* stem the string and add it to terms */
		token = as_stemmer_stem (stemmer, strv[i]);
		if (token != NULL)
			terms[idx++] = token;
	}
	/* if we have no valid terms, return NULL */
	if (idx == 0) {
		g_strfreev (terms);
		return NULL;
	}

	return terms;
}

/**
 * as_pool_search:
 * @pool: An instance of #AsPool
 * @search: A search string
 *
 * Search for a list of components matching the search term.
 * The list will be ordered by match score.
 *
 * Returns: (transfer full): an #AsComponentBox of the found components.
 *
 * Since: 0.9.7
 */
AsComponentBox *
as_pool_search (AsPool *pool, const gchar *search)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(AsProfileTask) ptask = NULL;
	g_autoptr(GError) tmp_error = NULL;
	AsComponentBox *result = NULL;
	g_auto(GStrv) tokens = NULL;
	g_autoptr(AsCache) cache = NULL;
	g_autoptr(GRWLockReaderLocker) locker = NULL;

	ptask = as_profile_start_literal (priv->profile, "AsPool:search");

	/* sanitize user's search term (this reads the pool's locale, so we must lock) */
	locker = g_rw_lock_reader_locker_new (&priv->rw_lock);
	tokens = as_pool_build_search_tokens (pool, search);
	cache = g_object_ref (priv->cache);
	g_clear_pointer (&locker, g_rw_lock_reader_locker_free);

	if (tokens == NULL) {
		/* the query was invalid */
		g_autofree gchar *tmp = g_strdup (search);
		as_strstripnl (tmp);
		if (strlen (tmp) <= 1) {
			/* we have a one-letter search query - we cheat here and just return everything */
			g_debug ("Search query '%s' too broad. Matching everything.", tmp);
			return as_pool_get_components (pool);
		} else {
			g_debug ("No valid search tokens. Trying explicit match for '%s' as last "
				 "resort.",
				 tmp);
			tokens = g_new0 (gchar *, 2);
			tokens[0] = g_steal_pointer (&tmp);
			tokens[1] = NULL;
		}
	} else {
		g_autofree gchar *tmp_str = NULL;
		tmp_str = g_strjoinv (" ", tokens);
		g_debug ("Searching for: %s", tmp_str);
	}

	result = as_cache_search (cache,
				  (const gchar *const *) tokens,
				  TRUE, /* sort */
				  &tmp_error);
	if (result == NULL) {
		g_warning ("Search failed: %s", tmp_error->message);
		return as_component_box_new_simple ();
	}

	return result;
}

/**
 * as_pool_refresh_system_cache:
 * @pool: An instance of #AsPool.
 * @force: Enforce refresh, even if source data has not changed.
 * @caches_updated: Return whether caches were updated or not.
 *
 * Update the AppStream cache. There is normally no need to call this function manually, because cache updates are handled
 * transparently in the background.
 *
 * Returns: %TRUE on success, %FALSE on error.
 */
gboolean
as_pool_refresh_system_cache (AsPool *pool,
			      gboolean force,
			      gboolean *caches_updated,
			      GError **error)
{
	GError *tmp_error = NULL;

	/* collect metadata */
#ifdef HAVE_APT_SUPPORT
	/* currently, we only do something here if we are running with explicit APT support compiled in and are root */
	if (as_utils_is_root ()) {
		as_pool_scan_apt (pool, force, &tmp_error);
		if (tmp_error != NULL) {
			/* the exact error is not forwarded here, since we might be able to partially update the cache */
			g_warning ("Error while collecting metadata: %s", tmp_error->message);
			g_clear_error (&tmp_error);
		}
	}
#endif

	/* load AppStream system metadata only and refine it */
	as_pool_prepare_load (pool, FALSE /* no user data, only system data */);
	if (!as_pool_refresh_sync (pool, force, caches_updated, NULL, &tmp_error)) {
		g_propagate_prefixed_error (error,
					    tmp_error,
					    "Failed to refresh the metadata cache:");
		return FALSE;
	}

	g_signal_emit (pool, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/**
 * as_pool_set_locale:
 * @pool: An instance of #AsPool.
 * @locale: the BCP47 or POSIX locale to use for this pool.
 *
 * Sets the current locale which should be used when parsing metadata.
 **/
void
as_pool_set_locale (AsPool *pool, const gchar *locale)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	g_free (priv->locale_bcp47);
	g_free (priv->locale_posix);
	priv->locale_posix = g_strdup (locale);
	priv->locale_bcp47 = as_utils_posix_locale_to_bcp47 (priv->locale_posix);
	as_pool_apply_cache_settings (pool, priv->cache);
}

/**
 * as_pool_get_locale:
 * @pool: An instance of #AsPool.
 *
 * Gets the currently used locale.
 *
 * Returns: Locale used for metadata parsing.
 **/
const gchar *
as_pool_get_locale (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockReaderLocker) locker = g_rw_lock_reader_locker_new (&priv->rw_lock);
	return priv->locale_posix;
}

/**
 * as_pool_add_extra_data_location:
 * @pool: An instance of #AsPool.
 * @directory: An existing filesystem location.
 * @format_style: The expected format style of the metadata, e.g. %AS_FORMAT_STYLE_CATALOG
 *
 * Add an additional non-standard location to the metadata pool where metadata will be read from.
 * If @directory contains a "xml", "xmls", "yaml" or "icons" subdirectory (or all of them),
 * those paths will be added to the search paths instead.
 */
void
as_pool_add_extra_data_location (AsPool *pool, const gchar *directory, AsFormatStyle format_style)
{
	as_pool_add_extra_data_location_full (pool,
					      directory,
					      format_style,
					      as_utils_guess_scope_from_path (directory),
					      NULL);
}

/**
 * as_pool_add_extra_data_location_full:
 * @pool: An instance of #AsPool.
 * @directory: An existing filesystem location.
 * @format_style: The expected format style of the metadata, e.g. %AS_FORMAT_STYLE_CATALOG
 * @scope: The #AsComponentScope to assign to components found in @directory.
 * @origin: (nullable): An origin name to assign to components found in @directory, or %NULL to keep the origin from the metadata.
 *
 * Like as_pool_add_extra_data_location(), but with explicit control over the scope
 * and origin of the loaded components.
 * This is useful for bundling systems where the metadata origin does not identify
 * its source, e.g. to load the metadata of a Flatpak remote with the remote's name as origin.
 *
 * Since: 1.2.2
 */
void
as_pool_add_extra_data_location_full (AsPool *pool,
				      const gchar *directory,
				      AsFormatStyle format_style,
				      AsComponentScope scope,
				      const gchar *origin)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	AsLocationGroup *extra_group;
	g_autofree gchar *cache_key = NULL;
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	/* the origin is part of the cached data, so it must be part of the cache key */
	cache_key = (origin == NULL) ? g_strdup (directory)
				     : g_strconcat (directory, "#", origin, NULL);
	extra_group = as_location_group_new (pool,
					     scope,
					     format_style,
					     FALSE, /* is not OS data */
					     cache_key);
	as_ref_string_assign_safe (&extra_group->origin, origin);
	g_hash_table_insert (priv->extra_data_locations,
			     g_strdup (extra_group->cache_key),
			     extra_group);
	as_pool_add_catalog_metadata_dir_internal (pool,
						   extra_group,
						   directory,
						   TRUE /* add root */,
						   FALSE /* no legacy support */);

	/* start watching the new location right away, if needed */
	if (as_flags_contains (priv->flags, AS_POOL_FLAG_MONITOR))
		as_pool_monitor_location_group (pool, extra_group);
	else
		g_hash_table_remove (priv->monitors, extra_group->cache_key);
}

/**
 * as_pool_reset_extra_data_locations:
 * @pool: An instance of #AsPool.
 *
 * Remove all explicitly added metadata locations.
 *
 * Since: 0.15.0
 */
void
as_pool_reset_extra_data_locations (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	GHashTableIter iter;
	gpointer key;
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	/* stop watching the locations */
	g_hash_table_iter_init (&iter, priv->extra_data_locations);
	while (g_hash_table_iter_next (&iter, &key, NULL))
		g_hash_table_remove (priv->monitors, key);

	/* clear arrays */
	g_hash_table_remove_all (priv->extra_data_locations);

	g_debug ("Cleared extra metadata search paths.");
}

/**
 * as_pool_print_location_group_info:
 */
static gboolean
as_pool_print_location_group_info (AsLocationGroup *lgroup)
{
	gboolean data_found = FALSE;
	g_print (" %s: %s\n", _("Group"), lgroup->cache_key);

	for (guint i = 0; i < lgroup->locations->len; i++) {
		AsLocationEntry *lentry = g_ptr_array_index (lgroup->locations, i);
		g_autoptr(GPtrArray) files = NULL;
		const gchar *format_kind_str;

		if (!g_file_test (lentry->location, G_FILE_TEST_IS_DIR))
			continue;

		g_print ("  %s\n", lentry->location);
		if (lentry->format_kind == AS_FORMAT_KIND_XML) {
			files = as_utils_find_files_matching (lentry->location,
							      "*.xml*",
							      FALSE,
							      NULL);
			if (lgroup->format_style == AS_FORMAT_STYLE_METAINFO)
				format_kind_str = "MetaInfo XML";
			else
				format_kind_str = "Catalog XML";
		} else if (lentry->format_kind == AS_FORMAT_KIND_YAML) {
			files = as_utils_find_files_matching (lentry->location,
							      "*.yml*",
							      FALSE,
							      NULL);
			format_kind_str = "YAML";
		} else if (lentry->format_kind == AS_FORMAT_KIND_DESKTOP_ENTRY) {
			files = as_utils_find_files_matching (lentry->location,
							      "*.desktop",
							      FALSE,
							      NULL);
			format_kind_str = "Desktop Entry";
		} else {
			g_warning ("Unknown data format type detected: %s",
				   as_format_kind_to_string (lentry->format_kind));
			continue;
		}

		if (files != NULL) {
			g_print ("    • %s:  %i\n", format_kind_str, files->len);
			if (files->len > 0)
				data_found = TRUE;
		}
	}

	for (guint i = 0; i < lgroup->icon_dirs->len; i++) {
		const gchar *icons_path = g_ptr_array_index (lgroup->icon_dirs, i);
		g_autoptr(GPtrArray) icon_dirs = NULL;

		if (!g_file_test (icons_path, G_FILE_TEST_IS_DIR))
			continue;
		g_print ("  %s\n", icons_path);

		icon_dirs = as_utils_find_files_matching (icons_path, "*", FALSE, NULL);
		if (icon_dirs != NULL) {
			g_print ("    • %s:\n", _("Iconsets"));
			for (guint j = 0; j < icon_dirs->len; j++) {
				const gchar *ipath;
				g_autofree gchar *dname = NULL;
				ipath = (const gchar *) g_ptr_array_index (icon_dirs, j);

				dname = g_path_get_basename (ipath);
				g_print ("        %s\n", dname);
			}
		}
	}

	return data_found;
}

/**
 * as_pool_print_std_data_locations_info_private:
 *
 * Internal diagnostic function to print information about the
 * standard data directories to stdout.
 * Used in appstreamcli, but not exposed as public API.
 */
gboolean
as_pool_print_std_data_locations_info_private (AsPool *pool,
					       gboolean print_os_data,
					       gboolean print_extra_data)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	gboolean data_found = FALSE;
	GHashTableIter loc_iter;
	gpointer loc_value;
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	/* find common locations that have metadata */
	if (g_hash_table_size (priv->std_data_locations) == 0)
		as_pool_detect_std_metadata_dirs (pool, TRUE);

	g_hash_table_iter_init (&loc_iter, priv->std_data_locations);
	while (g_hash_table_iter_next (&loc_iter, NULL, &loc_value)) {
		AsLocationGroup *lgroup = loc_value;
		if (!print_os_data && lgroup->is_os_data)
			continue;
		if (!print_extra_data && !lgroup->is_os_data)
			continue;

		if (lgroup->is_os_data) {
			if (lgroup->format_style == AS_FORMAT_STYLE_METAINFO)
				/* TRANSLATORS: Info in appstreamcli status about OS data origin */
				g_print (" %s\n", _("Data from locally installed software"));
			else
				/* TRANSLATORS: Info in appstreamcli status about OS data origin */
				g_print (" %s\n", _("Software catalog data"));
		}

		if (as_pool_print_location_group_info (lgroup))
			data_found = TRUE;
		g_print ("\n");
	}

	return data_found;
}

/**
 * as_pool_get_flags:
 * @pool: An instance of #AsPool.
 *
 * Get the #AsPoolFlags for this data pool.
 */
AsPoolFlags
as_pool_get_flags (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockReaderLocker) locker = g_rw_lock_reader_locker_new (&priv->rw_lock);
	return priv->flags;
}

/**
 * as_pool_set_flags:
 * @pool: An instance of #AsPool.
 * @flags: The new #AsPoolFlags.
 *
 * Set the #AsPoolFlags for this data pool.
 */
void
as_pool_set_flags (AsPool *pool, AsPoolFlags flags)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	priv->flags = flags;
	as_pool_apply_cache_settings (pool, priv->cache);
}

/**
 * as_pool_add_flags:
 * @pool: An instance of #AsPool.
 * @flags: The #AsPoolFlags to add.
 *
 * Convenience function to add one or multiple #AsPoolFlags to
 * the flag set of this data pool.
 *
 * Since: 0.15.0
 */
void
as_pool_add_flags (AsPool *pool, AsPoolFlags flags)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	as_flags_add (priv->flags, flags);
	as_pool_apply_cache_settings (pool, priv->cache);
}

/**
 * as_pool_remove_flags:
 * @pool: An instance of #AsPool.
 * @flags: The #AsPoolFlags to remove.
 *
 * Convenience function to remove one or multiple #AsPoolFlags from
 * the flag set of this data pool.
 *
 * Since: 0.15.0
 */
void
as_pool_remove_flags (AsPool *pool, AsPoolFlags flags)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	as_flags_remove (priv->flags, flags);
	as_pool_apply_cache_settings (pool, priv->cache);
}

/**
 * as_pool_set_load_std_data_locations:
 * @pool: An instance of #AsPool.
 * @enabled: Whether loading of data from standard locations should be enabled.
 *
 * This is a convenience function that enables or disables loading of metadata
 * from well-known standard locations by configuring the #AsPoolFlags of this
 * #AsPool accordingly.
 * Data affected by this includes the OS data catalog, metainfo, desktop-entry
 * files and Flatpak data.
 * If you need more fine-grained control, set the #AsPoolFlags explicitly.
 *
 * Since: 0.15.0
 */
void
as_pool_set_load_std_data_locations (AsPool *pool, gboolean enabled)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	if (enabled) {
		as_flags_add (priv->flags, AS_POOL_FLAG_LOAD_OS_CATALOG);
		as_flags_add (priv->flags, AS_POOL_FLAG_LOAD_OS_DESKTOP_FILES);
		as_flags_add (priv->flags, AS_POOL_FLAG_LOAD_OS_METAINFO);
		as_flags_add (priv->flags, AS_POOL_FLAG_LOAD_FLATPAK);
	} else {
		as_flags_remove (priv->flags, AS_POOL_FLAG_LOAD_OS_CATALOG);
		as_flags_remove (priv->flags, AS_POOL_FLAG_LOAD_OS_DESKTOP_FILES);
		as_flags_remove (priv->flags, AS_POOL_FLAG_LOAD_OS_METAINFO);
		as_flags_remove (priv->flags, AS_POOL_FLAG_LOAD_FLATPAK);
	}
}

/**
 * as_pool_get_os_metadata_cache_age:
 * @pool: An instance of #AsPool.
 *
 * Get the age of the system cache for OS catalog data.
 */
time_t
as_pool_get_os_metadata_cache_age (AsPool *pool)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockReaderLocker) locker = g_rw_lock_reader_locker_new (&priv->rw_lock);
	return as_cache_get_ctime (priv->cache,
				   AS_COMPONENT_SCOPE_SYSTEM,
				   OS_CATALOG_CACHE_KEY,
				   NULL);
}

/**
 * as_pool_override_cache_location:
 * @pool: An instance of #AsPool.
 * @dir_sys: Directory to store system/non-writable cache
 * @dir_user: Directory to store writable/user cache.
 *
 * Override the automatic cache location placement.
 * This is useful primarily for debugging purposes and unit tests.
 **/
void
as_pool_override_cache_locations (AsPool *pool, const gchar *dir_sys, const gchar *dir_user)
{
	AsPoolPrivate *priv = GET_PRIVATE (pool);
	g_autoptr(GRWLockWriterLocker) locker = g_rw_lock_writer_locker_new (&priv->rw_lock);

	g_free (priv->cache_dir_sys);
	g_free (priv->cache_dir_user);
	priv->cache_dir_sys = g_strdup (dir_sys != NULL ? dir_sys : dir_user);
	priv->cache_dir_user = g_strdup (dir_user != NULL ? dir_user : dir_sys);
	as_pool_apply_cache_settings (pool, priv->cache);
}

/**
 * as_pool_error_quark:
 *
 * Return value: An error quark.
 **/
GQuark
as_pool_error_quark (void)
{
	static GQuark quark = 0;
	if (!quark)
		quark = g_quark_from_static_string ("AsPool");
	return quark;
}

/**
 * as_pool_new:
 *
 * Creates a new #AsPool.
 *
 * Returns: (transfer full): a #AsPool
 *
 **/
AsPool *
as_pool_new (void)
{
	AsPool *pool;
	pool = g_object_new (AS_TYPE_POOL, NULL);
	return AS_POOL (pool);
}
