/*
 * Compatibility shim.
 *
 * The property-list, packet-field and requestForBlock protections from this
 * patch have been consolidated into anti_dos_attacks.c. This translation unit
 * remains for compatibility with existing installers, but installs no hooks
 * and intentionally emits no startup message.
 */
