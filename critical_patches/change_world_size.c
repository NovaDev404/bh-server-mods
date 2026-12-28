/*
 * Blockheads world-size patch.
 *
 * CommandLineDelegate.h declares credit as int. Keep this hook ABI-identical
 * to that declaration. World dimensions are validated before being passed to
 * either loadWorld or the World initializer.
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <getopt.h>

#define SIZE_DEFAULT_WORLD_WIDTH 512L
#define SIZE_MAX_WORLD_WIDTH     32768L
#define SIZE_MAX_MULTIPLIER      (SIZE_MAX_WORLD_WIDTH / SIZE_DEFAULT_WORLD_WIDTH)

typedef void (*Size_LoadWorldIMP)(id, SEL, id, id, id,
                                  int, int, int, int,
                                  id, id, id, BOOL, BOOL);
typedef id (*Size_InitWorldIMP)(id, SEL,
                                id, id, id, id, id, id, id, id, id,
                                int, int, id, BOOL);
typedef int (*Size_GetoptLongOnlyIMP)(int, char * const[],
                                      const char *, const struct option *,
                                      int *);

static Size_LoadWorldIMP Size_OriginalLoadWorld = NULL;
static Size_InitWorldIMP Size_OriginalInitWorld = NULL;
static Size_GetoptLongOnlyIMP Size_OriginalGetoptLongOnly = NULL;

static bool Size_LoadWorldHookInstalled = false;
static bool Size_InitWorldHookInstalled = false;
static int Size_TargetMacroWidth = 0;
static bool Size_HookStatusLogged = false;

static bool Size_ParseInteger(const char *text,
                              long minimum,
                              long maximum,
                              long *result) {
    if (!text || !*text || !result) return false;

    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);

    if (errno == ERANGE || end == text || !end || *end != '\0' ||
        value < minimum || value > maximum) {
        return false;
    }

    *result = value;
    return true;
}

static int Size_ReadRequestedWidth(void) {
    const char *raw = getenv("BH_RAW");
    const char *multiplier = getenv("BH_MUL");
    long parsed = 0;

    if (raw) {
        if (!Size_ParseInteger(raw, 1L, SIZE_MAX_WORLD_WIDTH, &parsed)) {
            fprintf(stderr,
                    "[WORLD-SIZE] Ignoring invalid BH_RAW; expected 1..%ld.\n",
                    SIZE_MAX_WORLD_WIDTH);
            return 0;
        }
        return (int)parsed;
    }

    if (multiplier) {
        if (!Size_ParseInteger(multiplier, 1L,
                              SIZE_MAX_MULTIPLIER, &parsed)) {
            fprintf(stderr,
                    "[WORLD-SIZE] Ignoring invalid BH_MUL; expected 1..%ld.\n",
                    SIZE_MAX_MULTIPLIER);
            return 0;
        }

        /* The validated bounds make this multiplication overflow-safe. */
        return (int)(SIZE_DEFAULT_WORLD_WIDTH * parsed);
    }

    return 0;
}

static bool Size_ReadIntIvar(id object, const char *name, int *value) {
    if (!object || !name || !value) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding || encoding[0] != 'i') return false;

    ptrdiff_t offset = ivar_getOffset(ivar);
    if (offset < 0) return false;

    memcpy(value, (const char *)object + offset, sizeof(*value));
    return true;
}

static void Size_HookLoadWorld(id self, SEL command,
                               id saveDict, id saveID, id port,
                               int maxPlayers, int saveDelay,
                               int worldWidthMacro, int credit,
                               id cloudSalt, id ownerName, id privacy,
                               BOOL convertToCustomRules, BOOL noExit) {
    if (!Size_OriginalLoadWorld) {
        fprintf(stderr, "[WORLD-SIZE] Original loadWorld implementation unavailable.\n");
        return;
    }

    Size_TargetMacroWidth = Size_ReadRequestedWidth();
    int widthToPass = Size_TargetMacroWidth > 0
        ? Size_TargetMacroWidth
        : worldWidthMacro;

    if (Size_TargetMacroWidth > 0) {
    }

    Size_OriginalLoadWorld(self, command, saveDict, saveID, port,
                           maxPlayers, saveDelay, widthToPass, credit,
                           cloudSalt, ownerName, privacy,
                           convertToCustomRules, noExit);
}

static id Size_HookInitWorld(id self, SEL command,
                             id windowInfo, id cache, id delegate,
                             id saveID, id name, id client, id server,
                             id multiplayerWorldData, id serverHostData,
                             int saveDelay, int worldWidthMacro,
                             id customRules, BOOL expertMode) {
    if (!Size_OriginalInitWorld) {
        fprintf(stderr, "[WORLD-SIZE] Original World initializer unavailable.\n");
        return nil;
    }

    /*
     * Pass the validated size into the initializer itself. Do not rewrite
     * worldWidthMacro after init: the constructor may already have allocated
     * macro tiles and other size-dependent structures.
     */
    int widthToPass = Size_TargetMacroWidth > 0
        ? Size_TargetMacroWidth
        : worldWidthMacro;

    id result = Size_OriginalInitWorld(
        self, command, windowInfo, cache, delegate, saveID, name, client,
        server, multiplayerWorldData, serverHostData, saveDelay,
        widthToPass, customRules, expertMode);

    if (result && Size_TargetMacroWidth > 0) {
        int actualWidth = 0;
        if (Size_ReadIntIvar(result, "worldWidthMacro", &actualWidth)) {
            if (actualWidth != Size_TargetMacroWidth) {
                fprintf(stderr,
                        "[WORLD-SIZE] Width verification failed: requested %d, got %d.\\n",
                        Size_TargetMacroWidth, actualWidth);
            }
        } else {
            fprintf(stderr,
                    "[WORLD-SIZE] Could not verify World.worldWidthMacro after initialisation.\n");
        }
    }

    return result;
}

static bool Size_InstallLoadWorldHook(void) {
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
    if (current == (IMP)Size_HookLoadWorld) {
        return Size_OriginalLoadWorld != NULL;
    }

    IMP previous = method_setImplementation(method, (IMP)Size_HookLoadWorld);
    if (!previous) return false;

    Size_OriginalLoadWorld = (Size_LoadWorldIMP)previous;
    return true;
}

static bool Size_InstallInitWorldHook(void) {
    Class worldClass = objc_getClass("World");
    if (!worldClass) return false;

    SEL selector = sel_registerName(
        "initWithWindowInfo:cache:delegate:saveID:name:client:server:"
        "multiplayerWorldData:serverHostData:saveDelay:worldWidthMacro:"
        "customRules:expertMode:");
    Method method = class_getInstanceMethod(worldClass, selector);
    if (!method || method_getNumberOfArguments(method) != 15U) return false;

    IMP current = method_getImplementation(method);
    if (!current) return false;
    if (current == (IMP)Size_HookInitWorld) {
        return Size_OriginalInitWorld != NULL;
    }

    IMP previous = method_setImplementation(method, (IMP)Size_HookInitWorld);
    if (!previous) return false;

    Size_OriginalInitWorld = (Size_InitWorldIMP)previous;
    return true;
}

static void Size_TryInstallHooks(void) {
    if (!Size_LoadWorldHookInstalled)
        Size_LoadWorldHookInstalled = Size_InstallLoadWorldHook();

    if (!Size_InitWorldHookInstalled)
        Size_InitWorldHookInstalled = Size_InstallInitWorldHook();

    if (!Size_HookStatusLogged && Size_LoadWorldHookInstalled &&
        Size_InitWorldHookInstalled) {
        fprintf(stderr, "[WORLD-SIZE] World-size hooks ACTIVE.\n");
        Size_HookStatusLogged = true;
    }
}

int getopt_long_only(int argc, char * const argv[],
                     const char *optstring,
                     const struct option *longopts,
                     int *longindex) {
    if (!Size_OriginalGetoptLongOnly) {
        dlerror();
        Size_OriginalGetoptLongOnly =
            (Size_GetoptLongOnlyIMP)dlsym(RTLD_NEXT, "getopt_long_only");
        if (dlerror()) Size_OriginalGetoptLongOnly = NULL;
    }

    Size_TryInstallHooks();

    if (!Size_OriginalGetoptLongOnly) {
        fprintf(stderr,
                "[WORLD-SIZE] Could not resolve the original getopt_long_only; refusing to recurse.\n");
        return -1;
    }

    return Size_OriginalGetoptLongOnly(argc, argv, optstring,
                                       longopts, longindex);
}
