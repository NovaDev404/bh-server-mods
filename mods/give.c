/*
 * Give mod
 *
 * Commands:
 *   /give <itemId>
 *   /give <itemName>
 *
 * Drops one item at the issuing player's active Blockhead position.
 * Numeric IDs are passed directly to the game (0-65535); common building and
 * material names are resolved through the game's ItemType name helper when
 * exported by the server, with a compatibility fallback table.
 *
 * Native DynamicWorld selector and ABI were inspected in blockheads_server171:
 *   createFreeBlockAtPosition:ofType:dataA:dataB:subItems:
 *     dynamicObjectSaveDict:hovers:playSound:priorityBlockhead:
 *   v68@0:8{?=ii}16i24S28S32@36@44C52i56@60
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

#ifndef nil
#define nil ((id)0)
#endif

#define GIVE_SERVER_CLASS "BHServer"
#define GIVE_DYNAMIC_WORLD_CLASS "DynamicWorld"
#define GIVE_MAX_ITEM_NAME 96

typedef struct {
    int32_t x;
    int32_t y;
} GIVE_Position;

typedef struct {
    const char *normalizedName;
    const char *displayName;
    int itemType;
} GIVE_ItemDefinition;

typedef void (*GIVE_CommandIMP)(id, SEL, id, id);
typedef void (*GIVE_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*GIVE_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*GIVE_UTF8IMP)(id, SEL);
typedef unsigned long (*GIVE_CountIMP)(id, SEL);
typedef id (*GIVE_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*GIVE_EqualIMP)(id, SEL, id);
typedef unsigned char (*GIVE_BoolGetterIMP)(id, SEL);
typedef id (*GIVE_AllocIMP)(id, SEL);
typedef id (*GIVE_InitIMP)(id, SEL);
typedef void (*GIVE_DrainIMP)(id, SEL);
typedef id (*GIVE_ItemTypeNameIMP)(int);

static GIVE_ItemTypeNameIMP GIVE_ItemTypeName = NULL;

/*
 * Names are normalised to lowercase alphanumeric characters, so entries such
 * as "redbrick" also match "red brick", "red-brick", and "red_brick".
 *
 * The table provides convenient names for common building/material items.
 * Numeric item IDs are accepted directly from 0 through 65535.
 */
static const GIVE_ItemDefinition GIVE_Items[] = {
    { "stone", "Stone", 1024 },
    { "dirt", "Dirt", 1048 },
    { "water", "Water", 105 },
    { "ice", "Ice", 1060 },
    { "sand", "Sand", 1051 },
    { "wood", "Wood", 1049 },
    { "redbrick", "Red Brick", 1026 },
    { "limestone", "Limestone", 1027 },
    { "marble", "Marble", 1029 },
    { "glass", "Glass", 1042 },
    { "timecrystal", "Time Crystal", 11 },
    { "sandstone", "Sandstone", 1035 },
    { "redmarble", "Red Marble", 1037 },
    { "portalbase", "Portal Base", 134 },
    { "northpole", "North Pole", 1045 },
    { "lapis", "Lapis", 1053 },
    { "lapislazuli", "Lapis", 1053 },
    { "woodenplatform", "Wooden Platform", 1057 },
    { "platform", "Wooden Platform", 1057 },
    { "compost", "Compost", 1062 },
    { "basalt", "Basalt", 1063 },
    { "copperblock", "Copper Block", 1066 },
    { "tinblock", "Tin Block", 1067 },
    { "bronzeblock", "Bronze Block", 1068 },
    { "ironblock", "Iron Block", 1069 },
    { "steelblock", "Steel Block", 1070 },
    { "blackglass", "Black Glass", 1076 },
    { "tradeportal", "Trade Portal", 210 },
    { "platinumblock", "Platinum Block", 1089 },
    { "titaniumblock", "Titanium Block", 1090 },
    { "carbonfiberblock", "Carbon Fiber Block", 1091 },
    { "carbonfibreblock", "Carbon Fiber Block", 1091 },
    { "gravel", "Gravel", 1092 }
};

static GIVE_CommandIMP GIVE_RealCommand = NULL;
static GIVE_ChatIMP GIVE_RealChat = NULL;

/*
 * Matches the executable's method encoding exactly:
 * v68@0:8{?=ii}16i24S28S32@36@44C52i56@60
 */
typedef void (*GIVE_CreateFreeBlockIMP)(
    id, SEL,
    GIVE_Position,
    int,
    uint16_t,
    uint16_t,
    id,
    id,
    unsigned char,
    int,
    id
);

static id GIVE_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;

    id pool = ((GIVE_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((GIVE_InitIMP)initImp)(pool, initSel) : pool;
}

static void GIVE_DrainPool(id pool) {
    if (!pool) return;
    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((GIVE_DrainIMP)imp)(pool, sel);
}

static id GIVE_String(const char *text) {
    if (!text) return nil;

    Class cls = objc_getClass("NSString");
    if (!cls) return nil;

    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((GIVE_StringFactoryIMP)imp)((id)cls, sel, text) : nil;
}

static const char *GIVE_UTF8(id value) {
    if (!value) return NULL;

    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((GIVE_UTF8IMP)imp)(value, sel) : NULL;
}

static id GIVE_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;

    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static bool GIVE_UInt64Ivar(id object, const char *name, uint64_t *value) {
    if (!object || !name || !value) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return false;

    memcpy(value, (char *)object + ivar_getOffset(ivar), sizeof(*value));
    return true;
}

static bool GIVE_StringEquals(id left, id right) {
    if (!left || !right) return false;

    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((GIVE_EqualIMP)imp)(left, sel, right) != 0;
}

static void GIVE_SendMessage(id server, const char *message) {
    if (!server || !message) return;
    if (!GIVE_RealChat) {
        fprintf(stderr, "[Give] Cannot send reply: server chat method was not captured.\n");
        return;
    }

    id text = GIVE_String(message);
    if (!text) {
        fprintf(stderr, "[Give] Could not create NSString for reply.\n");
        return;
    }

    GIVE_RealChat(
        server,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
        text,
        1,
        nil
    );
}

static id GIVE_GetDynamicWorld(id server) {
    id world = GIVE_ObjectIvar(server, "world");
    return GIVE_ObjectIvar(world, "dynamicWorld");
}

static id GIVE_FindActiveBlockhead(id dynamicWorld, id clientID) {
    if (!dynamicWorld || !clientID) return nil;

    id blockheads = GIVE_ObjectIvar(dynamicWorld, "netBlockheads");
    if (!blockheads) return nil;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    IMP countImp = objc_msg_lookup(blockheads, countSel);
    IMP indexImp = objc_msg_lookup(blockheads, indexSel);
    if (!countImp || !indexImp) return nil;

    unsigned long count = ((GIVE_CountIMP)countImp)(blockheads, countSel);
    SEL activeSel = sel_registerName(
        "isCurrentlyActiveBlockheadAccordingToNetData"
    );

    for (unsigned long i = 0; i < count; i++) {
        id blockhead = ((GIVE_ObjectAtIndexIMP)indexImp)(
            blockheads, indexSel, i
        );
        if (!blockhead) continue;

        id ownerID = GIVE_ObjectIvar(blockhead, "clientID");
        if (!GIVE_StringEquals(ownerID, clientID)) continue;

        Method activeMethod = class_getInstanceMethod(
            object_getClass(blockhead), activeSel
        );
        if (!activeMethod) continue;

        IMP activeImp = method_getImplementation(activeMethod);
        if (activeImp &&
            ((GIVE_BoolGetterIMP)activeImp)(blockhead, activeSel)) {
            return blockhead;
        }
    }

    return nil;
}

static bool GIVE_ValidateDropMethod(Method method) {
    if (!method || method_getNumberOfArguments(method) != 11) return false;

    const char *encoding = method_getTypeEncoding(method);
    const char *expected =
        "v68@0:8{?=ii}16i24S28S32@36@44C52i56@60";

    return encoding && strcmp(encoding, expected) == 0;
}

static bool GIVE_NormalizeName(
    const char *input,
    char *output,
    size_t outputSize
) {
    if (!input || !output || outputSize < 2) return false;

    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)input; *p; p++) {
        if (!isalnum(*p)) continue;
        if (used + 1 >= outputSize) return false;
        output[used++] = (char)tolower(*p);
    }

    output[used] = '\0';
    return used > 0;
}

static const char *GIVE_NameForItemType(int itemType) {
    if (!GIVE_ItemTypeName) return NULL;

    id nameObject = GIVE_ItemTypeName(itemType);
    const char *name = GIVE_UTF8(nameObject);
    return (name && *name) ? name : NULL;
}

static bool GIVE_ResolveItem(
    const char *argument,
    int *itemType,
    const char **displayName
) {
    if (!argument || !itemType) return false;

    while (*argument && isspace((unsigned char)*argument)) argument++;
    if (!*argument) return false;

    const char *end = argument + strlen(argument);
    while (end > argument && isspace((unsigned char)end[-1])) end--;

    bool numeric = true;
    for (const char *p = argument; p < end; p++) {
        if (!isdigit((unsigned char)*p)) {
            numeric = false;
            break;
        }
    }

    if (numeric) {
        char number[24];
        size_t length = (size_t)(end - argument);
        if (length == 0 || length >= sizeof(number)) return false;

        memcpy(number, argument, length);
        number[length] = '\0';

        char *parseEnd = NULL;
        long parsed = strtol(number, &parseEnd, 10);
        if (!parseEnd || *parseEnd != '\0' || parsed < 0 || parsed > 65535) {
            return false;
        }

        int resolved = (int)parsed;
        *itemType = resolved;
        if (displayName) {
            *displayName = NULL;
            const size_t count = sizeof(GIVE_Items) / sizeof(GIVE_Items[0]);
            for (size_t i = 0; i < count; i++) {
                if (GIVE_Items[i].itemType == resolved) {
                    *displayName = GIVE_Items[i].displayName;
                    break;
                }
            }
        }
        return true;
    }

    char name[GIVE_MAX_ITEM_NAME];
    char trimmed[GIVE_MAX_ITEM_NAME];
    size_t length = (size_t)(end - argument);
    if (length == 0 || length >= sizeof(trimmed)) return false;

    memcpy(trimmed, argument, length);
    trimmed[length] = '\0';

    if (!GIVE_NormalizeName(trimmed, name, sizeof(name))) return false;

    const size_t count = sizeof(GIVE_Items) / sizeof(GIVE_Items[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(name, GIVE_Items[i].normalizedName) == 0) {
            *itemType = GIVE_Items[i].itemType;
            if (displayName) *displayName = GIVE_Items[i].displayName;
            return true;
        }
    }

    /*
     * The inspected executable contains NSStringFromItemType(ItemType).
     * Resolve the exported helper dynamically so the game remains the source
     * of truth for item names instead of freezing a manually copied list.
     * The ItemType enum in this build is bounded by ITEM_MAX; scan a generous
     * range to include any values added by compatible server revisions.
     */
    if (GIVE_ItemTypeName) {
        for (int candidate = 0; candidate < 4096; candidate++) {
            const char *candidateName = GIVE_NameForItemType(candidate);
            if (!candidateName) continue;

            char candidateNormalized[GIVE_MAX_ITEM_NAME];
            if (!GIVE_NormalizeName(
                    candidateName,
                    candidateNormalized,
                    sizeof(candidateNormalized))) {
                continue;
            }

            if (strcmp(name, candidateNormalized) == 0) {
                *itemType = candidate;
                if (displayName) *displayName = candidateName;
                return true;
            }
        }
    }

    return false;
}

static void GIVE_DropItem(
    id server,
    id clientID,
    int itemType,
    const char *displayName
) {
    if (!clientID) {
        GIVE_SendMessage(server,
            "[Give] Run /give from in-game player chat.");
        return;
    }

    id dynamicWorld = GIVE_GetDynamicWorld(server);
    if (!dynamicWorld) {
        fprintf(stderr, "[Give] Drop aborted: DynamicWorld is nil.\n");
        GIVE_SendMessage(server,
            "[Give] The world's DynamicWorld is unavailable.");
        return;
    }

    id blockhead = GIVE_FindActiveBlockhead(dynamicWorld, clientID);
    if (!blockhead) {
        fprintf(stderr, "[Give] Drop aborted: no active Blockhead for client %p.\n",
                clientID);
        GIVE_SendMessage(server,
            "[Give] Could not find your active online Blockhead.");
        return;
    }

    uint64_t packedPosition = 0;
    if (!GIVE_UInt64Ivar(blockhead, "pos", &packedPosition)) {
        GIVE_SendMessage(server,
            "[Give] Could not read your active Blockhead's position.");
        return;
    }

    GIVE_Position position = {
        .x = (int32_t)(uint32_t)(packedPosition & UINT64_C(0xffffffff)),
        .y = (int32_t)(uint32_t)(packedPosition >> 32)
    };

    SEL spawnSel = sel_registerName(
        "createFreeBlockAtPosition:ofType:dataA:dataB:subItems:"
        "dynamicObjectSaveDict:hovers:playSound:priorityBlockhead:"
    );

    Method spawnMethod = class_getInstanceMethod(
        object_getClass(dynamicWorld), spawnSel
    );
    if (!GIVE_ValidateDropMethod(spawnMethod)) {
        const char *actual = spawnMethod
            ? method_getTypeEncoding(spawnMethod)
            : "(selector not found)";
        fprintf(stderr,
            "[Give] Refusing to call free-block method with unexpected "
            "signature: %s\n", actual ? actual : "(unknown)");
        GIVE_SendMessage(server,
            "[Give] Native drop method is missing or has an unexpected signature. Check server logs.");
        return;
    }

    IMP rawImp = method_getImplementation(spawnMethod);
    if (!rawImp) {
        GIVE_SendMessage(server,
            "[Give] Native drop method has no implementation.");
        return;
    }

    GIVE_CreateFreeBlockIMP spawn = (GIVE_CreateFreeBlockIMP)rawImp;
    fprintf(stderr,
            "[Give] Calling native drop: item=%d pos=(%d,%d) blockhead=%p world=%p\n",
            itemType, position.x, position.y, blockhead, dynamicWorld);
    spawn(
        dynamicWorld,
        spawnSel,
        position,
        itemType,
        1,
        0,
        nil,
        nil,
        1,
        0,
        blockhead
    );
    fprintf(stderr, "[Give] Native drop call returned for item=%d.\n",
            itemType);

    char message[192];
    if (displayName) {
        snprintf(message, sizeof(message),
            "[Give] Dropped 1 x %s (ID: %d) at (%d, %d).",
            displayName, itemType, position.x, position.y);
    } else {
        snprintf(message, sizeof(message),
            "[Give] Dropped 1 item (ID: %d) at (%d, %d).",
            itemType, position.x, position.y);
    }
    GIVE_SendMessage(server, message);
}

static void GIVE_HandleCommand(
    id self,
    SEL command,
    id commandString,
    id clientID
) {
    const char *raw = GIVE_UTF8(commandString);
    if (!raw) {
        if (GIVE_RealCommand) {
            GIVE_RealCommand(self, command, commandString, clientID);
        }
        return;
    }

    /*
     * Match the command using the tokenisation strategy from the previously
     * live-tested GiveTest hook. Preserve the full remainder for multi-word
     * names such as "red brick".
     */
    char commandBuffer[256];
    snprintf(commandBuffer, sizeof(commandBuffer), "%s", raw);
    char *save = NULL;
    char *commandName = strtok_r(commandBuffer, " \t\r\n", &save);
    if (!commandName || strcasecmp(commandName, "/give") != 0) {
        if (GIVE_RealCommand) {
            GIVE_RealCommand(self, command, commandString, clientID);
        }
        return;
    }

    fprintf(stderr, "[Give] Command handler received: %s (client=%p)\n",
            raw, clientID);

    id pool = GIVE_CreatePool();
    const char *argument = save ? save : "";
    while (*argument && isspace((unsigned char)*argument)) argument++;

    if (!*argument) {
        GIVE_SendMessage(self,
            "[Give] Usage: /give <itemId> or /give <itemName>. Try dirt, stone, red brick, or 1048.");
        GIVE_DrainPool(pool);
        return;
    }

    int itemType = 0;
    const char *displayName = NULL;
    if (!GIVE_ResolveItem(argument, &itemType, &displayName)) {
        char message[192];
        snprintf(message, sizeof(message),
            "[Give] Unknown or unsupported item: %.80s. Use a supported name or numeric ID.",
            argument);
        fprintf(stderr, "[Give] Could not resolve item argument: %.100s\n",
                argument);
        GIVE_SendMessage(self, message);
        GIVE_DrainPool(pool);
        return;
    }

    fprintf(stderr, "[Give] Resolved '%.100s' to item type %d.\n",
            argument, itemType);
    GIVE_DropItem(self, clientID, itemType, displayName);
    GIVE_DrainPool(pool);
}

static void *GIVE_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass(GIVE_SERVER_CLASS);
    Class dynamicWorldClass = objc_getClass(GIVE_DYNAMIC_WORLD_CLASS);

    /*
     * The binary contains the ItemType-to-NSString helper. Try the plain
     * symbol first, then the common Itanium C++ mangled forms.
     */
    GIVE_ItemTypeName = (GIVE_ItemTypeNameIMP)dlsym(
        RTLD_DEFAULT, "NSStringFromItemType"
    );
    if (!GIVE_ItemTypeName) {
        GIVE_ItemTypeName = (GIVE_ItemTypeNameIMP)dlsym(
            RTLD_DEFAULT, "_Z20NSStringFromItemType8ItemType"
        );
    }
    if (!GIVE_ItemTypeName) {
        GIVE_ItemTypeName = (GIVE_ItemTypeNameIMP)dlsym(
            RTLD_DEFAULT, "_ZL20NSStringFromItemType8ItemType"
        );
    }

    fprintf(stderr, "[Give] Dynamic item-name lookup: %s\n",
            GIVE_ItemTypeName ? "available" : "unavailable; using fallback table");
    if (!serverClass || !dynamicWorldClass) {
        fprintf(stderr,
            "[Give] BHServer or DynamicWorld class not found.\n");
        return NULL;
    }

    SEL chatSel = sel_registerName(
        "sendChatMessage:displayNotification:sendToClients:"
    );
    Method chatMethod = class_getInstanceMethod(serverClass, chatSel);
    if (chatMethod) {
        GIVE_RealChat = (GIVE_ChatIMP)method_getImplementation(chatMethod);
    }

    SEL spawnSel = sel_registerName(
        "createFreeBlockAtPosition:ofType:dataA:dataB:subItems:"
        "dynamicObjectSaveDict:hovers:playSound:priorityBlockhead:"
    );
    Method spawnMethod = class_getInstanceMethod(dynamicWorldClass, spawnSel);
    const char *encoding = spawnMethod
        ? method_getTypeEncoding(spawnMethod)
        : "(selector not found)";
    fprintf(stderr, "[Give] Native drop method type: %s\n",
            encoding ? encoding : "(unknown)");

    if (!GIVE_ValidateDropMethod(spawnMethod)) {
        fprintf(stderr,
            "[Give] Native drop method signature differs from the inspected "
            "server binary; /give will refuse to run.\n");
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr,
            "[Give] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        GIVE_RealCommand =
            (GIVE_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)GIVE_HandleCommand);
        fprintf(stderr, "[Give] /give command hook installed (original=%p new=%p).\n",
                (void *)GIVE_RealCommand, (void *)GIVE_HandleCommand);
    } else {
        fprintf(stderr, "[Give] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);
    return NULL;
}

__attribute__((constructor))
static void GIVE_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, GIVE_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[Give] Failed to create installer thread.\n");
    }
}
