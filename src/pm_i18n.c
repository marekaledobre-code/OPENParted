#include "pm_i18n.h"

#include <errno.h>
#include <glib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct PmTranslation {
	const char *pl;
	const char *en;
};

static const struct PmTranslation translations[] = {
#include "pm_i18n_catalog.h"
};

static PmLanguage current_language = PM_LANG_EN;

static int
config_path(char *out, size_t size)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	int n;

	if (xdg != NULL && xdg[0] == '/')
		n = snprintf(out, size, "%s/openbsd-partition-manager/language.conf", xdg);
	else if (home != NULL && home[0] == '/')
		n = snprintf(out, size, "%s/.config/openbsd-partition-manager/language.conf", home);
	else
		return -1;
	return n >= 0 && (size_t)n < size ? 0 : -1;
}

void
pm_i18n_init(void)
{
	char path[PATH_MAX], value[32];
	const char *env = getenv("PM_LANG");
	FILE *fp;

	current_language = PM_LANG_EN;
	if (env != NULL && (strcmp(env, "en") == 0 || strcmp(env, "pl") == 0)) {
		current_language = strcmp(env, "pl") == 0 ? PM_LANG_PL : PM_LANG_EN;
		return;
	}
	if (config_path(path, sizeof path) != 0 || (fp = fopen(path, "r")) == NULL)
		return;
	if (fgets(value, sizeof value, fp) != NULL && strcmp(value, "pl\n") == 0)
		current_language = PM_LANG_PL;
	fclose(fp);
}

PmLanguage
pm_language(void)
{
	return current_language;
}

void
pm_language_set(PmLanguage language)
{
	current_language = language;
}

int
pm_language_save(PmLanguage language)
{
	char path[PATH_MAX], dir[PATH_MAX], tmp[PATH_MAX];
	char *slash;
	FILE *fp;
	int fd, n, ok;

	if (config_path(path, sizeof path) != 0)
		return -1;
	n = snprintf(dir, sizeof dir, "%s", path);
	if (n < 0 || (size_t)n >= sizeof dir || (slash = strrchr(dir, '/')) == NULL)
		return -1;
	*slash = '\0';
	if (g_mkdir_with_parents(dir, 0700) != 0)
		return -1;
	n = snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
	if (n < 0 || (size_t)n >= sizeof tmp || (fd = mkstemp(tmp)) == -1)
		return -1;
	fp = fdopen(fd, "w");
	if (fp == NULL) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	ok = fprintf(fp, "%s\n", language == PM_LANG_PL ? "pl" : "en") > 0;
	if (ok && fflush(fp) != 0)
		ok = 0;
	if (fclose(fp) != 0)
		ok = 0;
	if (!ok || rename(tmp, path) == -1) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int
translation_cmp(const void *key, const void *entry)
{
	return strcmp(key, ((const struct PmTranslation *)entry)->pl);
}

const char *
pm_tr(const char *text)
{
	const struct PmTranslation *entry;

	if (text == NULL || current_language == PM_LANG_PL)
		return text;
	entry = bsearch(text, translations,
	    sizeof translations / sizeof translations[0],
	    sizeof translations[0], translation_cmp);
	return entry != NULL ? entry->en : text;
}

/* Match already formatted backend messages without changing their protocol. */
static const char *
format_end(const char *p)
{
	if (*p++ != '%')
		return NULL;
	while (*p != '\0' && strchr("-+ #0.123456789hljzt", *p) != NULL)
		p++;
	return *p != '\0' && strchr("diuoxXfFeEgGaAcsp", *p) != NULL ? p + 1 : NULL;
}

/* shortcut: values containing the next literal may not match; use message IDs if observed. */
static char *
match_format(const char *pattern, const char *english, const char *text)
{
	char *capture[12] = { NULL };
	const char *p = pattern, *t = text, *end, *next, *literal, *after;
	GString *out = NULL;
	size_t count = 0, index = 0, length, adjacent;
	int success = 0;

	while (*p != '\0') {
		if (*p != '%' || p[1] == '%') {
			char ch = p[0] == '%' ? '%' : p[0];
			if (*t != ch)
				goto done;
			t++;
			p += p[0] == '%' ? 2 : 1;
			continue;
		}
		end = format_end(p);
		if (end == NULL || count == 12)
			goto done;
		literal = end;
		adjacent = 0;
		while (*literal == '%' && literal[1] != '%' &&
		    (after = format_end(literal)) != NULL) {
			adjacent++;
			literal = after;
		}
		if (count + adjacent >= 12)
			goto done;
		next = literal;
		while (*next != '\0' && *next != '%')
			next++;
		length = (size_t)(next - literal);
		if (length == 0 && *next != '\0')
			goto done;
		if (length != 0) {
			const char *found = NULL;
			for (const char *scan = t; *scan != '\0'; scan++) {
				if (strncmp(scan, literal, length) == 0) {
					found = scan;
					break;
				}
			}
			if (found == NULL)
				goto done;
			capture[count++] = g_strndup(t, (gsize)(found - t));
			t = found;
		} else {
			capture[count++] = g_strdup(t);
			t += strlen(t);
		}
		while (adjacent-- > 0)
			capture[count++] = g_strdup("");
		p = literal;
	}
	if (*t != '\0' || count == 0)
		goto done;
	out = g_string_new(NULL);
	for (p = english; *p != '\0';) {
		if (*p == '%' && p[1] == '%') {
			g_string_append_c(out, '%');
			p += 2;
		} else if (*p == '%' && (end = format_end(p)) != NULL) {
			if (index == count)
				goto done;
			g_string_append(out, pm_tr(capture[index++]));
			p = end;
		} else {
			g_string_append_c(out, *p++);
		}
	}
	if (index != count)
		goto done;
	success = 1;
 done:
	for (size_t i = 0; i < count; i++)
		g_free(capture[i]);
	if (out == NULL)
		return NULL;
	if (!success) {
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

char *
pm_tr_message(const char *text)
{
	const char *direct;
	char *best = NULL;
	size_t i, best_len = 0;

	if (text == NULL)
		return g_strdup("");
	direct = pm_tr(text);
	if (direct != text || current_language == PM_LANG_PL)
		return g_strdup(direct);
	for (i = 0; i < sizeof translations / sizeof translations[0]; i++) {
		const char *pattern = translations[i].pl;
		const char *percent = strchr(pattern, '%');
		char *result;

		if (percent == NULL ||
		    strncmp(pattern, text, (size_t)(percent - pattern)) != 0)
			continue;
		result = match_format(pattern, translations[i].en, text);
		if (result != NULL) {
			size_t len = strlen(pattern);
			if (len > best_len) {
				g_free(best);
				best = result;
				best_len = len;
			} else
				g_free(result);
		}
	}
	return best != NULL ? best : g_strdup(text);
}

void
pm_tr_buffer(char *text, size_t size)
{
	char *display;

	if (text == NULL || size == 0)
		return;
	display = pm_tr_message(text);
	snprintf(text, size, "%s", display);
	g_free(display);
}
