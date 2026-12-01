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

/**
 * SECTION:as-metadata
 * @short_description: Parse & serialize various AppStream metadata
 * @include: appstream.h
 *
 * This object parses MetaInfo data, AppStream Catalog metadata
 * and AppStream release metadata into #AsComponent representations.
 *
 * It is also able to serialize #AsComponent entities into their
 * various AppStream XML/YAML representations.
 *
 * See also: #AsComponent, #AsRelease, #AsPool
 */

#include <config.h>
#include <glib.h>
#include <string.h>

#include "as-metadata.h"

#include "as-utils.h"
#include "as-utils-private.h"
#include "as-locale-private.h"
#include "as-component.h"
#include "as-component-private.h"
#include "as-release-list-private.h"
#include "as-context-private.h"
#include "as-desktop-entry.h"
#include "as-zstd-decompressor.h"

#include "as-xml.h"
#include "as-yaml.h"

typedef struct {
	AsFormatVersion format_version;
	AsFormatStyle mode;
	gchar *locale;
	gchar *origin;
	gchar *media_baseurl;
	gchar *arch;
	gint default_priority;

	gboolean update_existing;
	gboolean write_header;
	AsParseFlags parse_flags;

	AsComponentBox *cbox;
	GPtrArray *releases; /* of AsReleaseList */
} AsMetadataPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (AsMetadata, as_metadata, G_TYPE_OBJECT)
#define GET_PRIVATE(o) (as_metadata_get_instance_private (o))

/**
 * as_metadata_file_guess_style:
 * @filename: a file name
 *
 * Guesses the AppStream metadata style (metainfo or catalog) based on
 * the filename.
 *
 * Return value: An #AsFormatStyle, e.g. %AS_FORMAT_STYLE_METAINFO.
 *
 * Since: 0.14.0
 **/
AsFormatStyle
as_metadata_file_guess_style (const gchar *filename)
{
	if (g_str_has_suffix (filename, ".yml"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".yml.gz"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".yml.zst"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".yaml"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".yaml.gz"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".yaml.zst"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".appdata.xml"))
		return AS_FORMAT_STYLE_METAINFO;
	if (g_str_has_suffix (filename, ".appdata.xml.in"))
		return AS_FORMAT_STYLE_METAINFO;
	if (g_str_has_suffix (filename, ".metainfo.xml"))
		return AS_FORMAT_STYLE_METAINFO;
	if (g_str_has_suffix (filename, ".metainfo.xml.in"))
		return AS_FORMAT_STYLE_METAINFO;
	if (g_str_has_suffix (filename, ".metainfo.xml.in.in"))
		return AS_FORMAT_STYLE_METAINFO;
	if (g_str_has_suffix (filename, ".xml"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".xml.gz"))
		return AS_FORMAT_STYLE_CATALOG;
	if (g_str_has_suffix (filename, ".xml.zst"))
		return AS_FORMAT_STYLE_CATALOG;
	return AS_FORMAT_STYLE_UNKNOWN;
}

/**
 * as_metadata_init:
 **/
static void
as_metadata_init (AsMetadata *metad)
{
	gchar *str;
	AsMetadataPrivate *priv = GET_PRIVATE (metad);

	/* set active BCP47 locale */
	str = as_locale_get_current_bcp47 ();
	as_metadata_set_locale (metad, str);
	g_free (str);

	priv->format_version = AS_FORMAT_VERSION_LATEST;
	priv->mode = AS_FORMAT_STYLE_METAINFO;
	priv->default_priority = 0;
	priv->write_header = TRUE;
	priv->update_existing = FALSE;
	priv->parse_flags = AS_PARSE_FLAG_NONE;

	priv->cbox = as_component_box_new_simple ();
	priv->releases = g_ptr_array_new_with_free_func (g_object_unref);
}

/**
 * as_metadata_finalize:
 **/
static void
as_metadata_finalize (GObject *object)
{
	AsMetadata *metad = AS_METADATA (object);
	AsMetadataPrivate *priv = GET_PRIVATE (metad);

	g_free (priv->locale);
	g_free (priv->origin);
	g_free (priv->media_baseurl);
	g_free (priv->arch);

	g_object_unref (priv->cbox);
	g_ptr_array_unref (priv->releases);

	G_OBJECT_CLASS (as_metadata_parent_class)->finalize (object);
}

/**
 * as_metadata_new_context:
 **/
static AsContext *
as_metadata_new_context (AsMetadata *metad, AsFormatStyle style, const gchar *fname)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	AsContext *context = as_context_new ();

	as_context_set_format_version (context, priv->format_version);
	as_context_set_locale (context, priv->locale);
	as_context_set_origin (context, priv->origin);
	as_context_set_architecture (context, priv->arch);
	as_context_set_priority (context, priv->default_priority);

	if (!as_flags_contains (priv->parse_flags, AS_PARSE_FLAG_IGNORE_MEDIABASEURL))
		as_context_set_media_baseurl (context, priv->media_baseurl);

	as_context_set_style (context, style);
	as_context_set_filename (context, fname);

	return context;
}

/**
 * as_metadata_clear_components:
 * @metad: an instance of #AsMetadata.
 *
 * Remove all previously parsed or manually added components.
 **/
void
as_metadata_clear_components (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	as_component_box_clear (priv->cbox);
}

/**
 * as_metadata_xml_parse_components_node:
 */
static void
as_metadata_xml_parse_components_node (AsMetadata *metad,
				       AsContext *context,
				       xmlNode *node,
				       GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	xmlNode *iter;
	GError *tmp_error = NULL;
	gchar *priority_str;
	gchar *tmp;

	/* set origin of this metadata */
	tmp = as_xml_get_prop_value (node, "origin");
	as_context_set_origin (context, tmp);
	as_metadata_set_origin (metad, tmp);
	g_free (tmp);

	/* set baseurl for the media files */
	if (!as_flags_contains (priv->parse_flags, AS_PARSE_FLAG_IGNORE_MEDIABASEURL)) {
		tmp = as_xml_get_prop_value (node, "media_baseurl");
		as_context_set_media_baseurl (context, tmp);
		as_metadata_set_media_baseurl (metad, tmp);
		g_free (tmp);
	}

	/* set architecture for the components */
	tmp = as_xml_get_prop_value (node, "architecture");
	as_context_set_architecture (context, tmp);
	as_metadata_set_architecture (metad, tmp);
	g_free (tmp);

	/* catalog metadata allows setting a priority for components */
	priority_str = as_xml_get_prop_value (node, "priority");
	if (priority_str != NULL) {
		gint priority;
		priority = g_ascii_strtoll (priority_str, NULL, 10);
		as_context_set_priority (context, priority);
	}
	g_free (priority_str);

	for (iter = node->children; iter != NULL; iter = iter->next) {
		g_autoptr(AsComponent) cpt = NULL;

		/* discard spaces */
		if (iter->type != XML_ELEMENT_NODE)
			continue;

		cpt = as_component_new ();
		if (as_component_load_from_xml (cpt, context, iter, &tmp_error)) {
			as_component_set_origin_kind (cpt, AS_ORIGIN_KIND_CATALOG);
			as_component_box_add (priv->cbox, cpt, NULL);
		} else {
			if (tmp_error != NULL) {
				g_propagate_error (error, tmp_error);
				return;
			}
		}
	}
}

/**
 * as_metadata_yaml_parse_catalog_doc:
 * @metad: an instance of #AsMetadata.
 * @context: an #AsContext
 * @data: YAML metadata to parse
 * @data_len: Length of @data
 * @error: a #GError
 *
 * Read an array of #AsComponent from AppStream YAML metadata.
 *
 * Returns: (transfer container) (element-type AsComponent) (nullable): An array of #AsComponent or %NULL
 */
static GPtrArray *
as_metadata_yaml_parse_catalog_doc (AsMetadata *metad,
				    AsContext *context,
				    const gchar *data,
				    gssize data_len,
				    GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	struct fy_parser *parser = NULL;
	struct fy_document *ydoc = NULL;
	gboolean header = TRUE;
	gboolean ret = TRUE;
	g_autoptr(GPtrArray) cpts = NULL;
	struct fy_parse_cfg ycfg = {
		.search_path = "",
		.flags =
		    FYPCF_DEFAULT_VERSION_1_2 | /* AppStream YAML is always 1.2 or higher */
		    FYPCF_ALLOW_DUPLICATE_KEYS /* allowing duplicate keys vastly improves parsing speed
						* with libfyaml 0.9, which is what we care about here. */
	};

	/* we ignore empty data - usually happens if the file is broken, e.g. by disk corruption
	 * or download interruption. */
	if (data == NULL)
		return NULL;

	/* create container for the components we find */
	cpts = g_ptr_array_new_with_free_func (g_object_unref);

	/* initialize YAML parser */
	ycfg.diag = as_yaml_error_diag_create ();
	parser = fy_parser_create (&ycfg);
	if (parser == NULL) {
		g_set_error_literal (error,
				     AS_METADATA_ERROR,
				     AS_METADATA_ERROR_PARSE,
				     "Failed to create YAML parser.");
		fy_diag_destroy (ycfg.diag);
		return NULL;
	}

	if (fy_parser_set_string (parser, data, (size_t) data_len) != 0) {
		ret = FALSE;
		goto out;
	}

	/* Parse each document in the YAML stream */
	while ((ydoc = fy_parse_load_document (parser)) != NULL) {
		struct fy_node *root = fy_document_root (ydoc);
		struct fy_node_pair *fynp;
		gpointer yiter = NULL;
		gboolean header_found = FALSE;

		if (root == NULL) {
			fy_document_destroy (ydoc);
			continue;
		}

		if (!fy_node_is_mapping (root)) {
			if (header) {
				g_set_error_literal (
				    error,
				    AS_METADATA_ERROR,
				    AS_METADATA_ERROR_FAILED,
				    "Invalid DEP-11 file found: Root is not a mapping");
				ret = FALSE;
				fy_document_destroy (ydoc);
				break;
			}
			fy_document_destroy (ydoc);
			continue;
		}

		if (header) {
			/* Parse header document. We collect the values first and only apply
			 * them once the whole header was read, because keys which are absent
			 * have to reset the respective value: This #AsMetadata instance may
			 * have been used to parse a different file before, and none of that
			 * file's header must ever leak into this document. */
			const gchar *h_origin = NULL;
			const gchar *h_media_baseurl = NULL;
			const gchar *h_architecture = NULL;
			gint h_priority = priv->default_priority;

			while ((fynp = fy_node_mapping_iterate (root, &yiter)) != NULL) {
				struct fy_node *key_node = fy_node_pair_key (fynp);
				struct fy_node *value_node = fy_node_pair_value (fynp);
				const gchar *key;
				const gchar *value;

				if (key_node == NULL || value_node == NULL) {
					ret = FALSE;
					g_set_error_literal (
					    error,
					    AS_METADATA_ERROR,
					    AS_METADATA_ERROR_FAILED,
					    "Invalid DEP-11 file found: Header invalid");
					break;
				}

				key = fy_node_get_scalar0 (key_node);
				value = fy_node_get_scalar0 (value_node);

				if (g_strcmp0 (key, "File") == 0) {
					if (g_strcmp0 (value, "DEP-11") != 0) {
						ret = FALSE;
						g_set_error_literal (
						    error,
						    AS_METADATA_ERROR,
						    AS_METADATA_ERROR_FAILED,
						    "Invalid DEP-11 file found: Header invalid");
						break;
					}
					header_found = TRUE;
				}

				if (!header_found)
					continue;

				if (g_strcmp0 (key, "Origin") == 0) {
					if (value != NULL) {
						h_origin = value;
					} else {
						ret = FALSE;
						g_set_error_literal (error,
								     AS_METADATA_ERROR,
								     AS_METADATA_ERROR_FAILED,
								     "Invalid DEP-11 file found: "
								     "No origin set in header.");
						break;
					}
				} else if (g_strcmp0 (key, "Priority") == 0) {
					if (value != NULL)
						h_priority = (gint) g_ascii_strtoll (value,
										     NULL,
										     10);
				} else if (g_strcmp0 (key, "MediaBaseUrl") == 0) {
					if (value != NULL)
						h_media_baseurl = value;
				} else if (g_strcmp0 (key, "Architecture") == 0) {
					if (value != NULL)
						h_architecture = value;
				}
			}

			if (!ret) {
				fy_document_destroy (ydoc);
				break;
			}

			/* apply the header data, resetting everything the header did not set */
			as_context_set_origin (context, h_origin);
			as_metadata_set_origin (metad, h_origin);

			if (!as_flags_contains (priv->parse_flags,
						AS_PARSE_FLAG_IGNORE_MEDIABASEURL)) {
				as_context_set_media_baseurl (context, h_media_baseurl);
				as_metadata_set_media_baseurl (metad, h_media_baseurl);
			}

			as_context_set_architecture (context, h_architecture);
			as_metadata_set_architecture (metad, h_architecture);

			as_context_set_priority (context, h_priority);

			header = FALSE;

			if (!header_found) {
				/* This is not a header document, treat it as a component */
				AsComponent *cpt = as_component_new ();
				if (as_component_load_from_yaml (cpt, context, root, NULL)) {
					/* add found component to the results set */
					g_ptr_array_add (cpts, cpt);
				} else {
					g_warning ("Parsing of YAML metadata failed: Could not "
						   "read data for component.");
					g_object_unref (cpt);
				}
			}
		} else {
			/* Parse component document */
			AsComponent *cpt = as_component_new ();
			if (as_component_load_from_yaml (cpt, context, root, NULL)) {
				/* add found component to the results set */
				g_ptr_array_add (cpts, cpt);
			} else {
				g_warning ("Parsing of YAML metadata failed: Could not read data "
					   "for component.");
				g_object_unref (cpt);
			}
		}

		fy_document_destroy (ydoc);
	}

out:
	/* check for errors */
	if (fy_diag_got_error (ycfg.diag) || !ret) {
		g_autofree gchar *yaml_error = as_yaml_make_error_message (ycfg.diag);

		if (yaml_error == NULL) {
			g_set_error_literal (error,
					     AS_METADATA_ERROR,
					     AS_METADATA_ERROR_PARSE,
					     "Failed to parse YAML data.");
		} else {
			g_set_error (error,
				     AS_METADATA_ERROR,
				     AS_METADATA_ERROR_PARSE,
				     "Failed to parse YAML: %s",
				     yaml_error);
		}

		/* ensure we return FALSE, parsing failed */
		ret = FALSE;
	}

	fy_parser_destroy (parser);
	fy_diag_destroy (ycfg.diag);

	/* return NULL on error, otherwise return the list of found components */
	if (ret)
		return g_steal_pointer (&cpts);
	else
		return NULL;
}

/**
 * as_metadata_parse_raw:
 *
 * Parses AppStream metadata.
 **/
static gboolean
as_metadata_parse_raw (AsMetadata *metad,
		       const gchar *data,
		       gssize data_len,
		       AsFormatKind format,
		       const gchar *filename,
		       GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_return_val_if_fail (format > AS_FORMAT_KIND_UNKNOWN && format < AS_FORMAT_KIND_LAST,
			      FALSE);

	if (format == AS_FORMAT_KIND_XML) {
		g_autoptr(AsContext) context = NULL;
		xmlDoc *doc;
		xmlNode *root;

		/* the parser needs the context already, so it can leave out translations we don't use */
		context = as_metadata_new_context (metad,
						   priv->mode == AS_FORMAT_STYLE_CATALOG
						       ? AS_FORMAT_STYLE_CATALOG
						       : AS_FORMAT_STYLE_METAINFO,
						   filename);
		doc = as_xml_parse_document (context,
					     data,
					     data_len,
					     FALSE, /* pedantic */
					     error);
		if (doc == NULL)
			return FALSE;
		root = xmlDocGetRootElement (doc);

		if (priv->mode == AS_FORMAT_STYLE_CATALOG) {
			if (g_strcmp0 ((gchar *) root->name, "components") == 0) {
				as_metadata_xml_parse_components_node (metad, context, root, error);
			} else if (g_strcmp0 ((gchar *) root->name, "component") == 0) {
				g_autoptr(AsComponent) cpt = as_component_new ();
				/* we explicitly allow parsing single component entries in distro-XML mode, since this is a scenario
				* which might very well happen, e.g. in AppStream metadata generators */
				if (as_component_load_from_xml (cpt, context, root, error))
					as_component_box_add (priv->cbox, cpt, NULL);
			} else {
				g_set_error_literal (
				    error,
				    AS_METADATA_ERROR,
				    AS_METADATA_ERROR_FAILED,
				    "XML file does not contain valid AppStream data!");
				xmlFreeDoc (doc);
				return FALSE;
			}
		} else {
			g_autoptr(AsComponent) cpt = NULL;

			if (priv->update_existing) {
				/* we should update the existing component with new metadata */
				cpt = as_metadata_get_component (metad);
				if (cpt == NULL) {
					g_set_error_literal (
					    error,
					    AS_METADATA_ERROR,
					    AS_METADATA_ERROR_NO_COMPONENT,
					    "No component found that could be updated.");
					xmlFreeDoc (doc);
					return FALSE;
				} else {
					cpt = g_object_ref (cpt);
					as_component_load_from_xml (cpt, context, root, error);
				}
			} else {
				cpt = as_component_new ();
				if (as_component_load_from_xml (cpt, context, root, error))
					as_component_box_add (priv->cbox, cpt, NULL);
			}

			if (cpt != NULL)
				as_component_set_origin_kind (cpt, AS_ORIGIN_KIND_METAINFO);
		}

		/* free the XML document */
		xmlFreeDoc (doc);
		return TRUE;
	}

	if (format == AS_FORMAT_KIND_YAML) {
		if (priv->mode == AS_FORMAT_STYLE_CATALOG) {
			g_autoptr(AsContext) context = NULL;
			g_autoptr(GPtrArray) new_cpts = NULL;
			guint i;

			context = as_metadata_new_context (metad,
							   AS_FORMAT_STYLE_CATALOG,
							   filename);
			new_cpts = as_metadata_yaml_parse_catalog_doc (metad,
								       context,
								       data,
								       data_len,
								       error);
			if (new_cpts == NULL)
				return TRUE;
			for (i = 0; i < new_cpts->len; i++) {
				AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (new_cpts, i));
				as_component_set_origin_kind (cpt, AS_ORIGIN_KIND_CATALOG);

				as_component_box_add (priv->cbox, cpt, NULL);
			}
		} else {
			g_set_error_literal (error,
					     AS_METADATA_ERROR,
					     AS_METADATA_ERROR_FORMAT_UNEXPECTED,
					     "Can not load non-catalog AppStream YAML data, "
					     "because their format is not specified.");
			return FALSE;
		}
		return TRUE;
	}

	if (format == AS_FORMAT_KIND_DESKTOP_ENTRY) {
		g_set_error_literal (error,
				     AS_METADATA_ERROR,
				     AS_METADATA_ERROR_FORMAT_UNEXPECTED,
				     "Refusing to load desktop entry without knowing its ID. Use "
				     "as_metadata_parse_desktop() to parse .desktop files.");
		return FALSE;
	}

	g_set_error_literal (error,
			     AS_METADATA_ERROR,
			     AS_METADATA_ERROR_FORMAT_UNEXPECTED,
			     "The selected metadata format is unknown.");
	return FALSE;
}

/**
 * as_metadata_parse_data:
 * @metad: An instance of #AsMetadata.
 * @data: Metadata describing one or more software components as string.
 * @data_len: Length of @data, or -1 if length is unknown and @data is NULL-terminated.
 * @format: The format of the data (XML or YAML).
 * @error: A #GError or %NULL.
 *
 * Parses any AppStream metadata into one or more #AsComponent instances.
 *
 * Returns: %TRUE on success.
 **/
gboolean
as_metadata_parse_data (AsMetadata *metad,
			const gchar *data,
			gssize data_len,
			AsFormatKind format,
			GError **error)
{
	return as_metadata_parse_raw (metad, data, data_len, format, NULL, error);
}

/**
 * as_metadata_parse_bytes:
 * @metad: An instance of #AsMetadata.
 * @bytes: Metadata describing one or more software components.
 * @format: The format of the data (XML or YAML).
 * @error: A #GError or %NULL.
 *
 * Parses any AppStream metadata into one or more #AsComponent instances.
 *
 * Returns: %TRUE on success.
 *
 * Since: 0.14.0
 **/
gboolean
as_metadata_parse_bytes (AsMetadata *metad, GBytes *bytes, AsFormatKind format, GError **error)
{
	gsize data_len;
	const gchar *data = g_bytes_get_data (bytes, &data_len);
	return as_metadata_parse_raw (metad, data, data_len, format, NULL, error);
}

/**
 * as_metadata_parse_desktop_data:
 * @metad: An instance of #AsMetadata.
 * @cid: The component-id the new #AsComponent should have.
 * @data: Metadata describing one or more software components.
 * @data_len: The data length, or -1 if unknown and null-terminated.
 * @error: A #GError or %NULL.
 *
 * Parses XDG Desktop Entry metadata and adds it to the list of parsed entities.
 *
 * Please note that not every desktop-entry file will result in a valid component
 * being generated, even if parsing succeeds without error (The desktiop-entry file
 * may be valid but not generate a component on purpose).
 *
 * Returns: %TRUE if the file was parsed without error.
 **/
gboolean
as_metadata_parse_desktop_data (AsMetadata *metad,
				const gchar *cid,
				const gchar *data,
				gssize data_len,
				GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	gboolean ret;
	GError *tmp_error = NULL;
	g_autoptr(AsComponent) cpt = as_component_new ();

	as_component_set_id (cpt, cid);
	ret = as_desktop_entry_parse_data (cpt,
					   data,
					   data_len,
					   priv->format_version,
					   TRUE,
					   NULL, /* issues */
					   NULL, /* l10n function */
					   NULL, /* l10n func user data */
					   &tmp_error);
	if (ret)
		ret = !as_is_empty (cid);
	if (!ret) {
		if (tmp_error == NULL) {
			if (cid == NULL)
				g_debug ("No component found in desktop-entry data.");
			else
				g_debug ("No component found in desktop-entry file: %s", cid);

			/* not an actual error here, we just haven't found data */
			ret = TRUE;
		} else {
			g_propagate_error (error, tmp_error);
			ret = FALSE;
		}
		return ret;
	}

	/* ensure the right locale is set on the component's context */
	as_component_set_context_locale (cpt, priv->locale);

	/* add component to our list */
	as_component_box_add (priv->cbox, cpt, NULL);

	return TRUE;
}

/**
 * as_metadata_parse_file:
 * @metad: A valid #AsMetadata instance
 * @file: #GFile for the upstream metadata
 * @format: The format the data is in, or %AS_FORMAT_KIND_UNKNOWN if not known.
 * @error: A #GError or %NULL.
 *
 * Parses an AppStream upstream metadata file.
 *
 * If @file does not exist, %G_IO_ERROR_NOT_FOUND will be returned. Other
 * #GIOErrors and #AsMetadataErrors may be returned as appropriate.
 *
 * Returns: %TRUE if the file was parsed without error.
 **/
gboolean
as_metadata_parse_file (AsMetadata *metad, GFile *file, AsFormatKind format, GError **error)
{
	g_autofree gchar *file_basename = NULL;
	g_autofree gchar *filename = NULL;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GInputStream) file_stream = NULL;
	g_autoptr(GInputStream) stream_data = NULL;
	g_autoptr(GConverter) conv = NULL;
	g_autoptr(GString) asdata = NULL;
	GError *tmp_error = NULL;
	gssize len;
	const gsize buffer_size = 1024 * 32;
	g_autofree gchar *buffer = NULL;
	const gchar *content_type = NULL;

	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
				  G_FILE_QUERY_INFO_NONE,
				  NULL,
				  NULL);
	if (info != NULL)
		content_type = g_file_info_get_attribute_string (
		    info,
		    G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);

	file_basename = g_file_get_basename (file);
	filename = g_file_get_path (file);
	if (format == AS_FORMAT_KIND_UNKNOWN) {
		/* we should autodetect the format type. assume XML until we can find evidence that it's YAML */
		format = AS_FORMAT_KIND_XML;

		/* check if we are dealing with a YAML document */
		if (g_strcmp0 (content_type, "application/x-yaml") == 0)
			format = AS_FORMAT_KIND_YAML;

		if ((g_str_has_suffix (file_basename, ".yml.gz")) ||
		    (g_str_has_suffix (file_basename, ".yaml.gz")) ||
		    (g_str_has_suffix (file_basename, ".yml")) ||
		    (g_str_has_suffix (file_basename, ".yaml"))) {
			format = AS_FORMAT_KIND_YAML;
		}

		/* check if we have a .desktop file */
		if (g_str_has_suffix (file_basename, ".desktop"))
			format = AS_FORMAT_KIND_DESKTOP_ENTRY;
	}

	file_stream = G_INPUT_STREAM (g_file_read (file, NULL, &tmp_error));
	if (file_stream == NULL) {
		g_propagate_error (error, tmp_error);
		return FALSE;
	}

	if (as_str_equal0 (content_type, "application/zstd")) {
		/* decompress the Zstd stream */
		conv = G_CONVERTER (as_zstd_decompressor_new ());
		stream_data = g_converter_input_stream_new (file_stream, conv);

	} else if (as_str_equal0 (content_type, "application/gzip") ||
		   as_str_equal0 (content_type, "application/x-gzip")) {
		/* decompress the GZip stream */
		conv = G_CONVERTER (g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP));
		stream_data = g_converter_input_stream_new (file_stream, conv);
	} else {
		stream_data = g_object_ref (file_stream);
	}

	/* Now read the whole file into memory to parse it.
	 * On memory-contrained systems we could adjust the code later to allow parsing
	 * a stream of data instead.
	 */

	asdata = g_string_new ("");
	buffer = g_malloc (buffer_size);
	while ((len = g_input_stream_read (stream_data, buffer, buffer_size, NULL, &tmp_error)) >
	       0) {
		g_string_append_len (asdata, buffer, len);
	}
	/* check if there was an error */
	if (len < 0) {
		g_propagate_error (error, tmp_error);
		return FALSE;
	}

	/* parse metadata */
	if (format == AS_FORMAT_KIND_DESKTOP_ENTRY)
		as_metadata_parse_desktop_data (metad,
						file_basename,
						asdata->str,
						asdata->len,
						&tmp_error);
	else
		as_metadata_parse_raw (metad,
				       asdata->str,
				       asdata->len,
				       format,
				       filename,
				       &tmp_error);
	if (tmp_error != NULL) {
		g_propagate_error (error, tmp_error);
		return FALSE;
	}
	return TRUE;
}

/**
 * as_metadata_parse_releases_bytes:
 * @metad: An instance of #AsMetadata.
 * @bytes: Metadata describing release notes.
 * @error: A #GError or %NULL.
 *
 * Parses any AppStream release metadata into #AsRelease objects.
 * You can retrieve the last parsed #AsReleaseList using %as_metadata_get_release_list.
 *
 * Returns: %TRUE on success.
 *
 * Since: 0.16.0
 **/
gboolean
as_metadata_parse_releases_bytes (AsMetadata *metad, GBytes *bytes, GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_autoptr(AsReleaseList) releases = NULL;
	g_autoptr(AsContext) context = NULL;
	xmlDoc *xdoc;
	xmlNode *xroot;
	gsize data_len;
	const gchar *data = g_bytes_get_data (bytes, &data_len);

	context = as_metadata_new_context (metad, AS_FORMAT_STYLE_METAINFO, NULL);
	xdoc = as_xml_parse_document (context,
				      data,
				      data_len,
				      FALSE, /* pedantic */
				      error);
	if (xdoc == NULL)
		return FALSE;

	releases = as_release_list_new ();

	/* load releases */
	xroot = xmlDocGetRootElement (xdoc);
	for (xmlNode *iter = xroot->children; iter != NULL; iter = iter->next) {
		if (iter->type != XML_ELEMENT_NODE)
			continue;
		if (as_str_equal0 (iter->name, "release")) {
			g_autoptr(AsRelease) release = as_release_new ();
			if (as_release_load_from_xml (release, context, iter, NULL))
				as_release_list_add (releases, release);
		}
	}
	xmlFreeDoc (xdoc);

	g_ptr_array_add (priv->releases, g_steal_pointer (&releases));
	return TRUE;
}

/**
 * as_metadata_parse_releases_file:
 * @metad: A valid #AsMetadata instance
 * @file: #GFile for the release metadata
 * @error: A #GError or %NULL.
 *
 * Parses any AppStream release metadata into #AsRelease objects
 * using the provided file.
 * You can retrieve the last parsed #AsReleaseList using %as_metadata_get_release_list.
 *
 * Returns: %TRUE on success.
 *
 * Since: 0.16.0
 **/
gboolean
as_metadata_parse_releases_file (AsMetadata *metad, GFile *file, GError **error)
{
	g_autoptr(GFileInputStream) input_stream = NULL;
	g_autoptr(GByteArray) byte_array = NULL;
	g_autoptr(GBytes) bytes = NULL;
	gsize bytes_read;

	input_stream = g_file_read (file, NULL, error);
	if (input_stream == NULL)
		return FALSE;

	byte_array = g_byte_array_new ();
	do {
		guint8 buffer[1024];
		if (!g_input_stream_read_all (G_INPUT_STREAM (input_stream),
					      buffer,
					      sizeof (buffer),
					      &bytes_read,
					      NULL,
					      error))
			return FALSE;

		if (bytes_read > 0)
			g_byte_array_append (byte_array, buffer, bytes_read);
	} while (bytes_read > 0);

	bytes = g_byte_array_free_to_bytes (g_steal_pointer (&byte_array));
	return as_metadata_parse_releases_bytes (metad, bytes, error);
}

/**
 * as_metadata_releases_to_data:
 * @metad: A valid #AsMetadata instance
 * @releases: the #AsReleaseList to convert.
 * @error: A #GError or %NULL.
 *
 * Convert a releases of an #AsReleaseList entity into a release metadata XML representation.
 *
 * Returns: The XML representation or %NULL on error.
 *
 * Since: 0.16.0
 **/
gchar *
as_metadata_releases_to_data (AsMetadata *metad, AsReleaseList *releases, GError **error)
{
	xmlNode *root;
	g_autoptr(AsContext) context = NULL;

	root = as_xml_node_new ("releases");
	context = as_metadata_new_context (metad, AS_FORMAT_STYLE_METAINFO, NULL);

	as_release_list_sort (releases);
	for (guint i = 0; i < as_release_list_len (releases); i++) {
		AsRelease *rel = as_release_list_index (releases, i);
		as_release_to_xml_node (rel, context, root);
	}

	return as_xml_node_free_to_str (root, error);
}

/**
 * as_metadata_get_release_list:
 * @metad: a #AsMetadata instance.
 *
 * Gets the recently parsed #AsReleaseList entry.
 *
 * Returns: (transfer none) (nullable): An #AsReleaseList or %NULL
 **/
AsReleaseList *
as_metadata_get_release_list (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);

	if (priv->releases->len == 0)
		return NULL;
	return AS_RELEASE_LIST (g_ptr_array_index (priv->releases, priv->releases->len - 1));
}

/**
 * as_metadata_get_release_lists:
 * @metad: a #AsMetadata instance.
 *
 * Returns: (transfer none) (element-type AsReleaseList): A #GPtrArray of all parsed release metadata.
 **/
GPtrArray *
as_metadata_get_release_lists (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->releases;
}

/**
 * as_metadata_clear_releases:
 * @metad: a #AsMetadata instance.
 *
 * Remove all previously parsed releases entries.
 */
void
as_metadata_clear_releases (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_ptr_array_set_size (priv->releases, 0);
}

/**
 * as_metadata_save_data:
 */
static gboolean
as_metadata_save_data (AsMetadata *metad, const gchar *fname, const gchar *metadata, GError **error)
{
	g_autoptr(GFile) file = NULL;
	GError *tmp_error = NULL;

	file = g_file_new_for_path (fname);
	if (g_str_has_suffix (fname, ".gz")) {
		g_autoptr(GOutputStream) out2 = NULL;
		g_autoptr(GOutputStream) out = NULL;
		GZlibCompressor *compressor = NULL;

		/* write a gzip compressed file */
		compressor = g_zlib_compressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP, -1);
		out = g_memory_output_stream_new_resizable ();
		out2 = g_converter_output_stream_new (out, G_CONVERTER (compressor));
		g_object_unref (compressor);

		/* ensure data is not NULL */
		if (metadata == NULL) {
			g_set_error_literal (error,
					     AS_METADATA_ERROR,
					     AS_METADATA_ERROR_FAILED,
					     "Metadata to save was NULL.");
			return FALSE;
		}

		if (!g_output_stream_write_all (out2,
						metadata,
						strlen (metadata),
						NULL,
						NULL,
						&tmp_error)) {
			g_propagate_error (error, tmp_error);
			return FALSE;
		}

		g_output_stream_close (out2, NULL, &tmp_error);
		if (tmp_error != NULL) {
			g_propagate_error (error, tmp_error);
			return FALSE;
		}

		if (!g_file_replace_contents (
			file,
			g_memory_output_stream_get_data (G_MEMORY_OUTPUT_STREAM (out)),
			g_memory_output_stream_get_data_size (G_MEMORY_OUTPUT_STREAM (out)),
			NULL,
			FALSE,
			G_FILE_CREATE_NONE,
			NULL,
			NULL,
			&tmp_error)) {
			g_propagate_error (error, tmp_error);
			return FALSE;
		}
	} else {
		GFileOutputStream *fos = NULL;
		GDataOutputStream *dos = NULL;

		/* write uncompressed file */
		if (g_file_query_exists (file, NULL)) {
			fos = g_file_replace (file,
					      NULL,
					      FALSE,
					      G_FILE_CREATE_REPLACE_DESTINATION,
					      NULL,
					      &tmp_error);
		} else {
			fos = g_file_create (file,
					     G_FILE_CREATE_REPLACE_DESTINATION,
					     NULL,
					     &tmp_error);
		}

		if (tmp_error != NULL) {
			g_object_unref (fos);
			g_propagate_error (error, tmp_error);
			return FALSE;
		}

		dos = g_data_output_stream_new (G_OUTPUT_STREAM (fos));
		g_data_output_stream_put_string (dos, metadata, NULL, &tmp_error);

		g_object_unref (dos);
		g_object_unref (fos);

		if (tmp_error != NULL) {
			g_propagate_error (error, tmp_error);
			return FALSE;
		}
	}

	return TRUE;
}

/**
 * as_metadata_save_metainfo:
 * @fname: The filename for the new metadata file.
 * @format: The format to save this file in. Only XML is supported at time.
 *
 * Serialize #AsComponent instance to XML and save it to file.
 * An existing file at the same location will be overridden.
 *
 * Returns: %TRUE if the file was written without error.
 */
gboolean
as_metadata_save_metainfo (AsMetadata *metad,
			   const gchar *fname,
			   AsFormatKind format,
			   GError **error)
{
	g_autofree gchar *xml_data = NULL;
	GError *tmp_error = NULL;

	xml_data = as_metadata_component_to_metainfo (metad, format, &tmp_error);
	if (tmp_error != NULL) {
		g_propagate_error (error, tmp_error);
		return FALSE;
	}
	return as_metadata_save_data (metad, fname, xml_data, error);
}

/**
 * as_metadata_save_catalog:
 * @metad: An instance of #AsMetadata.
 * @fname: The filename for the new metadata file.
 *
 * Serialize all #AsComponent instances to XML or YAML metadata and save
 * the data to a file.
 * An existing file at the same location will be overridden.
 *
 * Returns: %TRUE if the file was written without error.
 */
gboolean
as_metadata_save_catalog (AsMetadata *metad,
			  const gchar *fname,
			  AsFormatKind format,
			  GError **error)
{
	g_autofree gchar *data = NULL;
	GError *tmp_error = NULL;

	data = as_metadata_components_to_catalog (metad, format, &tmp_error);
	if (tmp_error != NULL) {
		g_propagate_error (error, tmp_error);
		return FALSE;
	}
	return as_metadata_save_data (metad, fname, data, error);
}

/**
 * as_metadata_component_to_metainfo:
 * @metad: An instance of #AsMetadata.
 * @format: The format to use (XML or YAML)
 * @error: A #GError
 *
 * Convert an #AsComponent to metainfo data.
 * This will always be XML, YAML is no valid format for metainfo files.
 *
 * The amount of localization included in the metadata depends on how the #AsComponent
 * was initially loaded and whether it contains data for all locale.
 *
 * The first #AsComponent added to the internal list will be transformed.
 * In case no component is present, %NULL is returned.
 *
 * Returns: (transfer full) (nullable): A string containing the XML metadata, or %NULL if there is no component. Free with g_free()
 */
gchar *
as_metadata_component_to_metainfo (AsMetadata *metad, AsFormatKind format, GError **error)
{
	xmlNode *node;
	gchar *xmlstr;
	g_autoptr(AsContext) context = NULL;
	AsComponent *cpt;

	g_return_val_if_fail (format > AS_FORMAT_KIND_UNKNOWN && format < AS_FORMAT_KIND_LAST,
			      NULL);
	if (format == AS_FORMAT_KIND_YAML) {
		g_critical ("Can not serialize to YAML-metainfo, because metainfo files have to be "
			    "XML data.");
		return NULL;
	}

	context = as_metadata_new_context (metad, AS_FORMAT_STYLE_METAINFO, NULL);
	cpt = as_metadata_get_component (metad);
	if (cpt == NULL)
		return NULL;

	node = as_component_to_xml_node (cpt, context, NULL);
	xmlstr = as_xml_node_free_to_str (node, error);

	return xmlstr;
}

/**
 * as_metadata_xml_serialize_to_catalog_with_rootnode:
 *
 * Returns: Valid catalog XML metadata.
 */
static gchar *
as_metadata_xml_serialize_to_catalog_with_rootnode (AsMetadata *metad,
						    AsContext *context,
						    GPtrArray *cpts)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	xmlNode *root;

	root = as_xml_node_new ("components");
	as_xml_add_text_prop (root, "version", as_format_version_to_string (priv->format_version));
	if (priv->origin != NULL)
		as_xml_add_text_prop (root, "origin", priv->origin);
	if (priv->arch != NULL)
		as_xml_add_text_prop (root, "architecture", priv->arch);
	if (as_context_has_media_baseurl (context))
		as_xml_add_text_prop (root,
				      "media_baseurl",
				      as_context_get_media_baseurl (context));

	for (guint i = 0; i < cpts->len; i++) {
		xmlNode *node;
		AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (cpts, i));

		node = as_component_to_xml_node (cpt, context, NULL);
		if (node == NULL)
			continue;
		xmlAddChild (root, node);
	}

	return as_xml_node_free_to_str (root, NULL);
}

/**
 * as_metadata_xml_serialize_to_catalog_without_rootnode:
 *
 * Returns: Catalog XML metadata slices without rootnode.
 */
static gchar *
as_metadata_xml_serialize_to_catalog_without_rootnode (AsMetadata *metad,
						       AsContext *context,
						       GPtrArray *cpts)
{
	guint i;
	GString *out_data;

	out_data = g_string_new ("");

	for (i = 0; i < cpts->len; i++) {
		AsComponent *cpt;
		xmlDoc *doc;
		xmlNode *node;
		xmlBufferPtr buf;
		xmlSaveCtxtPtr sctx;
		cpt = AS_COMPONENT (g_ptr_array_index (cpts, i));

		node = as_component_to_xml_node (cpt, context, NULL);
		if (node == NULL)
			continue;

		doc = xmlNewDoc ((xmlChar *) NULL);
		xmlDocSetRootElement (doc, node);

		buf = xmlBufferCreate ();
		sctx = xmlSaveToBuffer (buf, "utf-8", XML_SAVE_FORMAT | XML_SAVE_NO_DECL);
		xmlSaveDoc (sctx, doc);
		xmlSaveClose (sctx);

		g_string_append (out_data, (const gchar *) xmlBufferContent (buf));
		xmlBufferFree (buf);
		xmlFreeDoc (doc);
	}

	return g_string_free (out_data, FALSE);
}

/**
 * as_yamldata_write_header:
 *
 * Emit a DEP-11 header for the new document.
 */
static void
as_yamldata_write_header (AsContext *context, struct fy_emitter *emitter, gboolean add_timestamp)
{
	struct fy_event *ype;

	ype = fy_emit_event_create (emitter,
				    FYET_DOCUMENT_START,
				    FALSE,
				    fy_version_make (1, 2),
				    NULL);
	fy_emit_event (emitter, ype);

	as_yaml_mapping_start (emitter);

	as_yaml_emit_entry (emitter, "File", "DEP-11");
	as_yaml_emit_entry_str (
	    emitter,
	    "Version",
	    as_format_version_to_string (as_context_get_format_version (context)));
	as_yaml_emit_entry (emitter, "Origin", as_context_get_origin (context));
	if (as_context_has_media_baseurl (context))
		as_yaml_emit_entry (emitter,
				    "MediaBaseUrl",
				    as_context_get_media_baseurl (context));
	if (as_context_get_architecture (context) != NULL)
		as_yaml_emit_entry (emitter, "Architecture", as_context_get_architecture (context));
	if (as_context_get_priority (context) != 0) {
		g_autofree gchar *tmp = g_strdup_printf ("%i", as_context_get_priority (context));
		as_yaml_emit_entry (emitter, "Priority", tmp);
	}

	as_yaml_mapping_end (emitter);

	ype = fy_emit_event_create (emitter, FYET_DOCUMENT_END, TRUE);
	fy_emit_event (emitter, ype);
}

/**
 * as_yamldata_write_handler_cb:
 *
 * Helper function to store the emitted YAML document.
 */
static int
as_yamldata_write_handler_cb (struct fy_emitter *emit,
			      enum fy_emitter_write_type type,
			      const char *str,
			      int len,
			      void *userdata)
{
	GString *result = (GString *) userdata;
	g_string_append_len (result, str, len);

	return len;
}

/**
 * as_metadata_yaml_serialize_to_catalog:
 */
static gchar *
as_metadata_yaml_serialize_to_catalog (AsMetadata *metad,
				       AsContext *context,
				       GPtrArray *cpts,
				       gboolean write_header,
				       gboolean add_timestamp,
				       GError **error)
{
	struct fy_emitter *emitter;
	struct fy_event *ype;
	GString *out_data;
	gboolean res = FALSE;
	struct fy_emitter_cfg ecfg = { .flags = FYECF_MODE_BLOCK | FYECF_INDENT_2 |
						FYECF_WIDTH_132 | FYECF_VERSION_DIR_OFF |
						FYECF_TAG_DIR_OFF | FYECF_DOC_START_MARK_ON,
				       .output = as_yamldata_write_handler_cb };

	if (cpts->len == 0)
		return NULL;

	/* create a GString to receive the output the emitter generates */
	out_data = g_string_new ("");
	ecfg.userdata = out_data;

	/* create the emitter */
	emitter = fy_emitter_create (&ecfg);
	if (emitter == NULL) {
		g_set_error_literal (error,
				     AS_METADATA_ERROR,
				     AS_METADATA_ERROR_FAILED,
				     "Failed to create YAML emitter.");
		g_string_free (out_data, TRUE);
		return NULL;
	}

	/* emit start event */
	ype = fy_emit_event_create (emitter, FYET_STREAM_START);
	if (ype == NULL || fy_emit_event (emitter, ype) != 0)
		goto error;

	/* write header */
	if (write_header)
		as_yamldata_write_header (context, emitter, add_timestamp);

	/* write components as YAML documents */
	for (guint i = 0; i < cpts->len; i++) {
		AsComponent *cpt = AS_COMPONENT (g_ptr_array_index (cpts, i));
		as_component_emit_yaml (cpt, context, emitter);
	}

	/* emit end event */
	ype = fy_emit_event_create (emitter, FYET_STREAM_END);
	if (ype == NULL || fy_emit_event (emitter, ype) != 0)
		goto error;

	res = TRUE;
	goto out;

error:
	g_set_error_literal (error,
			     AS_METADATA_ERROR,
			     AS_METADATA_ERROR_FAILED,
			     "Emission of YAML event failed.");

out:
	/* destroy the Emitter object */
	fy_emitter_destroy (emitter);

	if (res) {
		return g_string_free (out_data, FALSE);
	} else {
		g_string_free (out_data, TRUE);
		return NULL;
	}
}

/**
 * as_metadata_components_to_catalog:
 * @metad: An instance of #AsMetadata.
 * @format: The format to serialize the data to (XML or YAML).
 * @error: A #GError
 *
 * Serialize all #AsComponent instances into AppStream
 * catalog metadata.
 * %NULL is returned if there is nothing to serialize.
 *
 * Returns: (transfer full): A string containing the YAML or XML data. Free with g_free()
 */
gchar *
as_metadata_components_to_catalog (AsMetadata *metad, AsFormatKind format, GError **error)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_autoptr(AsContext) context = NULL;
	g_return_val_if_fail (format > AS_FORMAT_KIND_UNKNOWN && format < AS_FORMAT_KIND_LAST,
			      NULL);

	if (as_component_box_is_empty (priv->cbox))
		return g_strdup ("");

	context = as_metadata_new_context (metad, AS_FORMAT_STYLE_CATALOG, NULL);

	if (format == AS_FORMAT_KIND_XML) {
		if (priv->write_header)
			return as_metadata_xml_serialize_to_catalog_with_rootnode (
			    metad,
			    context,
			    as_component_box_as_array (priv->cbox));
		else
			return as_metadata_xml_serialize_to_catalog_without_rootnode (
			    metad,
			    context,
			    as_component_box_as_array (priv->cbox));
	} else if (format == AS_FORMAT_KIND_YAML) {
		return as_metadata_yaml_serialize_to_catalog (
		    metad,
		    context,
		    as_component_box_as_array (priv->cbox),
		    priv->write_header,
		    TRUE, /* add timestamp */
		    error);
	} else {
		g_set_error (error,
			     AS_METADATA_ERROR,
			     AS_METADATA_ERROR_FAILED,
			     "Unknown metadata format (%i).",
			     format);
		return NULL;
	}
}

/**
 * as_metadata_add_component:
 *
 * Add an #AsComponent to the list of components.
 * This can be used to add multiple components in order to
 * produce a distro-XML AppStream metadata file.
 */
void
as_metadata_add_component (AsMetadata *metad, AsComponent *cpt)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	as_component_box_add (priv->cbox, cpt, NULL);
}

/**
 * as_metadata_get_component:
 * @metad: a #AsMetadata instance.
 *
 * Gets the #AsComponent which has been parsed from the XML.
 * If the AppStream XML contained multiple components, return the last
 * component that has been parsed.
 *
 * Returns: (transfer none) (nullable): An #AsComponent or %NULL
 **/
AsComponent *
as_metadata_get_component (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);

	if (as_component_box_len (priv->cbox) == 0)
		return NULL;
	return as_component_box_index (priv->cbox, as_component_box_len (priv->cbox) - 1);
}

/**
 * as_metadata_get_components:
 * @metad: a #AsMetadata instance.
 *
 * Returns: (transfer none): an #AsComponentBox of all parsed components
 **/
AsComponentBox *
as_metadata_get_components (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->cbox;
}

/**
 * as_metadata_set_locale:
 * @metad: a #AsMetadata instance.
 * @locale: the BCP47 locale.
 *
 * Sets the locale which should be read when processing metadata.
 * All other locales are ignored, which increases parsing speed and
 * reduces memory usage.
 * If you set the locale to "ALL", all locales will be read.
 **/
void
as_metadata_set_locale (AsMetadata *metad, const gchar *locale)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);

	g_free (priv->locale);
	priv->locale = as_utils_posix_locale_to_bcp47 (locale);
}

/**
 * as_metadata_get_locale:
 * @metad: a #AsMetadata instance.
 *
 * Gets the current active locale for parsing metadata,
 * or "ALL" if all locales are read.
 *
 * Returns: Locale used for metadata parsing.
 **/
const gchar *
as_metadata_get_locale (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->locale;
}

/**
 * as_metadata_set_origin:
 * @metad: an #AsMetadata instance.
 * @origin: the origin of AppStream distro metadata.
 *
 * Set the origin of AppStream distro metadata
 **/
void
as_metadata_set_origin (AsMetadata *metad, const gchar *origin)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_free (priv->origin);
	priv->origin = g_strdup (origin);
}

/**
 * as_metadata_get_origin:
 * @metad: an #AsMetadata instance.
 *
 * Returns: The origin of AppStream distro metadata
 **/
const gchar *
as_metadata_get_origin (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->origin;
}

/**
 * as_metadata_set_media_baseurl:
 * @metad: an #AsMetadata instance.
 * @url: the base URL.
 *
 * Set the base URL for all media links referenced in the metadata,
 * or %NULL if every component has absolute URLs.
 **/
void
as_metadata_set_media_baseurl (AsMetadata *metad, const gchar *url)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_free (priv->media_baseurl);
	priv->media_baseurl = g_strdup (url);
}

/**
 * as_metadata_get_media_baseurl:
 * @metad: an #AsMetadata instance.
 *
 * Returns: The media URL prefix.
 **/
const gchar *
as_metadata_get_media_baseurl (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->media_baseurl;
}

/**
 * as_metadata_set_architecture:
 * @metad: an #AsMetadata instance.
 * @arch: an architecture string.
 *
 * Set the architecture the components in this metadata belong to.
 **/
void
as_metadata_set_architecture (AsMetadata *metad, const gchar *arch)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	g_free (priv->arch);
	priv->arch = g_strdup (arch);
}

/**
 * as_metadata_get_architecture:
 * @metad: an #AsMetadata instance.
 *
 * Returns: The architecture of AppStream distro metadata
 **/
const gchar *
as_metadata_get_architecture (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->arch;
}

/**
 * as_metadata_get_format_version:
 * @metad: an #AsMetadata instance.
 *
 * Returns: The AppStream metadata format version.
 **/
AsFormatVersion
as_metadata_get_format_version (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->format_version;
}

/**
 * as_metadata_set_format_version:
 * @metad: a #AsMetadata instance.
 * @version: the AppStream metadata format version as #AsFormatVersion.
 *
 * Set the current AppStream format version that we should generate data for
 * or be able to read.
 **/
void
as_metadata_set_format_version (AsMetadata *metad, AsFormatVersion version)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	priv->format_version = version;
}

/**
 * as_metadata_set_update_existing:
 * @metad: an #AsMetadata instance.
 * @update: A boolean value.
 *
 * If set to %TRUE, the parser will not create new components but
 * instead update existing components in the pool with new metadata.
 *
 * NOTE: Right now, this feature is only implemented for metainfo XML parsing!
 **/
void
as_metadata_set_update_existing (AsMetadata *metad, gboolean update)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	priv->update_existing = update;
}

/**
 * as_metadata_get_update_existing:
 * @metad: an #AsMetadata instance.
 *
 * Returns: Whether existing components should be updates with the parsed data,
 *          instead of creating new ones.
 **/
gboolean
as_metadata_get_update_existing (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->update_existing;
}

/**
 * as_metadata_set_write_header:
 * @metad: an #AsMetadata instance.
 * @wheader: A boolean value.
 *
 * If set to %TRUE, tehe metadata writer will omit writing a DEP-11
 * header document when in YAML mode, and will not write a root components node
 * when writing XML data.
 * Please keep in mind that this will create an invalid DEP-11 YAML AppStream
 * catalog metadata file, and an invalid XML file.
 * This parameter should only be changed e.g. by the appstream-generator tool.
 *
 * NOTE: Right now, this feature is only implemented for YAML!
 **/
void
as_metadata_set_write_header (AsMetadata *metad, gboolean wheader)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	priv->write_header = wheader;
}

/**
 * as_metadata_get_write_header:
 * @metad: an #AsMetadata instance.
 *
 * Returns: Whether we will write a header/root node in catalog metadata.
 **/
gboolean
as_metadata_get_write_header (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->write_header;
}

/**
 * as_metadata_get_format_style:
 * @metad: a #AsMetadata instance.
 *
 * Get the metadata parsing mode.
 **/
AsFormatStyle
as_metadata_get_format_style (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->mode;
}

/**
 * as_metadata_set_format_style:
 * @metad: a #AsMetadata instance.
 * @mode: the #AsFormatStyle.
 *
 * Sets the current metadata parsing mode.
 **/
void
as_metadata_set_format_style (AsMetadata *metad, AsFormatStyle mode)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	priv->mode = mode;
}

/**
 * as_metadata_get_parse_flags:
 * @metad: a #AsMetadata instance.
 *
 * Get the metadata parse flags.
 **/
AsParseFlags
as_metadata_get_parse_flags (AsMetadata *metad)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	return priv->parse_flags;
}

/**
 * as_metadata_set_parse_flags:
 * @metad: a #AsMetadata instance.
 * @flags: the #AsParseFlags.
 *
 * Sets the current metadata parse flags.
 **/
void
as_metadata_set_parse_flags (AsMetadata *metad, AsParseFlags flags)
{
	AsMetadataPrivate *priv = GET_PRIVATE (metad);
	priv->parse_flags = flags;
}

/**
 * as_metadata_class_init:
 **/
static void
as_metadata_class_init (AsMetadataClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = as_metadata_finalize;
}

/**
 * as_metadata_error_quark:
 *
 * Return value: An error quark.
 **/
GQuark
as_metadata_error_quark (void)
{
	static GQuark quark = 0;
	if (!quark)
		quark = g_quark_from_static_string ("AsMetadataError");
	return quark;
}

/**
 * as_metadata_new:
 *
 * Creates a new #AsMetadata.
 *
 * Returns: (transfer full): a #AsMetadata
 **/
AsMetadata *
as_metadata_new (void)
{
	AsMetadata *metad;
	metad = g_object_new (AS_TYPE_METADATA, NULL);
	return AS_METADATA (metad);
}
