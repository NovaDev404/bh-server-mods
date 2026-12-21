/*
 * Blockheads world-mode patch.
 *
 * The loadWorld ABI is verified against the reconstructed
 * CommandLineDelegate.h: credit is an int, not a floating-point value.
 *
 * World.customRules is a C struct. Only customRulesDict (an object ivar) and
 * expertMode (a BOOL ivar) are modified; the struct is rebuilt by the game's
 * customRulesChanged implementation.
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <objc/runtime.h>
#include <objc/message.h>

#define MODE_RETRY_ATTEMPTS 2000U
#define MODE_RETRY_NS       10000000L

typedef void (*Mode_LoadWorldIMP)(id, SEL, id, id, id,
                                  int, int, int, int,
                                  id, id, id, BOOL, BOOL);
typedef BOOL (*Mode_LoadGameIMP)(id, SEL);
typedef void (*Mode_RulesChangedIMP)(id, SEL);

static Mode_LoadWorldIMP Mode_OriginalLoadWorld = NULL;
static Mode_LoadGameIMP Mode_OriginalLoadGame = NULL;
static Mode_RulesChangedIMP Mode_OriginalRulesChanged = NULL;

static bool Mode_CommandHookInstalled = false;
static bool Mode_WorldHookInstalled = false;

static bool Mode_ClearObjectIvar(id object, const char *name) {
    if (!object || !name) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding || encoding[0] != '@') {
        fprintf(stderr,
                "[MODE-MGR] Refusing to clear '%s': ivar is not an Objective-C object.\n",
                name);
        return false;
    }

    object_setIvar(object, ivar, nil);
    return true;
}

static bool Mode_SetBoolIvar(id object, const char *name, BOOL value) {
    if (!object || !name || sizeof(BOOL) != 1U) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding ||
        (encoding[0] != 'C' && encoding[0] != 'c' && encoding[0] != 'B')) {
        fprintf(stderr,
                "[MODE-MGR] Refusing to write '%s': ivar is not a one-byte BOOL.\n",
                name);
        return false;
    }

    ptrdiff_t offset = ivar_getOffset(ivar);
    if (offset < 0) return false;

    memcpy((char *)object + offset, &value, sizeof(value));
    return true;
}

static bool Mode_RecalculateRules(id world) {
    if (!world || !Mode_OriginalRulesChanged) return false;

    Mode_OriginalRulesChanged(
        world, sel_registerName("customRulesChanged"));
    return true;
}

static void Mode_HookLoadWorld(id self, SEL command,
                               id saveDict, id saveID, id port,
                               int maxPlayers, int saveDelay,
                               int worldWidthMacro, int credit,
                               id cloudSalt, id ownerName, id privacy,
                               BOOL convertToCustomRules, BOOL noExit) {
    if (!Mode_OriginalLoadWorld) {
        fprintf(stderr, "[MODE-MGR] Original loadWorld implementation unavailable.\n");
        return;
    }

    const char *mode = getenv("BH_MODE");
    BOOL finalConvert = convertToCustomRules;

    if (mode && strcmp(mode, "CUSTOM") == 0) {
        finalConvert = YES;
        fprintf(stderr, "[MODE-MGR] Requesting custom-rules conversion.\n");
    } else if (mode && strcmp(mode, "VANILLA") == 0) {
        finalConvert = NO;
        fprintf(stderr, "[MODE-MGR] Requesting vanilla world mode.\n");
    }

    Mode_OriginalLoadWorld(self, command, saveDict, saveID, port,
                           maxPlayers, saveDelay, worldWidthMacro, credit,
                           cloudSalt, ownerName, privacy, finalConvert, noExit);
}

static BOOL Mode_HookLoadGame(id self, SEL command) {
    if (!Mode_OriginalLoadGame) {
        fprintf(stderr, "[MODE-MGR] Original loadGame implementation unavailable.\n");
        return NO;
    }

    BOOL result = Mode_OriginalLoadGame(self, command);
    if (!result) return result;

    const char *mode = getenv("BH_MODE");
    if (!mode) return result;

    if (strcmp(mode, "VANILLA") == 0) {
        /*
         * customRules is a value-type struct (see GameConstants.h), not an id.
         * Clearing it with object_setIvar would corrupt the World instance.
         * The game's customRulesChanged method reconstructs it from the
         * dictionary and expertMode state after these object/BOOL ivars change.
         */
        bool dictionaryCleared =
            Mode_ClearObjectIvar(self, "customRulesDict");
        bool expertModeCleared =
            Mode_SetBoolIvar(self, "expertMode", NO);

        if (dictionaryCleared && expertModeCleared &&
            Mode_RecalculateRules(self)) {
            fprintf(stderr,
                    "[MODE-MGR] World switched to vanilla rules and recalculated.\n");
        } else {
            fprintf(stderr,
                    "[MODE-MGR] Vanilla mode was only partially applied; required ivar or method was unavailable.\n");
        }
    } else if (strcmp(mode, "EXPERT") == 0) {
        if (Mode_SetBoolIvar(self, "expertMode", YES) &&
            Mode_RecalculateRules(self)) {
            fprintf(stderr,
                    "[MODE-MGR] Expert mode enabled and rules recalculated.\n");
        } else {
            fprintf(stderr,
                    "[MODE-MGR] Expert mode could not be fully applied.\n");
        }
    }

    return result;
}

static bool Mode_InstallCommandHook(void) {
    Class commandClass = objc_getClass("CommandLineDelegate");
    if (!commandClass) return false;

    SEL selector = sel_registerName(
        "loadWorldWithSaveDict:saveID:port:maxPlayers:saveDelay:"
        "worldWidthMacro:credit:cloudSalt:ownerName:privacy:"
        "convertToCustomRules:noExit:");
    Method method = class_getInstanceMethod(commandClass, selector);
    if (!method || method_getNumberOfArguments(method) != 14U) return false;

    IMP current = method_getImplementation(method);
    if (!current) return false;
    if (current == (IMP)Mode_HookLoadWorld) {
        return Mode_OriginalLoadWorld != NULL;
    }

    IMP previous = method_setImplementation(method, (IMP)Mode_HookLoadWorld);
    if (!previous) return false;

    Mode_OriginalLoadWorld = (Mode_LoadWorldIMP)previous;
    return true;
}

static bool Mode_InstallWorldHook(void) {
    Class worldClass = objc_getClass("World");
    if (!worldClass) return false;

    SEL loadSelector = sel_registerName("loadGame");
    SEL rulesSelector = sel_registerName("customRulesChanged");
    Method loadMethod = class_getInstanceMethod(worldClass, loadSelector);
    Method rulesMethod = class_getInstanceMethod(worldClass, rulesSelector);

    if (!loadMethod || !rulesMethod ||
        method_getNumberOfArguments(loadMethod) != 2U ||
        method_getNumberOfArguments(rulesMethod) != 2U) {
        return false;
    }

    IMP currentLoad = method_getImplementation(loadMethod);
    IMP currentRules = method_getImplementation(rulesMethod);
    if (!currentLoad || !currentRules) return false;

    if (currentLoad == (IMP)Mode_HookLoadGame) {
        return Mode_OriginalLoadGame != NULL &&
               Mode_OriginalRulesChanged != NULL;
    }

    IMP previousLoad =
        method_setImplementation(loadMethod, (IMP)Mode_HookLoadGame);
    if (!previousLoad) return false;

    Mode_OriginalLoadGame = (Mode_LoadGameIMP)previousLoad;
    Mode_OriginalRulesChanged = (Mode_RulesChangedIMP)currentRules;
    return true;
}

static void *Mode_InstallThread(void *argument) {
    (void)argument;

    const struct timespec retryDelay = {
        .tv_sec = 0,
        .tv_nsec = MODE_RETRY_NS
    };

    for (unsigned int attempt = 0;
         attempt < MODE_RETRY_ATTEMPTS;
         ++attempt) {
        if (!Mode_CommandHookInstalled)
            Mode_CommandHookInstalled = Mode_InstallCommandHook();

        if (!Mode_WorldHookInstalled)
            Mode_WorldHookInstalled = Mode_InstallWorldHook();

        if (Mode_CommandHookInstalled && Mode_WorldHookInstalled) break;
        nanosleep(&retryDelay, NULL);
    }

    fprintf(stderr, "[MODE-MGR] loadWorld hook: %s\n",
            Mode_CommandHookInstalled ? "ACTIVE" : "UNAVAILABLE");
    fprintf(stderr, "[MODE-MGR] loadGame/customRulesChanged hooks: %s\n",
            Mode_WorldHookInstalled ? "ACTIVE" : "UNAVAILABLE");
    return NULL;
}

__attribute__((constructor))
static void Mode_Entry(void) {
    pthread_t thread;
    int result = pthread_create(&thread, NULL, Mode_InstallThread, NULL);
    if (result != 0) {
        fprintf(stderr, "[MODE-MGR] Failed to start installer thread: %d\n",
                result);
        return;
    }

    result = pthread_detach(thread);
    if (result != 0) {
        fprintf(stderr, "[MODE-MGR] Warning: could not detach installer thread: %d\n",
                result);
    }
}
