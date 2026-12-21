/*
 * Teleportation reconnect test mod
 *
 * Test commands:
 *   /tp noReconnect  Calls Blockhead.teleportToPos: without disconnecting.
 *   /tp reconnect    Waits five seconds, disconnects the player, then calls
 *                    Blockhead.teleportToPos: and writes the saved pos.
 *
 * Both commands teleport the sender's active Blockhead to World.startPortalPos.
 * This is intentionally a separate test module. The main teleportation mod
 * delegates these two exact subcommands to this module.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

typedef struct {
    int32_t x;
    int32_t y;
} TPT_IntPair;

typedef void (*TPT_CommandIMP)(id, SEL, id, id);
typedef void (*TPT_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*TPT_ObjectGetterIMP)(id, SEL);
typedef id (*TPT_ObjectArgIMP)(id, SEL, id);
typedef unsigned long (*TPT_CountIMP)(id, SEL);
typedef id (*TPT_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*TPT_BoolArgIMP)(id, SEL, id);
typedef void (*TPT_VoidObjectIMP)(id, SEL, id);
typedef void (*TPT_TeleportIMP)(id, SEL, TPT_IntPair);
typedef long (*TPT_CompareIMP)(id, SEL, id);
typedef void (*TPT_VoidIMP)(id, SEL);
typedef id (*TPT_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*TPT_UTF8IMP)(id, SEL);
typedef id (*TPT_AllocIMP)(id, SEL);
typedef id (*TPT_InitIMP)(id, SEL);
typedef void (*TPT_DrainIMP)(id, SEL);

typedef struct {
    id server;
    id world;
    id blockhead;
    id clientID;
    uint64_t spawnPosition;
    char playerName[128];
} TPT_PendingReconnect;

static TPT_CommandIMP TPT_RealCommand = NULL;
static TPT_ChatIMP TPT_RealChat = NULL;

static id TPT_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;

    id pool = ((TPT_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((TPT_InitIMP)initImp)(pool, initSel) : pool;
}

static void TPT_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((TPT_DrainIMP)imp)(pool, sel);
}

static id TPT_String(const char *value) {
    if (!value) return nil;
    Class cls = objc_getClass("NSString");
    if (!cls) return nil;

    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TPT_StringFactoryIMP)imp)((id)cls, sel, value) : nil;
}

static const char *TPT_UTF8(id value) {
    if (!value) return NULL;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((TPT_UTF8IMP)imp)(value, sel) : NULL;
}

static id TPT_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;

    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static bool TPT_SetPositionIvar(id blockhead, uint64_t position) {
    if (!blockhead) return false;
    Ivar ivar = class_getInstanceVariable(object_getClass(blockhead), "pos");
    if (!ivar) return false;

    memcpy((char *)blockhead + ivar_getOffset(ivar), &position, sizeof(position));
    return true;
}

static bool TPT_StringEquals(id left, id right) {
    if (!left || !right) return false;
    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((TPT_BoolArgIMP)imp)(left, sel, right) != 0;
}

static id TPT_GetWorld(id server) {
    return TPT_ObjectIvar(server, "world");
}

static id TPT_GetDynamicWorld(id world) {
    return TPT_ObjectIvar(world, "dynamicWorld");
}

static id TPT_FindActiveBlockhead(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id blockheads = TPT_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((TPT_CountIMP)countImp)(blockheads, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPT_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id blockheadClientID = TPT_ObjectIvar(blockhead, "clientID");
        if (!TPT_StringEquals(blockheadClientID, clientID)) continue;

        if (!firstMatch) firstMatch = blockhead;

        Ivar activeIvar = class_getInstanceVariable(
            object_getClass(blockhead),
            "isCurrentlyActiveBlockheadAccordingToNetData"
        );
        if (activeIvar) {
            unsigned char active =
                *((unsigned char *)blockhead + ivar_getOffset(activeIvar));
            if (active) return blockhead;
        }
    }

    return firstMatch;
}

static id TPT_FindBlockheadByName(id dynamicWorld, const char *name) {
    if (!dynamicWorld || !name || !*name) return nil;

    id blockheads = TPT_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    id wanted = TPT_String(name);
    if (!wanted) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    SEL compareSel = sel_registerName("caseInsensitiveCompare:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((TPT_CountIMP)countImp)(blockheads, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPT_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        id playerName = TPT_ObjectIvar(blockhead, "clientName");
        if (!playerName) continue;

        IMP compareImp = objc_msg_lookup(playerName, compareSel);
        if (!compareImp ||
            ((TPT_CompareIMP)compareImp)(playerName, compareSel, wanted) != 0) {
            continue;
        }

        if (!firstMatch) firstMatch = blockhead;

        Ivar activeIvar = class_getInstanceVariable(
            object_getClass(blockhead),
            "isCurrentlyActiveBlockheadAccordingToNetData"
        );
        if (activeIvar) {
            unsigned char active =
                *((unsigned char *)blockhead + ivar_getOffset(activeIvar));
            if (active) return blockhead;
        }
    }

    return firstMatch;
}

static id TPT_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;

    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return nil;

    return ((TPT_ObjectArgIMP)method_getImplementation(method))(server, sel, clientID);
}

static bool TPT_GetSpawnPosition(id world, uint64_t *position) {
    if (!world || !position) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(world), "startPortalPos");
    if (!ivar) return false;

    TPT_IntPair spawn = {0, 0};
    memcpy(&spawn, (char *)world + ivar_getOffset(ivar), sizeof(spawn));

    *position = ((uint64_t)(uint32_t)spawn.y << 32) | (uint32_t)spawn.x;
    return true;
}

static bool TPT_IsConnected(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("connectedClientIDs");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    id connectedIDs = ((TPT_ObjectGetterIMP)method_getImplementation(method))(server, sel);
    if (!connectedIDs) return false;

    SEL containsSel = sel_registerName("containsObject:");
    IMP containsImp = objc_msg_lookup(connectedIDs, containsSel);
    return containsImp &&
        ((TPT_BoolArgIMP)containsImp)(connectedIDs, containsSel, clientID) != 0;
}

static void TPT_Retain(id object) {
    if (!object) return;
    SEL sel = sel_registerName("retain");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TPT_ObjectGetterIMP)imp)(object, sel);
}

static void TPT_Release(id object) {
    if (!object) return;
    SEL sel = sel_registerName("release");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TPT_DrainIMP)imp)(object, sel);
}

static void TPT_SendMessage(id server, const char *message) {
    if (!server || !message || !TPT_RealChat) return;

    id text = TPT_String(message);
    if (text) {
        TPT_RealChat(
            server,
            sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
            text,
            1,
            nil
        );
    }
}

static bool TPT_CallNativeTeleport(id blockhead, uint64_t packedPosition) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("teleportToPos:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr, "[TPReconnectTest] Blockhead.teleportToPos: method not found on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    IMP imp = method_getImplementation(method);
    if (!imp) return false;

    /*
     * The game represents tile positions as IntPair { int x; int y; }.
     * Pass the native structure type rather than relying on a packed integer
     * having an identical calling convention.
     */
    TPT_IntPair position = {
        (int32_t)(uint32_t)(packedPosition & UINT64_C(0xffffffff)),
        (int32_t)(uint32_t)(packedPosition >> 32)
    };

    fprintf(stderr, "[TPReconnectTest] Calling teleportToPos: (%d, %d).\n",
            position.x, position.y);
    ((TPT_TeleportIMP)imp)(blockhead, sel, position);
    return true;
}

static void TPT_SaveBlockheads(id world) {
    if (!world) return;

    SEL sel = sel_registerName("saveBlockheads");
    Method method = class_getInstanceMethod(object_getClass(world), sel);
    if (method) ((TPT_VoidIMP)method_getImplementation(method))(world, sel);
}

static bool TPT_DisconnectForReconnect(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("delayedDisconnectPlayerDueToKickWithID:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    ((TPT_VoidObjectIMP)method_getImplementation(method))(server, sel, clientID);
    return true;
}

static void *TPT_RunReconnect(void *opaque) {
    TPT_PendingReconnect *pending = (TPT_PendingReconnect *)opaque;
    if (!pending) return NULL;

    id pool = TPT_CreatePool();
    sleep(5);

    if (!TPT_IsConnected(pending->server, pending->clientID)) {
        TPT_SendMessage(pending->server,
            "[TP Test] Player disconnected before the reconnect test; cancelled.");
    } else if (!TPT_DisconnectForReconnect(pending->server, pending->clientID)) {
        TPT_SendMessage(pending->server,
            "[TP Test] Native disconnect method unavailable; test cancelled.");
    } else if (!TPT_CallNativeTeleport(pending->blockhead, pending->spawnPosition)) {
        TPT_SendMessage(pending->server,
            "[TP Test] Blockhead.teleportToPos: was unavailable.");
    } else {
        /*
         * Match the saved-position part of the production reconnect approach.
         * The noReconnect test deliberately does NOT write this ivar directly.
         */
        (void)TPT_SetPositionIvar(pending->blockhead, pending->spawnPosition);
        TPT_SaveBlockheads(pending->world);

        TPT_SendMessage(pending->server,
            "[TP Test] Reconnect test applied. Rejoin at the starting portal.");
    }

    TPT_Release(pending->clientID);
    TPT_Release(pending->blockhead);
    TPT_Release(pending->world);
    TPT_Release(pending->server);
    free(pending);
    TPT_DrainPool(pool);
    return NULL;
}

static bool TPT_QueueReconnect(id server, id world, id blockhead, id clientID,
                               uint64_t spawnPosition, const char *playerName) {
    if (!server || !world || !blockhead || !clientID) return false;

    TPT_PendingReconnect *pending = calloc(1, sizeof(*pending));
    if (!pending) return false;

    pending->server = server;
    pending->world = world;
    pending->blockhead = blockhead;
    pending->clientID = clientID;
    pending->spawnPosition = spawnPosition;
    snprintf(pending->playerName, sizeof(pending->playerName), "%s",
             playerName && *playerName ? playerName : "Player");

    TPT_Retain(pending->server);
    TPT_Retain(pending->world);
    TPT_Retain(pending->blockhead);
    TPT_Retain(pending->clientID);

    pthread_t thread;
    if (pthread_create(&thread, NULL, TPT_RunReconnect, pending) != 0) {
        TPT_Release(pending->clientID);
        TPT_Release(pending->blockhead);
        TPT_Release(pending->world);
        TPT_Release(pending->server);
        free(pending);
        return false;
    }

    pthread_detach(thread);

    char message[220];
    snprintf(message, sizeof(message),
             "[TP Test] Reconnect test for %s in 5 seconds. You will be disconnected; rejoin to test the saved spawn position.",
             pending->playerName);
    TPT_SendMessage(server, message);
    return true;
}

static void TPT_HandleCommand(id self, SEL command, id commandString, id clientID) {
    const char *raw = TPT_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/tp", 3) != 0 ||
        (raw[3] != '\0' && !isspace((unsigned char)raw[3]))) {
        if (TPT_RealCommand) TPT_RealCommand(self, command, commandString, clientID);
        return;
    }

    char buffer[256];
    snprintf(buffer, sizeof(buffer), "%s", raw);

    char *save = NULL;
    char *commandToken = strtok_r(buffer, " \t\r\n", &save);
    char *mode = strtok_r(NULL, " \t\r\n", &save);
    char *extra = strtok_r(NULL, " \t\r\n", &save);

    bool noReconnect = mode && strcasecmp(mode, "noReconnect") == 0 && !extra;
    bool reconnect = mode && strcasecmp(mode, "reconnect") == 0 && !extra;

    if (!commandToken || (!noReconnect && !reconnect)) {
        if (TPT_RealCommand) TPT_RealCommand(self, command, commandString, clientID);
        return;
    }

    fprintf(stderr, "[TPReconnectTest] Received test command: %s\n", raw);

    id pool = TPT_CreatePool();
    if (!clientID) {
        TPT_SendMessage(self, "[TP Test] Run this command in-game as a player.");
        TPT_DrainPool(pool);
        return;
    }

    id world = TPT_GetWorld(self);
    id dynamicWorld = TPT_GetDynamicWorld(world);
    id aliasObject = TPT_PlayerNameForID(self, clientID);
    id blockhead = TPT_FindActiveBlockhead(dynamicWorld, clientID);

    /*
     * The server's client IDs and Blockhead client IDs are not guaranteed to
     * have identical representations for every player/session. Match the
     * established mob-spawner/teleportation behaviour and fall back to alias.
     */
    if (!blockhead && aliasObject) {
        const char *alias = TPT_UTF8(aliasObject);
        if (alias && *alias) {
            fprintf(stderr, "[TPReconnectTest] Client-ID lookup missed; trying player name '%s'.\n", alias);
            blockhead = TPT_FindBlockheadByName(dynamicWorld, alias);
        }
    }

    if (!blockhead) {
        fprintf(stderr, "[TPReconnectTest] Could not resolve sender Blockhead from client ID.\n");
        TPT_SendMessage(self, "[TP Test] Could not find your active Blockhead.");
        TPT_DrainPool(pool);
        return;
    }

    uint64_t spawnPosition = 0;
    if (!TPT_GetSpawnPosition(world, &spawnPosition)) {
        fprintf(stderr, "[TPReconnectTest] Could not read World.startPortalPos.\n");
        TPT_SendMessage(self, "[TP Test] World's starting portal position unavailable.");
        TPT_DrainPool(pool);
        return;
    }

    const char *playerName = TPT_UTF8(aliasObject);
    if (!playerName || !*playerName) {
        playerName = TPT_UTF8(TPT_ObjectIvar(blockhead, "clientName"));
    }

    if (noReconnect) {
        fprintf(stderr, "[TPReconnectTest] Running no-reconnect test for %s.\n",
                playerName && *playerName ? playerName : "unknown player");
        if (!TPT_CallNativeTeleport(blockhead, spawnPosition)) {
            TPT_SendMessage(self, "[TP Test] Blockhead.teleportToPos: was unavailable.");
        } else {
            TPT_SaveBlockheads(world);
            TPT_SendMessage(self,
                "[TP Test] Called Blockhead.teleportToPos: without disconnecting. Check whether your client moved.");
        }
        TPT_DrainPool(pool);
        return;
    }

    fprintf(stderr, "[TPReconnectTest] Running reconnect test for %s.\n",
            playerName && *playerName ? playerName : "unknown player");
    if (!TPT_QueueReconnect(self, world, blockhead, clientID,
                            spawnPosition, playerName)) {
        TPT_SendMessage(self, "[TP Test] Could not start the reconnect test.");
    }

    TPT_DrainPool(pool);
}

static void *TPT_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass("BHServer");
    if (!serverClass) {
        fprintf(stderr, "[TPReconnectTest] BHServer class not found.\n");
        return NULL;
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr, "[TPReconnectTest] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        TPT_RealCommand = (TPT_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)TPT_HandleCommand);
        printf("[TPReconnectTest] /tp noReconnect and /tp reconnect hooks installed.\n");
    } else {
        fprintf(stderr, "[TPReconnectTest] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(
        serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:")
    );
    if (chatMethod) TPT_RealChat = (TPT_ChatIMP)method_getImplementation(chatMethod);

    return NULL;
}

__attribute__((constructor))
static void TPT_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, TPT_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[TPReconnectTest] Failed to create installer thread.\n");
    }
}
