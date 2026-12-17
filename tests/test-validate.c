/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2014-2024 Matthias Klumpp <matthias@tenstral.net>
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

#include <glib.h>
#include <locale.h>

#include "appstream.h"
#include "as-component-private.h"
#include "as-validator-issue-tag.h"

#include "as-test-utils.h"

static gchar *datadir = NULL;

typedef struct {
	const gchar *tag;
	const gchar *hint;
	glong line;
	AsIssueSeverity severity;
} AsVResultCheck;

/**
 * _astest_validate_sample_fname:
 *
 * Validate file from sample directory with the given validator.
 */
static gboolean
_astest_validate_sample_fname (AsValidator *validator, const gchar *basename)
{
	g_autofree gchar *fname = NULL;
	g_autoptr(GFile) file = NULL;

	fname = g_build_filename (datadir, basename, NULL);
	file = g_file_new_for_path (fname);
	g_assert_true (g_file_query_exists (file, NULL));

	return as_validator_validate_file (validator, file);
}

/**
 * print_single_issue:
 **/
static gchar *
_astest_issue_info_to_string (const gchar *tag,
			      const gchar *hint,
			      glong line,
			      AsIssueSeverity severity)
{
	return g_strdup_printf ("%s:%s:%li:%s",
				tag,
				hint == NULL ? "" : hint,
				line,
				as_issue_severity_to_string (severity));
}

/**
 * _astest_validate_check_results:
 *
 * Ensure the specified checks pass for the given validator results.
 */
static void
_astest_check_validate_issues (GList *issues, AsVResultCheck *checks_all)
{
	g_autoptr(GHashTable)
		      checks = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

	for (guint i = 0; checks_all[i].tag != NULL; i++)
		g_hash_table_insert (checks,
				     g_strconcat (checks_all[i].tag, ":", checks_all[i].hint, NULL),
				     &checks_all[i]);

	for (GList *l = issues; l != NULL; l = l->next) {
		g_autofree gchar *issue_idstr = NULL;
		g_autofree gchar *expected_idstr = NULL;
		g_autofree gchar *check_key = NULL;
		AsVResultCheck *check;
		AsValidatorIssue *issue = AS_VALIDATOR_ISSUE (l->data);
		const gchar *tag = as_validator_issue_get_tag (issue);
		const gchar *hint = as_validator_issue_get_hint (issue);

		check_key = g_strconcat (tag, ":", hint == NULL ? "" : hint, NULL);
		issue_idstr = _astest_issue_info_to_string (
		    tag,
		    hint,
		    as_validator_issue_get_line (issue),
		    as_validator_issue_get_severity (issue));
		check = g_hash_table_lookup (checks, check_key);
		if (check == NULL) {
			g_critical ("Encountered unexpected validation issue: %s", issue_idstr);
			g_assert_not_reached ();
		}
		expected_idstr = _astest_issue_info_to_string (check->tag,
							       check->hint,
							       check->line,
							       check->severity);

		g_assert_cmpstr (expected_idstr, ==, issue_idstr);
		g_hash_table_remove (checks, check_key);
	}

	if (g_hash_table_size (checks) != 0) {
		g_autofree gchar *tmp = NULL;
		g_autofree gchar **strv = NULL;
		strv = (gchar **) g_hash_table_get_keys_as_array (checks, NULL);
		tmp = g_strjoinv ("; ", strv);
		g_critical ("Expected validation issues were not found: %s", tmp);
		g_assert_not_reached ();
	}
}

/**
 * _astest_issues_contain_tag:
 *
 * Check whether the given list of validator issues contains an issue
 * with the given tag.
 */
static gboolean
_astest_issues_contain_tag (GList *issues, const gchar *tag)
{
	for (GList *l = issues; l != NULL; l = l->next) {
		AsValidatorIssue *issue = AS_VALIDATOR_ISSUE (l->data);
		if (g_strcmp0 (as_validator_issue_get_tag (issue), tag) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * test_validator_tag_sanity:
 */
static void
test_validator_tag_sanity (void)
{
	g_autoptr(GHashTable) tag_map = NULL;
	tag_map = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	for (guint i = 0; as_validator_issue_tag_list[i].tag != NULL; i++) {
		gboolean r = g_hash_table_insert (tag_map,
						  g_strdup (as_validator_issue_tag_list[i].tag),
						  &as_validator_issue_tag_list[i]);
		if (!r) {
			g_critical ("Duplicate issue-tag '%s' found in tag list. This is a bug in "
				    "the validator.",
				    as_validator_issue_tag_list[i].tag);
			g_assert_not_reached ();
		}
	}
}

/**
 * test_validator_manyerrors_desktopapp:
 *
 * Test desktop-application metainfo file with many issues.
 */
static void
test_validator_manyerrors_desktopapp (void)
{
	gboolean ret;
	g_autoptr(GList) issues = NULL;
	g_autoptr(AsValidator) validator = as_validator_new ();

	AsVResultCheck expected_results[] = {
		{
		 "content-rating-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_INFO, },
		{
		 "desktop-app-launchable-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_ERROR, },
		{
		 "developer-info-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_INFO, },
		{
		 "cid-domain-not-lowercase", "invalid.7-bad-ID.app",
		 7, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "cid-rdns-contains-hyphen", "invalid.7-bad-ID.app",
		 7, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "cid-contains-uppercase-letter", "invalid.7-bad-ID.app",
		 7, AS_ISSUE_SEVERITY_PEDANTIC,
		 },
		{
		 "cid-has-number-prefix", "invalid.7-bad-ID.app: 7-bad-ID → _7-bad-ID",
		 7, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "cid-maybe-not-rdns", "invalid.7-bad-ID.app",
		 7, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "metadata-license-invalid", "GPL-2.0+",
		 8, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "spdx-license-unknown", "weird",
		 9, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "name-has-dot-suffix", "A name.",
		 11, AS_ISSUE_SEVERITY_PEDANTIC,
		 },
		{
		 "summary-has-dot-suffix", "Too short, ends with dot.",
		 12, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "description-first-para-too-short", "Have some invalid markup as well as some valid one.",
		 15, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "description-para-markup-invalid", "b",
		 16, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "description-markup-attribute-invalid", "em/@id",
		 18, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "description-markup-nesting-too-deep", "em",
		 18, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "description-heading-too-long", "This section heading is far too long to work as a label for the section that "
		    "follows it", 19,
		 AS_ISSUE_SEVERITY_WARNING, },
		{
		 "description-heading-markup-invalid", "em",
		 24, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "web-url-expected", "not a link",
		 27, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "url-not-secure", "http://www.example.org/insecure-url",
		 28, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "url-redefined", "homepage",
		 29, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "release-urgency-invalid", "superduperhigh",
		 34, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "web-url-expected", "not an URL",
		 39, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "release-issue-is-cve-but-no-cve-id", "hmm...",
		 41, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "release-issue-is-gcve-but-no-gcve-id", "nope",
		 42, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "artifact-invalid-platform-triplet", "OS/Kernel invalid: lunix",
		 47, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "artifact-filename-not-basename", "/root/file.dat",
		 53, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "release-type-invalid", "unstable",
		 57, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "launchable-duplicated", "https://example.org/launch",
		 62, AS_ISSUE_SEVERITY_WARNING,
		 },

		{ NULL, NULL, 0, AS_ISSUE_SEVERITY_UNKNOWN }
	};

	ret = _astest_validate_sample_fname (validator, "validate_many-errors-desktopapp.xml");

	issues = as_validator_get_issues (validator);
	_astest_check_validate_issues (issues, (AsVResultCheck *) &expected_results);
	g_assert_false (ret);
}

/**
 * test_validator_relationissues:
 *
 * Test requires/recommends & Co.
 */
static void
test_validator_relationissues (void)
{
	gboolean ret;
	g_autoptr(GList) issues = NULL;
	g_autoptr(AsValidator) validator = as_validator_new ();

	AsVResultCheck expected_results[] = {
		{
		 "developer-info-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_INFO, },
		{
		 "url-homepage-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_WARNING, },
		{
		 "relation-control-value-invalid", "telekinesis",
		 26, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "relation-item-has-vercmp", "gt",
		 27, AS_ISSUE_SEVERITY_INFO,
		 },
		{
		 "relation-item-invalid-vercmp", "gl",
		 28, AS_ISSUE_SEVERITY_ERROR,
		 },
		{
		 "relation-display-length-side-property-invalid", "alpha",
		 31, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "relation-display-length-value-invalid", "bleh",
		 29, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "relation-item-redefined", "requires & recommends",
		 32, AS_ISSUE_SEVERITY_WARNING,
		 },
		{
		 "releases-info-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_PEDANTIC, },
		{
		 "desktop-app-launchable-missing", "",
		 -1,
		 AS_ISSUE_SEVERITY_ERROR, },

		{ NULL, NULL, 0, AS_ISSUE_SEVERITY_UNKNOWN }
	};

	ret = _astest_validate_sample_fname (validator, "validate_relationissues.xml");

	issues = as_validator_get_issues (validator);
	_astest_check_validate_issues (issues, (AsVResultCheck *) &expected_results);
	g_assert_false (ret);
}

/**
 * test_validator_relationissues:
 *
 * Test requires/recommends & Co.
 */
static void
test_validator_overrides (void)
{
	gboolean ret;
	g_autoptr(GList) issues = NULL;
	gboolean has_noreltime_issue = FALSE;
	g_autoptr(GError) error = NULL;

	const gchar *SAMPLE_XML = "<component>\n"
				  "  <id>org.example.Test</id>\n"
				  "  <name>Test</name>\n"
				  "  <summary>Just a unittest.</summary>\n"
				  "  <description>\n"
				  "    <p>First paragraph</p>\n"
				  "  </description>\n"
				  "  <icon type=\"stock\">test-icon</icon>\n"
				  "  <releases>\n"
				  "    <release type=\"stable\" version=\"1.0\"/>\n"
				  "  </releases>\n"
				  "</component>\n";

	g_autoptr(AsValidator) validator = as_validator_new ();

	/* try without override */
	ret = as_validator_validate_data (validator, SAMPLE_XML);
	g_assert_false (ret);

	has_noreltime_issue = FALSE;
	issues = as_validator_get_issues (validator);
	for (GList *l = issues; l != NULL; l = l->next) {
		AsValidatorIssue *issue = AS_VALIDATOR_ISSUE (l->data);
		const gchar *tag = as_validator_issue_get_tag (issue);

		if (g_strcmp0 (tag, "release-time-missing") == 0) {
			has_noreltime_issue = TRUE;
			g_assert_cmpint (as_validator_issue_get_severity (issue),
					 ==,
					 AS_ISSUE_SEVERITY_ERROR);
			break;
		}
	}
	g_assert_true (has_noreltime_issue);
	g_list_free (g_steal_pointer (&issues));

	/* apply override and check again - first try something invalid */
	ret = as_validator_add_override (validator,
					 "cid-punctuation-prefix",
					 AS_ISSUE_SEVERITY_INFO,
					 &error);
	g_assert_error (error, AS_VALIDATOR_ERROR, AS_VALIDATOR_ERROR_INVALID_OVERRIDE);
	g_assert_false (ret);
	g_clear_error (&error);

	/* npw test an override that works */
	ret = as_validator_add_override (validator,
					 "release-time-missing",
					 AS_ISSUE_SEVERITY_PEDANTIC,
					 &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	ret = as_validator_validate_data (validator, SAMPLE_XML);
	g_assert_false (ret);

	has_noreltime_issue = FALSE;
	issues = as_validator_get_issues (validator);
	for (GList *l = issues; l != NULL; l = l->next) {
		AsValidatorIssue *issue = AS_VALIDATOR_ISSUE (l->data);
		const gchar *tag = as_validator_issue_get_tag (issue);

		if (g_strcmp0 (tag, "release-time-missing") == 0) {
			has_noreltime_issue = TRUE;
			g_assert_cmpint (as_validator_issue_get_severity (issue),
					 ==,
					 AS_ISSUE_SEVERITY_PEDANTIC);
			break;
		}
	}
	g_assert_true (has_noreltime_issue);
}

/**
 * test_validator_icon_format:
 *
 * Test that icons using an unsupported file format are flagged, while
 * supported icon formats and screenshot images of any format are not.
 */
static void
test_validator_icon_format (void)
{
	/* an icon referencing an unsupported format must be flagged */
	{
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		const gchar *SAMPLE_XML =
		    "<component>\n"
		    "  <id>org.example.Test</id>\n"
		    "  <name>Test</name>\n"
		    "  <summary>Just a unittest.</summary>\n"
		    "  <description>\n"
		    "    <p>First paragraph</p>\n"
		    "  </description>\n"
		    "  <icon type=\"remote\">https://example.org/icons/foo.webp</icon>\n"
		    "</component>\n";

		as_validator_validate_data (validator, SAMPLE_XML);
		issues = as_validator_get_issues (validator);
		g_assert_true (_astest_issues_contain_tag (issues, "icon-format-unsupported"));
	}

	/* supported icon formats, and screenshot images in any format, must not be flagged */
	{
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		const gchar *SAMPLE_XML =
		    "<component>\n"
		    "  <id>org.example.Test</id>\n"
		    "  <name>Test</name>\n"
		    "  <summary>Just a unittest.</summary>\n"
		    "  <description>\n"
		    "    <p>First paragraph</p>\n"
		    "  </description>\n"
		    "  <icon type=\"remote\">https://example.org/icons/foo.jxl</icon>\n"
		    "  <screenshots>\n"
		    "    <screenshot type=\"default\">\n"
		    "      <caption>An example screenshot</caption>\n"
		    "      <image type=\"source\">https://example.org/screens/a.webp</image>\n"
		    "    </screenshot>\n"
		    "  </screenshots>\n"
		    "</component>\n";

		as_validator_validate_data (validator, SAMPLE_XML);
		issues = as_validator_get_issues (validator);
		g_assert_false (_astest_issues_contain_tag (issues, "icon-format-unsupported"));
	}
}

/**
 * test_validator_extern_ids:
 *
 * Test that package names and bundle IDs which could be misread by the tools
 * that consume them are flagged.
 */
static void
test_validator_extern_ids (void)
{
	const gchar *XML_TMPL = "<component>\n"
				"  <id>org.example.Test</id>\n"
				"  <name>Test</name>\n"
				"  <summary>Just a unittest.</summary>\n"
				"  <description>\n"
				"    <p>First paragraph</p>\n"
				"  </description>\n"
				"  %s\n"
				"</component>\n";

	const struct {
		const gchar *tag_xml;
		const gchar *expected_tag;
	} test_cases[] = {
		/* valid values must not be flagged */
		{ "<pkgname>hello</pkgname>",						  NULL			    },
		{ "<pkgname>libstdc++6</pkgname>",					  NULL			    },
		{ "<pkgname>python3.11</pkgname>",					  NULL			    },
		{ "<pkgname>libfoo:i386</pkgname>",					  NULL			    },
		{ "<bundle type=\"flatpak\">app/org.example.Test/x86_64/stable</bundle>", NULL			    },

		/* a value that would be read as a switch by the package manager */
		{ "<pkgname>-oDPkg::Pre-Invoke::=/bin/sh</pkgname>",			  "pkgname-invalid-chars"   },
		/* a value that apt would install as a local .deb file */
		{ "<pkgname>./evil.deb</pkgname>",					  "pkgname-invalid-chars"   },
		/* version pinning is still honored after an end-of-options marker */
		{ "<pkgname>hello=1.0</pkgname>",					  "pkgname-invalid-chars"   },
		/* a name that would be expanded as a regular expression */
		{ "<pkgname>.*</pkgname>",						  "pkgname-invalid-chars"   },
		{ "<bundle type=\"flatpak\">--nonsense</bundle>",			  "bundle-id-invalid-chars" },
	};

	for (guint i = 0; i < G_N_ELEMENTS (test_cases); i++) {
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		g_autofree gchar *sample_xml = NULL;

		sample_xml = g_strdup_printf (XML_TMPL, test_cases[i].tag_xml);
		as_validator_validate_data (validator, sample_xml);
		issues = as_validator_get_issues (validator);

		if (test_cases[i].expected_tag == NULL) {
			g_assert_false (
			    _astest_issues_contain_tag (issues, "pkgname-invalid-chars"));
			g_assert_false (
			    _astest_issues_contain_tag (issues, "bundle-id-invalid-chars"));
		} else {
			g_assert_true (
			    _astest_issues_contain_tag (issues, test_cases[i].expected_tag));
		}
	}
}

/**
 * test_validator_licenses:
 *
 * Test that broken SPDX license expressions and unknown licenses are flagged.
 */
static void
test_validator_licenses (void)
{
	const gchar *XML_TMPL = "<component>\n"
				"  <id>org.example.Test</id>\n"
				"  <name>Test</name>\n"
				"  <summary>Just a unittest.</summary>\n"
				"  <%s>%s</%s>\n"
				"</component>\n";
	const gchar *license_issue_tags[] = { "spdx-expression-invalid",
					      "spdx-license-unknown",
					      "metadata-license-invalid",
					      "metadata-license-too-complex" };

	const struct {
		const gchar *tag_name;
		const gchar *license;
		const gchar *expected_tag;
	} test_cases[] = {
		/* well-formed expressions must not be flagged */
		{ "project_license",  "MIT",					       NULL			      },
		{ "project_license",  "GPL-2.0-only OR LicenseRef-KDE-Accepted-GPL",   NULL			      },
		{ "project_license",  "MIT AND (Zlib OR GFDL-1.3-no-invariants-only)", NULL			      },
		{ "project_license",  "GPL-3.0-or-later WITH GCC-exception-3.1",       NULL			      },
		{ "project_license",  "LicenseRef-free=https://example.com/l.html",    NULL			      },
		{ "metadata_license", "FSFAP",					       NULL			      },
		{ "metadata_license", "MIT AND CC0-1.0",			       NULL			      },
		{ "metadata_license", "GPL-2.0+ OR GFDL-1.3-only",		       NULL			      },

		/* surrounding whitespace is ignored */
		{ "project_license",  "\n    MIT\n  ",				       NULL			      },
		{ "metadata_license", "\n\tCC0-1.0\n  ",			       NULL			      },

		/* known licenses, but the expression is broken */
		{ "project_license",  "MIT BSD-3-Clause",			       "spdx-expression-invalid"      },
		{ "project_license",  "MIT OR",					       "spdx-expression-invalid"      },
		{ "project_license",  "(MIT",					       "spdx-expression-invalid"      },
		{ "project_license",  "MIT WITH GPL-3.0-only",			       "spdx-expression-invalid"      },
		{ "project_license",  "GCC-exception-3.1",			       "spdx-expression-invalid"      },
		{ "metadata_license", "MIT CC0-1.0",				       "spdx-expression-invalid"      },
		{ "metadata_license", "MIT AND",				       "spdx-expression-invalid"      },

		/* unknown licenses have their own tag */
		{ "project_license",  "MIT OR foo",				       "spdx-license-unknown"	      },
		{ "project_license",  "XMIT",					       "spdx-license-unknown"	      },
		{ "metadata_license", "MIT OR foo",				       "metadata-license-invalid"     },
		{ "metadata_license", "foo",					       "metadata-license-invalid"     },
		{ "metadata_license", "GPL-3.0-only",				       "metadata-license-invalid"     },
		{ "metadata_license", "(MIT",					       "metadata-license-too-complex" },
	};

	for (guint i = 0; i < G_N_ELEMENTS (test_cases); i++) {
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		g_autofree gchar *sample_xml = NULL;

		g_test_message ("%s: %s", test_cases[i].tag_name, test_cases[i].license);
		sample_xml = g_strdup_printf (XML_TMPL,
					      test_cases[i].tag_name,
					      test_cases[i].license,
					      test_cases[i].tag_name);
		as_validator_validate_data (validator, sample_xml);
		issues = as_validator_get_issues (validator);

		for (guint j = 0; j < G_N_ELEMENTS (license_issue_tags); j++) {
			gboolean expected = g_strcmp0 (license_issue_tags[j],
						       test_cases[i].expected_tag) == 0;
			g_assert_cmpint (_astest_issues_contain_tag (issues, license_issue_tags[j]),
					 ==,
					 expected);
		}
	}
}

/**
 * test_validator_references:
 *
 * Test that valid references are accepted, and malformed DOIs and
 * citation URLs are flagged.
 */
static void
test_validator_references (void)
{
	const gchar *XML_TMPL = "<component>\n"
				"  <id>org.example.Test</id>\n"
				"  <name>Test</name>\n"
				"  <summary>Just a unittest.</summary>\n"
				"  <description>\n"
				"    <p>First paragraph</p>\n"
				"  </description>\n"
				"  <references>\n"
				"    %s\n"
				"  </references>\n"
				"</component>\n";

	const struct {
		const gchar *tag_xml;
		const gchar *expected_tag;
	} test_cases[] = {
		/* valid values must not be flagged */
		{ "<doi>10.1000/182</doi>",					   NULL				    },
		{ "<citation_cff>https://example.org/CITATION.cff</citation_cff>", NULL				    },

		{ "<doi>https://doi.org/10.1000/182</doi>",			   "reference-doi-invalid"	    },
		{ "<citation_cff>CITATION.cff</citation_cff>",			   "reference-citation-url-invalid" },
		{ "<citation_cff>https://example.org/CITATION.txt</citation_cff>",
		 "reference-citation-url-invalid"								    },
	};

	for (guint i = 0; i < G_N_ELEMENTS (test_cases); i++) {
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		g_autofree gchar *sample_xml = NULL;

		sample_xml = g_strdup_printf (XML_TMPL, test_cases[i].tag_xml);
		as_validator_validate_data (validator, sample_xml);
		issues = as_validator_get_issues (validator);

		if (test_cases[i].expected_tag == NULL) {
			g_assert_false (
			    _astest_issues_contain_tag (issues, "reference-doi-invalid"));
			g_assert_false (
			    _astest_issues_contain_tag (issues, "reference-citation-url-invalid"));
		} else {
			g_assert_true (
			    _astest_issues_contain_tag (issues, test_cases[i].expected_tag));
		}
	}
}

/**
 * _astest_sort_hints_cb:
 */
static gint
_astest_sort_hints_cb (gconstpointer a, gconstpointer b)
{
	return g_strcmp0 (*((const gchar **) a), *((const gchar **) b));
}

/**
 * _astest_issue_hints_for_tag:
 *
 * Return all hints emitted for the given issue tag as one sorted, semicolon-separated
 * string, so they can easily be compared against an expected value.
 */
static gchar *
_astest_issue_hints_for_tag (GList *issues, const gchar *tag)
{
	g_autoptr(GPtrArray) hints = g_ptr_array_new_with_free_func (g_free);

	for (GList *l = issues; l != NULL; l = l->next) {
		AsValidatorIssue *issue = AS_VALIDATOR_ISSUE (l->data);
		if (g_strcmp0 (as_validator_issue_get_tag (issue), tag) != 0)
			continue;
		g_ptr_array_add (hints, g_strdup (as_validator_issue_get_hint (issue)));
	}

	g_ptr_array_sort (hints, _astest_sort_hints_cb);
	g_ptr_array_add (hints, NULL);
	return g_strjoinv (";", (gchar **) hints->pdata);
}

/**
 * test_validator_cid_chars:
 *
 * Test that invalid characters in a component-ID are flagged, and that multi-byte
 * UTF-8 characters are reported as whole characters instead of being sliced apart
 * or making us read past the end of the ID string.
 */
static void
test_validator_cid_chars (void)
{
	const gchar *XML_TMPL = "<component>\n"
				"  <id>%s</id>\n"
				"  <name>Test</name>\n"
				"  <summary>Just a unittest.</summary>\n"
				"  <description>\n"
				"    <p>First paragraph</p>\n"
				"  </description>\n"
				"</component>\n";

	const struct {
		const gchar *cid;
		const gchar *expected_hints;
	} test_cases[] = {
		/* a well-formed ID must not be flagged */
		{ "org.example.Test",	  ""			       },
		/* plain ASCII offenders are reported as-is */
		{ "org.example.Te st",	  "org.example.Te st: ' '"     },
		/* a multi-byte character must be reported as one whole character, not per byte */
		{ "org.example.Tä",	  "org.example.Tä: 'ä'"	       },
		/* an ID made up almost entirely of multi-byte characters: its byte length far
		 * exceeds its character count, which used to make us read past the end of the
		 * heap allocation holding the ID. We stop at the first bad character, so only
		 * that one is reported. */
		{ "日本語.日本語.日本語", "日本語.日本語.日本語: '日'" },
	};

	for (guint i = 0; i < G_N_ELEMENTS (test_cases); i++) {
		g_autoptr(AsValidator) validator = as_validator_new ();
		g_autoptr(GList) issues = NULL;
		g_autofree gchar *sample_xml = NULL;
		g_autofree gchar *hints = NULL;

		sample_xml = g_strdup_printf (XML_TMPL, test_cases[i].cid);
		as_validator_validate_data (validator, sample_xml);
		issues = as_validator_get_issues (validator);

		hints = _astest_issue_hints_for_tag (issues, "cid-invalid-character");
		g_assert_cmpstr (hints, ==, test_cases[i].expected_hints);
	}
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

	g_test_add_func ("/AppStream/Validate/TagSanity", test_validator_tag_sanity);
	g_test_add_func ("/AppStream/Validate/DesktopAppManyErrors",
			 test_validator_manyerrors_desktopapp);
	g_test_add_func ("/AppStream/Validate/RelationIssues", test_validator_relationissues);
	g_test_add_func ("/AppStream/Validate/Overrides", test_validator_overrides);
	g_test_add_func ("/AppStream/Validate/IconFormat", test_validator_icon_format);
	g_test_add_func ("/AppStream/Validate/ExternIds", test_validator_extern_ids);
	g_test_add_func ("/AppStream/Validate/Licenses", test_validator_licenses);
	g_test_add_func ("/AppStream/Validate/ComponentIdChars", test_validator_cid_chars);
	g_test_add_func ("/AppStream/Validate/References", test_validator_references);

	ret = g_test_run ();
	g_free (datadir);
	return ret;
}
