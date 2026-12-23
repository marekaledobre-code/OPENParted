/*
 * pm_auth.c - czysta logika klasyfikacji (bez GTK i bez I/O).
 */
#include "pm_auth.h"

#include <string.h>

static int
ci_contains(const char *hay, const char *needle)
{
	size_t nlen;

	if (hay == NULL || needle == NULL)
		return 0;
	nlen = strlen(needle);
	if (nlen == 0)
		return 1;
	for (; *hay != '\0'; hay++) {
		size_t i;

		for (i = 0; i < nlen; i++) {
			unsigned char a, b;

			if (hay[i] == '\0')
				break;
			a = (unsigned char)hay[i];
			b = (unsigned char)needle[i];

			if (a >= 'A' && a <= 'Z')
				a = (unsigned char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z')
				b = (unsigned char)(b - 'A' + 'a');
			if (a != b)
				break;
		}
		if (i == nlen)
			return 1;
	}
	return 0;
}

PmAuthOutcome
pm_auth_classify_output(const char *text)
{
	if (text == NULL)
		return PM_AUTH_NONE;
	if (ci_contains(text, "authentication failed") ||
	    ci_contains(text, "incorrect password") ||
	    ci_contains(text, "password incorrect") ||
	    ci_contains(text, "sorry"))
		return PM_AUTH_WRONG_PASSWORD;
	if (ci_contains(text, "not allowed") ||
	    ci_contains(text, "permission denied") ||
	    ci_contains(text, "not permitted") ||
	    ci_contains(text, "no rule"))
		return PM_AUTH_POLICY_DENIED;
	if (ci_contains(text, "a tty is required") ||
	    ci_contains(text, "tty is required") ||
	    ci_contains(text, "not a terminal"))
		return PM_AUTH_TTY_REQUIRED;
	if (ci_contains(text, "doas:"))
		return PM_AUTH_UNKNOWN;
	return PM_AUTH_NONE;
}

int
pm_result_stage_is_validation(const char *stage)
{
	if (stage == NULL || stage[0] == '\0')
		return 1;
	return ci_contains(stage, "walidac") ||
	    ci_contains(stage, "mount") ||
	    ci_contains(stage, "zamont") ||
	    ci_contains(stage, "odcisk") ||
	    ci_contains(stage, "otwarcie urządzenia i weryfikacja tożsamości") ||
	    ci_contains(stage, "rozmiar/sektory/schemat");
}

PmResultKind
pm_result_classify(int have_result, int status_ok, int partial,
    const char *stage, int exit_code, int backend_started)
{
	if (!have_result) {
		if (backend_started)
			return PM_RESULT_UNKNOWN_STATE;
		return PM_RESULT_NONE;
	}
	if (status_ok) {
		if (exit_code == 0)
			return PM_RESULT_OK;
		return PM_RESULT_INCONSISTENT;
	}
	if (partial)
		return PM_RESULT_PARTIAL;
	if (pm_result_stage_is_validation(stage))
		return PM_RESULT_VALIDATION;
	return PM_RESULT_WRITE_ERROR;
}

const char *
pm_auth_outcome_text(PmAuthOutcome outcome)
{
	switch (outcome) {
	case PM_AUTH_WRONG_PASSWORD:
		return "Nieprawidłowe hasło administratora";
	case PM_AUTH_POLICY_DENIED:
		return "Polityka doas nie zezwala na uruchomienie backendu";
	case PM_AUTH_TTY_REQUIRED:
		return "doas nie otrzymał terminala kontrolującego";
	case PM_AUTH_UNKNOWN:
		return "doas zgłosił błąd autoryzacji";
	default:
		return "Autoryzacja nie została ukończona";
	}
}

const char *
pm_result_kind_text(PmResultKind kind)
{
	switch (kind) {
	case PM_RESULT_OK:
		return "sukces";
	case PM_RESULT_VALIDATION:
		return "odrzucenie planu przed zapisem";
	case PM_RESULT_WRITE_ERROR:
		return "błąd zapisu bez wykonania częściowego";
	case PM_RESULT_PARTIAL:
		return "wykonanie częściowe";
	case PM_RESULT_UNKNOWN_STATE:
		return "backend wystartował, ale nie zwrócił wyniku";
	case PM_RESULT_INCONSISTENT:
		return "wynik niespójny z kodem wyjścia procesu";
	default:
		return "backend nie wystartował";
	}
}
