#ifndef PM_I18N_H
#define PM_I18N_H

#include <stddef.h>

typedef enum { PM_LANG_EN, PM_LANG_PL } PmLanguage;

void pm_i18n_init(void);
PmLanguage pm_language(void);
void pm_language_set(PmLanguage language);
int pm_language_save(PmLanguage language);
const char *pm_tr(const char *text);
char *pm_tr_message(const char *text); /* caller frees with g_free() */
void pm_tr_buffer(char *text, size_t size);

#endif
