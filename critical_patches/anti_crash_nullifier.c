/*
 * Compatibility shim.
 *
 * The property-list, packet-field and requestForBlock protections from this
 * patch have been consolidated into anti_dos_attacks.c. Keeping this source
 * file avoids breaking existing install scripts, but it deliberately installs
 * no hooks so the same methods are never intercepted twice.
 */

#include <stdio.h>

__attribute__((constructor))
static void AntiCrash_Entry(void) {
    fprintf(stderr,
            "[AntiCrash] Protections are provided by anti_dos_attacks; duplicate hooks disabled.\n");
}
