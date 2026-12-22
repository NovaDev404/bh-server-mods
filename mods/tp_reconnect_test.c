/*
 * Teleportation reconnect test mod
 *
 * Test commands:
 *   /tp noReconnect  Calls Blockhead.teleportToPos: without disconnecting.
 *   /tp reconnect    Calls Blockhead.teleportToPos:, saves the Blockheads, then
 *                    disconnects the player five seconds later on the server run loop.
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
typedef unsigned char (*TPT_BoolGetterIMP)(id, SEL);
typedef void (*TPT_VoidObjectIMP)(id, SEL, id);
typedef unsigned char (*TPT_TeleportIMP)(id, SEL, TPT_IntPair);
typedef void (*TPT_BoolSetterIMP)(id, SEL, unsigned char);
typedef long (*TPT_CompareIMP)(id, SEL, id);
typedef void (*TPT_VoidIMP)(id, SEL);
typedef id (*TPT_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*TPT_UTF8IMP)(id, SEL);
typedef id (*TPT_AllocIMP)(id, SEL);
typedef id (*TPT_InitIMP)(id, SEL);
typedef void (*TPT_DrainIMP)(id, SEL);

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

static bool TPT_IsActiveBlockhead(id blockhead) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("isCurrentlyActiveBlockheadAccordingToNetData");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr,
                "[TPReconnectTest] Active-blockhead getter unavailable on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    IMP imp = method_getImplementation(method);
    return imp && ((TPT_BoolGetterIMP)imp)(blockhead, sel) != 0;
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

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPT_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id blockheadClientID = TPT_ObjectIvar(blockhead, "clientID");
        if (!TPT_StringEquals(blockheadClientID, clientID)) continue;

        bool active = TPT_IsActiveBlockhead(blockhead);
        fprintf(stderr,
                "[TPReconnectTest] Client-ID candidate %p active=%d.\n",
                blockhead, active ? 1 : 0);
        if (active) return blockhead;
    }

    return nil;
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

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPT_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id playerName = TPT_ObjectIvar(blockhead, "clientName");
        if (!playerName) continue;

        IMP compareImp = objc_msg_lookup(playerName, compareSel);
        if (!compareImp ||
            ((TPT_CompareIMP)compareImp)(playerName, compareSel, wanted) != 0) {
            continue;
        }

        bool active = TPT_IsActiveBlockhead(blockhead);
        fprintf(stderr,
                "[TPReconnectTest] Name candidate '%s' %p active=%d.\n",
                name, blockhead, active ? 1 : 0);
        if (active) return blockhead;
    }

    return nil;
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

static bool TPT_GetBlockheadPosition(id blockhead, TPT_IntPair *position) {
    if (!blockhead || !position) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(blockhead), "pos");
    if (!ivar) return false;

    memcpy(position, (char *)blockhead + ivar_getOffset(ivar), sizeof(*position));
    return true;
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
     * Binary method encoding: C24@0:8{?=ii}16.
     * C is the one-byte BOOL return; {?=ii} is the two-int position pair.
     */
    TPT_IntPair destination = {
        (int32_t)(uint32_t)(packedPosition & UINT64_C(0xffffffff)),
        (int32_t)(uint32_t)(packedPosition >> 32)
    };

    TPT_IntPair before = {0, 0};
    if (TPT_GetBlockheadPosition(blockhead, &before) &&
        before.x == destination.x && before.y == destination.y) {
        fprintf(stderr,
                "[TPReconnectTest] Blockhead is already at destination (%d, %d); treating this as an already-completed teleport.\n",
                destination.x, destination.y);
        return true;
    }

    const char *encoding = method_getTypeEncoding(method);
    fprintf(stderr,
            "[TPReconnectTest] Calling teleportToPos: (%d, %d), encoding=%s.\n",
            destination.x, destination.y, encoding ? encoding : "unknown");

    unsigned char success = ((TPT_TeleportIMP)imp)(blockhead, sel, destination);
    if (!success) {
        fprintf(stderr,
                "[TPReconnectTest] Native teleport rejected destination (%d, %d).\n",
                destination.x, destination.y);
        return false;
    }

    TPT_IntPair actual = {0, 0};
    if (!TPT_GetBlockheadPosition(blockhead, &actual)) {
        fprintf(stderr,
                "[TPReconnectTest] Native method returned success but Blockhead.pos could not be read.\n");
        return false;
    }

    fprintf(stderr,
            "[TPReconnectTest] Native method returned success; Blockhead.pos is (%d, %d).\n",
            actual.x, actual.y);

    if (actual.x != destination.x || actual.y != destination.y) {
        fprintf(stderr,
                "[TPReconnectTest] Position verification failed: expected (%d, %d), found (%d, %d).\n",
                destination.x, destination.y, actual.x, actual.y);
        return false;
    }

    return true;
}

static bool TPT_SaveBlockheads(id dynamicWorld) {
    if (!dynamicWorld) {
        fprintf(stderr, "[TPReconnectTest] Cannot save Blockheads: DynamicWorld is null.\n");
        return false;
    }

    SEL sel = sel_registerName("saveBlockheads");
    Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
    if (!method) {
        fprintf(stderr,
                "[TPReconnectTest] DynamicWorld.saveBlockheads is unavailable on %s.\n",
                class_getName(object_getClass(dynamicWorld)));
        return false;
    }

    const char *encoding = method_getTypeEncoding(method);
    if (method_getNumberOfArguments(method) != 2 ||
        !encoding || encoding[0] != 'v') {
        fprintf(stderr,
                "[TPReconnectTest] Unexpected saveBlockheads signature: %s.\n",
                encoding ? encoding : "unknown");
        return false;
    }

    ((TPT_VoidIMP)method_getImplementation(method))(dynamicWorld, sel);
    fprintf(stderr,
            "[TPReconnectTest] Called DynamicWorld.saveBlockheads on %p.\n",
            dynamicWorld);
    return true;
}

static bool TPT_SendNetUpdate(id dynamicWorld, id blockhead) {
    if (!dynamicWorld || !blockhead) return false;

    SEL sel = sel_registerName("sendNetDataIfNeededForObject:isCreation:");
    Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
    if (!method) {
        fprintf(stderr,
                "[TPReconnectTest] DynamicWorld.sendNetDataIfNeededForObject:isCreation: is unavailable.\n");
        return false;
    }

    char *returnType = method_copyReturnType(method);
    char *objectType = method_copyArgumentType(method, 2);
    char *creationType = method_copyArgumentType(method, 3);
    const char *encoding = method_getTypeEncoding(method);
    bool valid = method_getNumberOfArguments(method) == 4 &&
                 returnType && returnType[0] == 'v' &&
                 objectType && objectType[0] == '@' &&
                 creationType &&
                 (creationType[0] == 'C' || creationType[0] == 'c' ||
                  creationType[0] == 'B');

    fprintf(stderr,
            "[TPReconnectTest] Network-send method encoding=%s valid=%d.\n",
            encoding ? encoding : "unknown", valid ? 1 : 0);

    free(returnType);
    free(objectType);
    free(creationType);

    if (!valid) return false;

    typedef void (*TPT_SendNetDataIMP)(id, SEL, id, unsigned char);
    ((TPT_SendNetDataIMP)method_getImplementation(method))(
        dynamicWorld, sel, blockhead, 0
    );

    fprintf(stderr,
            "[TPReconnectTest] Requested normal network update for Blockhead %p.\n",
            blockhead);

    SEL clientUpdateSel = sel_registerName("updateNetDataForClient:");
    Method clientUpdateMethod = class_getInstanceMethod(
        object_getClass(blockhead), clientUpdateSel
    );
    const char *clientUpdateEncoding = clientUpdateMethod
        ? method_getTypeEncoding(clientUpdateMethod) : NULL;
    fprintf(stderr,
            "[TPReconnectTest] Blockhead.updateNetDataForClient: candidate encoding=%s.\n",
            clientUpdateEncoding ? clientUpdateEncoding : "unavailable");
    return true;
}

static bool TPT_ScheduleSelector(id server, const char *selectorName,
                                 IMP callback, id object, double delay);
static bool TPT_DisconnectForReconnect(id server, id clientID);

static bool TPT_GetServerControlState(id blockhead, bool *enabled) {
    if (!blockhead || !enabled) return false;

    SEL sel = sel_registerName("isClientBlockheadBeingControlledByServer");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method || method_getNumberOfArguments(method) != 2) return false;

    char *returnType = method_copyReturnType(method);
    bool valid = returnType &&
                 (returnType[0] == 'C' || returnType[0] == 'c' ||
                  returnType[0] == 'B');
    free(returnType);
    if (!valid) return false;

    *enabled = ((TPT_BoolGetterIMP)method_getImplementation(method))(
        blockhead, sel
    ) != 0;
    return true;
}

static bool TPT_SetServerControlled(id blockhead, bool enabled) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("setIsClientBlockheadBeingControlledByServer:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr,
                "[TPReconnectTest] Server-control setter unavailable on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    const char *encoding = method_getTypeEncoding(method);
    char *returnType = method_copyReturnType(method);
    char *valueType = method_copyArgumentType(method, 2);
    bool valid = method_getNumberOfArguments(method) == 3 &&
                 returnType && returnType[0] == 'v' &&
                 valueType &&
                 (valueType[0] == 'C' || valueType[0] == 'c' ||
                  valueType[0] == 'B');
    fprintf(stderr,
            "[TPReconnectTest] Server-control setter encoding=%s valid=%d value=%d.\n",
            encoding ? encoding : "unknown", valid ? 1 : 0, enabled ? 1 : 0);
    free(returnType);
    free(valueType);
    if (!valid) return false;

    ((TPT_BoolSetterIMP)method_getImplementation(method))(
        blockhead, sel, enabled ? 1 : 0
    );

    bool actual = false;
    if (TPT_GetServerControlState(blockhead, &actual)) {
        fprintf(stderr,
                "[TPReconnectTest] Server-control readback=%d expected=%d.\n",
                actual ? 1 : 0, enabled ? 1 : 0);
    } else {
        fprintf(stderr,
                "[TPReconnectTest] Server-control getter unavailable for readback.\n");
    }
    return true;
}

static void TPT_RestoreControlAfterDelay(id server, SEL selector, id blockhead) {
    (void)server;
    (void)selector;

    TPT_IntPair position = {0, 0};
    bool hasPosition = TPT_GetBlockheadPosition(blockhead, &position);
    bool serverControlled = false;
    bool hasControlState = TPT_GetServerControlState(blockhead, &serverControlled);
    fprintf(stderr,
            "[TPReconnectTest] Two-second check before restoring control: pos=%s(%d,%d) server-controlled=%s%d.\n",
            hasPosition ? "" : "unavailable ",
            position.x, position.y,
            hasControlState ? "" : "unavailable ",
            hasControlState ? (serverControlled ? 1 : 0) : -1);

    if (TPT_SetServerControlled(blockhead, false)) {
        fprintf(stderr,
                "[TPReconnectTest] Restored client control after temporary server authority.\n");
    }
}

static id TPT_FindBlockheadInCollection(id collection, id clientID,
                                       const char *playerName) {
    if (!collection) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(collection, countSel);
    IMP indexImp = objc_msg_lookup(collection, indexSel);
    if (!countImp || !indexImp) return nil;

    id wanted = playerName && *playerName ? TPT_String(playerName) : nil;
    SEL compareSel = sel_registerName("caseInsensitiveCompare:");
    id firstClientMatch = nil;
    id firstNameMatch = nil;
    unsigned long count = ((TPT_CountIMP)countImp)(collection, countSel);
    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPT_ObjectAtIndexIMP)indexImp)(collection, indexSel, i);
        if (!blockhead) continue;

        id blockheadClientID = TPT_ObjectIvar(blockhead, "clientID");
        bool clientMatch = clientID &&
            TPT_StringEquals(blockheadClientID, clientID);

        bool nameMatch = false;
        if (wanted) {
            id name = TPT_ObjectIvar(blockhead, "clientName");
            if (name) {
                IMP compareImp = objc_msg_lookup(name, compareSel);
                nameMatch = compareImp &&
                    ((TPT_CompareIMP)compareImp)(name, compareSel, wanted) == 0;
            }
        }

        bool active = TPT_IsActiveBlockhead(blockhead);
        if (clientMatch && active) return blockhead;
        if (nameMatch && active) return blockhead;

        if (clientMatch && !firstClientMatch) firstClientMatch = blockhead;
        if (nameMatch && !firstNameMatch) firstNameMatch = blockhead;
    }

    return firstClientMatch ? firstClientMatch : firstNameMatch;
}

static id TPT_FindBlockheadAfterDisconnect(id dynamicWorld, id clientID,
                                           const char *playerName) {
    if (!dynamicWorld) return nil;

    const char *selectors[] = {
        "allBlockheadsIncludingNet",
        "localAndDisconnectedClientBlockheads",
        NULL
    };

    for (unsigned i = 0; selectors[i]; i++) {
        SEL sel = sel_registerName(selectors[i]);
        Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
        if (!method) continue;

        id collection = ((TPT_ObjectGetterIMP)method_getImplementation(method))(
            dynamicWorld, sel
        );
        id found = TPT_FindBlockheadInCollection(collection, clientID, playerName);
        fprintf(stderr,
                "[TPReconnectTest] Post-disconnect search %s: collection=%p class=%s result=%p.\n",
                selectors[i], collection,
                collection ? class_getName(object_getClass(collection)) : "nil",
                found);
        if (found) return found;
    }

    id netBlockheads = TPT_ObjectIvar(dynamicWorld, "netBlockheads");
    id found = TPT_FindBlockheadInCollection(netBlockheads, clientID, playerName);
    fprintf(stderr,
            "[TPReconnectTest] Post-disconnect fallback netBlockheads=%p result=%p.\n",
            netBlockheads, found);
    return found;
}

static bool TPT_ScheduleSelector(id server, const char *selectorName,
                                 IMP callback, id object, double delay) {
    if (!server || !selectorName || !callback) return false;

    Class cls = object_getClass(server);
    SEL callbackSel = sel_registerName(selectorName);
    Method callbackMethod = class_getInstanceMethod(cls, callbackSel);
    if (!callbackMethod) {
        if (!class_addMethod(cls, callbackSel, callback, "v@:@")) {
            fprintf(stderr,
                    "[TPReconnectTest] Could not register callback %s.\n",
                    selectorName);
            return false;
        }
        callbackMethod = class_getInstanceMethod(cls, callbackSel);
    }

    SEL performSel = sel_registerName("performSelector:withObject:afterDelay:");
    Method performMethod = class_getInstanceMethod(cls, performSel);
    if (!callbackMethod || !performMethod) return false;

    char *returnType = method_copyReturnType(performMethod);
    char *selectorType = method_copyArgumentType(performMethod, 2);
    char *objectType = method_copyArgumentType(performMethod, 3);
    char *delayType = method_copyArgumentType(performMethod, 4);
    bool valid = method_getNumberOfArguments(performMethod) == 5 &&
                 returnType && returnType[0] == 'v' &&
                 selectorType && selectorType[0] == ':' &&
                 objectType && objectType[0] == '@' &&
                 delayType && delayType[0] == 'd';
    free(returnType);
    free(selectorType);
    free(objectType);
    free(delayType);
    if (!valid) {
        fprintf(stderr,
                "[TPReconnectTest] Invalid performSelector:withObject:afterDelay: signature.\n");
        return false;
    }

    typedef void (*TPT_PerformAfterDelayIMP)(id, SEL, SEL, id, double);
    ((TPT_PerformAfterDelayIMP)method_getImplementation(performMethod))(
        server, performSel, callbackSel, object, delay
    );
    return true;
}

static void TPT_ApplyTeleportAfterDisconnect(id server, SEL selector,
                                             id clientID) {
    (void)selector;
    id pool = TPT_CreatePool();

    if (TPT_IsConnected(server, clientID)) {
        fprintf(stderr,
                "[TPReconnectTest] Player reconnected before post-disconnect teleport; aborting.\n");
        TPT_DrainPool(pool);
        return;
    }

    id world = TPT_GetWorld(server);
    id dynamicWorld = TPT_GetDynamicWorld(world);
    id aliasObject = TPT_PlayerNameForID(server, clientID);
    const char *playerName = TPT_UTF8(aliasObject);

    SEL loadSel = sel_registerName("loadAnyBlockheadsForDisconnectedClients");
    Method loadMethod = dynamicWorld
        ? class_getInstanceMethod(object_getClass(dynamicWorld), loadSel)
        : NULL;
    if (loadMethod) {
        ((TPT_VoidIMP)method_getImplementation(loadMethod))(dynamicWorld, loadSel);
        fprintf(stderr,
                "[TPReconnectTest] Refreshed disconnected Blockheads before lookup.\n");
    }

    id blockhead = TPT_FindBlockheadAfterDisconnect(
        dynamicWorld, clientID, playerName
    );
    if (!blockhead) {
        fprintf(stderr,
                "[TPReconnectTest] Could not find %s's Blockhead after disconnect.\n",
                playerName && *playerName ? playerName : "player");
        TPT_SendMessage(server,
            "[TP Test] Disconnected, but could not find the Blockhead to teleport. Check server logs.");
        TPT_DrainPool(pool);
        return;
    }

    uint64_t spawnPosition = 0;
    if (!TPT_GetSpawnPosition(world, &spawnPosition)) {
        fprintf(stderr,
                "[TPReconnectTest] Could not read spawn position after disconnect.\n");
        TPT_DrainPool(pool);
        return;
    }

    TPT_IntPair before = {0, 0};
    TPT_GetBlockheadPosition(blockhead, &before);
    fprintf(stderr,
            "[TPReconnectTest] Post-disconnect target=%p active=%d before=(%d,%d).\n",
            blockhead, TPT_IsActiveBlockhead(blockhead) ? 1 : 0,
            before.x, before.y);

    if (!TPT_CallNativeTeleport(blockhead, spawnPosition)) {
        TPT_SendMessage(server,
            "[TP Test] Disconnected Blockhead rejected the native teleport. Check server logs.");
        TPT_DrainPool(pool);
        return;
    }

    bool saved = TPT_SaveBlockheads(dynamicWorld);
    TPT_IntPair after = {0, 0};
    TPT_GetBlockheadPosition(blockhead, &after);
    fprintf(stderr,
            "[TPReconnectTest] Post-disconnect teleport result=(%d,%d) save=%d.\n",
            after.x, after.y, saved ? 1 : 0);

    if (saved) {
        char message[220];
        snprintf(message, sizeof(message),
                 "[TP Test] Disconnected Blockhead for %s saved at spawn (%d, %d). Rejoin now.",
                 playerName && *playerName ? playerName : "Player",
                 after.x, after.y);
        TPT_SendMessage(server, message);
    } else {
        TPT_SendMessage(server,
            "[TP Test] Post-disconnect teleport ran, but DynamicWorld.saveBlockheads failed.");
    }
    TPT_DrainPool(pool);
}

static void TPT_DisconnectAfterDelay(id server, SEL selector, id clientID) {
    (void)selector;
    fprintf(stderr,
            "[TPReconnectTest] Five-second timer fired; disconnecting on the server thread.\n");

    if (!TPT_DisconnectForReconnect(server, clientID)) {
        TPT_SendMessage(server,
            "[TP Test] Delayed native disconnect failed; player remains connected.");
        fprintf(stderr,
                "[TPReconnectTest] Delayed native disconnect method unavailable.\n");
        return;
    }

    fprintf(stderr,
            "[TPReconnectTest] Disconnect requested. Teleport will run after disconnect cleanup.\n");
    if (!TPT_ScheduleSelector(
            server, "tpt_applyTeleportAfterDisconnect:",
            (IMP)TPT_ApplyTeleportAfterDisconnect, clientID, 0.5)) {
        fprintf(stderr,
                "[TPReconnectTest] Could not schedule post-disconnect teleport.\n");
        TPT_SendMessage(server,
            "[TP Test] Disconnected, but could not schedule the post-disconnect teleport.");
    }
}

static bool TPT_DisconnectForReconnect(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("delayedDisconnectPlayerDueToKickWithID:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    ((TPT_VoidObjectIMP)method_getImplementation(method))(server, sel, clientID);
    return true;
}

static bool TPT_QueueReconnect(id server, id clientID,
                               const char *playerName) {
    if (!server || !clientID) return false;

    char message[240];
    snprintf(message, sizeof(message),
             "[TP Test] Disconnecting %s in 5 seconds. Teleport will be applied after disconnect cleanup; rejoin after that.",
             playerName && *playerName ? playerName : "Player");
    TPT_SendMessage(server, message);

    if (!TPT_ScheduleSelector(
            server, "tpt_disconnectAfterReconnectDelay:",
            (IMP)TPT_DisconnectAfterDelay, clientID, 5.0)) {
        fprintf(stderr,
                "[TPReconnectTest] Could not schedule delayed disconnect on server run loop.\n");
        return false;
    }

    fprintf(stderr,
            "[TPReconnectTest] Scheduled disconnect in 5 seconds; teleport will happen afterwards.\n");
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
    const char *playerName = TPT_UTF8(aliasObject);

    /*
     * Reconnect deliberately does not require an active Blockhead here.
     * The disconnect callback searches disconnected-player collections
     * after the server has completed its cleanup.
     */
    if (reconnect) {
        fprintf(stderr,
                "[TPReconnectTest] Queueing reconnect test without active-Blockhead prelookup for %s.\n",
                playerName && *playerName ? playerName : "unknown player");
        if (!TPT_QueueReconnect(self, clientID, playerName)) {
            TPT_SendMessage(self,
                "[TP Test] Could not schedule the disconnect-first test.");
        }
        TPT_DrainPool(pool);
        return;
    }

    id blockhead = TPT_FindActiveBlockhead(dynamicWorld, clientID);

    /*
     * Client IDs and Blockhead client IDs may have different representations.
     * Fall back to the sender's resolved player name.
     */
    if (!blockhead && aliasObject) {
        const char *alias = TPT_UTF8(aliasObject);
        if (alias && *alias) {
            fprintf(stderr,
                    "[TPReconnectTest] Client-ID lookup missed; trying player name '%s'.\n",
                    alias);
            blockhead = TPT_FindBlockheadByName(dynamicWorld, alias);
        }
    }

    if (!blockhead) {
        fprintf(stderr,
                "[TPReconnectTest] Could not resolve sender Blockhead from client ID.\n");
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

    if (!playerName || !*playerName) {
        playerName = TPT_UTF8(TPT_ObjectIvar(blockhead, "clientName"));
    }

    if (noReconnect) {
        fprintf(stderr, "[TPReconnectTest] Running no-reconnect test for %s.\n",
                playerName && *playerName ? playerName : "unknown player");

        bool serverControl = TPT_SetServerControlled(blockhead, true);
        if (!TPT_CallNativeTeleport(blockhead, spawnPosition)) {
            if (serverControl) TPT_SetServerControlled(blockhead, false);
            TPT_SendMessage(self,
                "[TP Test] Native teleport rejected the destination; you were not moved.");
        } else {
            bool netUpdated = TPT_SendNetUpdate(dynamicWorld, blockhead);
            bool saved = TPT_SaveBlockheads(dynamicWorld);
            bool restoreScheduled = false;
            if (serverControl) {
                restoreScheduled = TPT_ScheduleSelector(
                    self, "tpt_restoreClientControl:",
                    (IMP)TPT_RestoreControlAfterDelay, blockhead, 2.0
                );
            }

            char message[240];
            snprintf(message, sizeof(message),
                     "[TP Test] Position set to %d, %d. Network: %s; save: %s; server-control: %s.",
                     (int32_t)(uint32_t)(spawnPosition & UINT64_C(0xffffffff)),
                     (int32_t)(uint32_t)(spawnPosition >> 32),
                     netUpdated ? "requested" : "unavailable",
                     saved ? "requested" : "FAILED",
                     !serverControl ? "unavailable" :
                         (restoreScheduled ? "enabled for 2s" : "enabled, restore not scheduled"));
            TPT_SendMessage(self, message);
        }
        TPT_DrainPool(pool);
        return;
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
