/*
 * Coordinates mod
 *
 * Adds /coords and exposes the last captured coordinate to Teleportation
 * through BH_Coordinates_GetLast().
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

typedef void (*COORDS_CommandIMP)(id, SEL, id, id);
typedef void (*COORDS_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*COORDS_ObjectGetterIMP)(id, SEL);
typedef id (*COORDS_ObjectArgIMP)(id, SEL, id);
typedef unsigned long (*COORDS_CountIMP)(id, SEL);
typedef id (*COORDS_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*COORDS_EqualIMP)(id, SEL, id);
typedef id (*COORDS_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*COORDS_UTF8IMP)(id, SEL);
typedef id (*COORDS_AllocIMP)(id, SEL);
typedef id (*COORDS_InitIMP)(id, SEL);
typedef void (*COORDS_DrainIMP)(id, SEL);

static COORDS_CommandIMP COORDS_RealCommand = NULL;
static COORDS_ChatIMP COORDS_RealChat = NULL;

static id COORDS_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;
    id pool = ((COORDS_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((COORDS_InitIMP)initImp)(pool, initSel) : pool;
}

static void COORDS_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((COORDS_DrainIMP)imp)(pool, sel);
}

static id COORDS_String(const char *value) {
    if (!value) return nil;
    Class cls = objc_getClass("NSString");
    if (!cls) return nil;
    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((COORDS_StringFactoryIMP)imp)((id)cls, sel, value) : nil;
}

static const char *COORDS_UTF8(id value) {
    if (!value) return NULL;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((COORDS_UTF8IMP)imp)(value, sel) : NULL;
}

static id COORDS_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;
    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static uint64_t COORDS_UInt64Ivar(id object, const char *name, bool *found) {
    if (found) *found = false;
    if (!object || !name) return 0;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return 0;
    uint64_t value = 0;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    if (found) *found = true;
    return value;
}

static bool COORDS_StringEquals(id left, id right) {
    if (!left || !right) return false;
    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((COORDS_EqualIMP)imp)(left, sel, right) != 0;
}

static int COORDS_StringCompare(id left, id right) {
    if (!left || !right) return 1;
    SEL sel = sel_registerName("caseInsensitiveCompare:");
    IMP imp = objc_msg_lookup(left, sel);
    if (!imp) return 1;
    long (*compare)(id, SEL, id) = (long (*)(id, SEL, id))imp;
    return (int)compare(left, sel, right);
}

static id COORDS_GetWorld(id server) {
    return COORDS_ObjectIvar(server, "world");
}

static id COORDS_GetDynamicWorld(id server) {
    id world = COORDS_GetWorld(server);
    return COORDS_ObjectIvar(world, "dynamicWorld");
}

static id COORDS_FindBlockheadByClientID(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id list = COORDS_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!list) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(list, countSel);
    IMP indexImp = objc_msg_lookup(list, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((COORDS_CountIMP)countImp)(list, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((COORDS_ObjectAtIndexIMP)indexImp)(list, indexSel, i);
        id blockheadID = COORDS_ObjectIvar(blockhead, "clientID");
        if (!COORDS_StringEquals(blockheadID, clientID)) continue;

        if (!firstMatch) firstMatch = blockhead;
        Ivar activeIvar = class_getInstanceVariable(object_getClass(blockhead),
                                                     "isCurrentlyActiveBlockheadAccordingToNetData");
        if (activeIvar) {
            unsigned char active = *((unsigned char *)blockhead + ivar_getOffset(activeIvar));
            if (active) return blockhead;
        }
    }

    return firstMatch;
}

static id COORDS_FindBlockheadByName(id dynamicWorld, const char *name) {
    if (!dynamicWorld || !name || !*name) return nil;
    id list = COORDS_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!list) return nil;

    id wanted = COORDS_String(name);
    if (!wanted) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(list, countSel);
    IMP indexImp = objc_msg_lookup(list, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((COORDS_CountIMP)countImp)(list, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((COORDS_ObjectAtIndexIMP)indexImp)(list, indexSel, i);
        id playerName = COORDS_ObjectIvar(blockhead, "clientName");
        if (COORDS_StringCompare(playerName, wanted) != 0) continue;

        if (!firstMatch) firstMatch = blockhead;
        Ivar activeIvar = class_getInstanceVariable(object_getClass(blockhead),
                                                     "isCurrentlyActiveBlockheadAccordingToNetData");
        if (activeIvar) {
            unsigned char active = *((unsigned char *)blockhead + ivar_getOffset(activeIvar));
            if (active) return blockhead;
        }
    }

    return firstMatch;
}

static id COORDS_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;
    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return nil;
    return ((COORDS_ObjectArgIMP)method_getImplementation(method))(server, sel, clientID);
}

static void COORDS_CachePath(char *path, size_t size) {
    snprintf(path, size, "/tmp/blockheads_server171_coords_%ld.txt", (long)getpid());
}

static void COORDS_SaveLast(const char *playerName, int32_t x, int32_t y) {
    if (!playerName || !*playerName || strchr(playerName, '|') ||
        strchr(playerName, '\n') || strchr(playerName, '\r')) return;

    char path[128];
    COORDS_CachePath(path, sizeof(path));
    FILE *file = fopen(path, "a+");
    if (!file) return;

    int fd = fileno(file);
    if (flock(fd, LOCK_EX) == 0) {
        fseek(file, 0, SEEK_END);
        fprintf(file, "%s|%d|%d\n", playerName, (int)x, (int)y);
        fflush(file);
        (void)flock(fd, LOCK_UN);
    }
    fclose(file);
}

/*
 * Shared optional API used by teleportation.c.
 * Returns 1 when a saved coordinate exists, otherwise 0.
 */
__attribute__((visibility("default")))
int BH_Coordinates_GetLast(const char *playerName, int32_t *x, int32_t *y) {
    if (!playerName || !*playerName || !x || !y) return 0;

    char path[128];
    COORDS_CachePath(path, sizeof(path));
    FILE *file = fopen(path, "r");
    if (!file) return 0;

    int found = 0;
    char line[256];
    if (flock(fileno(file), LOCK_SH) == 0) {
        while (fgets(line, sizeof(line), file)) {
            char storedName[128];
            int storedX, storedY;
            if (sscanf(line, "%127[^|]|%d|%d", storedName, &storedX, &storedY) != 3)
                continue;
            if (strcasecmp(storedName, playerName) == 0) {
                *x = (int32_t)storedX;
                *y = (int32_t)storedY;
                found = 1;
            }
        }
        (void)flock(fileno(file), LOCK_UN);
    }
    fclose(file);
    return found;
}

static void COORDS_SendMessage(id server, const char *message) {
    if (!server || !message || !COORDS_RealChat) return;
    id text = COORDS_String(message);
    if (text) {
        COORDS_RealChat(server,
                        sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
                        text, 1, nil);
    }
}

static void COORDS_HandleCommand(id self, SEL command, id commandString, id clientID) {
    const char *raw = COORDS_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/coords", 7) != 0 ||
        (raw[7] != '\0' && raw[7] != ' ' && raw[7] != '\t')) {
        if (COORDS_RealCommand) COORDS_RealCommand(self, command, commandString, clientID);
        return;
    }

    id pool = COORDS_CreatePool();
    const char *argument = raw + 7;
    while (*argument == ' ' || *argument == '\t') argument++;
    if (*argument != '\0') {
        COORDS_SendMessage(self, "[Coords] Usage: /coords");
        COORDS_DrainPool(pool);
        return;
    }

    id dynamicWorld = COORDS_GetDynamicWorld(self);
    id blockhead = COORDS_FindBlockheadByClientID(dynamicWorld, clientID);
    id playerNameObject = COORDS_PlayerNameForID(self, clientID);
    if (!blockhead && playerNameObject) {
        const char *alias = COORDS_UTF8(playerNameObject);
        blockhead = COORDS_FindBlockheadByName(dynamicWorld, alias);
    }

    bool hasPosition = false;
    uint64_t packed = COORDS_UInt64Ivar(blockhead, "pos", &hasPosition);
    if (!blockhead || !hasPosition) {
        COORDS_SendMessage(self, "[Coords] Could not find your active Blockhead.");
        COORDS_DrainPool(pool);
        return;
    }

    int32_t x = (int32_t)(uint32_t)(packed & UINT64_C(0xffffffff));
    int32_t y = (int32_t)(uint32_t)(packed >> 32);

    id nameObject = COORDS_ObjectIvar(blockhead, "clientName");
    const char *name = COORDS_UTF8(nameObject);
    if (name) COORDS_SaveLast(name, x, y);

    char message[256];
    if (name && *name) {
        snprintf(message, sizeof(message), "[Coords] %s: %d, %d", name, (int)x, (int)y);
    } else {
        snprintf(message, sizeof(message), "[Coords] %d, %d", (int)x, (int)y);
    }
    COORDS_SendMessage(self, message);
    COORDS_DrainPool(pool);
}

static void *COORDS_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass("BHServer");
    if (!serverClass) {
        fprintf(stderr, "[Coordinates] BHServer class not found.\n");
        return NULL;
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr, "[Coordinates] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        COORDS_RealCommand = (COORDS_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)COORDS_HandleCommand);
        printf("[Coordinates] /coords command hook installed.\n");
    } else {
        fprintf(stderr, "[Coordinates] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:"));
    if (chatMethod) COORDS_RealChat = (COORDS_ChatIMP)method_getImplementation(chatMethod);

    return NULL;
}

__attribute__((constructor))
static void COORDS_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, COORDS_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[Coordinates] Failed to create installer thread.\n");
    }
}
