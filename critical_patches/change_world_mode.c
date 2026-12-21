/*
 * Blockheads world-mode patch.
 *
 * ABI signatures are verified against the reconstructed
 * CommandLineDelegate.h and World.h. In particular, loadWorld's credit
 * parameter is an int. World.customRules is a C struct, so this patch never
 * treats it as an Objective-C object or writes to it after construction.
 *
 * Instead, VANILLA and EXPERT modes are applied to the arguments passed into
 * World's initializer, allowing the game to build a consistent rules struct.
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
#include <dlfcn.h>

#define MODE_RETRY_ATTEMPTS 2000U
#define MODE_RETRY_NS       10000000L

typedef void (*Mode_LoadWorldIMP)(id, SEL, id, id, id,
                                  int, int, int, int,
                                  id, id, id, BOOL, BOOL);
typedef id (*Mode_InitWorldIMP)(id, SEL,
                                id, id, id, id, id, id, id, id, id,
                                int, int, id, BOOL);

static Mode_LoadWorldIMP Mode_OriginalLoadWorld = NULL;
static Mode_InitWorldIMP Mode_OriginalInitWorld = NULL;

static bool Mode_CommandHookInstalled = false;
static bool Mode_WorldHookInstalled = false;

static void Mode_HookLoadWorld(id self, SEL command,
                               id saveDict, id saveID, id port,
                               int maxPlayers, int saveDelay,
                               int worldWidthMacro, int credit,
                               id cloudSalt, id ownerName, id privacy,
                               BOOL convertToCustomRules, BOOL noExit) {
    if (!Mode_OriginalLoadWorld) {
        fprintf(stderr,
                "[MODE-MGR] Original loadWorld implementation unavailable.\n");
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

static id Mode_HookInitWorld(id self, SEL command,
                             id windowInfo, id cache, id delegate,
                             id saveID, id name, id client, id server,
                             id multiplayerWorldData, id serverHostData,
                             int saveDelay, int worldWidthMacro,
                             id customRules, BOOL expertMode) {
    if (!Mode_OriginalInitWorld) {
        fprintf(stderr,
                "[MODE-MGR] Original World initializer unavailable.\n");
        return nil;
    }

    const char *mode = getenv("BH_MODE");
    id rulesToPass = customRules;
    BOOL expertModeToPass = expertMode;

    if (mode && strcmp(mode, "VANILLA") == 0) {
        /*
         * World.customRules is a value-type struct. Supplying a nil rules
         * dictionary and NO here lets the game's initializer construct its
         * normal default CustomRules value without unsafe post-init writes.
         */
        rulesToPass = nil;
        expertModeToPass = NO;
        fprintf(stderr,
                "[MODE-MGR] Initialising with default vanilla rules.\n");
    } else if (mode && strcmp(mode, "EXPERT") == 0) {
        expertModeToPass = YES;
        fprintf(stderr, "[MODE-MGR] Initialising with expert mode enabled.\n");
    }

    return Mode_OriginalInitWorld(
        self, command, windowInfo, cache, delegate, saveID, name, client,
        server, multiplayerWorldData, serverHostData, saveDelay,
        worldWidthMacro, rulesToPass, expertModeToPass);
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

static bool Mode_InstallWorldInitHook(void) {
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
    if (current == (IMP)Mode_HookInitWorld) {
        return Mode_OriginalInitWorld != NULL;
    }

    IMP previous = method_setImplementation(method, (IMP)Mode_HookInitWorld);
    if (!previous) return false;

    Mode_OriginalInitWorld = (Mode_InitWorldIMP)previous;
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
            Mode_WorldHookInstalled = Mode_InstallWorldInitHook();

        if (Mode_CommandHookInstalled && Mode_WorldHookInstalled) break;
        nanosleep(&retryDelay, NULL);
    }

    fprintf(stderr, "[MODE-MGR] loadWorld hook: %s\n",
            Mode_CommandHookInstalled ? "ACTIVE" : "UNAVAILABLE");
    fprintf(stderr, "[MODE-MGR] World initializer hook: %s\n",
            Mode_WorldHookInstalled ? "ACTIVE" : "UNAVAILABLE");
    return NULL;
}

__attribute__((constructor))
static void Mode_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return; // no ObjC runtime in this process

    pthread_t thread;
    int result = pthread_create(&thread, NULL, Mode_InstallThread, NULL);
    if (result != 0) {
        fprintf(stderr, "[MODE-MGR] Failed to start installer thread: %d\n",
                result);
        return;
    }

    result = pthread_detach(thread);
    if (result != 0) {
        fprintf(stderr,
                "[MODE-MGR] Warning: could not detach installer thread: %d\n",
                result);
    }
}
