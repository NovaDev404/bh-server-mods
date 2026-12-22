/*
 * ServerTPTest mod
 *
 * Debug command:
 *   /tp test
 *
 * Moves only the command sender using the server's native
 * Blockhead.teleportToPos: implementation. Destination is 10 tiles right
 * and 5 tiles up from the sender's current position.
 *
 * This is deliberately independent of mods/teleportation.c. It does not
 * update the world database, disconnect the player, or require reconnecting.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

typedef struct {
    int32_t x;
    int32_t y;
} STP_IntPair;

typedef void (*STP_CommandIMP)(id, SEL, id, id);
typedef void (*STP_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*STP_ObjectGetterIMP)(id, SEL);
typedef id (*STP_ObjectArgIMP)(id, SEL, id);
typedef unsigned long (*STP_CountIMP)(id, SEL);
typedef id (*STP_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*STP_BoolArgIMP)(id, SEL, id);
typedef unsigned char (*STP_BoolGetterIMP)(id, SEL);
typedef id (*STP_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*STP_UTF8IMP)(id, SEL);
typedef id (*STP_AllocInitIMP)(id, SEL);
typedef void (*STP_DrainIMP)(id, SEL);
typedef unsigned char (*STP_TeleportIMP)(id, SEL, STP_IntPair);
typedef void (*STP_SendNetUpdateIMP)(id, SEL, id, unsigned char);

static STP_CommandIMP STP_RealCommand = NULL;
static STP_ChatIMP STP_RealChat = NULL;

static id STP_CreatePool(void) {
    Class poolClass = objc_getClass("NSAutoreleasePool");
    if (!poolClass) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)poolClass, allocSel);
    if (!allocImp) return nil;

    id pool = ((STP_AllocInitIMP)allocImp)((id)poolClass, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((STP_AllocInitIMP)initImp)(pool, initSel) : pool;
}

static void STP_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((STP_DrainIMP)imp)(pool, sel);
}

static id STP_String(const char *value) {
    if (!value) return nil;
    Class stringClass = objc_getClass("NSString");
    if (!stringClass) return nil;

    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)stringClass, sel);
    return imp ? ((STP_StringFactoryIMP)imp)((id)stringClass, sel, value) : nil;
}

static const char *STP_UTF8(id value) {
    if (!value) return NULL;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((STP_UTF8IMP)imp)(value, sel) : NULL;
}

static id STP_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;

    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static bool STP_StringEquals(id left, id right) {
    if (!left || !right) return false;

    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((STP_BoolArgIMP)imp)(left, sel, right) != 0;
}

static id STP_GetWorld(id server) {
    return STP_ObjectIvar(server, "world");
}

static id STP_GetDynamicWorld(id world) {
    return STP_ObjectIvar(world, "dynamicWorld");
}

static bool STP_IsConnected(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("connectedClientIDs");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method || method_getNumberOfArguments(method) != 2) return false;

    id connectedIDs = ((STP_ObjectGetterIMP)method_getImplementation(method))(
        server, sel
    );
    if (!connectedIDs) return false;

    SEL containsSel = sel_registerName("containsObject:");
    IMP containsImp = objc_msg_lookup(connectedIDs, containsSel);
    return containsImp &&
        ((STP_BoolArgIMP)containsImp)(connectedIDs, containsSel, clientID) != 0;
}

static bool STP_IsActiveBlockhead(id blockhead) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("isCurrentlyActiveBlockheadAccordingToNetData");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method || method_getNumberOfArguments(method) != 2) return false;

    char *returnType = method_copyReturnType(method);
    bool valid = returnType &&
        (returnType[0] == 'C' || returnType[0] == 'c' || returnType[0] == 'B');
    free(returnType);
    if (!valid) return false;

    return ((STP_BoolGetterIMP)method_getImplementation(method))(
        blockhead, sel
    ) != 0;
}

static id STP_FindActiveBlockhead(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id blockheads = STP_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((STP_CountIMP)countImp)(blockheads, countSel);
    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((STP_ObjectAtIndexIMP)indexImp)(
            blockheads, indexSel, i
        );
        if (!blockhead) continue;

        id blockheadClientID = STP_ObjectIvar(blockhead, "clientID");
        if (!STP_StringEquals(blockheadClientID, clientID)) continue;
        if (STP_IsActiveBlockhead(blockhead)) return blockhead;
    }

    return nil;
}

static bool STP_GetPosition(id blockhead, STP_IntPair *position) {
    if (!blockhead || !position) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(blockhead), "pos");
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (encoding && encoding[0] != '{') {
        fprintf(stderr, "[ServerTPTest] Unexpected Blockhead.pos type: %s\n",
                encoding);
        return false;
    }

    memcpy(position, (char *)blockhead + ivar_getOffset(ivar), sizeof(*position));
    return true;
}

static bool STP_CallNativeTeleport(id blockhead, STP_IntPair destination) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("teleportToPos:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr, "[ServerTPTest] Blockhead.teleportToPos: not found.\n");
        return false;
    }

    char *returnType = method_copyReturnType(method);
    char *positionType = method_copyArgumentType(method, 2);
    bool valid = method_getNumberOfArguments(method) == 3 &&
        returnType &&
        (returnType[0] == 'C' || returnType[0] == 'c' || returnType[0] == 'B') &&
        positionType && positionType[0] == '{' && strstr(positionType, "ii");

    fprintf(stderr,
            "[ServerTPTest] teleportToPos: encoding=%s valid=%d destination=(%d,%d)\n",
            method_getTypeEncoding(method) ? method_getTypeEncoding(method) : "unknown",
            valid ? 1 : 0, destination.x, destination.y);
    free(returnType);
    free(positionType);
    if (!valid) return false;

    unsigned char success = ((STP_TeleportIMP)method_getImplementation(method))(
        blockhead, sel, destination
    );
    if (!success) {
        fprintf(stderr, "[ServerTPTest] Native teleport rejected destination.\n");
        return false;
    }

    STP_IntPair actual = {0, 0};
    if (!STP_GetPosition(blockhead, &actual) ||
        actual.x != destination.x || actual.y != destination.y) {
        fprintf(stderr,
                "[ServerTPTest] Position verification failed: expected=(%d,%d) actual=(%d,%d)\n",
                destination.x, destination.y, actual.x, actual.y);
        return false;
    }

    return true;
}

static bool STP_SendNetworkUpdate(id dynamicWorld, id blockhead) {
    if (!dynamicWorld || !blockhead) return false;

    SEL sel = sel_registerName("sendNetDataIfNeededForObject:isCreation:");
    Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
    if (!method) {
        fprintf(stderr,
                "[ServerTPTest] DynamicWorld network-send method unavailable; relying on the normal dirty-object update cycle.\n");
        return false;
    }

    char *returnType = method_copyReturnType(method);
    char *objectType = method_copyArgumentType(method, 2);
    char *creationType = method_copyArgumentType(method, 3);
    bool valid = method_getNumberOfArguments(method) == 4 &&
        returnType && returnType[0] == 'v' &&
        objectType && objectType[0] == '@' &&
        creationType &&
        (creationType[0] == 'C' || creationType[0] == 'c' ||
         creationType[0] == 'B');
    free(returnType);
    free(objectType);
    free(creationType);

    if (!valid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected DynamicWorld network-send signature.\n");
        return false;
    }

    ((STP_SendNetUpdateIMP)method_getImplementation(method))(
        dynamicWorld, sel, blockhead, 0
    );
    return true;
}

static void STP_SendMessage(id server, const char *message) {
    if (!server || !message || !STP_RealChat) return;

    id text = STP_String(message);
    if (!text) return;

    STP_RealChat(
        server,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
        text,
        1,
        nil
    );
}

static bool STP_IsTestCommand(const char *raw) {
    if (!raw) return false;

    char buffer[128];
    size_t length = strnlen(raw, sizeof(buffer));
    if (length == sizeof(buffer)) return false;
    memcpy(buffer, raw, length + 1);

    char *save = NULL;
    char *command = strtok_r(buffer, " \t\r\n", &save);
    char *subcommand = strtok_r(NULL, " \t\r\n", &save);
    char *extra = strtok_r(NULL, " \t\r\n", &save);

    return command && subcommand && !extra &&
        strcasecmp(command, "/tp") == 0 &&
        strcasecmp(subcommand, "test") == 0;
}

static void STP_HandleTestCommand(id server, id clientID) {
    id pool = STP_CreatePool();

    if (!clientID || !STP_IsConnected(server, clientID)) {
        STP_SendMessage(server,
            "[ServerTPTest] /tp test must be sent by a connected player in chat.");
        STP_DrainPool(pool);
        return;
    }

    id world = STP_GetWorld(server);
    id dynamicWorld = STP_GetDynamicWorld(world);
    id blockhead = STP_FindActiveBlockhead(dynamicWorld, clientID);
    if (!blockhead) {
        STP_SendMessage(server,
            "[ServerTPTest] Could not find your active Blockhead.");
        STP_DrainPool(pool);
        return;
    }

    STP_IntPair current = {0, 0};
    if (!STP_GetPosition(blockhead, &current)) {
        STP_SendMessage(server,
            "[ServerTPTest] Could not read your current Blockhead position.");
        STP_DrainPool(pool);
        return;
    }

    if (current.x > INT32_MAX - 10 || current.y > INT32_MAX - 5) {
        STP_SendMessage(server,
            "[ServerTPTest] Destination is outside the supported coordinate range.");
        STP_DrainPool(pool);
        return;
    }

    STP_IntPair destination = {
        current.x + 10,
        current.y + 5
    };

    if (!STP_CallNativeTeleport(blockhead, destination)) {
        STP_SendMessage(server,
            "[ServerTPTest] Native teleport failed or rejected the destination.");
        STP_DrainPool(pool);
        return;
    }

    bool sent = STP_SendNetworkUpdate(dynamicWorld, blockhead);
    char message[192];
    snprintf(message, sizeof(message),
        "[ServerTPTest] Native teleport moved you from (%d, %d) to (%d, %d). Network update: %s.",
        current.x, current.y, destination.x, destination.y,
        sent ? "requested" : "queued for normal sync");
    STP_SendMessage(server, message);

    fprintf(stderr,
        "[ServerTPTest] %s teleported from (%d,%d) to (%d,%d); network update %s.\n",
        STP_UTF8(STP_ObjectIvar(blockhead, "clientName"))
            ? STP_UTF8(STP_ObjectIvar(blockhead, "clientName")) : "player",
        current.x, current.y, destination.x, destination.y,
        sent ? "requested" : "left to normal sync");
    STP_DrainPool(pool);
}

static void STP_HandleCommand(id self, SEL selector,
                              id commandString, id clientID) {
    const char *raw = STP_UTF8(commandString);
    if (!STP_IsTestCommand(raw)) {
        if (STP_RealCommand) {
            STP_RealCommand(self, selector, commandString, clientID);
        }
        return;
    }

    STP_HandleTestCommand(self, clientID);
}

static void *STP_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass("BHServer");
    if (!serverClass) {
        fprintf(stderr, "[ServerTPTest] BHServer class not found.\n");
        return NULL;
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr, "[ServerTPTest] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (!commandMethod) {
        fprintf(stderr,
                "[ServerTPTest] BHServer.handleCommand:issueClient: not found.\n");
        BH_CommandHookUnlock(lockFD);
        return NULL;
    }

    STP_RealCommand = (STP_CommandIMP)method_getImplementation(commandMethod);
    if (!STP_RealCommand) {
        fprintf(stderr, "[ServerTPTest] Original command handler unavailable.\n");
        BH_CommandHookUnlock(lockFD);
        return NULL;
    }

    method_setImplementation(commandMethod, (IMP)STP_HandleCommand);
    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(
        serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:")
    );
    if (chatMethod) STP_RealChat = (STP_ChatIMP)method_getImplementation(chatMethod);

    printf("[ServerTPTest] Installed. Use /tp test to move +10 X and +5 Y.\n");
    fflush(stdout);
    return NULL;
}

__attribute__((constructor))
static void STP_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, STP_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[ServerTPTest] Failed to create installer thread.\n");
    }
}
