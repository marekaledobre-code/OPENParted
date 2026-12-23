/*
 * pm_auth.h - klasyfikacja autoryzacji doas i wyniku backendu.
 *
 * Warstwa niezależna od GTK. Służy do jednoznacznego odróżnienia:
 *   - złego hasła, odmowy polityki doas i braku tty,
 *   - odrzucenia planu, błędu zapisu, wykonania częściowego,
 *   - braku wyniku po starcie backendu (stan nieznany).
 *
 * Dzięki temu GUI nie zgłasza sukcesu na podstawie samego uruchomienia
 * procesu i nie pokazuje jednego ogólnego komunikatu "brak wyniku".
 */
#ifndef PM_AUTH_H
#define PM_AUTH_H

#include <stddef.h>

typedef enum {
	PM_AUTH_NONE = 0,
	PM_AUTH_WRONG_PASSWORD,
	PM_AUTH_POLICY_DENIED,
	PM_AUTH_TTY_REQUIRED,
	PM_AUTH_UNKNOWN
} PmAuthOutcome;

typedef enum {
	PM_RESULT_NONE = 0,	/* brak wyniku, backend nie wystartował */
	PM_RESULT_OK,		/* wynik ok i proces zakończony kodem 0 */
	PM_RESULT_VALIDATION,	/* odrzucenie planu przed zapisem */
	PM_RESULT_WRITE_ERROR,	/* błąd otwarcia/zapisu bez partial */
	PM_RESULT_PARTIAL,	/* zapis częściowy: wymagany ponowny odczyt */
	PM_RESULT_UNKNOWN_STATE,/* backend wystartował, brak wyniku */
	PM_RESULT_INCONSISTENT	/* wynik "ok", ale proces zakończył się błędem */
} PmResultKind;

/* Klasyfikuje tekst wypisany przez doas na PTY (prompt jest ignorowany). */
PmAuthOutcome pm_auth_classify_output(const char *text);

/* Klasyfikuje wynik backendu na podstawie pliku result, kodu wyjścia
 * i markera started. stage może być NULL. */
PmResultKind pm_result_classify(int have_result, int status_ok, int partial,
    const char *stage, int exit_code, int backend_started);

const char *pm_auth_outcome_text(PmAuthOutcome outcome);
const char *pm_result_kind_text(PmResultKind kind);

/* 1, jeśli etap oznacza odrzucenie przed pierwszym zapisem tablicy. */
int pm_result_stage_is_validation(const char *stage);

#endif /* PM_AUTH_H */
