/*
 * ServerTPTest mod
 *
 * Debug command:
 *   /tp test
 *
 * Moves the command sender +10 X and +5 Y using the game's native
 * coordinate teleport and the server's reliable authoritative update path.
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

/* Diagnostic wrappers: record the real replication path, not just our calls. */
typedef void (*STP_NetworkSendIMP)(id, SEL, id, id, unsigned char);
typedef void (*STP_AddUpdateIMP)(id, SEL, id, unsigned char, unsigned char);
typedef void (*STP_SendAllIMP)(id, SEL);
typedef void (*STP_RemoteObjectIMP)(id, SEL, id);
typedef void (*STP_WorldRemoteIMP)(id, SEL, id, int, id);
typedef id (*STP_DescriptionIMP)(id, SEL);

static STP_NetworkSendIMP STP_RealNetworkSend = NULL;
static STP_AddUpdateIMP STP_RealAddUpdate = NULL;
static STP_SendAllIMP STP_RealSendAll = NULL;
static STP_RemoteObjectIMP STP_RealBlockheadRemoteUpdate = NULL;
static STP_WorldRemoteIMP STP_RealWorldRemoteUpdate = NULL;
static STP_WorldRemoteIMP STP_RealDynamicWorldRemoteUpdate = NULL;
static Method STP_HookedMethods[16];
static unsigned int STP_HookedMethodCount = 0;

static const char *STP_UTF8(id value);
static bool STP_GetPosition(id blockhead, STP_IntPair *position);

static void STP_LogObject(const char *label, id object) {
    if (!object) {
        fprintf(stderr, "[ServerTPTest][NET] %s: nil\n", label);
        return;
    }

    const char *className = class_getName(object_getClass(object));
    SEL descriptionSel = sel_registerName("description");
    IMP descriptionImp = objc_msg_lookup(object, descriptionSel);
    id description = descriptionImp
        ? ((STP_DescriptionIMP)descriptionImp)(object, descriptionSel)
        : nil;
    const char *utf8 = STP_UTF8(description);
    fprintf(stderr,
        "[ServerTPTest][NET] %s: ptr=%p class=%s description=%.*s\n",
        label, object, className ? className : "(unknown)",
        utf8 ? 700 : 0, utf8 ? utf8 : "");
}

static bool STP_MethodAlreadyHooked(Method method) {
    if (!method) return true;
    for (unsigned int i = 0; i < STP_HookedMethodCount; i++) {
        if (STP_HookedMethods[i] == method) return true;
    }
    if (STP_HookedMethodCount < sizeof(STP_HookedMethods) / sizeof(STP_HookedMethods[0])) {
        STP_HookedMethods[STP_HookedMethodCount++] = method;
        return false;
    }
    return true;
}

static void STP_DiagnosticNetworkSend(id self, SEL selector,
                                      id data, id peers,
                                      unsigned char reliable) {
    fprintf(stderr,
        "[ServerTPTest][NET] BHServer.sendNetworkData:toPeers:reliable: ENTER reliable=%u\n",
        reliable);
    STP_LogObject("outgoing network data", data);
    STP_LogObject("outgoing peers", peers);
    if (STP_RealNetworkSend) {
        STP_RealNetworkSend(self, selector, data, peers, reliable);
        fprintf(stderr,
            "[ServerTPTest][NET] BHServer.sendNetworkData:toPeers:reliable: RETURN\n");
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original sendNetworkData IMP is NULL\n");
    }
}

static void STP_DiagnosticAddUpdate(id self, SEL selector,
                                    id data, unsigned char objectType,
                                    unsigned char reliable) {
    fprintf(stderr,
        "[ServerTPTest][NET] ServerClient.addUpdateObjectDataToSend ENTER client=%p objectType=%u reliable=%u\n",
        self, objectType, reliable);
    STP_LogObject("queued object data", data);
    if (STP_RealAddUpdate) {
        STP_RealAddUpdate(self, selector, data, objectType, reliable);
        fprintf(stderr,
            "[ServerTPTest][NET] ServerClient.addUpdateObjectDataToSend RETURN\n");
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original addUpdate IMP is NULL\n");
    }
}

static void STP_DiagnosticSendAll(id self, SEL selector) {
    fprintf(stderr,
        "[ServerTPTest][NET] ServerClient.sendAllObjectData ENTER client=%p\n",
        self);
    if (STP_RealSendAll) {
        STP_RealSendAll(self, selector);
        fprintf(stderr,
            "[ServerTPTest][NET] ServerClient.sendAllObjectData RETURN client=%p\n",
            self);
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original sendAllObjectData IMP is NULL\n");
    }
}

static void STP_DiagnosticBlockheadRemoteUpdate(id self, SEL selector, id data) {
    STP_IntPair before = {0, 0};
    STP_GetPosition(self, &before);
    fprintf(stderr,
        "[ServerTPTest][NET] Blockhead.remoteUpdate ENTER blockhead=%p before=(%d,%d)\n",
        self, before.x, before.y);
    STP_LogObject("incoming Blockhead remoteUpdate data", data);
    if (STP_RealBlockheadRemoteUpdate) {
        STP_RealBlockheadRemoteUpdate(self, selector, data);
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original Blockhead.remoteUpdate IMP is NULL\n");
    }
    STP_IntPair after = {0, 0};
    STP_GetPosition(self, &after);
    fprintf(stderr,
        "[ServerTPTest][NET] Blockhead.remoteUpdate RETURN blockhead=%p after=(%d,%d)\n",
        self, after.x, after.y);
}

static void STP_DiagnosticWorldRemoteUpdate(id self, SEL selector,
                                            id data, int objectType,
                                            id clientID) {
    fprintf(stderr,
        "[ServerTPTest][NET] World.remoteUpdate ENTER world=%p objectType=%d client=%s\n",
        self, objectType,
        STP_UTF8(clientID) ? STP_UTF8(clientID) : "(nil)");
    STP_LogObject("World remoteUpdate payload", data);
    if (STP_RealWorldRemoteUpdate) {
        STP_RealWorldRemoteUpdate(self, selector, data, objectType, clientID);
        fprintf(stderr, "[ServerTPTest][NET] World.remoteUpdate RETURN\n");
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original World.remoteUpdate IMP is NULL\n");
    }
}

static void STP_DiagnosticDynamicWorldRemoteUpdate(id self, SEL selector,
                                                   id data, int objectType,
                                                   id clientID) {
    fprintf(stderr,
        "[ServerTPTest][NET] DynamicWorld.remoteUpdate ENTER world=%p objectType=%d client=%s\n",
        self, objectType,
        STP_UTF8(clientID) ? STP_UTF8(clientID) : "(nil)");
    STP_LogObject("DynamicWorld remoteUpdate payload", data);
    if (STP_RealDynamicWorldRemoteUpdate) {
        STP_RealDynamicWorldRemoteUpdate(self, selector, data, objectType, clientID);
        fprintf(stderr, "[ServerTPTest][NET] DynamicWorld.remoteUpdate RETURN\n");
    } else {
        fprintf(stderr,
            "[ServerTPTest][NET] ERROR: original DynamicWorld.remoteUpdate IMP is NULL\n");
    }
}

static void STP_InstallDiagnosticHook(const char *className,
                                      const char *selectorName,
                                      IMP replacement,
                                      IMP *original,
                                      const char *label) {
    Class cls = objc_getClass(className);
    if (!cls) {
        fprintf(stderr, "[ServerTPTest][DIAG] Class %s unavailable for %s\n",
                className, label);
        return;
    }

    SEL selector = sel_registerName(selectorName);
    Method method = class_getInstanceMethod(cls, selector);
    if (!method) {
        fprintf(stderr, "[ServerTPTest][DIAG] %s.%s unavailable\n",
                className, selectorName);
        return;
    }
    if (STP_MethodAlreadyHooked(method)) {
        fprintf(stderr,
            "[ServerTPTest][DIAG] %s.%s shares an already-hooked Method; skipped\n",
            className, selectorName);
        return;
    }

    const char *encoding = method_getTypeEncoding(method);
    IMP previous = method_getImplementation(method);
    if (!previous || !encoding) {
        fprintf(stderr, "[ServerTPTest][DIAG] %s.%s has no IMP/encoding\n",
                className, selectorName);
        return;
    }

    *original = previous;
    method_setImplementation(method, replacement);
    fprintf(stderr,
        "[ServerTPTest][DIAG] Hooked %s.%s encoding=%s original=%p wrapper=%p\n",
        className, selectorName, encoding, previous, replacement);
}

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
    fprintf(stderr,
        "[ServerTPTest][DIAG] updateNetDataForClient returned for blockhead=%p client=%s object=%p\n",
        blockhead, STP_UTF8(clientID) ? STP_UTF8(clientID) : "(unknown)", data);
    STP_LogObject("Blockhead.updateNetDataForClient payload", data);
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

    bool wasServerControlled = false;
    if (!STP_GetServerControlState(blockhead, &wasServerControlled)) {
        STP_SendMessage(server,
            "[ServerTPTest] Cannot read server-authority state; teleport cancelled.");
        STP_DrainPool(pool);
        return;
    }

    if (!wasServerControlled && !STP_SetServerControlled(blockhead, true)) {
        STP_SendMessage(server,
            "[ServerTPTest] Cannot enable server authority; teleport cancelled.");
        STP_DrainPool(pool);
        return;
    }

    /*
     * Use the game's own coordinate teleport primitive. It invokes
     * canTeleportToPos: internally and updates the Blockhead's native
     * position and movement state without requiring a portal interaction.
     */
    if (!STP_CallNativeTeleport(blockhead, destination)) {
        if (!wasServerControlled) {
            STP_SetServerControlled(blockhead, false);
            STP_SendAuthoritativeBlockheadUpdate(
                dynamicWorld, blockhead, clientID
            );
        }
        STP_SendMessage(server,
            "[ServerTPTest] Native teleport failed or rejected the destination.");
        STP_DrainPool(pool);
        return;
    }

    /*
     * Send the new Blockhead state to its owning client using a reliable
     * per-client object update, then flush the ServerClient queue.
     */
    int sendResult = STP_SendAuthoritativeBlockheadUpdate(
        dynamicWorld, blockhead, clientID
    );

    bool restoreScheduled = true;
    if (!wasServerControlled) {
        restoreScheduled = STP_ScheduleSelector(
            server,
            "stpRestoreClientControlAfterTeleport:",
            (IMP)STP_RestoreClientControlAfterDelay,
            blockhead,
            2.0
        );

        if (!restoreScheduled) {
            fprintf(stderr,
                    "[ServerTPTest] Could not schedule authority restore; restoring immediately.\n");
            STP_SetServerControlled(blockhead, false);
            STP_SendAuthoritativeBlockheadUpdate(
                dynamicWorld, blockhead, clientID
            );
        }
    }

    const char *sendStatus = sendResult > 0
        ? "queued; flush returned (network send traced separately)"
        : (sendResult == 0 ? "queued for normal send" : "failed; see server log");
    char message[256];
    snprintf(message, sizeof(message),
        "[ServerTPTest] Moved from (%d,%d) to (%d,%d). Update: %s. Client control restore: %s.",
        current.x, current.y, destination.x, destination.y, sendStatus,
        wasServerControlled ? "not needed" :
            (restoreScheduled ? "scheduled in 2 seconds" : "restored immediately"));
    STP_SendMessage(server, message);

    fprintf(stderr,
        "[ServerTPTest] %s server position changed (%d,%d)->(%d,%d); update status=%s; previous server-control=%d; restore=%s.\n",
        STP_UTF8(STP_ObjectIvar(blockhead, "clientName"))
            ? STP_UTF8(STP_ObjectIvar(blockhead, "clientName")) : "player",
        current.x, current.y, destination.x, destination.y,
        sendResult > 0 ? "sent" :
            (sendResult == 0 ? "queued" : "failed"),
        wasServerControlled ? 1 : 0,
        restoreScheduled ? "scheduled" : "immediate");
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

    /*
     * Instrument both directions of the real replication path. These hooks
     * let the next log prove whether data is queued, sent, and then received/
     * applied, instead of treating sendAllObjectData returning as success.
     */
    STP_InstallDiagnosticHook(
        "BHServer", "sendNetworkData:toPeers:reliable:",
        (IMP)STP_DiagnosticNetworkSend, (IMP *)&STP_RealNetworkSend,
        "network send"
    );
    STP_InstallDiagnosticHook(
        "ServerClient", "addUpdateObjectDataToSend:ofType:reliable:",
        (IMP)STP_DiagnosticAddUpdate, (IMP *)&STP_RealAddUpdate,
        "object update queue"
    );
    STP_InstallDiagnosticHook(
        "ServerClient", "sendAllObjectData",
        (IMP)STP_DiagnosticSendAll, (IMP *)&STP_RealSendAll,
        "object update flush"
    );
    STP_InstallDiagnosticHook(
        "Blockhead", "remoteUpdate:",
        (IMP)STP_DiagnosticBlockheadRemoteUpdate,
        (IMP *)&STP_RealBlockheadRemoteUpdate,
        "Blockhead receive"
    );
    STP_InstallDiagnosticHook(
        "World", "remoteUpdate:forObjectsOfType:fromClient:",
        (IMP)STP_DiagnosticWorldRemoteUpdate,
        (IMP *)&STP_RealWorldRemoteUpdate,
        "World receive"
    );
    STP_InstallDiagnosticHook(
        "DynamicWorld", "remoteUpdate:forObjectsOfType:fromClient:",
        (IMP)STP_DiagnosticDynamicWorldRemoteUpdate,
        (IMP *)&STP_RealDynamicWorldRemoteUpdate,
        "DynamicWorld receive"
    );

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
