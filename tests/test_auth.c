/*
 * test_auth.c - testy klasyfikacji autoryzacji i wyniku backendu.
 * Nie uruchamia doas ani nie dotyka urządzeń.
 */
#include "pm_auth.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void
check(int cond, const char *msg)
{
	checks++;
	if (cond) {
		printf("AUTH OK   %s\n", msg);
	} else {
		printf("AUTH FAIL %s\n", msg);
		failures++;
	}
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	check(pm_auth_classify_output(NULL) == PM_AUTH_NONE,
	    "brak tekstu -> brak błędu autoryzacji");
	check(pm_auth_classify_output(
	    "doas (user@host) password: ") == PM_AUTH_NONE,
	    "sam prompt hasła nie jest błędem");
	check(pm_auth_classify_output(
	    "doas: Authentication failed") == PM_AUTH_WRONG_PASSWORD,
	    "Authentication failed -> złe hasło");
	check(pm_auth_classify_output(
	    "AUTHENTICATION FAILED") == PM_AUTH_WRONG_PASSWORD,
	    "klasyfikacja bez względu na wielkość liter");
	check(pm_auth_classify_output(
	    "doas: incorrect password") == PM_AUTH_WRONG_PASSWORD,
	    "incorrect password -> złe hasło");
	check(pm_auth_classify_output(
	    "doas: Permission denied") == PM_AUTH_POLICY_DENIED,
	    "Permission denied -> odmowa polityki");
	check(pm_auth_classify_output(
	    "doas: operation not permitted") == PM_AUTH_POLICY_DENIED,
	    "not permitted -> odmowa polityki");
	check(pm_auth_classify_output(
	    "doas: a tty is required") == PM_AUTH_TTY_REQUIRED,
	    "brak tty -> błąd PTY");
	check(pm_auth_classify_output(
	    "doas: some unexpected failure") == PM_AUTH_UNKNOWN,
	    "inny komunikat doas -> błąd nieznany");

	check(pm_result_stage_is_validation(NULL) == 1,
	    "brak etapu traktowany jako walidacja");
	check(pm_result_stage_is_validation("walidacja planu") == 1,
	    "etap walidacji planu");
	check(pm_result_stage_is_validation(
	    "Dysk ma zamontowaną partycję") == 1,
	    "etap mountu jest przed zapisem");
	check(pm_result_stage_is_validation(
	    "odcisk tablicy partycji") == 1,
	    "etap odcisku jest przed zapisem");
	check(pm_result_stage_is_validation(
	    "zapis tablicy partycji") == 0,
	    "zapis tablicy nie jest walidacją");
	check(pm_result_stage_is_validation(
	    "formatowanie / powiększanie systemów plików") == 0,
	    "formatowanie nie jest walidacją");

	check(pm_result_classify(0, 0, 0, NULL, 1, 0) == PM_RESULT_NONE,
	    "brak wyniku i brak startu backendu");
	check(pm_result_classify(0, 0, 0, NULL, 1, 1) ==
	    PM_RESULT_UNKNOWN_STATE,
	    "brak wyniku po starcie backendu -> stan nieznany");
	check(pm_result_classify(1, 1, 0, "koniec", 0, 1) == PM_RESULT_OK,
	    "wynik ok i kod 0 -> sukces");
	check(pm_result_classify(1, 1, 0, "koniec", 1, 1) ==
	    PM_RESULT_INCONSISTENT,
	    "wynik ok, ale kod procesu != 0 -> niespójny");
	check(pm_result_classify(1, 0, 1,
	    "formatowanie / powiększanie systemów plików", 6, 1) ==
	    PM_RESULT_PARTIAL,
	    "partial=1 -> wykonanie częściowe");
	check(pm_result_classify(1, 0, 0, "walidacja planu", 5, 1) ==
	    PM_RESULT_VALIDATION,
	    "odrzucenie planu przed zapisem");
	check(pm_result_classify(1, 0, 0,
	    "otwarcie urządzenia i weryfikacja tożsamości", 5, 1) ==
	    PM_RESULT_VALIDATION,
	    "odrzucenie tożsamości przed zapisem zachowuje kolejkę");
	check(pm_result_classify(1, 0, 1,
	    "otwarcie urządzenia i weryfikacja tożsamości", 6, 1) ==
	    PM_RESULT_PARTIAL,
	    "partial=1 ma pierwszeństwo także dla etapu tożsamości");
	check(pm_result_classify(1, 0, 0, "zapis tablicy partycji", 6, 1) ==
	    PM_RESULT_WRITE_ERROR,
	    "błąd zapisu bez partial");
	check(pm_result_classify(1, 0, 0, NULL, 2, 1) ==
	    PM_RESULT_VALIDATION,
	    "brak etapu bez partial -> bezpiecznie walidacja");
	check(pm_result_classify(1, 0, 1, NULL, 6, 1) == PM_RESULT_PARTIAL,
	    "partial ma pierwszeństwo przed brakiem etapu");

	check(pm_auth_outcome_text(PM_AUTH_WRONG_PASSWORD) != NULL &&
	    strlen(pm_auth_outcome_text(PM_AUTH_WRONG_PASSWORD)) > 0,
	    "opis złego hasła");
	check(pm_result_kind_text(PM_RESULT_UNKNOWN_STATE) != NULL &&
	    strstr(pm_result_kind_text(PM_RESULT_UNKNOWN_STATE),
	    "nie zwrócił") != NULL,
	    "opis stanu nieznanego");

	printf("%d/%d sprawdzeń OK\n", checks - failures, checks);
	if (failures != 0) {
		printf("TEST_AUTH FAIL\n");
		return 1;
	}
	printf("TEST_AUTH PASS\n");
	return 0;
}
