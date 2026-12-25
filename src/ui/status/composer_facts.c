/* composer_facts.c - the status line's facts inside the native composer (port of omp ui/status/composer-facts.tsx). */
#include "ui/composer/composer.h"

void composer_facts(ui_t *u, composer_slots_t *s) { (void)u, (void)s; }

bool composer_bar_action(ui_t *u, const char *act, const char *value) {
    (void)u, (void)act, (void)value;
    return false;
}
