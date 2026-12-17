/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "config.h"
#include "as-gcve.h"

#include <string.h>

/**
 * SECTION:as-gcve
 * @short_description: Helpers to work with GCVE vulnerability identifiers.
 * @include: appstream.h
 *
 * Helper functions to work with identifiers of the decentralized
 * Global CVE Allocation System (GCVE), and to translate legacy CVE
 * identifiers into their GCVE representation.
 */

#define AS_GCVE_DB_WEB_URL  "https://db.gcve.eu/vuln/"
#define AS_GCVE_DB_JSON_URL "https://db.gcve.eu/api/vulnerability/"
#define AS_CVE_WEB_URL	    "https://www.cve.org/CVERecord?id="

/* Maximum length of a GCVE ID, including its prefix.
 * GCVE-BCP-04 permits 255 characters, but no sane identifier needs that many. */
#define AS_GCVE_ID_MAX_LEN 100

/* The conventional "<YEAR>-<UNIQUE-ID>" value, also used by all CVE IDs */
#define AS_GCVE_YEAR_VALUE_PATTERN "[0-9]{4}-[0-9]+"

/* GCVE-BCP-04 permits almost any printable ASCII character in a GNA-VALUE. We are
 * intentionally stricter, so IDs can be used in filenames, URLs and markup as-is. */
#define AS_GCVE_GNA_VALUE_PATTERN "[A-Za-z0-9](?:[A-Za-z0-9._+-]*[A-Za-z0-9])?"

/* An ID assigned by any GNA, except for the reserved GNA ID 0 */
#define AS_GCVE_GNA_ID_PATTERN "GCVE-[1-9][0-9]*-" AS_GCVE_GNA_VALUE_PATTERN

/* GNA ID 0 is reserved for CVE IDs, so its values must always map to a valid CVE ID */
#define AS_GCVE_ID_PATTERN "(?:GCVE-0-" AS_GCVE_YEAR_VALUE_PATTERN "|" AS_GCVE_GNA_ID_PATTERN ")"

static const GRegex *
as_gcve_id_regex (void)
{
	static GRegex *re = NULL;
	static gsize initialized = 0;
	if (g_once_init_enter (&initialized)) {
		re = g_regex_new ("^" AS_GCVE_ID_PATTERN "\\z", G_REGEX_OPTIMIZE, 0, NULL);
		g_once_init_leave (&initialized, 1);
	}
	return re;
}

/**
 * as_gcve_cve_id_word_regex:
 *
 * Get a regular expression to find GCVE and CVE identifiers in free-form text,
 * regardless of their case.
 *
 * Both are matched by one expression, so a CVE ID that is part of
 * a GCVE ID is not mistaken for a separate reference.
 * Matches are only candidates, and still need to be validated.
 *
 * Returns: (transfer none): the compiled #GRegex
 */
const GRegex *
as_gcve_cve_id_word_regex (void)
{
	static GRegex *re = NULL;
	static gsize initialized = 0;
	if (g_once_init_enter (&initialized)) {
		/* We know where CVE IDs end, so any text attached to them is ignored, like in
		 * "GCVE-0-2025-0001-related". For all other GNAs, it may be part of the ID. */
		re = g_regex_new ("\\b(?:(?:GCVE-0|CVE)-" AS_GCVE_YEAR_VALUE_PATTERN "\\b"
				  "|" AS_GCVE_GNA_ID_PATTERN ")",
				  G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
				  0,
				  NULL);
		g_once_init_leave (&initialized, 1);
	}
	return re;
}

static const GRegex *
as_gcve_cve_id_regex (void)
{
	static GRegex *re = NULL;
	static gsize initialized = 0;
	if (g_once_init_enter (&initialized)) {
		re = g_regex_new ("^CVE-" AS_GCVE_YEAR_VALUE_PATTERN "\\z",
				  G_REGEX_OPTIMIZE,
				  0,
				  NULL);
		g_once_init_leave (&initialized, 1);
	}
	return re;
}

/**
 * as_is_gcve_id:
 * @gcve_id: a potential GCVE identifier, e.g. `GCVE-1-2025-0001`
 *
 * Check whether the given string is a valid identifier of the
 * Global CVE Allocation System (GCVE), following the
 * `GCVE-<GNA-ID>-<GNA-VALUE>` scheme of GCVE-BCP-04.
 *
 * We are more conservative than the specification: The GNA-VALUE may only consist
 * of ASCII letters, digits and any of `-._+`, has to start and end with a letter
 * or digit, and the whole ID must not be longer than 100 characters.
 * IDs of the GNA `0` namespace must have a CVE equivalent.
 *
 * Returns: %TRUE if the string is a valid GCVE ID.
 */
gboolean
as_is_gcve_id (const gchar *gcve_id)
{
	if (gcve_id == NULL)
		return FALSE;
	if (strlen (gcve_id) > AS_GCVE_ID_MAX_LEN)
		return FALSE;
	return g_regex_match (as_gcve_id_regex (), gcve_id, 0, NULL);
}

/**
 * as_is_cve_id:
 * @cve_id: a potential CVE identifier, e.g. `CVE-2023-40224`
 *
 * Check whether the given string is a valid legacy CVE identifier,
 * following the `CVE-<YEAR>-<UNIQUE-ID>` scheme.
 *
 * Returns: %TRUE if the string is a valid CVE ID.
 */
gboolean
as_is_cve_id (const gchar *cve_id)
{
	if (cve_id == NULL)
		return FALSE;
	return g_regex_match (as_gcve_cve_id_regex (), cve_id, 0, NULL);
}

/**
 * as_gcve_id_from_cve:
 * @cve_id: a CVE identifier, e.g. `CVE-2023-40224`
 *
 * Convert a legacy CVE identifier into its GCVE representation
 * (GNA ID `0` is reserved for existing CVE identifiers), so
 * `CVE-2023-40224` becomes `GCVE-0-2023-40224`.
 *
 * Returns: (transfer full) (nullable): The GCVE ID, or %NULL if the input was no valid CVE ID.
 */
gchar *
as_gcve_id_from_cve (const gchar *cve_id)
{
	if (cve_id == NULL)
		return NULL;
	if (!as_is_cve_id (cve_id))
		return NULL;

	return g_strdup_printf ("GCVE-0-%s", cve_id + 4);
}

/**
 * as_get_gcve_url:
 * @id: a GCVE or CVE identifier, e.g. `GCVE-1-2025-0001` or `CVE-2023-40224`
 *
 * Get a web URL to a page with human-readable information about the
 * given vulnerability.
 * GCVE identifiers are resolved via the database of the Global CVE
 * Allocation System (GCVE), while legacy CVE identifiers are resolved
 * via the CVE Program database.
 *
 * Returns: (transfer full) (nullable): The web URL, or %NULL if the ID was not valid.
 */
gchar *
as_get_gcve_url (const gchar *id)
{
	if (id == NULL)
		return NULL;

	if (as_is_gcve_id (id))
		return g_strconcat (AS_GCVE_DB_WEB_URL, id, NULL);
	if (as_is_cve_id (id))
		return g_strconcat (AS_CVE_WEB_URL, id, NULL);

	return NULL;
}

/**
 * as_get_gcve_json_url:
 * @id: a GCVE or CVE identifier, e.g. `GCVE-1-2025-0001` or `CVE-2023-40224`
 *
 * Get a URL to fetch machine-readable JSON data about the given
 * vulnerability from the Global CVE Allocation System (GCVE) database.
 *
 * Returns: (transfer full) (nullable): The JSON data URL, or %NULL if the ID was not valid.
 */
gchar *
as_get_gcve_json_url (const gchar *id)
{
	if (id == NULL)
		return NULL;

	if (as_is_gcve_id (id) || as_is_cve_id (id))
		return g_strconcat (AS_GCVE_DB_JSON_URL, id, NULL);

	return NULL;
}
