/*
 * Teleportation mod
 *
 * Commands:
 *   /tp PlayerName       Move yourself to PlayerName.
 *   /tp p1 p2            (mod/admin) Move p1 to p2.
 *   /tp spawn            Move yourself to the world's starting portal.
 *   /tp coords            Move yourself to your last /coords location.
 *   /tp PlayerName coords (mod/admin) Move PlayerName to their last /coords location.
 *
 * The optional "coords" destinations are enabled through the exported
 * BH_Coordinates_GetLast() function in coordinates.c.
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

typedef void (*TP_CommandIMP)(id, SEL, id, id);
typedef void (*TP_ChatIMP)(id, SEL, id, unsigned char, id);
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
typedef int (*TP_GetSavedCoordsIMP)(const char *, int32_t *, int32_t *);

typedef struct {
    int32_t x;
    int32_t y;
} TP_IntPair;

typedef struct {
    id server;
    id world;
    id target;
    id targetClientID;
    uint64_t destination;
    char playerName[128];
} TP_PendingTeleport;

static TP_CommandIMP TP_RealCommand = NULL;
static TP_ChatIMP TP_RealChat = NULL;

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

static void TP_Retain(id object) {
    if (!object) return;
    SEL sel = sel_registerName("retain");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TP_ObjectGetterIMP)imp)(object, sel);
}

static void TP_Release(id object) {
    if (!object) return;
    SEL sel = sel_registerName("release");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((TP_DrainIMP)imp)(object, sel);
}

static void TP_SendMessage(id server, const char *message) {
    if (!server || !message || !TP_RealChat) return;
    id text = TP_String(message);
    if (text) {
        TP_RealChat(server,
                    sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
                    text, 1, nil);
    }
}

static bool TP_ApplyPosition(id target, uint64_t destination) {
    if (!target) return false;

    SEL teleportSel = sel_registerName("teleportToPos:");
    Method teleportMethod = class_getInstanceMethod(object_getClass(target), teleportSel);
    if (teleportMethod) {
        IMP imp = method_getImplementation(teleportMethod);
        if (imp) ((TP_VoidPositionIMP)imp)(target, teleportSel, destination);
    }

    /* Keep the save-state position exact even if the visual teleport method
       performs additional movement bookkeeping. */
    return TP_SetUInt64Ivar(target, "pos", destination);
}

static bool TP_KickForReconnect(id server, id targetClientID) {
    if (!server || !targetClientID) return false;
    SEL sel = sel_registerName("delayedDisconnectPlayerDueToKickWithID:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    ((TP_VoidObjectIMP)method_getImplementation(method))(server, sel, targetClientID);
    return true;
}

static void TP_SaveBlockheads(id world) {
    if (!world) return;
    SEL sel = sel_registerName("saveBlockheads");
    Method method = class_getInstanceMethod(object_getClass(world), sel);
    if (method) ((TP_VoidIMP)method_getImplementation(method))(world, sel);
}

static void *TP_RunPendingTeleport(void *opaque) {
    TP_PendingTeleport *pending = (TP_PendingTeleport *)opaque;
    if (!pending) return NULL;

    id pool = TP_CreatePool();
    sleep(5);

    if (!TP_IsConnected(pending->server, pending->targetClientID)) {
        char message[220];
        snprintf(message, sizeof(message),
                 "[Teleport] %s disconnected before the teleport; cancelled.",
                 pending->playerName);
        TP_SendMessage(pending->server, message);
    } else if (!TP_KickForReconnect(pending->server, pending->targetClientID)) {
        TP_SendMessage(pending->server,
                       "[Teleport] The server's kick method was unavailable; teleport cancelled.");
    } else if (!TP_ApplyPosition(pending->target, pending->destination)) {
        TP_SendMessage(pending->server,
                       "[Teleport] The Blockhead position field was unavailable.");
    } else {
        TP_SaveBlockheads(pending->world);

        int32_t x, y;
        TP_UnpackPosition(pending->destination, &x, &y);
        char message[256];
        snprintf(message, sizeof(message),
                 "[Teleport] %s moved to %d, %d. Rejoin the world to continue.",
                 pending->playerName, (int)x, (int)y);
        TP_SendMessage(pending->server, message);
    }

    TP_Release(pending->targetClientID);
    TP_Release(pending->target);
    TP_Release(pending->world);
    TP_Release(pending->server);
    free(pending);
    TP_DrainPool(pool);
    return NULL;
}

static bool TP_QueueTeleport(id server, id world, id target,
                             uint64_t destination, const char *playerName) {
    if (!server || !world || !target) return false;

    id targetClientID = TP_ObjectIvar(target, "clientID");
    if (!targetClientID) return false;

    TP_PendingTeleport *pending = calloc(1, sizeof(*pending));
    if (!pending) return false;

    pending->server = server;
    pending->world = world;
    pending->target = target;
    pending->targetClientID = targetClientID;
    pending->destination = destination;
    snprintf(pending->playerName, sizeof(pending->playerName), "%s",
             playerName && *playerName ? playerName : "Player");

    TP_Retain(pending->server);
    TP_Retain(pending->world);
    TP_Retain(pending->target);
    TP_Retain(pending->targetClientID);

    pthread_t thread;
    if (pthread_create(&thread, NULL, TP_RunPendingTeleport, pending) != 0) {
        TP_Release(pending->targetClientID);
        TP_Release(pending->target);
        TP_Release(pending->world);
        TP_Release(pending->server);
        free(pending);
        return false;
    }
    pthread_detach(thread);

    char message[256];
    snprintf(message, sizeof(message),
             "[Teleport] %s will be teleported in 5 seconds and disconnected. Rejoin to appear at the destination.",
             pending->playerName);
    TP_SendMessage(server, message);
    return true;
}

static TP_GetSavedCoordsIMP TP_GetCoordinatesAPI(void) {
    return (TP_GetSavedCoordsIMP)dlsym(RTLD_DEFAULT, "BH_Coordinates_GetLast");
}

static bool TP_GetSavedCoordinates(const char *playerName, uint64_t *position,
                                   id server) {
    TP_GetSavedCoordsIMP getLast = TP_GetCoordinatesAPI();
    if (!getLast) {
        TP_SendMessage(server,
            "[Teleport] Install the Coordinates mod to use the 'coords' destination.");
        return false;
    }

    int32_t x = 0, y = 0;
    if (!getLast(playerName, &x, &y)) {
        char message[220];
        snprintf(message, sizeof(message),
                 "[Teleport] %s has no saved coordinates. Run /coords first.",
                 playerName && *playerName ? playerName : "That player");
        TP_SendMessage(server, message);
        return false;
    }

    *position = TP_PackPosition(x, y);
    return true;
}


static bool TP_IsReconnectTestCommand(const char *raw) {
    if (!raw || strncasecmp(raw, "/tp", 3) != 0 ||
        (raw[3] != '\0' && !isspace((unsigned char)raw[3]))) return false;

    const char *cursor = raw + 3;
    while (*cursor && isspace((unsigned char)*cursor)) cursor++;

    char token[32];
    size_t length = 0;
    while (cursor[length] && !isspace((unsigned char)cursor[length])) {
        if (length + 1 >= sizeof(token)) return false;
        token[length] = cursor[length];
        length++;
    }
    token[length] = '\0';

    if (!length) return false;
    cursor += length;
    while (*cursor && isspace((unsigned char)*cursor)) cursor++;
    if (*cursor != '\0') return false;

    return strcasecmp(token, "noReconnect") == 0 ||
           strcasecmp(token, "reconnect") == 0;
}

static void TP_ShowUsage(id server) {
    TP_SendMessage(server, "[Teleport] /tp PlayerName | /tp p1 p2 (mod/admin) | /tp spawn | /tp coords | /tp PlayerName coords (mod/admin)");
}

static void TP_HandleCommand(id self, SEL command, id commandString, id clientID) {
    const char *raw = TP_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/tp", 3) != 0 ||
        (raw[3] != '\0' && !isspace((unsigned char)raw[3]))) {
        if (TP_RealCommand) TP_RealCommand(self, command, commandString, clientID);
        return;
    }

    /*
     * These two exact subcommands belong to the separate reconnect-test mod.
     * Forward them through the hook chain regardless of module load order.
     */
    if (TP_IsReconnectTestCommand(raw)) {
        fprintf(stderr, "[Teleportation] Forwarding test command to TP reconnect test: %s\\n", raw);
        if (TP_RealCommand) TP_RealCommand(self, command, commandString, clientID);
        else fprintf(stderr, "[Teleportation] No previous command hook to receive test command.\\n");
        return;
    }

    id pool = TP_CreatePool();
    char buffer[513];
    snprintf(buffer, sizeof(buffer), "%s", raw);

    char *save = NULL;
    char *token = strtok_r(buffer, " \t\r\n", &save); /* /tp */
    char *args[4] = {0};
    int count = 0;
    while ((token = strtok_r(NULL, " \t\r\n", &save)) != NULL && count < 4) {
        args[count++] = token;
    }

    if (count < 1 || count > 2) {
        TP_ShowUsage(self);
        TP_DrainPool(pool);
        return;
    }
    id world = TP_GetWorld(self);
    id dynamicWorld = TP_ObjectIvar(world, "dynamicWorld");
    id senderAlias = TP_PlayerNameForID(self, clientID);
    id senderBlockhead = TP_FindBlockheadByClientID(dynamicWorld, clientID);

    if (!senderBlockhead && senderAlias) {
        const char *alias = TP_UTF8(senderAlias);
        senderBlockhead = TP_FindBlockheadByName(dynamicWorld, alias);
    }

    const char *senderName = TP_UTF8(senderAlias);
    if ((!senderName || !*senderName) && senderBlockhead) {
        senderName = TP_UTF8(TP_ObjectIvar(senderBlockhead, "clientName"));
    }

    bool hasPermission = TP_IsModeratorOrAdmin(self, clientID, senderAlias);

    if (count == 1 && strcasecmp(args[0], "spawn") == 0) {
        uint64_t destination = 0;
        if (!senderBlockhead) {
            TP_SendMessage(self, "[Teleport] Could not find your active Blockhead.");
        } else if (!TP_GetSpawnPosition(world, &destination)) {
            TP_SendMessage(self, "[Teleport] The world's starting portal position was unavailable.");
        } else {
            TP_QueueTeleport(self, world, senderBlockhead, destination, senderName);
        }
        TP_DrainPool(pool);
        return;
    }

    if (count == 1 && strcasecmp(args[0], "coords") == 0) {
        uint64_t destination = 0;
        if (!senderBlockhead || !senderName || !*senderName) {
            TP_SendMessage(self, "[Teleport] Could not identify your player.");
        } else if (TP_GetSavedCoordinates(senderName, &destination, self)) {
            TP_QueueTeleport(self, world, senderBlockhead, destination, senderName);
        }
        TP_DrainPool(pool);
        return;
    }

    if (count == 1) {
        /* /tp PlayerName: move the command sender to that player's position. */
        id destinationPlayer = TP_FindBlockheadByName(dynamicWorld, args[0]);
        uint64_t destination = 0;
        if (!senderBlockhead) {
            TP_SendMessage(self, "[Teleport] Could not find your active Blockhead.");
        } else if (!destinationPlayer) {
            TP_SendMessage(self, "[Teleport] Player not found or not online.");
        } else if (!TP_GetBlockheadPosition(destinationPlayer, &destination)) {
            TP_SendMessage(self, "[Teleport] Could not read that player's position.");
        } else {
            TP_QueueTeleport(self, world, senderBlockhead, destination, senderName);
        }
        TP_DrainPool(pool);
        return;
    }

    /* The two-target and named-coordinates forms both move another player. */
    if (!hasPermission) {
        TP_SendMessage(self, "[Teleport] Only moderators and admins can teleport another player.");
        TP_DrainPool(pool);
        return;
    }

    id targetPlayer = TP_FindBlockheadByName(dynamicWorld, args[0]);
    if (!targetPlayer) {
        TP_SendMessage(self, "[Teleport] Target player not found or not online.");
        TP_DrainPool(pool);
        return;
    }

    uint64_t destination = 0;
    if (strcasecmp(args[1], "coords") == 0) {
        const char *targetName = TP_UTF8(TP_ObjectIvar(targetPlayer, "clientName"));
        if (!targetName || !*targetName) {
            TP_SendMessage(self, "[Teleport] Could not identify the target player's name.");
        } else if (TP_GetSavedCoordinates(targetName, &destination, self)) {
            TP_QueueTeleport(self, world, targetPlayer, destination, targetName);
        }
        TP_DrainPool(pool);
        return;
    }

    id destinationPlayer = TP_FindBlockheadByName(dynamicWorld, args[1]);
    if (!destinationPlayer) {
        TP_SendMessage(self, "[Teleport] Destination player not found or not online.");
        TP_DrainPool(pool);
        return;
    }
    if (!TP_GetBlockheadPosition(destinationPlayer, &destination)) {
        TP_SendMessage(self, "[Teleport] Could not read the destination player's position.");
        TP_DrainPool(pool);
        return;
    }

    const char *targetName = TP_UTF8(TP_ObjectIvar(targetPlayer, "clientName"));
    TP_QueueTeleport(self, world, targetPlayer, destination,
                     targetName && *targetName ? targetName : args[0]);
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
        printf("[Teleportation] /tp command hook installed.\n");
    } else {
        fprintf(stderr, "[Teleportation] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:"));
    if (chatMethod) TP_RealChat = (TP_ChatIMP)method_getImplementation(chatMethod);

    if (TP_GetCoordinatesAPI()) {
        printf("[Teleportation] Coordinates integration detected.\n");
    } else {
        printf("[Teleportation] Coordinates integration not loaded; /tp coords disabled.\n");
    }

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
