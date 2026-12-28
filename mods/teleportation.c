/*
 * Teleportation mod
 *
 * Commands:
 *   /tp self destination                  Teleport your active Blockhead.
 *   /tp BlockheadName destination          Teleport a uniquely named Blockhead.
 *   /tp Player/BlockheadName destination    Disambiguate a Blockhead by owner.
 *   /tp self X Y                            Teleport your active Blockhead to coordinates.
 *   /tp BlockheadName X Y                   Teleport a named Blockhead to coordinates.
 *   /listblockheads self|Player             List a player's online Blockheads.
 *
 * Destinations: self, spawn, BlockheadName, or Player/BlockheadName.
 * Numeric X Y destinations require the Coordinates mod to be loaded.
 * A plain name always means a Blockhead name, never a player name. Duplicate
 * Blockhead names across owners require Player/BlockheadName. Duplicate names
 * for one owner prefer the active Blockhead. Teleporting another player's
 * Blockhead requires moderator/admin permission.
 *
 * Teleports are persisted to world_db after a five-second warning and completed
 * disconnect. The player reconnects at the requested destination.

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
#include <errno.h>
#include <zlib.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

typedef void (*TP_CommandIMP)(id, SEL, id, id);
typedef void (*TP_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*TPR_ArrayWithObjectsCountIMP)(id, SEL, const id *, unsigned long);
typedef id (*TP_ObjectGetterIMP)(id, SEL);
typedef id (*TP_ObjectArgIMP)(id, SEL, id);
typedef unsigned long (*TP_CountIMP)(id, SEL);
typedef id (*TP_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*TP_EqualIMP)(id, SEL, id);
typedef id (*TP_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*TP_UTF8IMP)(id, SEL);
typedef id (*TP_AllocIMP)(id, SEL);
typedef id (*TP_InitIMP)(id, SEL);
typedef void (*TP_DrainIMP)(id, SEL);
typedef unsigned char (*TP_BoolArgIMP)(id, SEL, id);
typedef void (*TP_VoidObjectIMP)(id, SEL, id);
typedef void (*TP_VoidPositionIMP)(id, SEL, uint64_t);
typedef void (*TP_VoidIMP)(id, SEL);
typedef int (*TP_CoordinatesEnabledIMP)(void);

typedef struct {
    int32_t x;
    int32_t y;
} TP_IntPair;

static TP_CommandIMP TP_RealCommand = NULL;
static TP_ChatIMP TP_RealChat = NULL;
static __thread id TPR_MessageRecipients = nil;

static id TP_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;
    id pool = ((TP_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((TP_InitIMP)initImp)(pool, initSel) : pool;
}

static void TP_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((TP_DrainIMP)imp)(pool, sel);
}

static id TP_String(const char *value) {
    if (!value) return nil;
    Class cls = objc_getClass("NSString");
    if (!cls) return nil;
    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TP_StringFactoryIMP)imp)((id)cls, sel, value) : nil;
}

static const char *TP_UTF8(id value) {
    if (!value) return NULL;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((TP_UTF8IMP)imp)(value, sel) : NULL;
}

static id TP_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;
    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static uint64_t TP_UInt64Ivar(id object, const char *name, bool *found) {
    if (found) *found = false;
    if (!object || !name) return 0;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return 0;
    uint64_t value = 0;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    if (found) *found = true;
    return value;
}

static bool TP_SetUInt64Ivar(id object, const char *name, uint64_t value) {
    if (!object || !name) return false;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;
    memcpy((char *)object + ivar_getOffset(ivar), &value, sizeof(value));
    return true;
}

static bool TP_StringEquals(id left, id right) {
    if (!left || !right) return false;
    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((TP_EqualIMP)imp)(left, sel, right) != 0;
}

static int TP_StringCompare(id left, id right) {
    if (!left || !right) return 1;
    SEL sel = sel_registerName("caseInsensitiveCompare:");
    IMP imp = objc_msg_lookup(left, sel);
    if (!imp) return 1;
    long (*compare)(id, SEL, id) = (long (*)(id, SEL, id))imp;
    return (int)compare(left, sel, right);
}

static uint64_t TP_PackPosition(int32_t x, int32_t y) {
    return ((uint64_t)(uint32_t)y << 32) | (uint32_t)x;
}

static void TP_UnpackPosition(uint64_t packed, int32_t *x, int32_t *y) {
    if (x) *x = (int32_t)(uint32_t)(packed & UINT64_C(0xffffffff));
    if (y) *y = (int32_t)(uint32_t)(packed >> 32);
}

static bool TP_ParseCoordinate(const char *value, int32_t *coordinate) {
    if (!value || !*value || !coordinate) return false;

    errno = 0;
    char *end = NULL;
    long parsed = strtol(value, &end, 10);
    if (errno == ERANGE || end == value || !end || *end != 0 ||
        parsed < INT32_MIN || parsed > INT32_MAX) {
        return false;
    }

    *coordinate = (int32_t)parsed;
    return true;
}

static id TP_GetWorld(id server) {
    return TP_ObjectIvar(server, "world");
}

static id TP_GetDynamicWorld(id server) {
    return TP_ObjectIvar(TP_GetWorld(server), "dynamicWorld");
}

static id TP_FindBlockheadByClientID(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;
    id list = TP_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!list) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(list, countSel);
    IMP indexImp = objc_msg_lookup(list, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((TP_CountIMP)countImp)(list, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TP_ObjectAtIndexIMP)indexImp)(list, indexSel, i);
        id blockheadID = TP_ObjectIvar(blockhead, "clientID");
        if (!TP_StringEquals(blockheadID, clientID)) continue;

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

static id TP_FindBlockheadByName(id dynamicWorld, const char *name) {
    if (!dynamicWorld || !name || !*name) return nil;
    id list = TP_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!list) return nil;

    id wanted = TP_String(name);
    if (!wanted) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(list, countSel);
    IMP indexImp = objc_msg_lookup(list, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((TP_CountIMP)countImp)(list, countSel);
    id firstMatch = nil;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TP_ObjectAtIndexIMP)indexImp)(list, indexSel, i);
        id playerName = TP_ObjectIvar(blockhead, "clientName");
        if (TP_StringCompare(playerName, wanted) != 0) continue;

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

static id TP_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;
    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return nil;
    return ((TP_ObjectArgIMP)method_getImplementation(method))(server, sel, clientID);
}

static bool TP_ServerPermission(id server, const char *selectorName, id argument) {
    if (!server || !selectorName || !argument) return false;
    SEL sel = sel_registerName(selectorName);
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;
    return ((TP_BoolArgIMP)method_getImplementation(method))(server, sel, argument) != 0;
}

static bool TP_IsModeratorOrAdmin(id server, id clientID, id alias) {
    /* Console commands are issued without a client and use owner authority. */
    if (!clientID) return true;

    if (TP_ServerPermission(server, "playerIsModWithAlias:", alias)) return true;
    if (TP_ServerPermission(server, "playerIsAdminWithAlias:", alias)) return true;
    if (TP_ServerPermission(server, "playerIsCloudWideAdminWithAlias:", alias)) return true;
    if (TP_ServerPermission(server, "playerIsCloudWideInvisibleAdminWithAlias:", alias)) return true;
    if (TP_ServerPermission(server, "playerIsOwnerWithAlias:", alias)) return true;
    if (TP_ServerPermission(server, "playerIsAdminWithID:", clientID)) return true;
    return false;
}

static bool TP_IsConnected(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL idsSel = sel_registerName("connectedClientIDs");
    Method idsMethod = class_getInstanceMethod(object_getClass(server), idsSel);
    if (!idsMethod) return false;

    id connectedIDs = ((TP_ObjectGetterIMP)method_getImplementation(idsMethod))(server, idsSel);
    if (!connectedIDs) return false;

    SEL containsSel = sel_registerName("containsObject:");
    IMP containsImp = objc_msg_lookup(connectedIDs, containsSel);
    return containsImp &&
        ((TP_BoolArgIMP)containsImp)(connectedIDs, containsSel, clientID) != 0;
}

static bool TP_GetBlockheadPosition(id blockhead, uint64_t *position) {
    if (!blockhead || !position) return false;
    bool found = false;
    uint64_t value = TP_UInt64Ivar(blockhead, "pos", &found);
    if (!found) return false;
    *position = value;
    return true;
}

static bool TP_GetSpawnPosition(id world, uint64_t *position) {
    if (!world || !position) return false;
    Ivar ivar = class_getInstanceVariable(object_getClass(world), "startPortalPos");
    if (!ivar) return false;

    TP_IntPair start = {0, 0};
    memcpy(&start, (char *)world + ivar_getOffset(ivar), sizeof(start));
    *position = TP_PackPosition(start.x, start.y);
    return true;
}

typedef struct {
    int32_t x;
    int32_t y;
} TPR_IntPair;

typedef void (*TPR_CommandIMP)(id, SEL, id, id);
typedef void (*TPR_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*TPR_ObjectGetterIMP)(id, SEL);
typedef id (*TPR_ObjectArgIMP)(id, SEL, id);
typedef unsigned long (*TPR_CountIMP)(id, SEL);
typedef id (*TPR_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*TPR_BoolArgIMP)(id, SEL, id);
typedef unsigned char (*TPR_BoolGetterIMP)(id, SEL);
typedef void (*TPR_VoidObjectIMP)(id, SEL, id);
typedef unsigned char (*TPR_TeleportIMP)(id, SEL, TPR_IntPair);
typedef void (*TPR_BoolSetterIMP)(id, SEL, unsigned char);
typedef long (*TPR_CompareIMP)(id, SEL, id);
typedef void (*TPR_VoidIMP)(id, SEL);
typedef id (*TPR_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*TPR_UTF8IMP)(id, SEL);
typedef id (*TPR_AllocIMP)(id, SEL);
typedef id (*TPR_InitIMP)(id, SEL);
typedef void (*TPR_DrainIMP)(id, SEL);
typedef void (*TPR_SetObjectObjectIMP)(id, SEL, id, id);
typedef void (*TPR_ArrayAddObjectIMP)(id, SEL, id);
typedef id (*TPR_ArrayAtIndexIMP)(id, SEL, unsigned long);
typedef const void *(*TPR_DataBytesIMP)(id, SEL);
typedef void *(*TPR_DataMutableBytesIMP)(id, SEL);
typedef unsigned long (*TPR_DataLengthIMP)(id, SEL);
typedef id (*TPR_DataFactoryIMP)(id, SEL, const void *, unsigned long);
typedef id (*TPR_NumberIntFactoryIMP)(id, SEL, int);
typedef id (*TPR_NumberDoubleFactoryIMP)(id, SEL, double);
typedef unsigned long long (*TPR_UInt64ValueIMP)(id, SEL);
typedef long long (*TPR_Int64ValueIMP)(id, SEL);
typedef int (*TPR_IntValueIMP)(id, SEL);
typedef id (*TPR_ParsePropertyListIMP)(id, SEL, id, unsigned long,
                                       unsigned long *, id *);
typedef id (*TPR_SerializePropertyListIMP)(id, SEL, id, unsigned long,
                                           unsigned long, id *);
#define TPR_RECONNECT_REQUEST_MAGIC UINT32_C(0x54505452)

typedef struct {
    uint32_t magic;
    uint32_t attempts;
    uint32_t kickIssued;
    uint64_t blockheadID;
    int32_t x;
    int32_t y;
    char playerUUID[65];
    char playerName[128];
} TPR_ReconnectRequest;

static TPR_CommandIMP TPR_RealCommand = NULL;
static TPR_ChatIMP TPR_RealChat = NULL;

static id TPR_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;

    id pool = ((TPR_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((TPR_InitIMP)initImp)(pool, initSel) : pool;
}

static void TPR_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((TPR_DrainIMP)imp)(pool, sel);
}

static id TPR_String(const char *value) {
    if (!value) return nil;
    Class cls = objc_getClass("NSString");
    if (!cls) return nil;

    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TPR_StringFactoryIMP)imp)((id)cls, sel, value) : nil;
}

static const char *TPR_UTF8(id value) {
    if (!value) return NULL;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((TPR_UTF8IMP)imp)(value, sel) : NULL;
}

static id TPR_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;

    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static bool TPR_StringEquals(id left, id right) {
    if (!left || !right) return false;
    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((TPR_BoolArgIMP)imp)(left, sel, right) != 0;
}

static id TPR_GetWorld(id server) {
    return TPR_ObjectIvar(server, "world");
}

/*
 * Accept the server object (same convention as TP_GetDynamicWorld above),
 * then resolve server -> world -> dynamicWorld. Passing the server straight
 * to an ivar lookup for "dynamicWorld" caused /listblockheads to report that
 * online Blockheads were unavailable.
 */
static id TPR_GetDynamicWorld(id server) {
    id world = TPR_GetWorld(server);
    return TPR_ObjectIvar(world, "dynamicWorld");
}

static bool TPR_IsActiveBlockhead(id blockhead) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("isCurrentlyActiveBlockheadAccordingToNetData");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr,
                "[Teleportation] Active-blockhead getter unavailable on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    IMP imp = method_getImplementation(method);
    return imp && ((TPR_BoolGetterIMP)imp)(blockhead, sel) != 0;
}

static id TPR_FindActiveBlockhead(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id blockheads = TPR_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((TPR_CountIMP)countImp)(blockheads, countSel);

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPR_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id blockheadClientID = TPR_ObjectIvar(blockhead, "clientID");
        if (!TPR_StringEquals(blockheadClientID, clientID)) continue;

        bool active = TPR_IsActiveBlockhead(blockhead);
        fprintf(stderr,
                "[Teleportation] Client-ID candidate %p active=%d.\n",
                blockhead, active ? 1 : 0);
        if (active) return blockhead;
    }

    return nil;
}

typedef enum {
    TPR_BLOCKHEAD_NOT_FOUND = 0,
    TPR_BLOCKHEAD_FOUND = 1,
    TPR_BLOCKHEAD_AMBIGUOUS = 2
} TPR_BlockheadLookupStatus;

static int TPR_CompareStringToCString(id value, const char *text) {
    if (!value || !text || !*text) return 1;

    id wanted = TPR_String(text);
    if (!wanted) return 1;

    SEL compareSel = sel_registerName("caseInsensitiveCompare:");
    IMP compareImp = objc_msg_lookup(value, compareSel);
    if (!compareImp) return 1;

    return (int)((TPR_CompareIMP)compareImp)(value, compareSel, wanted);
}

/*
 * Resolve Blockhead.name, not clientName (which is the owning player's name).
 * Without an owner filter, duplicate names belonging to different client IDs
 * are ambiguous. Multiple same-name Blockheads belonging to one client are
 * resolved by preferring isCurrentlyActiveBlockheadAccordingToNetData.
 */
static TPR_BlockheadLookupStatus TPR_FindBlockheadByName(
    id dynamicWorld, const char *blockheadName, const char *ownerName,
    id *resolvedBlockhead) {
    if (resolvedBlockhead) *resolvedBlockhead = nil;
    if (!dynamicWorld || !blockheadName || !*blockheadName ||
        !resolvedBlockhead) {
        return TPR_BLOCKHEAD_NOT_FOUND;
    }

    id blockheads = TPR_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return TPR_BLOCKHEAD_NOT_FOUND;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return TPR_BLOCKHEAD_NOT_FOUND;

    unsigned long count = ((TPR_CountIMP)countImp)(blockheads, countSel);
    id firstMatch = nil;
    id firstClientID = nil;
    id activeMatch = nil;
    bool multipleOwners = false;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPR_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id name = TPR_ObjectIvar(blockhead, "name");
        if (TPR_CompareStringToCString(name, blockheadName) != 0) continue;

        id clientName = TPR_ObjectIvar(blockhead, "clientName");
        if (ownerName && TPR_CompareStringToCString(clientName, ownerName) != 0)
            continue;

        id candidateClientID = TPR_ObjectIvar(blockhead, "clientID");
        if (!candidateClientID) continue;

        if (!firstMatch) {
            firstMatch = blockhead;
            firstClientID = candidateClientID;
        } else if (!TPR_StringEquals(firstClientID, candidateClientID)) {
            multipleOwners = true;
        }

        bool active = TPR_IsActiveBlockhead(blockhead);
        fprintf(stderr,
                "[Teleportation] Blockhead '%s' owned by '%s' %p active=%d.\n",
                blockheadName,
                clientName && TPR_UTF8(clientName) ? TPR_UTF8(clientName) : "unknown",
                blockhead, active ? 1 : 0);
        if (active && !activeMatch) activeMatch = blockhead;
    }

    if (!firstMatch) return TPR_BLOCKHEAD_NOT_FOUND;
    if (multipleOwners) return TPR_BLOCKHEAD_AMBIGUOUS;

    *resolvedBlockhead = activeMatch ? activeMatch : firstMatch;
    return TPR_BLOCKHEAD_FOUND;
}

static id TPR_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;

    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return nil;

    return ((TPR_ObjectArgIMP)method_getImplementation(method))(server, sel, clientID);
}

static bool TPR_GetSpawnPosition(id world, uint64_t *position) {
    if (!world || !position) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(world), "startPortalPos");
    if (!ivar) return false;

    TPR_IntPair spawn = {0, 0};
    memcpy(&spawn, (char *)world + ivar_getOffset(ivar), sizeof(spawn));

    *position = ((uint64_t)(uint32_t)spawn.y << 32) | (uint32_t)spawn.x;
    return true;
}

static bool TPR_IsConnected(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("connectedClientIDs");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    id connectedIDs = ((TPR_ObjectGetterIMP)method_getImplementation(method))(server, sel);
    if (!connectedIDs) return false;

    SEL containsSel = sel_registerName("containsObject:");
    IMP containsImp = objc_msg_lookup(connectedIDs, containsSel);
    return containsImp &&
        ((TPR_BoolArgIMP)containsImp)(connectedIDs, containsSel, clientID) != 0;
}

static id TPR_RecipientsForClients(id first, id second, id third) {
    id clients[3];
    unsigned long count = 0;
    id candidates[3] = { first, second, third };

    for (unsigned long i = 0; i < 3; i++) {
        id candidate = candidates[i];
        if (!candidate) continue;

        bool duplicate = false;
        for (unsigned long j = 0; j < count; j++) {
            if (TPR_StringEquals(clients[j], candidate)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) clients[count++] = candidate;
    }

    if (count == 0) return nil;
    Class arrayClass = objc_getClass("NSArray");
    if (!arrayClass) return nil;
    SEL sel = sel_registerName("arrayWithObjects:count:");
    Method method = class_getClassMethod(arrayClass, sel);
    if (!method) return nil;
    IMP imp = method_getImplementation(method);
    return imp ? ((TPR_ArrayWithObjectsCountIMP)imp)(
        (id)arrayClass, sel, clients, count
    ) : nil;
}

static void TPR_SendMessage(id server, const char *message) {
    if (!message) return;
    fprintf(stderr, "%s\n", message);
    if (!server || !TPR_RealChat || !TPR_MessageRecipients) return;

    id text = TPR_String(message);
    if (text) {
        TPR_RealChat(
            server,
            sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
            text,
            1,
            TPR_MessageRecipients
        );
    }
}

static bool TPR_GetBlockheadPosition(id blockhead, TPR_IntPair *position) {
    if (!blockhead || !position) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(blockhead), "pos");
    if (!ivar) return false;

    memcpy(position, (char *)blockhead + ivar_getOffset(ivar), sizeof(*position));
    return true;
}

static bool TPR_CallNativeTeleport(id blockhead, uint64_t packedPosition) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("teleportToPos:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr, "[Teleportation] Blockhead.teleportToPos: method not found on %s.\n",
                class_getName(object_getClass(blockhead)));
        return false;
    }

    IMP imp = method_getImplementation(method);
    if (!imp) return false;

    /*
     * Binary method encoding: C24@0:8{?=ii}16.
     * C is the one-byte BOOL return; {?=ii} is the two-int position pair.
     */
    TPR_IntPair destination = {
        (int32_t)(uint32_t)(packedPosition & UINT64_C(0xffffffff)),
        (int32_t)(uint32_t)(packedPosition >> 32)
    };

    TPR_IntPair before = {0, 0};
    if (TPR_GetBlockheadPosition(blockhead, &before) &&
        before.x == destination.x && before.y == destination.y) {
        fprintf(stderr,
                "[Teleportation] Blockhead is already at destination (%d, %d); treating this as an already-completed teleport.\n",
                destination.x, destination.y);
        return true;
    }

    const char *encoding = method_getTypeEncoding(method);
    fprintf(stderr,
            "[Teleportation] Calling teleportToPos: (%d, %d), encoding=%s.\n",
            destination.x, destination.y, encoding ? encoding : "unknown");

    unsigned char success = ((TPR_TeleportIMP)imp)(blockhead, sel, destination);
    if (!success) {
        fprintf(stderr,
                "[Teleportation] Native teleport rejected destination (%d, %d).\n",
                destination.x, destination.y);
        return false;
    }

    TPR_IntPair actual = {0, 0};
    if (!TPR_GetBlockheadPosition(blockhead, &actual)) {
        fprintf(stderr,
                "[Teleportation] Native method returned success but Blockhead.pos could not be read.\n");
        return false;
    }

    fprintf(stderr,
            "[Teleportation] Native method returned success; Blockhead.pos is (%d, %d).\n",
            actual.x, actual.y);

    if (actual.x != destination.x || actual.y != destination.y) {
        fprintf(stderr,
                "[Teleportation] Position verification failed: expected (%d, %d), found (%d, %d).\n",
                destination.x, destination.y, actual.x, actual.y);
        return false;
    }

    return true;
}

static bool TPR_SaveBlockheads(id dynamicWorld) {
    if (!dynamicWorld) {
        fprintf(stderr, "[Teleportation] Cannot save Blockheads: DynamicWorld is null.\n");
        return false;
    }

    SEL sel = sel_registerName("saveBlockheads");
    Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
    if (!method) {
        fprintf(stderr,
                "[Teleportation] DynamicWorld.saveBlockheads is unavailable on %s.\n",
                class_getName(object_getClass(dynamicWorld)));
        return false;
    }

    const char *encoding = method_getTypeEncoding(method);
    if (method_getNumberOfArguments(method) != 2 ||
        !encoding || encoding[0] != 'v') {
        fprintf(stderr,
                "[Teleportation] Unexpected saveBlockheads signature: %s.\n",
                encoding ? encoding : "unknown");
        return false;
    }

    ((TPR_VoidIMP)method_getImplementation(method))(dynamicWorld, sel);
    fprintf(stderr,
            "[Teleportation] Called DynamicWorld.saveBlockheads on %p.\n",
            dynamicWorld);
    return true;
}

static bool TPR_SendNetUpdate(id dynamicWorld, id blockhead) {
    if (!dynamicWorld || !blockhead) return false;

    SEL sel = sel_registerName("sendNetDataIfNeededForObject:isCreation:");
    Method method = class_getInstanceMethod(object_getClass(dynamicWorld), sel);
    if (!method) {
        fprintf(stderr,
                "[Teleportation] DynamicWorld.sendNetDataIfNeededForObject:isCreation: is unavailable.\n");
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
            "[Teleportation] Network-send method encoding=%s valid=%d.\n",
            encoding ? encoding : "unknown", valid ? 1 : 0);

    free(returnType);
    free(objectType);
    free(creationType);

    if (!valid) return false;

    typedef void (*TPR_SendNetDataIMP)(id, SEL, id, unsigned char);
    ((TPR_SendNetDataIMP)method_getImplementation(method))(
        dynamicWorld, sel, blockhead, 0
    );

    fprintf(stderr,
            "[Teleportation] Requested normal network update for Blockhead %p.\n",
            blockhead);

    SEL clientUpdateSel = sel_registerName("updateNetDataForClient:");
    Method clientUpdateMethod = class_getInstanceMethod(
        object_getClass(blockhead), clientUpdateSel
    );
    const char *clientUpdateEncoding = clientUpdateMethod
        ? method_getTypeEncoding(clientUpdateMethod) : NULL;
    fprintf(stderr,
            "[Teleportation] Blockhead.updateNetDataForClient: candidate encoding=%s.\n",
            clientUpdateEncoding ? clientUpdateEncoding : "unavailable");
    return true;
}

static bool TPR_ScheduleSelector(id server, const char *selectorName,
                                 IMP callback, id object, double delay);
static bool TPR_DisconnectForReconnect(id server, id clientID);

static bool TPR_GetServerControlState(id blockhead, bool *enabled) {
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

    *enabled = ((TPR_BoolGetterIMP)method_getImplementation(method))(
        blockhead, sel
    ) != 0;
    return true;
}

static bool TPR_SetServerControlled(id blockhead, bool enabled) {
    if (!blockhead) return false;

    SEL sel = sel_registerName("setIsClientBlockheadBeingControlledByServer:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) {
        fprintf(stderr,
                "[Teleportation] Server-control setter unavailable on %s.\n",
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
            "[Teleportation] Server-control setter encoding=%s valid=%d value=%d.\n",
            encoding ? encoding : "unknown", valid ? 1 : 0, enabled ? 1 : 0);
    free(returnType);
    free(valueType);
    if (!valid) return false;

    ((TPR_BoolSetterIMP)method_getImplementation(method))(
        blockhead, sel, enabled ? 1 : 0
    );

    bool actual = false;
    if (TPR_GetServerControlState(blockhead, &actual)) {
        fprintf(stderr,
                "[Teleportation] Server-control readback=%d expected=%d.\n",
                actual ? 1 : 0, enabled ? 1 : 0);
    } else {
        fprintf(stderr,
                "[Teleportation] Server-control getter unavailable for readback.\n");
    }
    return true;
}

static void TPR_RestoreControlAfterDelay(id server, SEL selector, id blockhead) {
    (void)server;
    (void)selector;

    TPR_IntPair position = {0, 0};
    bool hasPosition = TPR_GetBlockheadPosition(blockhead, &position);
    bool serverControlled = false;
    bool hasControlState = TPR_GetServerControlState(blockhead, &serverControlled);
    fprintf(stderr,
            "[Teleportation] Two-second check before restoring control: pos=%s(%d,%d) server-controlled=%s%d.\n",
            hasPosition ? "" : "unavailable ",
            position.x, position.y,
            hasControlState ? "" : "unavailable ",
            hasControlState ? (serverControlled ? 1 : 0) : -1);

    if (TPR_SetServerControlled(blockhead, false)) {
        fprintf(stderr,
                "[Teleportation] Restored client control after temporary server authority.\n");
    }
}

static id TPR_FindBlockheadInCollection(id collection, id clientID,
                                       const char *playerName) {
    if (!collection) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(collection, countSel);
    IMP indexImp = objc_msg_lookup(collection, indexSel);
    if (!countImp || !indexImp) return nil;

    id wanted = playerName && *playerName ? TPR_String(playerName) : nil;
    SEL compareSel = sel_registerName("caseInsensitiveCompare:");
    id firstClientMatch = nil;
    id firstNameMatch = nil;
    unsigned long count = ((TPR_CountIMP)countImp)(collection, countSel);
    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPR_ObjectAtIndexIMP)indexImp)(collection, indexSel, i);
        if (!blockhead) continue;

        id blockheadClientID = TPR_ObjectIvar(blockhead, "clientID");
        bool clientMatch = clientID &&
            TPR_StringEquals(blockheadClientID, clientID);

        bool nameMatch = false;
        if (wanted) {
            id name = TPR_ObjectIvar(blockhead, "clientName");
            if (name) {
                IMP compareImp = objc_msg_lookup(name, compareSel);
                nameMatch = compareImp &&
                    ((TPR_CompareIMP)compareImp)(name, compareSel, wanted) == 0;
            }
        }

        bool active = TPR_IsActiveBlockhead(blockhead);
        if (clientMatch && active) return blockhead;
        if (nameMatch && active) return blockhead;

        if (clientMatch && !firstClientMatch) firstClientMatch = blockhead;
        if (nameMatch && !firstNameMatch) firstNameMatch = blockhead;
    }

    return firstClientMatch ? firstClientMatch : firstNameMatch;
}

static id TPR_FindBlockheadAfterDisconnect(id dynamicWorld, id clientID,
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

        id collection = ((TPR_ObjectGetterIMP)method_getImplementation(method))(
            dynamicWorld, sel
        );
        id found = TPR_FindBlockheadInCollection(collection, clientID, playerName);
        fprintf(stderr,
                "[Teleportation] Post-disconnect search %s: collection=%p class=%s result=%p.\n",
                selectors[i], collection,
                collection ? class_getName(object_getClass(collection)) : "nil",
                found);
        if (found) return found;
    }

    id netBlockheads = TPR_ObjectIvar(dynamicWorld, "netBlockheads");
    id found = TPR_FindBlockheadInCollection(netBlockheads, clientID, playerName);
    fprintf(stderr,
            "[Teleportation] Post-disconnect fallback netBlockheads=%p result=%p.\n",
            netBlockheads, found);
    return found;
}

static bool TPR_ScheduleSelector(id server, const char *selectorName,
                                 IMP callback, id object, double delay) {
    if (!server || !selectorName || !callback) return false;

    Class cls = object_getClass(server);
    SEL callbackSel = sel_registerName(selectorName);
    Method callbackMethod = class_getInstanceMethod(cls, callbackSel);
    if (!callbackMethod) {
        if (!class_addMethod(cls, callbackSel, callback, "v@:@")) {
            fprintf(stderr,
                    "[Teleportation] Could not register callback %s.\n",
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
                "[Teleportation] Invalid performSelector:withObject:afterDelay: signature.\n");
        return false;
    }

    typedef void (*TPR_PerformAfterDelayIMP)(id, SEL, SEL, id, double);
    ((TPR_PerformAfterDelayIMP)method_getImplementation(performMethod))(
        server, performSel, callbackSel, object, delay
    );
    return true;
}

static bool TPR_ReadUInt64Ivar(id object, const char *name, uint64_t *value) {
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

    fprintf(stderr, "[Teleportation] Ivar %s has unsupported ID encoding %s.\n",
            name, encoding ? encoding : "unavailable");
    return false;
}

static id TPR_CreateFoundationData(const void *bytes, size_t length,
                                   bool mutableData) {
    if (!bytes || !length || length > ULONG_MAX) return nil;
    Class cls = objc_getClass(mutableData ? "NSMutableData" : "NSData");
    if (!cls) return nil;
    SEL sel = sel_registerName("dataWithBytes:length:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TPR_DataFactoryIMP)imp)(
        (id)cls, sel, bytes, (unsigned long)length
    ) : nil;
}

static bool TPR_GetFoundationDataBytes(id data, const void **bytes,
                                       size_t *length) {
    if (!data || !bytes || !length) return false;
    SEL bytesSel = sel_registerName("bytes");
    SEL lengthSel = sel_registerName("length");
    IMP bytesImp = objc_msg_lookup(data, bytesSel);
    IMP lengthImp = objc_msg_lookup(data, lengthSel);
    if (!bytesImp || !lengthImp) return false;
    *bytes = ((TPR_DataBytesIMP)bytesImp)(data, bytesSel);
    *length = (size_t)((TPR_DataLengthIMP)lengthImp)(data, lengthSel);
    return *bytes != NULL && *length > 0;
}

static bool TPR_Gunzip(const unsigned char *input, size_t inputLength,
                       unsigned char **output, size_t *outputLength) {
    if (!input || !inputLength || !output || !outputLength ||
        inputLength > UINT_MAX || inputLength > 128U * 1024U * 1024U)
        return false;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = inflateInit2(&stream, MAX_WBITS + 16);
    if (status != Z_OK) {
        fprintf(stderr, "[Teleportation] inflateInit2 failed: %d.\n", status);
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
                "[Teleportation] Gzip decompression failed: status=%d input=%zu output=%zu.\n",
                status, inputLength, produced);
        free(buffer);
        return false;
    }

    *output = buffer;
    *outputLength = produced;
    return true;
}

static bool TPR_Gzip(const unsigned char *input, size_t inputLength,
                     unsigned char **output, size_t *outputLength) {
    if (!input || !inputLength || !output || !outputLength ||
        inputLength > UINT_MAX || inputLength > 128U * 1024U * 1024U)
        return false;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                              MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY);
    if (status != Z_OK) {
        fprintf(stderr, "[Teleportation] deflateInit2 failed: %d.\n", status);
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
                "[Teleportation] Gzip compression failed: status=%d input=%zu output=%zu.\n",
                status, inputLength, produced);
        free(buffer);
        return false;
    }

    *output = buffer;
    *outputLength = produced;
    return true;
}

static id TPR_ParsePropertyList(const unsigned char *bytes, size_t length,
                                unsigned long *format) {
    if (!bytes || !length || length > ULONG_MAX) return nil;
    Class cls = objc_getClass("NSPropertyListSerialization");
    if (!cls) return nil;

    SEL sel = sel_registerName("propertyListWithData:options:format:error:");
    Method method = class_getClassMethod(cls, sel);
    if (!method || method_getNumberOfArguments(method) != 6) {
        fprintf(stderr, "[Teleportation] Plist parser unavailable.\n");
        return nil;
    }

    id data = TPR_CreateFoundationData(bytes, length, false);
    if (!data) return nil;

    unsigned long parsedFormat = 0;
    id error = nil;
    id result = ((TPR_ParsePropertyListIMP)method_getImplementation(method))(
        (id)cls, sel, data, 2, &parsedFormat, &error
    );
    if (!result) {
        const char *description = TPR_UTF8(error);
        fprintf(stderr, "[Teleportation] Plist parse failed: %s.\n",
                description ? description : "unknown Foundation error");
        return nil;
    }
    if (format) *format = parsedFormat;
    return result;
}

static id TPR_SerializePropertyList(id propertyList, unsigned long format) {
    if (!propertyList) return nil;
    Class cls = objc_getClass("NSPropertyListSerialization");
    if (!cls) return nil;

    SEL sel = sel_registerName("dataWithPropertyList:format:options:error:");
    Method method = class_getClassMethod(cls, sel);
    if (!method || method_getNumberOfArguments(method) != 6) {
        fprintf(stderr, "[Teleportation] Plist writer unavailable.\n");
        return nil;
    }

    id error = nil;
    id result = ((TPR_SerializePropertyListIMP)method_getImplementation(method))(
        (id)cls, sel, propertyList, format, 0, &error
    );
    if (!result) {
        const char *description = TPR_UTF8(error);
        fprintf(stderr, "[Teleportation] Plist serialisation failed: %s.\n",
                description ? description : "unknown Foundation error");
    }
    return result;
}

static id TPR_DictionaryValue(id dictionary, id key) {
    if (!dictionary || !key) return nil;
    SEL sel = sel_registerName("objectForKey:");
    Method method = class_getInstanceMethod(object_getClass(dictionary), sel);
    return method ? ((TPR_ObjectArgIMP)method_getImplementation(method))(
        dictionary, sel, key
    ) : nil;
}

static bool TPR_NumberToUInt64(id number, uint64_t *value) {
    if (!number || !value) return false;

    SEL sel = sel_registerName("unsignedLongLongValue");
    Method method = class_getInstanceMethod(object_getClass(number), sel);
    if (method) {
        *value = (uint64_t)((TPR_UInt64ValueIMP)
            method_getImplementation(method))(number, sel);
        return true;
    }

    sel = sel_registerName("longLongValue");
    method = class_getInstanceMethod(object_getClass(number), sel);
    if (!method) return false;

    long long signedValue = ((TPR_Int64ValueIMP)
        method_getImplementation(method))(number, sel);
    if (signedValue < 0) return false;
    *value = (uint64_t)signedValue;
    return true;
}

static id TPR_UnwrapSerializedObject(id object) {
    if (!object) return nil;
    id uniqueKey = TPR_String("uniqueID");
    if (TPR_DictionaryValue(object, uniqueKey)) return object;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    Method countMethod = class_getInstanceMethod(object_getClass(object), countSel);
    Method indexMethod = class_getInstanceMethod(object_getClass(object), indexSel);
    if (!countMethod || !indexMethod) return nil;

    unsigned long count = ((TPR_CountIMP)
        method_getImplementation(countMethod))(object, countSel);
    if (count != 1) return nil;

    id inner = ((TPR_ArrayAtIndexIMP)
        method_getImplementation(indexMethod))(object, indexSel, 0);
    return inner && TPR_DictionaryValue(inner, uniqueKey) ? inner : nil;
}

static id TPR_FindSerializedBlockhead(id propertyList, uint64_t wantedID) {
    id dynamicObjects = TPR_DictionaryValue(
        propertyList, TPR_String("dynamicObjects")
    );
    if (!dynamicObjects) {
        fprintf(stderr, "[Teleportation] Plist has no dynamicObjects key.\n");
        return nil;
    }

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    Method countMethod = class_getInstanceMethod(object_getClass(dynamicObjects),
                                                  countSel);
    Method indexMethod = class_getInstanceMethod(object_getClass(dynamicObjects),
                                                  indexSel);
    if (!countMethod || !indexMethod) {
        fprintf(stderr, "[Teleportation] dynamicObjects is not an array.\n");
        return nil;
    }

    unsigned long count = ((TPR_CountIMP)
        method_getImplementation(countMethod))(dynamicObjects, countSel);
    if (count > 100000) {
        fprintf(stderr, "[Teleportation] Refusing dynamicObjects count %lu.\n",
                count);
        return nil;
    }

    id uniqueKey = TPR_String("uniqueID");
    for (unsigned long i = 0; i < count; i++) {
        id object = ((TPR_ArrayAtIndexIMP)
            method_getImplementation(indexMethod))(dynamicObjects, indexSel, i);
        id candidate = TPR_UnwrapSerializedObject(object);
        if (!candidate) continue;

        uint64_t uniqueID = 0;
        id number = TPR_DictionaryValue(candidate, uniqueKey);
        if (TPR_NumberToUInt64(number, &uniqueID) && uniqueID == wantedID)
            return candidate;
    }

    fprintf(stderr,
            "[Teleportation] Blockhead uniqueID %llu not found in %lu dynamic objects.\n",
            (unsigned long long)wantedID, count);
    return nil;
}

static bool TPR_ReadNumberInt(id dictionary, const char *keyName, int *value) {
    if (!dictionary || !keyName || !value) return false;
    id number = TPR_DictionaryValue(dictionary, TPR_String(keyName));
    if (!number) return false;

    SEL sel = sel_registerName("intValue");
    Method method = class_getInstanceMethod(object_getClass(number), sel);
    if (!method) return false;

    *value = ((TPR_IntValueIMP)method_getImplementation(method))(number, sel);
    return true;
}

static bool TPR_UpdateSerializedBlockhead(id propertyList, uint64_t blockheadID,
                                          int32_t x, int32_t y) {
    id blockhead = TPR_FindSerializedBlockhead(propertyList, blockheadID);
    if (!blockhead) return false;

    SEL setSel = sel_registerName("setObject:forKey:");
    Method setMethod = class_getInstanceMethod(object_getClass(blockhead), setSel);
    if (!setMethod) {
        fprintf(stderr, "[Teleportation] Parsed Blockhead dictionary is immutable.\n");
        return false;
    }

    Class numberClass = objc_getClass("NSNumber");
    if (!numberClass) return false;
    SEL intSel = sel_registerName("numberWithInt:");
    SEL doubleSel = sel_registerName("numberWithDouble:");
    IMP intImp = objc_msg_lookup((id)numberClass, intSel);
    IMP doubleImp = objc_msg_lookup((id)numberClass, doubleSel);
    if (!intImp || !doubleImp) return false;

    id numberX = ((TPR_NumberIntFactoryIMP)intImp)((id)numberClass, intSel, x);
    id numberY = ((TPR_NumberIntFactoryIMP)intImp)((id)numberClass, intSel, y);
    if (!numberX || !numberY) return false;

    int beforeX = 0, beforeY = 0;
    TPR_ReadNumberInt(blockhead, "pos_x", &beforeX);
    TPR_ReadNumberInt(blockhead, "pos_y", &beforeY);

    id posXKey = TPR_String("pos_x");
    id posYKey = TPR_String("pos_y");
    id floatPosKey = TPR_String("floatPos");
    if (!posXKey || !posYKey || !floatPosKey) return false;

    ((TPR_SetObjectObjectIMP)method_getImplementation(setMethod))(
        blockhead, setSel, numberX, posXKey
    );
    ((TPR_SetObjectObjectIMP)method_getImplementation(setMethod))(
        blockhead, setSel, numberY, posYKey
    );

    if (TPR_DictionaryValue(blockhead, floatPosKey)) {
        Class arrayClass = objc_getClass("NSMutableArray");
        if (!arrayClass) return false;
        SEL arraySel = sel_registerName("array");
        IMP arrayImp = objc_msg_lookup((id)arrayClass, arraySel);
        if (!arrayImp) return false;

        id floatArray = ((TPR_ObjectGetterIMP)arrayImp)((id)arrayClass, arraySel);
        if (!floatArray) return false;
        SEL addSel = sel_registerName("addObject:");
        Method addMethod = class_getInstanceMethod(object_getClass(floatArray), addSel);
        if (!addMethod) return false;

        id floatX = ((TPR_NumberDoubleFactoryIMP)doubleImp)(
            (id)numberClass, doubleSel, (double)x
        );
        id floatY = ((TPR_NumberDoubleFactoryIMP)doubleImp)(
            (id)numberClass, doubleSel, (double)y
        );
        if (!floatX || !floatY) return false;

        ((TPR_ArrayAddObjectIMP)method_getImplementation(addMethod))(
            floatArray, addSel, floatX
        );
        ((TPR_ArrayAddObjectIMP)method_getImplementation(addMethod))(
            floatArray, addSel, floatY
        );
        ((TPR_SetObjectObjectIMP)method_getImplementation(setMethod))(
            blockhead, setSel, floatArray, floatPosKey
        );
    }

    int actualX = 0, actualY = 0;
    bool valid = TPR_ReadNumberInt(blockhead, "pos_x", &actualX) &&
                 TPR_ReadNumberInt(blockhead, "pos_y", &actualY) &&
                 actualX == x && actualY == y;
    fprintf(stderr,
            "[Teleportation] Record coordinates: (%d,%d) -> (%d,%d), verified=%d.\n",
            beforeX, beforeY, actualX, actualY, valid ? 1 : 0);
    return valid;
}

static bool TPR_NormalisePlayerUUID(const char *input, char *output,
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

static id TPR_NativeDatabaseDataForKey(id database, id key) {
    if (!database || !key) return nil;
    SEL sel = sel_registerName("dataForKey:");
    Method method = class_getInstanceMethod(object_getClass(database), sel);
    if (!method || method_getNumberOfArguments(method) != 3) {
        fprintf(stderr, "[Teleportation] Database.dataForKey: unavailable or unexpected signature.\n");
        return nil;
    }
    char *returnType = method_copyReturnType(method);
    char *keyType = method_copyArgumentType(method, 2);
    bool valid = returnType && returnType[0] == '@' &&
                 keyType && keyType[0] == '@';
    free(returnType);
    free(keyType);
    if (!valid) {
        const char *encoding = method_getTypeEncoding(method);
        fprintf(stderr, "[Teleportation] Database.dataForKey: unexpected encoding: %s.\n",
                encoding ? encoding : "unavailable");
        return nil;
    }
    return ((TPR_ObjectArgIMP)method_getImplementation(method))(
        database, sel, key
    );
}

static bool TPR_NativeDatabaseSetData(id database, id data, id key) {
    if (!database || !data || !key) return false;
    SEL sel = sel_registerName("setData:forKey:");
    Method method = class_getInstanceMethod(object_getClass(database), sel);
    if (!method || method_getNumberOfArguments(method) != 4) {
        fprintf(stderr, "[Teleportation] Database.setData:forKey: unavailable or unexpected signature.\n");
        return false;
    }
    char *returnType = method_copyReturnType(method);
    char *dataType = method_copyArgumentType(method, 2);
    char *keyType = method_copyArgumentType(method, 3);
    bool objectArguments = dataType && dataType[0] == '@' &&
                           keyType && keyType[0] == '@';
    const char *encoding = method_getTypeEncoding(method);
    bool success = false;
    if (objectArguments && returnType && returnType[0] == 'v') {
        typedef void (*TPR_SetDataForKeyIMP)(id, SEL, id, id);
        ((TPR_SetDataForKeyIMP)method_getImplementation(method))(
            database, sel, data, key
        );
        success = true;
    } else if (objectArguments && returnType &&
               (returnType[0] == 'C' || returnType[0] == 'c' ||
                returnType[0] == 'B')) {
        typedef unsigned char (*TPR_SetDataForKeyBoolIMP)(id, SEL, id, id);
        success = ((TPR_SetDataForKeyBoolIMP)method_getImplementation(method))(
            database, sel, data, key
        ) != 0;
    }
    if (!success) {
        fprintf(stderr, "[Teleportation] Database.setData:forKey: signature validation or write failure (encoding=%s).\n",
                encoding ? encoding : "unavailable");
    }
    free(returnType);
    free(dataType);
    free(keyType);
    return success;
}

static bool TPR_VerifyNativeDatabaseRecord(id database, id key,
                                           const TPR_ReconnectRequest *request) {
    id storedData = TPR_NativeDatabaseDataForKey(database, key);
    const void *rawBytes = NULL;
    size_t rawLength = 0;
    if (!TPR_GetFoundationDataBytes(storedData, &rawBytes, &rawLength) ||
        rawLength > 128U * 1024U * 1024U) {
        fprintf(stderr, "[Teleportation] Native database read-back missing or oversized.\n");
        return false;
    }
    const unsigned char *plistBytes = (const unsigned char *)rawBytes;
    size_t plistLength = rawLength;
    unsigned char *decompressed = NULL;
    bool wasGzip = rawLength >= 2 &&
                   plistBytes[0] == 0x1f && plistBytes[1] == 0x8b;
    if (wasGzip) {
        if (!TPR_Gunzip(plistBytes, rawLength, &decompressed, &plistLength))
            return false;
        plistBytes = decompressed;
    }
    unsigned long format = 0;
    id propertyList = TPR_ParsePropertyList(plistBytes, plistLength, &format);
    free(decompressed);
    if (!propertyList || (format != 100UL && format != 200UL)) {
        fprintf(stderr, "[Teleportation] Native database read-back plist parse failed.\n");
        return false;
    }
    id blockhead = TPR_FindSerializedBlockhead(propertyList, request->blockheadID);
    int actualX = 0, actualY = 0;
    bool valid = blockhead &&
                 TPR_ReadNumberInt(blockhead, "pos_x", &actualX) &&
                 TPR_ReadNumberInt(blockhead, "pos_y", &actualY) &&
                 actualX == request->x && actualY == request->y;
    fprintf(stderr,
            "[Teleportation] Native database read-back: expected=(%d,%d) actual=(%d,%d) verified=%d.\n",
            request->x, request->y, actualX, actualY, valid ? 1 : 0);
    return valid;
}

/*
 * Database.getTransaction reuses DatabaseEnvironment.bulkTransaction when
 * active. Database.finishTransaction does not commit that shared transaction;
 * the world's normal bulk-save lifecycle owns the commit.
 */
static int TPR_UpdateBlockheadRecordInNativeDatabase(
    id world, const TPR_ReconnectRequest *request) {
    id database = TPR_ObjectIvar(world, "mainDatabase");
    if (!database) {
        fprintf(stderr, "[Teleportation] World.mainDatabase unavailable.\n");
        return 0;
    }
    id nameObject = TPR_ObjectIvar(database, "name");
    const char *databaseName = TPR_UTF8(nameObject);
    if (!databaseName || strcmp(databaseName, "main") != 0) {
        fprintf(stderr, "[Teleportation] Refusing DB name '%s'; expected main.\n",
                databaseName ? databaseName : "unavailable");
        return 0;
    }
    id environmentObject = TPR_ObjectIvar(database, "databaseEnvironment");
    if (!environmentObject)
        environmentObject = TPR_ObjectIvar(world, "databaseEnvironment");
    if (!environmentObject) {
        fprintf(stderr, "[Teleportation] DatabaseEnvironment unavailable.\n");
        return 0;
    }
    id pathObject = TPR_ObjectIvar(environmentObject, "environmentDirectoryPath");
    const char *databasePath = TPR_UTF8(pathObject);
    if (!databasePath || !strstr(databasePath, "world_db")) {
        fprintf(stderr, "[Teleportation] Refusing non-world_db environment: %s.\n",
                databasePath ? databasePath : "unavailable");
        return 0;
    }

    char uuid[65];
    if (!TPR_NormalisePlayerUUID(request->playerUUID, uuid, sizeof(uuid))) {
        fprintf(stderr, "[Teleportation] Invalid player UUID in request.\n");
        return 0;
    }
    char keyBuffer[96];
    int keyLength = snprintf(keyBuffer, sizeof(keyBuffer), "%s_blockheads", uuid);
    if (keyLength <= 0 || (size_t)keyLength >= sizeof(keyBuffer)) return 0;
    id key = TPR_String(keyBuffer);
    if (!key) {
        fprintf(stderr, "[Teleportation] Could not construct native database key.\n");
        return 0;
    }

    fprintf(stderr,
            "[Teleportation] Native Database API: name=%s path=%s bulkTransaction=%s.\n",
            databaseName, databasePath,
            TPR_ObjectIvar(environmentObject, "bulkTransaction")
                ? "active" : "inactive");

    id storedData = TPR_NativeDatabaseDataForKey(database, key);
    const void *rawBytes = NULL;
    size_t rawLength = 0;
    if (!TPR_GetFoundationDataBytes(storedData, &rawBytes, &rawLength)) {
        fprintf(stderr, "[Teleportation] Database.dataForKey: could not read %s.\n",
                keyBuffer);
        return 0;
    }
    if (rawLength > 128U * 1024U * 1024U) {
        fprintf(stderr, "[Teleportation] Blockhead record too large: %zu bytes.\n",
                rawLength);
        return 0;
    }

    const unsigned char *raw = (const unsigned char *)rawBytes;
    bool wasGzip = rawLength >= 2 && raw[0] == 0x1f && raw[1] == 0x8b;
    unsigned char *plistBytes = NULL;
    size_t plistLength = 0;
    if (wasGzip) {
        if (!TPR_Gunzip(raw, rawLength, &plistBytes, &plistLength))
            return 0;
    } else {
        plistBytes = malloc(rawLength);
        if (!plistBytes) return 0;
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
        fprintf(stderr, "[Teleportation] Unsupported plist header: %02x %02x %02x %02x.\n",
                plistLength > 0 ? plistBytes[0] : 0,
                plistLength > 1 ? plistBytes[1] : 0,
                plistLength > 2 ? plistBytes[2] : 0,
                plistLength > 3 ? plistBytes[3] : 0);
        free(plistBytes);
        return 0;
    }
    unsigned long format = 0;
    id propertyList = TPR_ParsePropertyList(plistBytes, plistLength, &format);
    free(plistBytes);
    if (!propertyList) return 0;
    unsigned long expectedFormat = binaryPlist ? 200UL : 100UL;
    if (format != expectedFormat) {
        fprintf(stderr, "[Teleportation] Unexpected plist format %lu.\n", format);
        return 0;
    }
    if (!TPR_UpdateSerializedBlockhead(propertyList, request->blockheadID,
                                       request->x, request->y))
        return 0;

    id serialisedData = TPR_SerializePropertyList(propertyList, format);
    const void *serialisedBytes = NULL;
    size_t serialisedLength = 0;
    if (!TPR_GetFoundationDataBytes(serialisedData, &serialisedBytes,
                                    &serialisedLength)) {
        fprintf(stderr, "[Teleportation] Could not obtain serialised plist bytes.\n");
        return 0;
    }

    unsigned char *storedBytes = NULL;
    size_t storedLength = 0;
    if (wasGzip) {
        if (!TPR_Gzip(serialisedBytes, serialisedLength,
                      &storedBytes, &storedLength))
            return 0;
    } else {
        storedBytes = malloc(serialisedLength);
        if (!storedBytes) return 0;
        memcpy(storedBytes, serialisedBytes, serialisedLength);
        storedLength = serialisedLength;
    }
    id replacementData = TPR_CreateFoundationData(storedBytes, storedLength, false);
    free(storedBytes);
    if (!replacementData) {
        fprintf(stderr, "[Teleportation] Could not create NSData for native database write.\n");
        return 0;
    }

    bool bulkTransactionActive =
        TPR_ObjectIvar(environmentObject, "bulkTransaction") != nil;
    if (!TPR_NativeDatabaseSetData(database, replacementData, key))
        return 0;
    if (!TPR_VerifyNativeDatabaseRecord(database, key, request)) {
        fprintf(stderr,
                "[Teleportation] Native Database.setData:forKey: read-back did not verify.\n");
        return 0;
    }

    fprintf(stderr,
            "[Teleportation] Native Database API updated %s: Blockhead %llu -> (%d,%d), %zu bytes; read-back verified; bulk transaction %s.\n",
            keyBuffer, (unsigned long long)request->blockheadID,
            request->x, request->y, storedLength,
            bulkTransactionActive ? "owned by World" : "committed independently");
    return 1;
}

static id TPR_CreateReconnectRequest(const char *playerUUID,
                                     const char *playerName,
                                     uint64_t blockheadID,
                                     int32_t x, int32_t y) {
    if (!playerUUID || !*playerUUID || !blockheadID) return nil;

    TPR_ReconnectRequest request;
    memset(&request, 0, sizeof(request));
    request.magic = TPR_RECONNECT_REQUEST_MAGIC;
    request.blockheadID = blockheadID;
    request.x = x;
    request.y = y;
    snprintf(request.playerUUID, sizeof(request.playerUUID), "%s", playerUUID);
    snprintf(request.playerName, sizeof(request.playerName), "%s",
             playerName && *playerName ? playerName : "Player");

    id data = TPR_CreateFoundationData(&request, sizeof(request), true);
    if (!data) return nil;

    SEL retainSel = sel_registerName("retain");
    IMP retainImp = objc_msg_lookup(data, retainSel);
    if (!retainImp) return nil;
    ((TPR_ObjectGetterIMP)retainImp)(data, retainSel);
    return data;
}

static TPR_ReconnectRequest *TPR_GetReconnectRequest(id object) {
    if (!object) return NULL;

    SEL bytesSel = sel_registerName("mutableBytes");
    SEL lengthSel = sel_registerName("length");
    IMP bytesImp = objc_msg_lookup(object, bytesSel);
    IMP lengthImp = objc_msg_lookup(object, lengthSel);
    if (!bytesImp || !lengthImp) return NULL;

    unsigned long length = ((TPR_DataLengthIMP)lengthImp)(object, lengthSel);
    if (length != sizeof(TPR_ReconnectRequest)) return NULL;

    TPR_ReconnectRequest *request = ((TPR_DataMutableBytesIMP)
        bytesImp)(object, bytesSel);
    if (!request || request->magic != TPR_RECONNECT_REQUEST_MAGIC)
        return NULL;
    return request;
}

static void TPR_ReleaseReconnectRequest(id object) {
    if (!object) return;
    SEL sel = sel_registerName("release");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TPR_ObjectGetterIMP)imp)(object, sel);
}

/* -1 means the connection state cannot be checked; 0 disconnected; 1 connected. */
static int TPR_GetConnectionState(id server, id clientID) {
    if (!server || !clientID) return -1;

    SEL listSel = sel_registerName("connectedClientIDs");
    Method listMethod = class_getInstanceMethod(object_getClass(server), listSel);
    if (!listMethod || method_getNumberOfArguments(listMethod) != 2)
        return -1;

    char *returnType = method_copyReturnType(listMethod);
    bool listValid = returnType && returnType[0] == '@';
    free(returnType);
    if (!listValid) return -1;

    id connectedIDs = ((TPR_ObjectGetterIMP)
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

    return ((TPR_BoolArgIMP)method_getImplementation(containsMethod))(
        connectedIDs, containsSel, clientID
    ) ? 1 : 0;
}

static void TPR_CommitTeleportAfterDisconnect(id server, SEL selector,
                                              id requestObject);

static void TPR_WaitForDisconnect(id server, SEL selector, id requestObject) {
    (void)selector;
    id pool = TPR_CreatePool();
    TPR_ReconnectRequest *request = TPR_GetReconnectRequest(requestObject);
    if (!request) {
        fprintf(stderr, "[Teleportation] Invalid pending reconnect request.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    if (!request->kickIssued) {
        fprintf(stderr,
                "[Teleportation] Disconnect was not issued; cancelling pending teleport.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    id clientID = TPR_String(request->playerUUID);
    int connectionState = TPR_GetConnectionState(server, clientID);
    if (connectionState < 0) {
        fprintf(stderr,
                "[Teleportation] Cannot verify connection state; refusing to write while disconnect status is unknown.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }
    if (connectionState == 1) {
        request->attempts++;
        if (request->attempts >= 150) {
            fprintf(stderr,
                    "[Teleportation] %s still connected after 15 seconds; aborting.\n",
                    request->playerName);
            TPR_ReleaseReconnectRequest(requestObject);
            TPR_DrainPool(pool);
            return;
        }
        if (!TPR_ScheduleSelector(server, "tpmod_waitForReconnectDisconnect:",
                                  (IMP)TPR_WaitForDisconnect,
                                  requestObject, 0.1)) {
            fprintf(stderr, "[Teleportation] Disconnect poll reschedule failed.\n");
            TPR_ReleaseReconnectRequest(requestObject);
        }
        TPR_DrainPool(pool);
        return;
    }

    fprintf(stderr,
            "[Teleportation] Confirmed %s disconnected; waiting 250ms for server cleanup.\n",
            request->playerName);
    if (!TPR_ScheduleSelector(server, "tpmod_commitReconnectTeleport:",
                              (IMP)TPR_CommitTeleportAfterDisconnect,
                              requestObject, 0.25)) {
        fprintf(stderr, "[Teleportation] Could not schedule database update.\n");
        TPR_ReleaseReconnectRequest(requestObject);
    }
    TPR_DrainPool(pool);
}

static void TPR_CommitTeleportAfterDisconnect(id server, SEL selector,
                                              id requestObject) {
    (void)selector;
    id pool = TPR_CreatePool();
    TPR_ReconnectRequest *request = TPR_GetReconnectRequest(requestObject);
    if (!request) {
        fprintf(stderr, "[Teleportation] Invalid pending request in database callback.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    id clientID = TPR_String(request->playerUUID);
    int connectionState = TPR_GetConnectionState(server, clientID);
    if (connectionState != 0) {
        fprintf(stderr,
                "[Teleportation] Connection state is %s before database write; refusing to race a live/unknown session.\n",
                connectionState > 0 ? "connected" : "unknown");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    int result = TPR_UpdateBlockheadRecordInNativeDatabase(
        TPR_GetWorld(server), request
    );
    if (result == 1) {
        fprintf(stderr,
                "[Teleportation] Record updated through native Database API for %s at (%d,%d).\n",
                request->playerName, request->x, request->y);
    } else {
        fprintf(stderr,
                "[Teleportation] Native database update failed for %s; see diagnostics above.\n",
                request->playerName);
    }

    TPR_ReleaseReconnectRequest(requestObject);
    TPR_DrainPool(pool);
}

static bool TPR_DisconnectForReconnect(id server, id clientID) {
    if (!server || !clientID) return false;

    SEL sel = sel_registerName("delayedDisconnectPlayerDueToKickWithID:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) {
        fprintf(stderr,
                "[Teleportation] Native delayed-disconnect selector unavailable.\n");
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
        fprintf(stderr, "[Teleportation] Unexpected native kick signature: %s.\n",
                encoding ? encoding : "unknown");
        return false;
    }

    ((TPR_VoidObjectIMP)method_getImplementation(method))(server, sel, clientID);
    fprintf(stderr, "[Teleportation] Native kick issued immediately for %s.\n",
            TPR_UTF8(clientID) ? TPR_UTF8(clientID) : "unknown");
    return true;
}


/* Five-second warning, followed by disconnect and a native database update. */
static void TPR_BeginDelayedDisconnect(id server, SEL selector, id requestObject) {
    (void)selector;
    id pool = TPR_CreatePool();
    TPR_ReconnectRequest *request = TPR_GetReconnectRequest(requestObject);
    if (!request) {
        fprintf(stderr, "[Teleportation] Invalid delayed teleport request.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    id clientID = TPR_String(request->playerUUID);
    int connectionState = TPR_GetConnectionState(server, clientID);
    if (connectionState != 1) {
        fprintf(stderr,
                "[Teleportation] %s is no longer connected after the 5-second delay; cancelling.\n",
                request->playerName);
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    if (!TPR_ScheduleSelector(server, "tpmod_waitForReconnectDisconnect:",
                               (IMP)TPR_WaitForDisconnect, requestObject, 0.1)) {
        fprintf(stderr,
                "[Teleportation] Could not schedule disconnect polling; player was not kicked.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        TPR_DrainPool(pool);
        return;
    }

    if (!TPR_DisconnectForReconnect(server, clientID)) {
        fprintf(stderr, "[Teleportation] Native disconnect failed for %s.\n",
                request->playerName);
        request->kickIssued = 0;
        TPR_DrainPool(pool);
        return;
    }

    request->kickIssued = 1;
    fprintf(stderr,
            "[Teleportation] Disconnect issued for %s; waiting for cleanup before native database update.\n",
            request->playerName);
    TPR_DrainPool(pool);
}

static bool TPR_QueuePersistedTeleport(id server, id clientID,
                                       const char *playerName,
                                       uint64_t blockheadID,
                                       int32_t x, int32_t y) {
    const char *rawUUID = TPR_UTF8(clientID);
    if (!server || !clientID || !rawUUID || !blockheadID) return false;
    char uuid[65];
    if (!TPR_NormalisePlayerUUID(rawUUID, uuid, sizeof(uuid))) {
        fprintf(stderr, "[Teleportation] Invalid player UUID: %s.\n", rawUUID);
        return false;
    }

    id requestObject = TPR_CreateReconnectRequest(uuid, playerName, blockheadID, x, y);
    if (!requestObject) {
        fprintf(stderr, "[Teleportation] Could not allocate teleport request.\n");
        return false;
    }

    if (!TPR_ScheduleSelector(server, "tpmod_beginReconnectTeleport:",
                              (IMP)TPR_BeginDelayedDisconnect, requestObject, 5.0)) {
        fprintf(stderr,
                "[Teleportation] Could not schedule the 5-second teleport delay.\n");
        TPR_ReleaseReconnectRequest(requestObject);
        return false;
    }

    char message[280];
    snprintf(message, sizeof(message),
             "[Teleport] %s will be teleported to (%d, %d) in 5 seconds. You will be disconnected; rejoin to arrive there.",
             playerName && *playerName ? playerName : "Player", (int)x, (int)y);
    TPR_SendMessage(server, message);
    fprintf(stderr,
            "[Teleportation] Queued player=%s uuid=%s blockheadID=%llu destination=(%d,%d); disconnect in 5 seconds.\n",
            playerName && *playerName ? playerName : "Player",
            uuid, (unsigned long long)blockheadID, (int)x, (int)y);
    return true;
}

static bool TP_QueueTeleport(id server, id world, id target,
                             uint64_t destination, const char *playerName) {
    (void)world;
    if (!server || !target) return false;
    id clientID = TP_ObjectIvar(target, "clientID");
    uint64_t blockheadID = 0;
    if (!clientID || !TPR_ReadUInt64Ivar(target, "uniqueID", &blockheadID) ||
        blockheadID == 0) {
        TPR_SendMessage(server,
            "[Teleport] Could not capture the target player's persistent identity. No disconnect was issued.");
        fprintf(stderr,
                "[Teleportation] Missing clientID or uniqueID for teleport target.\n");
        return false;
    }

    int32_t x = 0, y = 0;
    TP_UnpackPosition(destination, &x, &y);
    if (!TPR_QueuePersistedTeleport(server, clientID, playerName, blockheadID, x, y)) {
        TPR_SendMessage(server,
            "[Teleport] Could not queue the teleport. No disconnect was issued.");
        return false;
    }
    return true;
}


static void TP_ShowUsage(id server) {
    TPR_SendMessage(server,
        "[Teleport] /tp self|Blockhead|Player/Blockhead destination | /tp self|Blockhead|Player/Blockhead X Y. Destinations: self, spawn, or a Blockhead selector.");
}

/* The Coordinates mod exposes this marker only; no coordinate values are read. */
static bool TP_CoordinatesModEnabled(void) {
    TP_CoordinatesEnabledIMP check =
        (TP_CoordinatesEnabledIMP)dlsym(RTLD_DEFAULT, "BH_Coordinates_IsEnabled");
    return check && check() == 1;
}

static void TP_ShowListUsage(id server) {
    TPR_SendMessage(server,
        "[Teleport] /listblockheads self|Player");
}

static bool TP_IsCommand(const char *raw, const char *commandName) {
    if (!raw || !commandName) return false;
    size_t length = strlen(commandName);
    return strncasecmp(raw, commandName, length) == 0 &&
           (raw[length] == '\0' || isspace((unsigned char)raw[length]));
}

/*
 * Selector grammar:
 *   self
 *   BlockheadName
 *   PlayerName/BlockheadName
 *
 * Slash-qualified selectors are split in-place. A bare token is always
 * interpreted as a Blockhead name; it is never treated as a player name.
 */
static bool TP_ParseBlockheadSelector(char *selector,
                                      const char **ownerName,
                                      const char **blockheadName,
                                      bool *isSelf) {
    if (ownerName) *ownerName = NULL;
    if (blockheadName) *blockheadName = NULL;
    if (isSelf) *isSelf = false;
    if (!selector || !*selector || !ownerName || !blockheadName || !isSelf)
        return false;

    if (strcasecmp(selector, "self") == 0) {
        *isSelf = true;
        return true;
    }

    char *slash = strchr(selector, '/');
    if (slash) {
        if (slash == selector || !slash[1] || strchr(slash + 1, '/'))
            return false;
        *slash = '\0';
        *ownerName = selector;
        *blockheadName = slash + 1;
        return true;
    }

    *blockheadName = selector;
    return true;
}

static id TP_ResolveSelector(id dynamicWorld, char *selector,
                             id senderClientID,
                             const char **resolvedOwnerName,
                             bool *resolvedSelf,
                             TPR_BlockheadLookupStatus *status) {
    const char *ownerName = NULL;
    const char *blockheadName = NULL;
    bool isSelf = false;
    if (resolvedOwnerName) *resolvedOwnerName = NULL;
    if (resolvedSelf) *resolvedSelf = false;
    if (status) *status = TPR_BLOCKHEAD_NOT_FOUND;

    if (!TP_ParseBlockheadSelector(selector, &ownerName, &blockheadName,
                                   &isSelf))
        return nil;

    if (isSelf) {
        if (resolvedSelf) *resolvedSelf = true;
        id active = TPR_FindActiveBlockhead(dynamicWorld, senderClientID);
        if (active && status) *status = TPR_BLOCKHEAD_FOUND;
        return active;
    }

    id blockhead = nil;
    TPR_BlockheadLookupStatus lookup = TPR_FindBlockheadByName(
        dynamicWorld, blockheadName, ownerName, &blockhead
    );
    if (status) *status = lookup;
    if (lookup == TPR_BLOCKHEAD_FOUND && resolvedOwnerName)
        *resolvedOwnerName = ownerName;
    return lookup == TPR_BLOCKHEAD_FOUND ? blockhead : nil;
}

static void TP_HandleListBlockheads(id server, const char *raw,
                                    id senderClientID) {
    char buffer[513];
    snprintf(buffer, sizeof(buffer), "%s", raw ? raw : "");

    char *save = NULL;
    strtok_r(buffer, " \t\r\n", &save);
    char *selector = strtok_r(NULL, " \t\r\n", &save);
    char *extra = strtok_r(NULL, " \t\r\n", &save);
    if (!selector || extra) {
        TP_ShowListUsage(server);
        return;
    }

    bool listSelf = strcasecmp(selector, "self") == 0;
    if (listSelf && !senderClientID) {
        TPR_SendMessage(server,
            "[Teleport] 'self' can only be used by a connected player.");
        return;
    }

    id dynamicWorld = TPR_GetDynamicWorld(server);
    id blockheads = TPR_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) {
        TPR_SendMessage(server, "[Teleport] Online Blockheads are unavailable.");
        return;
    }

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) {
        TPR_SendMessage(server, "[Teleport] Could not read online Blockheads.");
        return;
    }

    unsigned long count = ((TPR_CountIMP)countImp)(blockheads, countSel);
    const char *displayOwner = listSelf ? NULL : selector;
    id selfName = listSelf ? TP_PlayerNameForID(server, senderClientID) : nil;
    if (listSelf && selfName) displayOwner = TPR_UTF8(selfName);
    if (!displayOwner || !*displayOwner) displayOwner = "your player";

    char message[900];
    size_t used = (size_t)snprintf(message, sizeof(message),
                                   "[Teleport] Online Blockheads for %s: ",
                                   displayOwner);
    unsigned int found = 0;
    bool truncated = false;

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((TPR_ObjectAtIndexIMP)indexImp)(blockheads, indexSel, i);
        if (!blockhead) continue;

        id ownerID = TPR_ObjectIvar(blockhead, "clientID");
        id ownerObject = TPR_ObjectIvar(blockhead, "clientName");
        bool matches = listSelf
            ? TPR_StringEquals(ownerID, senderClientID)
            : TPR_CompareStringToCString(ownerObject, selector) == 0;
        if (!matches) continue;

        id nameObject = TPR_ObjectIvar(blockhead, "name");
        const char *name = TPR_UTF8(nameObject);
        if (!name || !*name) name = "(unnamed)";

        char entry[180];
        snprintf(entry, sizeof(entry), "%s%s%s",
                 found ? ", " : "",
                 name,
                 TPR_IsActiveBlockhead(blockhead) ? " [active]" : "");

        size_t entryLength = strlen(entry);
        if (used + entryLength + 1 >= sizeof(message)) {
            truncated = true;
            break;
        }
        memcpy(message + used, entry, entryLength + 1);
        used += entryLength;
        found++;
    }

    if (found == 0) {
        char missing[240];
        snprintf(missing, sizeof(missing),
                 "[Teleport] No online Blockheads found for %s.",
                 displayOwner);
        TPR_SendMessage(server, missing);
        return;
    }

    if (truncated && used + 5 < sizeof(message)) {
        memcpy(message + used, ", ...", 6);
    }
    TPR_SendMessage(server, message);
}

static void TP_HandleCommand(id self, SEL command, id commandString, id clientID) {
    const char *raw = TP_UTF8(commandString);
    if (!raw) {
        if (TP_RealCommand) TP_RealCommand(self, command, commandString, clientID);
        return;
    }

    if (TP_IsCommand(raw, "/listblockheads")) {
        id pool = TP_CreatePool();
        TPR_MessageRecipients = TPR_RecipientsForClients(clientID, nil, nil);
        TP_HandleListBlockheads(self, raw, clientID);
        TP_DrainPool(pool);
        return;
    }

    if (!TP_IsCommand(raw, "/tp")) {
        if (TP_RealCommand) TP_RealCommand(self, command, commandString, clientID);
        return;
    }

    id pool = TP_CreatePool();
    TPR_MessageRecipients = TPR_RecipientsForClients(clientID, nil, nil);
    char buffer[513];
    snprintf(buffer, sizeof(buffer), "%s", raw);

    char *save = NULL;
    (void)strtok_r(buffer, " \t\r\n", &save);
    char *args[4] = {0};
    int count = 0;
    while (count < 4 &&
           (args[count] = strtok_r(NULL, " \t\r\n", &save)) != NULL)
        count++;

    if ((count != 2 && count != 3) || strtok_r(NULL, " \t\r\n", &save)) {
        TP_ShowUsage(self);
        TP_DrainPool(pool);
        return;
    }

    id world = TP_GetWorld(self);
    id dynamicWorld = TP_GetDynamicWorld(self);
    id senderAlias = TP_PlayerNameForID(self, clientID);
    bool hasPermission = TP_IsModeratorOrAdmin(self, clientID, senderAlias);

    char targetSelectorLabel[256];
    snprintf(targetSelectorLabel, sizeof(targetSelectorLabel), "%s", args[0]);

    const char *ignoredOwner = NULL;
    bool targetIsSelf = false;
    TPR_BlockheadLookupStatus targetStatus = TPR_BLOCKHEAD_NOT_FOUND;
    id targetBlockhead = TP_ResolveSelector(
        dynamicWorld, args[0], clientID, &ignoredOwner, &targetIsSelf,
        &targetStatus
    );

    if (targetStatus == TPR_BLOCKHEAD_AMBIGUOUS) {
        char message[320];
        snprintf(message, sizeof(message),
            "[Teleport] Multiple players have a Blockhead named '%s'. Use /tp Player/BlockheadName ...",
            targetSelectorLabel);
        TPR_SendMessage(self, message);
        TP_DrainPool(pool);
        return;
    }
    if (!targetBlockhead || targetStatus != TPR_BLOCKHEAD_FOUND) {
        char message[300];
        if (targetIsSelf) {
            snprintf(message, sizeof(message),
                "[Teleport] Could not find your active online Blockhead. Try /listblockheads self.");
        } else {
            snprintf(message, sizeof(message),
                "[Teleport] Could not find an online Blockhead matching '%s'. Use Player/BlockheadName when specifying another player's Blockhead.",
                targetSelectorLabel);
        }
        TPR_SendMessage(self, message);
        TP_DrainPool(pool);
        return;
    }

    id targetClientID = TPR_ObjectIvar(targetBlockhead, "clientID");
    bool isOwnBlockhead = clientID && targetClientID &&
                          TPR_StringEquals(clientID, targetClientID);
    if (clientID && !isOwnBlockhead && !hasPermission) {
        TPR_SendMessage(self,
            "[Teleport] You can teleport your own Blockheads. Moving another player's Blockhead requires moderator/admin permission.");
        TP_DrainPool(pool);
        return;
    }

    id targetOwnerObject = TPR_ObjectIvar(targetBlockhead, "clientName");
    const char *targetOwnerName = TPR_UTF8(targetOwnerObject);
    if (!targetOwnerName || !*targetOwnerName)
        targetOwnerName = targetIsSelf && senderAlias ? TPR_UTF8(senderAlias) : "Player";

    id targetNameObject = TPR_ObjectIvar(targetBlockhead, "name");
    const char *resolvedBlockheadName = TPR_UTF8(targetNameObject);
    if (!resolvedBlockheadName || !*resolvedBlockheadName)
        resolvedBlockheadName = targetIsSelf ? "self" : args[0];

    char targetLabel[220];
    snprintf(targetLabel, sizeof(targetLabel), "%s (%s)",
             resolvedBlockheadName, targetOwnerName);

    uint64_t destination = 0;
    id destinationClientID = nil;
    bool hasCoordinates = count == 3;
    if (hasCoordinates) {
        int32_t x = 0, y = 0;
        if (!TP_ParseCoordinate(args[1], &x) ||
            !TP_ParseCoordinate(args[2], &y)) {
            TP_ShowUsage(self);
            TP_DrainPool(pool);
            return;
        }
        if (!TP_CoordinatesModEnabled()) {
            TPR_SendMessage(self,
                "[Teleport] Enable the Coordinates mod to teleport to numeric coordinates.");
            TP_DrainPool(pool);
            return;
        }
        destination = ((uint64_t)(uint32_t)y << 32) | (uint32_t)x;
    } else if (strcasecmp(args[1], "spawn") == 0) {
        if (!TPR_GetSpawnPosition(world, &destination)) {
            TPR_SendMessage(self,
                "[Teleport] The world's starting portal position was unavailable.");
            TP_DrainPool(pool);
            return;
        }
    } else {
        char destinationSelectorLabel[256];
        snprintf(destinationSelectorLabel, sizeof(destinationSelectorLabel), "%s", args[1]);
        const char *destinationOwnerName = NULL;
        bool destinationIsSelf = false;
        TPR_BlockheadLookupStatus destinationStatus = TPR_BLOCKHEAD_NOT_FOUND;
        id destinationBlockhead = TP_ResolveSelector(
            dynamicWorld, args[1], clientID, &destinationOwnerName,
            &destinationIsSelf, &destinationStatus
        );

        if (destinationStatus == TPR_BLOCKHEAD_AMBIGUOUS) {
            char message[320];
            snprintf(message, sizeof(message),
                "[Teleport] Multiple players have a Blockhead named '%s'. Use Player/BlockheadName as the destination.",
                destinationSelectorLabel);
            TPR_SendMessage(self, message);
            TP_DrainPool(pool);
            return;
        }
        if (!destinationBlockhead ||
            destinationStatus != TPR_BLOCKHEAD_FOUND) {
            char message[300];
            snprintf(message, sizeof(message),
                "[Teleport] Could not find a destination Blockhead matching '%s'.",
                destinationSelectorLabel);
            TPR_SendMessage(self, message);
            TP_DrainPool(pool);
            return;
        }
        destinationClientID = TPR_ObjectIvar(destinationBlockhead, "clientID");
        TPR_IntPair destinationPosition = {0, 0};
        if (!TPR_GetBlockheadPosition(destinationBlockhead,
                                      &destinationPosition)) {
            TPR_SendMessage(self,
                "[Teleport] Could not read the destination Blockhead's position.");
            TP_DrainPool(pool);
            return;
        }
        destination = ((uint64_t)(uint32_t)destinationPosition.y << 32) |
                      (uint32_t)destinationPosition.x;
        /* Destination ownership is intentionally unrestricted; only the
         * Blockhead being moved is subject to the mod/admin permission check. */
        (void)destinationOwnerName;
        (void)destinationIsSelf;
    }

    TPR_MessageRecipients = TPR_RecipientsForClients(
        clientID, targetClientID, destinationClientID
    );
    TP_QueueTeleport(self, world, targetBlockhead, destination, targetLabel);
    TP_DrainPool(pool);
}

static void *TP_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass("BHServer");
    if (!serverClass) {
        fprintf(stderr, "[Teleportation] BHServer class not found.\n");
        return NULL;
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr, "[Teleportation] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        TP_RealCommand = (TP_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)TP_HandleCommand);
        printf("[Teleportation] /tp and /listblockheads command hooks installed.\n");
    } else {
        fprintf(stderr, "[Teleportation] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:"));
    if (chatMethod) TP_RealChat = (TP_ChatIMP)method_getImplementation(chatMethod);
    TPR_RealChat = (TPR_ChatIMP)TP_RealChat;

    return NULL;
}

__attribute__((constructor))
static void TP_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, TP_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[Teleportation] Failed to create installer thread.\n");
    }
}
