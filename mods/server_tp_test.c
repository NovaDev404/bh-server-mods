/*
 * ServerTPTest mod
 *
 * Debug command:
 *   /tp X Y
 *   /tp Player X Y (moderator/admin)
 *   /tp test (quick +10,+5 self-test)
 *
 * Uses Blockhead.teleportToPos: and the server's reliable authoritative
 * Blockhead-update path. No client tap or portal object is required.
 *
 * This is deliberately independent of mods/teleportation.c. It does not
 * update the world database, disconnect the player, or require reconnecting.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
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
typedef id (*STP_UpdateNetDataIMP)(id, SEL, id);
typedef int (*STP_ObjectTypeIMP)(id, SEL);
typedef void (*STP_AddObjectUpdateIMP)(id, SEL, id, unsigned char, unsigned char);
typedef void (*STP_SendAllObjectDataIMP)(id, SEL);
typedef void (*STP_BoolSetterIMP)(id, SEL, unsigned char);
typedef void (*STP_PerformAfterDelayIMP)(id, SEL, SEL, id, double);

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

static id STP_GetServerClientID(id serverClient) {
    if (!serverClient) return nil;

    id clientID = STP_ObjectIvar(serverClient, "clientID");
    if (clientID) return clientID;

    SEL sel = sel_registerName("clientID");
    Method method = class_getInstanceMethod(object_getClass(serverClient), sel);
    if (!method || method_getNumberOfArguments(method) != 2) return nil;
    return ((STP_ObjectGetterIMP)method_getImplementation(method))(
        serverClient, sel
    );
}

static id STP_FindServerClient(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id clients = STP_ObjectIvar(dynamicWorld, "serverClients");
    if (!clients) {
        fprintf(stderr, "[ServerTPTest] DynamicWorld.serverClients is nil.\n");
        return nil;
    }

    /*
     * The server keeps its ServerClient objects in DynamicWorld.serverClients.
     * Some server builds expose this collection as a keyed collection, so
     * try the player ID lookup first, then fall back to NSArray iteration.
     */
    SEL keySel = sel_registerName("objectForKey:");
    Method keyMethod = class_getInstanceMethod(object_getClass(clients), keySel);
    if (keyMethod && method_getNumberOfArguments(keyMethod) == 3) {
        id candidate = ((STP_ObjectArgIMP)method_getImplementation(keyMethod))(
            clients, keySel, clientID
        );
        if (candidate &&
            STP_StringEquals(STP_GetServerClientID(candidate), clientID)) {
            return candidate;
        }
    }

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    Method countMethod = class_getInstanceMethod(object_getClass(clients), countSel);
    Method indexMethod = class_getInstanceMethod(object_getClass(clients), indexSel);
    if (countMethod && indexMethod &&
        method_getNumberOfArguments(countMethod) == 2 &&
        method_getNumberOfArguments(indexMethod) == 3) {
        unsigned long count = ((STP_CountIMP)method_getImplementation(countMethod))(
            clients, countSel
        );
        for (unsigned long i = 0; i < count; i++) {
            id candidate = ((STP_ObjectAtIndexIMP)method_getImplementation(indexMethod))(
                clients, indexSel, i
            );
            if (candidate &&
                STP_StringEquals(STP_GetServerClientID(candidate), clientID)) {
                return candidate;
            }
        }
    }

    /*
     * NSDictionary/NSSet-like collections may not provide objectAtIndex:.
     * Fall back to their objectEnumerator so the lookup also works if the
     * server stores the peers in a keyed collection.
     */
    SEL enumeratorSel = sel_registerName("objectEnumerator");
    Method enumeratorMethod = class_getInstanceMethod(
        object_getClass(clients), enumeratorSel
    );
    if (enumeratorMethod && method_getNumberOfArguments(enumeratorMethod) == 2) {
        id enumerator = ((STP_ObjectGetterIMP)method_getImplementation(enumeratorMethod))(
            clients, enumeratorSel
        );
        SEL nextSel = sel_registerName("nextObject");
        Method nextMethod = enumerator
            ? class_getInstanceMethod(object_getClass(enumerator), nextSel)
            : NULL;
        if (nextMethod && method_getNumberOfArguments(nextMethod) == 2) {
            for (unsigned long i = 0; i < 4096; i++) {
                id candidate = ((STP_ObjectGetterIMP)method_getImplementation(nextMethod))(
                    enumerator, nextSel
                );
                if (!candidate) break;
                if (STP_StringEquals(STP_GetServerClientID(candidate), clientID)) {
                    return candidate;
                }
            }
        }
    }

    fprintf(stderr,
            "[ServerTPTest] No ServerClient matched player ID %s in %s.\n",
            STP_UTF8(clientID) ? STP_UTF8(clientID) : "(unknown)",
            class_getName(object_getClass(clients)));
    return nil;
}

static int STP_SendAuthoritativeBlockheadUpdate(
    id dynamicWorld, id blockhead, id clientID
) {
    if (!dynamicWorld || !blockhead || !clientID) return -1;

    id serverClient = STP_FindServerClient(dynamicWorld, clientID);
    if (!serverClient) return -1;

    SEL updateSel = sel_registerName("updateNetDataForClient:");
    Method updateMethod = class_getInstanceMethod(object_getClass(blockhead), updateSel);
    if (!updateMethod || method_getNumberOfArguments(updateMethod) != 3) {
        fprintf(stderr,
                "[ServerTPTest] Blockhead.updateNetDataForClient: unavailable.\n");
        return -1;
    }

    char *updateReturnType = method_copyReturnType(updateMethod);
    char *updateClientType = method_copyArgumentType(updateMethod, 2);
    bool updateValid = updateReturnType && updateReturnType[0] == '@' &&
        updateClientType && updateClientType[0] == '@';
    free(updateReturnType);
    free(updateClientType);
    if (!updateValid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected updateNetDataForClient: signature.\n");
        return -1;
    }

    id data = ((STP_UpdateNetDataIMP)method_getImplementation(updateMethod))(
        blockhead, updateSel, clientID
    );
    if (!data) {
        fprintf(stderr,
                "[ServerTPTest] Blockhead.updateNetDataForClient: returned nil.\n");
        return -1;
    }

    SEL typeSel = sel_registerName("objectType");
    Method typeMethod = class_getInstanceMethod(object_getClass(blockhead), typeSel);
    if (!typeMethod || method_getNumberOfArguments(typeMethod) != 2) {
        fprintf(stderr, "[ServerTPTest] DynamicObject.objectType unavailable.\n");
        return -1;
    }

    char *typeReturnType = method_copyReturnType(typeMethod);
    bool typeValid = typeReturnType &&
        (typeReturnType[0] == 'c' || typeReturnType[0] == 'C' ||
         typeReturnType[0] == 'B' || typeReturnType[0] == 's' ||
         typeReturnType[0] == 'S' || typeReturnType[0] == 'i' ||
         typeReturnType[0] == 'I');
    free(typeReturnType);
    if (!typeValid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected objectType getter return type.\n");
        return -1;
    }

    int objectType = ((STP_ObjectTypeIMP)method_getImplementation(typeMethod))(
        blockhead, typeSel
    );
    if (objectType < 0 || objectType > UINT8_MAX) {
        fprintf(stderr, "[ServerTPTest] Invalid Blockhead object type: %d.\n",
                objectType);
        return -1;
    }

    SEL queueSel = sel_registerName("addUpdateObjectDataToSend:ofType:reliable:");
    Method queueMethod = class_getInstanceMethod(object_getClass(serverClient), queueSel);
    if (!queueMethod || method_getNumberOfArguments(queueMethod) != 5) {
        fprintf(stderr,
                "[ServerTPTest] ServerClient update queue method unavailable.\n");
        return -1;
    }

    char *queueReturnType = method_copyReturnType(queueMethod);
    char *queueDataType = method_copyArgumentType(queueMethod, 2);
    char *queueObjectType = method_copyArgumentType(queueMethod, 3);
    char *queueReliableType = method_copyArgumentType(queueMethod, 4);
    bool queueValid = queueReturnType && queueReturnType[0] == 'v' &&
        queueDataType && queueDataType[0] == '@' &&
        queueObjectType &&
        (queueObjectType[0] == 'c' || queueObjectType[0] == 'C' ||
         queueObjectType[0] == 'B' || queueObjectType[0] == 's' ||
         queueObjectType[0] == 'S' || queueObjectType[0] == 'i' ||
         queueObjectType[0] == 'I') &&
        queueReliableType &&
        (queueReliableType[0] == 'c' || queueReliableType[0] == 'C' ||
         queueReliableType[0] == 'B');
    free(queueReturnType);
    free(queueDataType);
    free(queueObjectType);
    free(queueReliableType);
    if (!queueValid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected ServerClient update queue signature.\n");
        return -1;
    }

    ((STP_AddObjectUpdateIMP)method_getImplementation(queueMethod))(
        serverClient, queueSel, data, (unsigned char)objectType, 1
    );

    SEL sendSel = sel_registerName("sendAllObjectData");
    Method sendMethod = class_getInstanceMethod(object_getClass(serverClient), sendSel);
    if (!sendMethod || method_getNumberOfArguments(sendMethod) != 2) {
        fprintf(stderr,
                "[ServerTPTest] ServerClient.sendAllObjectData unavailable; update queued for normal flush.\n");
        return 0;
    }

    char *sendReturnType = method_copyReturnType(sendMethod);
    bool sendValid = sendReturnType && sendReturnType[0] == 'v';
    free(sendReturnType);
    if (!sendValid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected ServerClient.sendAllObjectData signature.\n");
        return -1;
    }

    ((STP_SendAllObjectDataIMP)method_getImplementation(sendMethod))(
        serverClient, sendSel
    );

    fprintf(stderr,
            "[ServerTPTest] Queued reliable Blockhead update for client %s (objectType=%d) and flushed ServerClient.sendAllObjectData.\n",
            STP_UTF8(clientID) ? STP_UTF8(clientID) : "(unknown)",
            objectType);
    return 1;
}

static bool STP_GetServerControlState(id blockhead, bool *enabled) {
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

    *enabled = ((STP_BoolGetterIMP)method_getImplementation(method))(
        blockhead, sel
    ) != 0;
    return true;
}

static bool STP_SetServerControlled(id blockhead, bool enabled) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("setIsClientBlockheadBeingControlledByServer:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method || method_getNumberOfArguments(method) != 3) {
        fprintf(stderr,
                "[ServerTPTest] Server-control setter unavailable on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    char *returnType = method_copyReturnType(method);
    char *valueType = method_copyArgumentType(method, 2);
    bool valid = returnType && returnType[0] == 'v' &&
        valueType &&
        (valueType[0] == 'C' || valueType[0] == 'c' || valueType[0] == 'B');
    free(returnType);
    free(valueType);
    if (!valid) {
        fprintf(stderr,
                "[ServerTPTest] Unexpected server-control setter signature.\n");
        return false;
    }

    ((STP_BoolSetterIMP)method_getImplementation(method))(
        blockhead, sel, enabled ? 1 : 0
    );

    bool actual = false;
    if (!STP_GetServerControlState(blockhead, &actual) || actual != enabled) {
        fprintf(stderr,
                "[ServerTPTest] Server-control readback failed: expected=%d actual=%d.\n",
                enabled ? 1 : 0, actual ? 1 : 0);
        return false;
    }

    fprintf(stderr, "[ServerTPTest] Server authority is now %s.\n",
            enabled ? "ENABLED" : "DISABLED");
    return true;
}

static void STP_RestoreClientControlAfterDelay(
    id server, SEL selector, id blockhead
) {
    (void)selector;
    id pool = STP_CreatePool();

    if (!blockhead) {
        fprintf(stderr, "[ServerTPTest] Delayed authority restore had no Blockhead.\n");
        STP_DrainPool(pool);
        return;
    }

    id clientID = STP_ObjectIvar(blockhead, "clientID");
    if (!STP_SetServerControlled(blockhead, false)) {
        fprintf(stderr,
                "[ServerTPTest] Failed to restore client control after teleport.\n");
        STP_DrainPool(pool);
        return;
    }

    id world = STP_GetWorld(server);
    id dynamicWorld = STP_GetDynamicWorld(world);
    int result = STP_SendAuthoritativeBlockheadUpdate(
        dynamicWorld, blockhead, clientID
    );
    fprintf(stderr,
            "[ServerTPTest] Sent post-teleport control-release update: %s.\n",
            result > 0 ? "reliably flushed" :
                (result == 0 ? "queued for normal flush" : "FAILED"));
    STP_DrainPool(pool);
}

static bool STP_ScheduleSelector(
    id server, const char *selectorName, IMP callback, id object, double delay
) {
    if (!server || !selectorName || !callback) return false;

    Class cls = object_getClass(server);
    SEL callbackSel = sel_registerName(selectorName);
    Method callbackMethod = class_getInstanceMethod(cls, callbackSel);
    if (!callbackMethod) {
        if (!class_addMethod(cls, callbackSel, callback, "v@:@")) {
            fprintf(stderr,
                    "[ServerTPTest] Could not register delayed callback %s.\n",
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
                "[ServerTPTest] Invalid performSelector:withObject:afterDelay: signature.\n");
        return false;
    }

    ((STP_PerformAfterDelayIMP)method_getImplementation(performMethod))(
        server, performSel, callbackSel, object, delay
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

static bool STP_ParseCoordinate(const char *text, int32_t *coordinate) {
    if (!text || !*text || !coordinate) return false;

    errno = 0;
    char *end = NULL;
    long long value = strtoll(text, &end, 10);
    if (errno == ERANGE || end == text || !end || *end != '\0' ||
        value < INT32_MIN || value > INT32_MAX) {
        return false;
    }

    *coordinate = (int32_t)value;
    return true;
}

static id STP_FindBlockheadByName(id dynamicWorld, const char *name) {
    if (!dynamicWorld || !name || !*name) return nil;

    id blockheads = STP_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((STP_CountIMP)countImp)(blockheads, countSel);
    id firstMatch = nil;
    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((STP_ObjectAtIndexIMP)indexImp)(
            blockheads, indexSel, i
        );
        const char *playerName = STP_UTF8(
            STP_ObjectIvar(blockhead, "clientName")
        );
        if (!playerName || strcasecmp(playerName, name) != 0) continue;

        if (!firstMatch) firstMatch = blockhead;
        if (STP_IsActiveBlockhead(blockhead)) return blockhead;
    }

    return firstMatch;
}

static id STP_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;

    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method || method_getNumberOfArguments(method) != 3) return nil;

    return ((STP_ObjectArgIMP)method_getImplementation(method))(
        server, sel, clientID
    );
}

static bool STP_ServerPermission(id server, const char *selectorName, id argument) {
    if (!server || !selectorName || !argument) return false;

    SEL sel = sel_registerName(selectorName);
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method || method_getNumberOfArguments(method) != 3) return false;

    return ((STP_BoolArgIMP)method_getImplementation(method))(
        server, sel, argument
    ) != 0;
}

static bool STP_IsModeratorOrAdmin(id server, id clientID, id alias) {
    /* Server-console commands have owner-level authority. */
    if (!clientID) return true;

    return STP_ServerPermission(server, "playerIsModWithAlias:", alias) ||
        STP_ServerPermission(server, "playerIsAdminWithAlias:", alias) ||
        STP_ServerPermission(server, "playerIsCloudWideAdminWithAlias:", alias) ||
        STP_ServerPermission(server, "playerIsCloudWideInvisibleAdminWithAlias:", alias) ||
        STP_ServerPermission(server, "playerIsOwnerWithAlias:", alias) ||
        STP_ServerPermission(server, "playerIsAdminWithID:", clientID);
}

static void STP_ShowUsage(id server) {
    STP_SendMessage(server,
        "[ServerTPTest] Usage: /tp X Y | /tp Player X Y. /tp test still moves you +10,+5.");
}

static void STP_HandleTeleportCommand(id server, id clientID, const char *raw) {
    id pool = STP_CreatePool();

    if (clientID && !STP_IsConnected(server, clientID)) {
        STP_SendMessage(server, "[ServerTPTest] You must be connected to use /tp.");
        STP_DrainPool(pool);
        return;
    }

    char buffer[513];
    size_t length = raw ? strnlen(raw, sizeof(buffer)) : sizeof(buffer);
    if (length == 0 || length >= sizeof(buffer)) {
        STP_ShowUsage(server);
        STP_DrainPool(pool);
        return;
    }
    memcpy(buffer, raw, length + 1);

    char *save = NULL;
    char *command = strtok_r(buffer, " \t\r\n", &save);
    char *args[4] = {0};
    int count = 0;
    char *token = NULL;
    while ((token = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
        if (count >= 4) {
            count++;
            break;
        }
        args[count++] = token;
    }

    if (!command || strcasecmp(command, "/tp") != 0 || count > 3) {
        STP_ShowUsage(server);
        STP_DrainPool(pool);
        return;
    }

    id world = STP_GetWorld(server);
    id dynamicWorld = STP_GetDynamicWorld(world);
    id targetBlockhead = nil;
    id targetClientID = nil;
    const char *targetName = NULL;
    STP_IntPair destination = {0, 0};
    bool isQuickTest = count == 1 && strcasecmp(args[0], "test") == 0;

    if (count == 2 || isQuickTest) {
        if (!clientID) {
            STP_SendMessage(server,
                "[ServerTPTest] /tp X Y must be issued by a connected player.");
            STP_DrainPool(pool);
            return;
        }

        targetClientID = clientID;
        targetBlockhead = STP_FindActiveBlockhead(dynamicWorld, targetClientID);
        if (!targetBlockhead) {
            STP_SendMessage(server,
                "[ServerTPTest] Could not find your active Blockhead.");
            STP_DrainPool(pool);
            return;
        }

        if (isQuickTest) {
            STP_IntPair current = {0, 0};
            if (!STP_GetPosition(targetBlockhead, &current) ||
                current.x > INT32_MAX - 10 || current.y > INT32_MAX - 5) {
                STP_SendMessage(server,
                    "[ServerTPTest] Could not calculate a valid test destination.");
                STP_DrainPool(pool);
                return;
            }
            destination.x = current.x + 10;
            destination.y = current.y + 5;
        } else if (!STP_ParseCoordinate(args[0], &destination.x) ||
                   !STP_ParseCoordinate(args[1], &destination.y)) {
            STP_ShowUsage(server);
            STP_DrainPool(pool);
            return;
        }

        targetName = STP_UTF8(STP_ObjectIvar(targetBlockhead, "clientName"));
    } else if (count == 3) {
        if (!STP_ParseCoordinate(args[1], &destination.x) ||
            !STP_ParseCoordinate(args[2], &destination.y)) {
            STP_ShowUsage(server);
            STP_DrainPool(pool);
            return;
        }

        targetBlockhead = STP_FindBlockheadByName(dynamicWorld, args[0]);
        if (!targetBlockhead) {
            STP_SendMessage(server,
                "[ServerTPTest] Target player not found or not online.");
            STP_DrainPool(pool);
            return;
        }

        targetClientID = STP_ObjectIvar(targetBlockhead, "clientID");
        if (!targetClientID || !STP_IsConnected(server, targetClientID)) {
            STP_SendMessage(server,
                "[ServerTPTest] Target player is not connected.");
            STP_DrainPool(pool);
            return;
        }

        if (clientID && !STP_StringEquals(clientID, targetClientID)) {
            id senderAlias = STP_PlayerNameForID(server, clientID);
            if (!senderAlias) {
                STP_SendMessage(server,
                    "[ServerTPTest] Could not verify your moderator/admin permissions.");
                STP_DrainPool(pool);
                return;
            }

            if (!STP_IsModeratorOrAdmin(server, clientID, senderAlias)) {
                STP_SendMessage(server,
                    "[ServerTPTest] Only moderators and admins can teleport another player.");
                STP_DrainPool(pool);
                return;
            }
        }

        targetName = STP_UTF8(STP_ObjectIvar(targetBlockhead, "clientName"));
    } else {
        STP_ShowUsage(server);
        STP_DrainPool(pool);
        return;
    }

    STP_IntPair current = {0, 0};
    if (!STP_GetPosition(targetBlockhead, &current)) {
        STP_SendMessage(server,
            "[ServerTPTest] Could not read the target Blockhead position.");
        STP_DrainPool(pool);
        return;
    }

    bool wasServerControlled = false;
    if (!STP_GetServerControlState(targetBlockhead, &wasServerControlled)) {
        STP_SendMessage(server,
            "[ServerTPTest] Cannot read server-authority state; teleport cancelled.");
        STP_DrainPool(pool);
        return;
    }

    if (!wasServerControlled && !STP_SetServerControlled(targetBlockhead, true)) {
        STP_SendMessage(server,
            "[ServerTPTest] Cannot enable server authority; teleport cancelled.");
        STP_DrainPool(pool);
        return;
    }

    /*
     * teleportToPos: performs the game's canTeleportToPos: validation itself,
     * then updates the native Blockhead position and movement state.
     */
    if (!STP_CallNativeTeleport(targetBlockhead, destination)) {
        if (!wasServerControlled) {
            STP_SetServerControlled(targetBlockhead, false);
            STP_SendAuthoritativeBlockheadUpdate(
                dynamicWorld, targetBlockhead, targetClientID
            );
        }
        STP_SendMessage(server,
            "[ServerTPTest] Native teleport rejected the destination or failed.");
        STP_DrainPool(pool);
        return;
    }

    /*
     * Replicate the changed Blockhead to its owning client using the native
     * per-client payload, reliable update queue, and immediate object flush.
     */
    int sendResult = STP_SendAuthoritativeBlockheadUpdate(
        dynamicWorld, targetBlockhead, targetClientID
    );

    bool restoreScheduled = true;
    if (!wasServerControlled) {
        restoreScheduled = STP_ScheduleSelector(
            server,
            "stpRestoreClientControlAfterTeleport:",
            (IMP)STP_RestoreClientControlAfterDelay,
            targetBlockhead,
            2.0
        );

        if (!restoreScheduled) {
            fprintf(stderr,
                    "[ServerTPTest] Could not schedule authority restore; restoring immediately.\n");
            STP_SetServerControlled(targetBlockhead, false);
            STP_SendAuthoritativeBlockheadUpdate(
                dynamicWorld, targetBlockhead, targetClientID
            );
        }
    }

    const char *sendStatus = sendResult > 0
        ? "sent reliably"
        : (sendResult == 0 ? "queued for normal send" : "failed; see server log");
    const char *name = targetName && *targetName ? targetName : "player";
    char message[256];
    snprintf(message, sizeof(message),
        "[ServerTPTest] %s moved from (%d,%d) to (%d,%d). Update: %s. Client control restore: %s.",
        name, current.x, current.y, destination.x, destination.y, sendStatus,
        wasServerControlled ? "not needed" :
            (restoreScheduled ? "scheduled in 2 seconds" : "restored immediately"));
    STP_SendMessage(server, message);

    fprintf(stderr,
        "[ServerTPTest] %s teleported from (%d,%d) to (%d,%d); update %s; previous server-control=%d; restore=%s.\n",
        name, current.x, current.y, destination.x, destination.y,
        sendResult > 0 ? "sent reliably" :
            (sendResult == 0 ? "queued" : "failed"),
        wasServerControlled ? 1 : 0,
        restoreScheduled ? "scheduled" : "immediate");
    STP_DrainPool(pool);
}

static void STP_HandleCommand(id self, SEL selector,
                              id commandString, id clientID) {
    const char *raw = STP_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/tp", 3) != 0 ||
        (raw[3] != '\0' && raw[3] != ' ' && raw[3] != '\t' &&
         raw[3] != '\r' && raw[3] != '\n')) {
        if (STP_RealCommand) {
            STP_RealCommand(self, selector, commandString, clientID);
        }
        return;
    }

    STP_HandleTeleportCommand(self, clientID, raw);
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
