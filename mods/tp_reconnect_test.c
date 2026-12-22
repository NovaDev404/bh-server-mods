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
#include <limits.h>
#include <zlib.h>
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
typedef void (*TPT_SetObjectObjectIMP)(id, SEL, id, id);
typedef void (*TPT_ArrayAddObjectIMP)(id, SEL, id);
typedef id (*TPT_ArrayAtIndexIMP)(id, SEL, unsigned long);
typedef const void *(*TPT_DataBytesIMP)(id, SEL);
typedef void *(*TPT_DataMutableBytesIMP)(id, SEL);
typedef unsigned long (*TPT_DataLengthIMP)(id, SEL);
typedef id (*TPT_DataFactoryIMP)(id, SEL, const void *, unsigned long);
typedef id (*TPT_NumberIntFactoryIMP)(id, SEL, int);
typedef id (*TPT_NumberDoubleFactoryIMP)(id, SEL, double);
typedef unsigned long long (*TPT_UInt64ValueIMP)(id, SEL);
typedef long long (*TPT_Int64ValueIMP)(id, SEL);
typedef int (*TPT_IntValueIMP)(id, SEL);
typedef id (*TPT_ParsePropertyListIMP)(id, SEL, id, unsigned long,
                                       unsigned long *, id *);
typedef id (*TPT_SerializePropertyListIMP)(id, SEL, id, unsigned long,
                                           unsigned long, id *);
typedef int (*TPT_MDBEnvGetPathIMP)(void *, const char **);
typedef int (*TPT_MDBTxnBeginIMP)(void *, void *, unsigned int, void **);
typedef int (*TPT_MDBTxnCommitIMP)(void *);
typedef void (*TPT_MDBTxnAbortIMP)(void *);
typedef int (*TPT_MDBGetIMP)(void *, unsigned int, void *, void *);
typedef int (*TPT_MDBPutIMP)(void *, unsigned int, void *, void *, unsigned int);
typedef const char *(*TPT_MDBStrerrorIMP)(int);

typedef struct {
    size_t size;
    void *data;
} TPT_MDBVal;

#define TPT_RECONNECT_REQUEST_MAGIC UINT32_C(0x54505452)

typedef struct {
    uint32_t magic;
    uint32_t attempts;
    uint64_t blockheadID;
    int32_t x;
    int32_t y;
    char playerUUID[65];
    char playerName[128];
} TPT_ReconnectRequest;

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

static void *TPT_ReadPointerIvar(id object, const char *name) {
    if (!object || !name) return NULL;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return NULL;
    void *value = NULL;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static bool TPT_ReadUInt32Ivar(id object, const char *name, uint32_t *value) {
    if (!object || !name || !value) return false;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;
    const char *encoding = ivar_getTypeEncoding(ivar);
    if (encoding && encoding[0] != 'I' && encoding[0] != 'i' &&
        encoding[0] != 'L' && encoding[0] != 'l') {
        fprintf(stderr, "[TPReconnectTest] Ivar %s has unexpected encoding %s.\n",
                name, encoding);
        return false;
    }
    memcpy(value, (char *)object + ivar_getOffset(ivar), sizeof(*value));
    return true;
}

static bool TPT_ReadUInt64Ivar(id object, const char *name, uint64_t *value) {
    if (!object || !name || !value) return false;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;
    const char *encoding = ivar_getTypeEncoding(ivar);
    const char *storage = (char *)object + ivar_getOffset(ivar);

    if (encoding && (encoding[0] == 'I' || encoding[0] == 'i')) {
        uint32_t narrowValue = 0;
        memcpy(&narrowValue, storage, sizeof(narrowValue));
        *value = (uint64_t)narrowValue;
        return true;
    }

    if (encoding && (encoding[0] == 'Q' || encoding[0] == 'q' ||
                     encoding[0] == 'L' || encoding[0] == 'l')) {
        memcpy(value, storage, sizeof(*value));
        return true;
    }

    fprintf(stderr, "[TPReconnectTest] Ivar %s has unsupported ID encoding %s.\n",
            name, encoding ? encoding : "unavailable");
    return false;
}

static id TPT_CreateFoundationData(const void *bytes, size_t length,
                                   bool mutableData) {
    if (!bytes || !length || length > ULONG_MAX) return nil;
    Class cls = objc_getClass(mutableData ? "NSMutableData" : "NSData");
    if (!cls) return nil;
    SEL sel = sel_registerName("dataWithBytes:length:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TPT_DataFactoryIMP)imp)(
        (id)cls, sel, bytes, (unsigned long)length
    ) : nil;
}

static bool TPT_GetFoundationDataBytes(id data, const void **bytes,
                                       size_t *length) {
    if (!data || !bytes || !length) return false;
    SEL bytesSel = sel_registerName("bytes");
    SEL lengthSel = sel_registerName("length");
    IMP bytesImp = objc_msg_lookup(data, bytesSel);
    IMP lengthImp = objc_msg_lookup(data, lengthSel);
    if (!bytesImp || !lengthImp) return false;
    *bytes = ((TPT_DataBytesIMP)bytesImp)(data, bytesSel);
    *length = (size_t)((TPT_DataLengthIMP)lengthImp)(data, lengthSel);
    return *bytes != NULL && *length > 0;
}

static bool TPT_Gunzip(const unsigned char *input, size_t inputLength,
                       unsigned char **output, size_t *outputLength) {
    if (!input || !inputLength || !output || !outputLength ||
        inputLength > UINT_MAX || inputLength > 128U * 1024U * 1024U)
        return false;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = inflateInit2(&stream, MAX_WBITS + 16);
    if (status != Z_OK) {
        fprintf(stderr, "[TPReconnectTest] inflateInit2 failed: %d.\n", status);
        return false;
    }

    size_t capacity = inputLength * 2 + 65536;
    if (capacity < 65536) capacity = 65536;
    if (capacity > 256U * 1024U * 1024U)
        capacity = 256U * 1024U * 1024U;
    unsigned char *buffer = malloc(capacity);
    if (!buffer) {
        inflateEnd(&stream);
        return false;
    }

    stream.next_in = (Bytef *)input;
    stream.avail_in = (uInt)inputLength;

    while (true) {
        size_t produced = (size_t)stream.total_out;
        if (produced >= capacity) {
            if (capacity >= 256U * 1024U * 1024U) {
                status = Z_MEM_ERROR;
                break;
            }
            size_t nextCapacity = capacity * 2;
            if (nextCapacity > 256U * 1024U * 1024U)
                nextCapacity = 256U * 1024U * 1024U;
            unsigned char *next = realloc(buffer, nextCapacity);
            if (!next) {
                status = Z_MEM_ERROR;
                break;
            }
            buffer = next;
            capacity = nextCapacity;
        }
        stream.next_out = buffer + produced;
        stream.avail_out = (uInt)(capacity - produced);
        status = inflate(&stream, Z_NO_FLUSH);
        if (status == Z_STREAM_END) break;
        if (status != Z_OK) break;
        if (stream.avail_in == 0 && stream.avail_out != 0) {
            status = Z_DATA_ERROR;
            break;
        }
    }

    size_t produced = (size_t)stream.total_out;
    inflateEnd(&stream);
    if (status != Z_STREAM_END || produced == 0) {
        fprintf(stderr,
                "[TPReconnectTest] Gzip decompression failed: status=%d input=%zu output=%zu.\n",
                status, inputLength, produced);
        free(buffer);
        return false;
    }

    *output = buffer;
    *outputLength = produced;
    return true;
}

static bool TPT_Gzip(const unsigned char *input, size_t inputLength,
                     unsigned char **output, size_t *outputLength) {
    if (!input || !inputLength || !output || !outputLength ||
        inputLength > UINT_MAX || inputLength > 128U * 1024U * 1024U)
        return false;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                              MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY);
    if (status != Z_OK) {
        fprintf(stderr, "[TPReconnectTest] deflateInit2 failed: %d.\n", status);
        return false;
    }

    size_t capacity = inputLength + inputLength / 8 + 65536;
    if (capacity < 65536) capacity = 65536;
    unsigned char *buffer = malloc(capacity);
    if (!buffer) {
        deflateEnd(&stream);
        return false;
    }

    stream.next_in = (Bytef *)input;
    stream.avail_in = (uInt)inputLength;

    while (true) {
        size_t produced = (size_t)stream.total_out;
        if (produced >= capacity) {
            if (capacity >= 256U * 1024U * 1024U) {
                status = Z_MEM_ERROR;
                break;
            }
            size_t nextCapacity = capacity * 2;
            if (nextCapacity > 256U * 1024U * 1024U)
                nextCapacity = 256U * 1024U * 1024U;
            unsigned char *next = realloc(buffer, nextCapacity);
            if (!next) {
                status = Z_MEM_ERROR;
                break;
            }
            buffer = next;
            capacity = nextCapacity;
        }
        stream.next_out = buffer + produced;
        stream.avail_out = (uInt)(capacity - produced);
        status = deflate(&stream, Z_FINISH);
        if (status == Z_STREAM_END) break;
        if (status != Z_OK) break;
    }

    size_t produced = (size_t)stream.total_out;
    deflateEnd(&stream);
    if (status != Z_STREAM_END || produced == 0) {
        fprintf(stderr,
                "[TPReconnectTest] Gzip compression failed: status=%d input=%zu output=%zu.\n",
                status, inputLength, produced);
        free(buffer);
        return false;
    }

    *output = buffer;
    *outputLength = produced;
    return true;
}

static id TPT_ParsePropertyList(const unsigned char *bytes, size_t length,
                                unsigned long *format) {
    if (!bytes || !length || length > ULONG_MAX) return nil;
    Class cls = objc_getClass("NSPropertyListSerialization");
    if (!cls) return nil;

    SEL sel = sel_registerName("propertyListWithData:options:format:error:");
    Method method = class_getClassMethod(cls, sel);
    if (!method || method_getNumberOfArguments(method) != 6) {
        fprintf(stderr, "[TPReconnectTest] Plist parser unavailable.\n");
        return nil;
    }

    id data = TPT_CreateFoundationData(bytes, length, false);
    if (!data) return nil;

    unsigned long parsedFormat = 0;
    id error = nil;
    id result = ((TPT_ParsePropertyListIMP)method_getImplementation(method))(
        (id)cls, sel, data, 2, &parsedFormat, &error
    );
    if (!result) {
        const char *description = TPT_UTF8(error);
        fprintf(stderr, "[TPReconnectTest] Plist parse failed: %s.\n",
                description ? description : "unknown Foundation error");
        return nil;
    }
    if (format) *format = parsedFormat;
    return result;
}

static id TPT_SerializePropertyList(id propertyList, unsigned long format) {
    if (!propertyList) return nil;
    Class cls = objc_getClass("NSPropertyListSerialization");
    if (!cls) return nil;

    SEL sel = sel_registerName("dataWithPropertyList:format:options:error:");
    Method method = class_getClassMethod(cls, sel);
    if (!method || method_getNumberOfArguments(method) != 6) {
        fprintf(stderr, "[TPReconnectTest] Plist writer unavailable.\n");
        return nil;
    }

    id error = nil;
    id result = ((TPT_SerializePropertyListIMP)method_getImplementation(method))(
        (id)cls, sel, propertyList, format, 0, &error
    );
    if (!result) {
        const char *description = TPT_UTF8(error);
        fprintf(stderr, "[TPReconnectTest] Plist serialisation failed: %s.\n",
                description ? description : "unknown Foundation error");
    }
    return result;
}

static id TPT_DictionaryValue(id dictionary, id key) {
    if (!dictionary || !key) return nil;
    SEL sel = sel_registerName("objectForKey:");
    Method method = class_getInstanceMethod(object_getClass(dictionary), sel);
    return method ? ((TPT_ObjectArgIMP)method_getImplementation(method))(
        dictionary, sel, key
    ) : nil;
}

static bool TPT_NumberToUInt64(id number, uint64_t *value) {
    if (!number || !value) return false;

    SEL sel = sel_registerName("unsignedLongLongValue");
    Method method = class_getInstanceMethod(object_getClass(number), sel);
    if (method) {
        *value = (uint64_t)((TPT_UInt64ValueIMP)
            method_getImplementation(method))(number, sel);
        return true;
    }

    sel = sel_registerName("longLongValue");
    method = class_getInstanceMethod(object_getClass(number), sel);
    if (!method) return false;

    long long signedValue = ((TPT_Int64ValueIMP)
        method_getImplementation(method))(number, sel);
    if (signedValue < 0) return false;
    *value = (uint64_t)signedValue;
    return true;
}

static id TPT_UnwrapSerializedObject(id object) {
    if (!object) return nil;
    id uniqueKey = TPT_String("uniqueID");
    if (TPT_DictionaryValue(object, uniqueKey)) return object;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    Method countMethod = class_getInstanceMethod(object_getClass(object), countSel);
    Method indexMethod = class_getInstanceMethod(object_getClass(object), indexSel);
    if (!countMethod || !indexMethod) return nil;

    unsigned long count = ((TPT_CountIMP)
        method_getImplementation(countMethod))(object, countSel);
    if (count != 1) return nil;

    id inner = ((TPT_ArrayAtIndexIMP)
        method_getImplementation(indexMethod))(object, indexSel, 0);
    return inner && TPT_DictionaryValue(inner, uniqueKey) ? inner : nil;
}

static id TPT_FindSerializedBlockhead(id propertyList, uint64_t wantedID) {
    id dynamicObjects = TPT_DictionaryValue(
        propertyList, TPT_String("dynamicObjects")
    );
    if (!dynamicObjects) {
        fprintf(stderr, "[TPReconnectTest] Plist has no dynamicObjects key.\n");
        return nil;
    }

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    Method countMethod = class_getInstanceMethod(object_getClass(dynamicObjects),
                                                  countSel);
    Method indexMethod = class_getInstanceMethod(object_getClass(dynamicObjects),
                                                  indexSel);
    if (!countMethod || !indexMethod) {
        fprintf(stderr, "[TPReconnectTest] dynamicObjects is not an array.\n");
        return nil;
    }

    unsigned long count = ((TPT_CountIMP)
        method_getImplementation(countMethod))(dynamicObjects, countSel);
    if (count > 100000) {
        fprintf(stderr, "[TPReconnectTest] Refusing dynamicObjects count %lu.\n",
                count);
        return nil;
    }

    id uniqueKey = TPT_String("uniqueID");
    for (unsigned long i = 0; i < count; i++) {
        id object = ((TPT_ArrayAtIndexIMP)
            method_getImplementation(indexMethod))(dynamicObjects, indexSel, i);
        id candidate = TPT_UnwrapSerializedObject(object);
        if (!candidate) continue;

        uint64_t uniqueID = 0;
        id number = TPT_DictionaryValue(candidate, uniqueKey);
        if (TPT_NumberToUInt64(number, &uniqueID) && uniqueID == wantedID)
            return candidate;
    }

    fprintf(stderr,
            "[TPReconnectTest] Blockhead uniqueID %llu not found in %lu dynamic objects.\n",
            (unsigned long long)wantedID, count);
    return nil;
}

static bool TPT_ReadNumberInt(id dictionary, const char *keyName, int *value) {
    if (!dictionary || !keyName || !value) return false;
    id number = TPT_DictionaryValue(dictionary, TPT_String(keyName));
    if (!number) return false;

    SEL sel = sel_registerName("intValue");
    Method method = class_getInstanceMethod(object_getClass(number), sel);
    if (!method) return false;

    *value = ((TPT_IntValueIMP)method_getImplementation(method))(number, sel);
    return true;
}

static bool TPT_UpdateSerializedBlockhead(id propertyList, uint64_t blockheadID,
                                          int32_t x, int32_t y) {
    id blockhead = TPT_FindSerializedBlockhead(propertyList, blockheadID);
    if (!blockhead) return false;

    SEL setSel = sel_registerName("setObject:forKey:");
    Method setMethod = class_getInstanceMethod(object_getClass(blockhead), setSel);
    if (!setMethod) {
        fprintf(stderr, "[TPReconnectTest] Parsed Blockhead dictionary is immutable.\n");
        return false;
    }

    Class numberClass = objc_getClass("NSNumber");
    if (!numberClass) return false;
    SEL intSel = sel_registerName("numberWithInt:");
    SEL doubleSel = sel_registerName("numberWithDouble:");
    IMP intImp = objc_msg_lookup((id)numberClass, intSel);
    IMP doubleImp = objc_msg_lookup((id)numberClass, doubleSel);
    if (!intImp || !doubleImp) return false;

    id numberX = ((TPT_NumberIntFactoryIMP)intImp)((id)numberClass, intSel, x);
    id numberY = ((TPT_NumberIntFactoryIMP)intImp)((id)numberClass, intSel, y);
    if (!numberX || !numberY) return false;

    int beforeX = 0, beforeY = 0;
    TPT_ReadNumberInt(blockhead, "pos_x", &beforeX);
    TPT_ReadNumberInt(blockhead, "pos_y", &beforeY);

    id posXKey = TPT_String("pos_x");
    id posYKey = TPT_String("pos_y");
    id floatPosKey = TPT_String("floatPos");
    if (!posXKey || !posYKey || !floatPosKey) return false;

    ((TPT_SetObjectObjectIMP)method_getImplementation(setMethod))(
        blockhead, setSel, numberX, posXKey
    );
    ((TPT_SetObjectObjectIMP)method_getImplementation(setMethod))(
        blockhead, setSel, numberY, posYKey
    );

    if (TPT_DictionaryValue(blockhead, floatPosKey)) {
        Class arrayClass = objc_getClass("NSMutableArray");
        if (!arrayClass) return false;
        SEL arraySel = sel_registerName("array");
        IMP arrayImp = objc_msg_lookup((id)arrayClass, arraySel);
        if (!arrayImp) return false;

        id floatArray = ((TPT_ObjectGetterIMP)arrayImp)((id)arrayClass, arraySel);
        if (!floatArray) return false;
        SEL addSel = sel_registerName("addObject:");
        Method addMethod = class_getInstanceMethod(object_getClass(floatArray), addSel);
        if (!addMethod) return false;

        id floatX = ((TPT_NumberDoubleFactoryIMP)doubleImp)(
            (id)numberClass, doubleSel, (double)x
        );
        id floatY = ((TPT_NumberDoubleFactoryIMP)doubleImp)(
            (id)numberClass, doubleSel, (double)y
        );
        if (!floatX || !floatY) return false;

        ((TPT_ArrayAddObjectIMP)method_getImplementation(addMethod))(
            floatArray, addSel, floatX
        );
        ((TPT_ArrayAddObjectIMP)method_getImplementation(addMethod))(
            floatArray, addSel, floatY
        );
        ((TPT_SetObjectObjectIMP)method_getImplementation(setMethod))(
            blockhead, setSel, floatArray, floatPosKey
        );
    }

    int actualX = 0, actualY = 0;
    bool valid = TPT_ReadNumberInt(blockhead, "pos_x", &actualX) &&
                 TPT_ReadNumberInt(blockhead, "pos_y", &actualY) &&
                 actualX == x && actualY == y;
    fprintf(stderr,
            "[TPReconnectTest] Record coordinates: (%d,%d) -> (%d,%d), verified=%d.\n",
            beforeX, beforeY, actualX, actualY, valid ? 1 : 0);
    return valid;
}

static bool TPT_NormalisePlayerUUID(const char *input, char *output,
                                    size_t outputSize) {
    if (!input || !output || outputSize < 33) return false;
    size_t length = 0;
    for (const char *p = input; *p; p++) {
        if (*p == '-') continue;
        if (!isxdigit((unsigned char)*p) || length >= outputSize - 1)
            return false;
        output[length++] = (char)tolower((unsigned char)*p);
    }
    output[length] = '\0';
    return length == 32;
}

static int TPT_UpdateBlockheadRecordInLMDB(id world,
                                           const TPT_ReconnectRequest *request) {
    id database = TPT_ObjectIvar(world, "mainDatabase");
    if (!database) {
        fprintf(stderr, "[TPReconnectTest] World.mainDatabase unavailable.\n");
        return 0;
    }

    id nameObject = TPT_ObjectIvar(database, "name");
    const char *databaseName = TPT_UTF8(nameObject);
    if (!databaseName || strcmp(databaseName, "main") != 0) {
        fprintf(stderr,
                "[TPReconnectTest] Refusing DB name '%s'; expected main.\n",
                databaseName ? databaseName : "unavailable");
        return 0;
    }

    id environmentObject = TPT_ObjectIvar(database, "databaseEnvironment");
    if (!environmentObject)
        environmentObject = TPT_ObjectIvar(world, "databaseEnvironment");
    if (!environmentObject) {
        fprintf(stderr, "[TPReconnectTest] DatabaseEnvironment unavailable.\n");
        return 0;
    }

    void *environment = TPT_ReadPointerIvar(environmentObject, "env");
    uint32_t dbi = 0;
    if (!environment || !TPT_ReadUInt32Ivar(database, "dbi", &dbi)) {
        fprintf(stderr, "[TPReconnectTest] Could not read LMDB env or DBI.\n");
        return 0;
    }

    TPT_MDBEnvGetPathIMP envGetPath =
        (TPT_MDBEnvGetPathIMP)dlsym(RTLD_DEFAULT, "mdb_env_get_path");
    TPT_MDBTxnBeginIMP txnBegin =
        (TPT_MDBTxnBeginIMP)dlsym(RTLD_DEFAULT, "mdb_txn_begin");
    TPT_MDBTxnCommitIMP txnCommit =
        (TPT_MDBTxnCommitIMP)dlsym(RTLD_DEFAULT, "mdb_txn_commit");
    TPT_MDBTxnAbortIMP txnAbort =
        (TPT_MDBTxnAbortIMP)dlsym(RTLD_DEFAULT, "mdb_txn_abort");
    TPT_MDBGetIMP dbGet =
        (TPT_MDBGetIMP)dlsym(RTLD_DEFAULT, "mdb_get");
    TPT_MDBPutIMP dbPut =
        (TPT_MDBPutIMP)dlsym(RTLD_DEFAULT, "mdb_put");
    TPT_MDBStrerrorIMP dbStrerror =
        (TPT_MDBStrerrorIMP)dlsym(RTLD_DEFAULT, "mdb_strerror");
    if (!envGetPath || !txnBegin || !txnCommit || !txnAbort ||
        !dbGet || !dbPut || !dbStrerror) {
        fprintf(stderr, "[TPReconnectTest] LMDB API exports unavailable.\n");
        return 0;
    }

    const char *databasePath = NULL;
    int pathResult = envGetPath(environment, &databasePath);
    fprintf(stderr,
            "[TPReconnectTest] Main DB name=%s dbi=%u env=%p path=%s.\n",
            databaseName, dbi, environment,
            pathResult == 0 && databasePath ? databasePath : "unavailable");
    if (pathResult != 0 || !databasePath ||
        !strstr(databasePath, "world_db")) {
        fprintf(stderr,
                "[TPReconnectTest] Refusing non-world_db LMDB environment.\n");
        return 0;
    }

    if (TPT_ReadPointerIvar(environmentObject, "bulkTransaction")) {
        fprintf(stderr,
                "[TPReconnectTest] World DB bulk transaction is active; retrying.\n");
        return 2;
    }

    char uuid[65];
    if (!TPT_NormalisePlayerUUID(request->playerUUID, uuid, sizeof(uuid))) {
        fprintf(stderr, "[TPReconnectTest] Invalid player UUID in request.\n");
        return 0;
    }

    char keyBuffer[96];
    int keyLength = snprintf(keyBuffer, sizeof(keyBuffer), "%s_blockheads", uuid);
    if (keyLength <= 0 || (size_t)keyLength >= sizeof(keyBuffer)) return 0;

    void *transaction = NULL;
    int status = txnBegin(environment, NULL, 0, &transaction);
    if (status != 0 || !transaction) {
        fprintf(stderr, "[TPReconnectTest] mdb_txn_begin failed: %d (%s).\n",
                status, dbStrerror(status));
        return 0;
    }

    TPT_MDBVal key = {(size_t)keyLength, keyBuffer};
    TPT_MDBVal value = {0, NULL};
    status = dbGet(transaction, dbi, &key, &value);
    if (status != 0 || !value.data || value.size == 0) {
        fprintf(stderr, "[TPReconnectTest] mdb_get failed: %d (%s).\n",
                status, dbStrerror(status));
        txnAbort(transaction);
        return 0;
    }
    if (value.size > 128U * 1024U * 1024U) {
        fprintf(stderr, "[TPReconnectTest] Blockhead record too large: %zu bytes.\n",
                value.size);
        txnAbort(transaction);
        return 0;
    }

    const unsigned char *raw = (const unsigned char *)value.data;
    size_t rawLength = value.size;
    bool wasGzip = rawLength >= 2 && raw[0] == 0x1f && raw[1] == 0x8b;
    unsigned char *plistBytes = NULL;
    size_t plistLength = 0;

    if (wasGzip) {
        if (!TPT_Gunzip(raw, rawLength, &plistBytes, &plistLength)) {
            txnAbort(transaction);
            return 0;
        }
    } else {
        plistBytes = malloc(rawLength);
        if (!plistBytes) {
            txnAbort(transaction);
            return 0;
        }
        memcpy(plistBytes, raw, rawLength);
        plistLength = rawLength;
    }

    bool binaryPlist = plistLength >= 8 &&
                       memcmp(plistBytes, "bplist00", 8) == 0;
    size_t offset = 0;
    while (offset < plistLength &&
           (plistBytes[offset] == ' ' || plistBytes[offset] == '\n' ||
            plistBytes[offset] == '\r' || plistBytes[offset] == '\t'))
        offset++;
    bool xmlPlist = plistLength - offset >= 5 &&
                    memcmp(plistBytes + offset, "<?xml", 5) == 0;
    if (!binaryPlist && !xmlPlist) {
        fprintf(stderr,
                "[TPReconnectTest] Unsupported plist header: %02x %02x %02x %02x.\n",
                plistLength > 0 ? plistBytes[0] : 0,
                plistLength > 1 ? plistBytes[1] : 0,
                plistLength > 2 ? plistBytes[2] : 0,
                plistLength > 3 ? plistBytes[3] : 0);
        free(plistBytes);
        txnAbort(transaction);
        return 0;
    }

    unsigned long format = 0;
    id propertyList = TPT_ParsePropertyList(plistBytes, plistLength, &format);
    free(plistBytes);
    if (!propertyList) {
        txnAbort(transaction);
        return 0;
    }

    unsigned long expectedFormat = binaryPlist ? 200UL : 100UL;
    if (format != expectedFormat) {
        fprintf(stderr, "[TPReconnectTest] Unexpected plist format %lu.\n", format);
        txnAbort(transaction);
        return 0;
    }

    if (!TPT_UpdateSerializedBlockhead(propertyList, request->blockheadID,
                                       request->x, request->y)) {
        txnAbort(transaction);
        return 0;
    }

    id serialisedData = TPT_SerializePropertyList(propertyList, format);
    const void *serialisedBytes = NULL;
    size_t serialisedLength = 0;
    if (!TPT_GetFoundationDataBytes(serialisedData, &serialisedBytes,
                                    &serialisedLength)) {
        fprintf(stderr, "[TPReconnectTest] Could not obtain serialised plist bytes.\n");
        txnAbort(transaction);
        return 0;
    }

    unsigned char *storedBytes = NULL;
    size_t storedLength = 0;
    if (wasGzip) {
        if (!TPT_Gzip(serialisedBytes, serialisedLength,
                      &storedBytes, &storedLength)) {
            txnAbort(transaction);
            return 0;
        }
    } else {
        storedBytes = malloc(serialisedLength);
        if (!storedBytes) {
            txnAbort(transaction);
            return 0;
        }
        memcpy(storedBytes, serialisedBytes, serialisedLength);
        storedLength = serialisedLength;
    }

    TPT_MDBVal newValue = {storedLength, storedBytes};
    status = dbPut(transaction, dbi, &key, &newValue, 0);
    free(storedBytes);
    if (status != 0) {
        fprintf(stderr, "[TPReconnectTest] mdb_put failed: %d (%s).\n",
                status, dbStrerror(status));
        txnAbort(transaction);
        return 0;
    }

    status = txnCommit(transaction);
    if (status != 0) {
        fprintf(stderr, "[TPReconnectTest] mdb_txn_commit failed: %d (%s).\n",
                status, dbStrerror(status));
        return 0;
    }

    fprintf(stderr,
            "[TPReconnectTest] LMDB committed %s: Blockhead %llu -> (%d,%d), %zu bytes.\n",
            keyBuffer, (unsigned long long)request->blockheadID,
            request->x, request->y, storedLength);
    return 1;
}

static id TPT_CreateReconnectRequest(const char *playerUUID,
                                     const char *playerName,
                                     uint64_t blockheadID,
                                     int32_t x, int32_t y) {
    if (!playerUUID || !*playerUUID || !blockheadID) return nil;

    TPT_ReconnectRequest request;
    memset(&request, 0, sizeof(request));
    request.magic = TPT_RECONNECT_REQUEST_MAGIC;
    request.blockheadID = blockheadID;
    request.x = x;
    request.y = y;
    snprintf(request.playerUUID, sizeof(request.playerUUID), "%s", playerUUID);
    snprintf(request.playerName, sizeof(request.playerName), "%s",
             playerName && *playerName ? playerName : "Player");

    id data = TPT_CreateFoundationData(&request, sizeof(request), true);
    if (!data) return nil;

    SEL retainSel = sel_registerName("retain");
    IMP retainImp = objc_msg_lookup(data, retainSel);
    if (!retainImp) return nil;
    ((TPT_ObjectGetterIMP)retainImp)(data, retainSel);
    return data;
}

static TPT_ReconnectRequest *TPT_GetReconnectRequest(id object) {
    if (!object) return NULL;

    SEL bytesSel = sel_registerName("mutableBytes");
    SEL lengthSel = sel_registerName("length");
    IMP bytesImp = objc_msg_lookup(object, bytesSel);
    IMP lengthImp = objc_msg_lookup(object, lengthSel);
    if (!bytesImp || !lengthImp) return NULL;

    unsigned long length = ((TPT_DataLengthIMP)lengthImp)(object, lengthSel);
    if (length != sizeof(TPT_ReconnectRequest)) return NULL;

    TPT_ReconnectRequest *request = ((TPT_DataMutableBytesIMP)
        bytesImp)(object, bytesSel);
    if (!request || request->magic != TPT_RECONNECT_REQUEST_MAGIC)
        return NULL;
    return request;
}

static void TPT_ReleaseReconnectRequest(id object) {
    if (!object) return;
    SEL sel = sel_registerName("release");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TPT_ObjectGetterIMP)imp)(object, sel);
}

/* -1 means the connection state cannot be checked; 0 disconnected; 1 connected. */
static int TPT_GetConnectionState(id server, id clientID) {
    if (!server || !clientID) return -1;

    SEL listSel = sel_registerName("connectedClientIDs");
    Method listMethod = class_getInstanceMethod(object_getClass(server), listSel);
    if (!listMethod || method_getNumberOfArguments(listMethod) != 2)
        return -1;

    char *returnType = method_copyReturnType(listMethod);
    bool listValid = returnType && returnType[0] == '@';
    free(returnType);
    if (!listValid) return -1;

    id connectedIDs = ((TPT_ObjectGetterIMP)
        method_getImplementation(listMethod))(server, listSel);
    if (!connectedIDs) return -1;

    SEL containsSel = sel_registerName("containsObject:");
    Method containsMethod = class_getInstanceMethod(object_getClass(connectedIDs),
                                                     containsSel);
    if (!containsMethod || method_getNumberOfArguments(containsMethod) != 3)
        return -1;

    char *containsReturn = method_copyReturnType(containsMethod);
    bool containsValid = containsReturn &&
        (containsReturn[0] == 'C' || containsReturn[0] == 'c' ||
         containsReturn[0] == 'B');
    free(containsReturn);
    if (!containsValid) return -1;

    return ((TPT_BoolArgIMP)method_getImplementation(containsMethod))(
        connectedIDs, containsSel, clientID
    ) ? 1 : 0;
}

static void TPT_CommitTeleportAfterDisconnect(id server, SEL selector,
                                              id requestObject);

static void TPT_WaitForDisconnect(id server, SEL selector, id requestObject) {
    (void)selector;
    id pool = TPT_CreatePool();
    TPT_ReconnectRequest *request = TPT_GetReconnectRequest(requestObject);
    if (!request) {
        fprintf(stderr, "[TPReconnectTest] Invalid pending reconnect request.\n");
        TPT_ReleaseReconnectRequest(requestObject);
        TPT_DrainPool(pool);
        return;
    }

    id clientID = TPT_String(request->playerUUID);
    int connectionState = TPT_GetConnectionState(server, clientID);
    if (connectionState < 0) {
        fprintf(stderr,
                "[TPReconnectTest] Cannot verify connection state; refusing to write LMDB while disconnect status is unknown.\n");
        TPT_ReleaseReconnectRequest(requestObject);
        TPT_DrainPool(pool);
        return;
    }
    if (connectionState == 1) {
        request->attempts++;
        if (request->attempts >= 150) {
            fprintf(stderr,
                    "[TPReconnectTest] %s still connected after 15 seconds; aborting.\n",
                    request->playerName);
            TPT_ReleaseReconnectRequest(requestObject);
            TPT_DrainPool(pool);
            return;
        }
        if (!TPT_ScheduleSelector(server, "tpt_waitForReconnectDisconnect:",
                                  (IMP)TPT_WaitForDisconnect,
                                  requestObject, 0.1)) {
            fprintf(stderr, "[TPReconnectTest] Disconnect poll reschedule failed.\n");
            TPT_ReleaseReconnectRequest(requestObject);
        }
        TPT_DrainPool(pool);
        return;
    }

    fprintf(stderr,
            "[TPReconnectTest] Confirmed %s disconnected; waiting 250ms for server cleanup.\n",
            request->playerName);
    if (!TPT_ScheduleSelector(server, "tpt_commitReconnectTeleport:",
                              (IMP)TPT_CommitTeleportAfterDisconnect,
                              requestObject, 0.25)) {
        fprintf(stderr, "[TPReconnectTest] Could not schedule LMDB write.\n");
        TPT_ReleaseReconnectRequest(requestObject);
    }
    TPT_DrainPool(pool);
}

static void TPT_CommitTeleportAfterDisconnect(id server, SEL selector,
                                              id requestObject) {
    (void)selector;
    id pool = TPT_CreatePool();
    TPT_ReconnectRequest *request = TPT_GetReconnectRequest(requestObject);
    if (!request) {
        fprintf(stderr, "[TPReconnectTest] Invalid pending request in LMDB callback.\n");
        TPT_ReleaseReconnectRequest(requestObject);
        TPT_DrainPool(pool);
        return;
    }

    id clientID = TPT_String(request->playerUUID);
    int connectionState = TPT_GetConnectionState(server, clientID);
    if (connectionState != 0) {
        fprintf(stderr,
                "[TPReconnectTest] Connection state is %s before LMDB write; refusing to race a live/unknown session.\n",
                connectionState > 0 ? "connected" : "unknown");
        TPT_ReleaseReconnectRequest(requestObject);
        TPT_DrainPool(pool);
        return;
    }

    int result = TPT_UpdateBlockheadRecordInLMDB(TPT_GetWorld(server), request);
    if (result == 2) {
        request->attempts++;
        if (request->attempts < 200 &&
            TPT_ScheduleSelector(server, "tpt_commitReconnectTeleport:",
                                 (IMP)TPT_CommitTeleportAfterDisconnect,
                                 requestObject, 0.1)) {
            TPT_DrainPool(pool);
            return;
        }
        fprintf(stderr,
                "[TPReconnectTest] Database bulk transaction did not clear; aborting.\n");
    } else if (result == 1) {
        fprintf(stderr,
                "[TPReconnectTest] Teleport saved for %s at (%d,%d). Reconnect now.\n",
                request->playerName, request->x, request->y);
        char message[220];
        snprintf(message, sizeof(message),
                 "[TP Test] Teleport saved for %s at (%d,%d). Reconnect now.",
                 request->playerName, request->x, request->y);
        TPT_SendMessage(server, message);
    } else {
        fprintf(stderr,
                "[TPReconnectTest] LMDB update failed for %s; see diagnostic above.\n",
                request->playerName);
    }

    TPT_ReleaseReconnectRequest(requestObject);
    TPT_DrainPool(pool);
}

static bool TPT_DisconnectForReconnect(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("delayedDisconnectPlayerDueToKickWithID:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) {
        fprintf(stderr,
                "[TPReconnectTest] Native delayed-disconnect selector unavailable.\n");
        return false;
    }

    const char *encoding = method_getTypeEncoding(method);
    char *returnType = method_copyReturnType(method);
    char *clientType = method_copyArgumentType(method, 2);
    bool valid = method_getNumberOfArguments(method) == 3 &&
                 returnType && returnType[0] == 'v' &&
                 clientType && clientType[0] == '@';
    free(returnType);
    free(clientType);
    if (!valid) {
        fprintf(stderr, "[TPReconnectTest] Unexpected native kick signature: %s.\n",
                encoding ? encoding : "unknown");
        return false;
    }

    ((TPT_VoidObjectIMP)method_getImplementation(method))(server, sel, clientID);
    fprintf(stderr, "[TPReconnectTest] Native kick issued immediately for %s.\n",
            TPT_UTF8(clientID) ? TPT_UTF8(clientID) : "unknown");
    return true;
}

static bool TPT_QueueReconnect(id server, id clientID, const char *playerName,
                               uint64_t blockheadID, int32_t x, int32_t y) {
    const char *rawUUID = TPT_UTF8(clientID);
    if (!server || !clientID || !rawUUID || !blockheadID) return false;

    char uuid[65];
    if (!TPT_NormalisePlayerUUID(rawUUID, uuid, sizeof(uuid))) {
        fprintf(stderr, "[TPReconnectTest] Invalid player UUID: %s.\n", rawUUID);
        return false;
    }

    id requestObject = TPT_CreateReconnectRequest(uuid, playerName,
                                                   blockheadID, x, y);
    if (!requestObject) {
        fprintf(stderr, "[TPReconnectTest] Could not allocate reconnect state.\n");
        return false;
    }

    char message[240];
    snprintf(message, sizeof(message),
             "[TP Test] Teleporting to spawn (%d,%d). Disconnecting now; reconnect in 3 seconds.",
             x, y);
    TPT_SendMessage(server, message);

    // Queue polling first so a scheduling failure never leaves the player kicked
    // without a pending database update.
    if (!TPT_ScheduleSelector(server, "tpt_waitForReconnectDisconnect:",
                              (IMP)TPT_WaitForDisconnect,
                              requestObject, 0.1)) {
        fprintf(stderr,
                "[TPReconnectTest] Could not schedule disconnect polling; player has not been kicked.\n");
        TPT_ReleaseReconnectRequest(requestObject);
        return false;
    }

    if (!TPT_DisconnectForReconnect(server, clientID)) {
        // The scheduled poll owns cleanup of the retained request if the
        // native method unexpectedly fails; do not release it twice here.
        fprintf(stderr, "[TPReconnectTest] Native kick failed after poll scheduling.\n");
        return false;
    }

    fprintf(stderr,
            "[TPReconnectTest] Captured player=%s uuid=%s blockheadID=%llu destination=(%d,%d); immediate kick issued.\n",
            playerName && *playerName ? playerName : "Player",
            uuid, (unsigned long long)blockheadID, x, y);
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
     * Capture the persistent Blockhead uniqueID while the player is online.
     * The object may disappear after disconnect; the callback edits its
     * UUID-keyed world_db record instead.
     */
    if (reconnect) {
        id blockhead = TPT_FindActiveBlockhead(dynamicWorld, clientID);
        if (!blockhead && aliasObject) {
            const char *alias = TPT_UTF8(aliasObject);
            if (alias && *alias)
                blockhead = TPT_FindBlockheadByName(dynamicWorld, alias);
        }

        uint64_t blockheadID = 0;
        if (!blockhead ||
            !TPT_ReadUInt64Ivar(blockhead, "uniqueID", &blockheadID) ||
            !blockheadID) {
            fprintf(stderr,
                    "[TPReconnectTest] Could not capture active Blockhead uniqueID before disconnect.\n");
            TPT_SendMessage(self,
                "[TP Test] Could not identify your active Blockhead. You have not been disconnected.");
            TPT_DrainPool(pool);
            return;
        }

        uint64_t packedSpawn = 0;
        if (!TPT_GetSpawnPosition(world, &packedSpawn)) {
            TPT_SendMessage(self,
                "[TP Test] World's starting portal position is unavailable. You have not been disconnected.");
            TPT_DrainPool(pool);
            return;
        }

        int32_t spawnX = (int32_t)(uint32_t)(packedSpawn & UINT64_C(0xffffffff));
        int32_t spawnY = (int32_t)(uint32_t)(packedSpawn >> 32);
        if (!TPT_QueueReconnect(self, clientID, playerName,
                                blockheadID, spawnX, spawnY)) {
            TPT_SendMessage(self,
                "[TP Test] Could not start the reconnect teleport. Check server logs.");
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
