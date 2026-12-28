/*
 * Give mod
 *
 * Commands:
 *   /give <itemId|itemName> [amount]
 *
 * Drops the requested number of items at the issuing player's active
 * Blockhead position. Amount defaults to 1 and is limited to 99.
 *
 * Item names are resolved through the inspected server binary's local
 * NSStringFromItemType(ItemType) helper, with a compatibility table if the
 * exact executable cannot be verified. Numeric IDs are passed to the game
 * directly after basic range validation.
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
#include <link.h>
#include <inttypes.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

#ifndef nil
#define nil ((id)0)
#endif

#define GIVE_SERVER_CLASS "BHServer"
#define GIVE_DYNAMIC_WORLD_CLASS "DynamicWorld"
#define GIVE_MAX_ITEM_NAME 96
#define GIVE_MAX_ITEM_TYPE 1105
#define GIVE_MAX_AMOUNT 99
#define GIVE_ITEM_NAME_HELPER_ADDRESS ((uintptr_t)0x864da0)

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

static bool GIVE_CheckMainExecutableRange(
    struct dl_phdr_info *info,
    size_t infoSize,
    void *context
) {
    (void)infoSize;
    uintptr_t *target = (uintptr_t *)context;
    if (!info || !target) return 0;
    if (info->dlpi_name && info->dlpi_name[0] != '\0') return 0;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
        if (phdr->p_type != PT_LOAD || !(phdr->p_flags & PF_X)) continue;

        uintptr_t start = (uintptr_t)info->dlpi_addr +
                          (uintptr_t)phdr->p_vaddr;
        uintptr_t end = start + (uintptr_t)phdr->p_memsz;
        if (*target >= start && *target < end &&
            32 <= end - *target) {
            return 1;
        }
    }
    return 0;
}

/*
 * blockheads_server171 is a non-PIE ELF. Its full static symbol table places
 * the local function _ZL20NSStringFromItemType8ItemType at 0x864da0.
 * This function is local (not in .dynsym), so dlsym() cannot resolve it.
 * Verify the executable mapping and the exact function prologue before use.
 */
static bool GIVE_InstallItemTypeNameHelper(void) {
    static const unsigned char expectedPrefix[32] = {
        0x55, 0x48, 0x89, 0xe5, 0x89, 0x7d, 0xf4, 0xff,
        0xcf, 0x89, 0xf8, 0x81, 0xef, 0x50, 0x04, 0x00,
        0x00, 0x48, 0x89, 0x45, 0xe8, 0x89, 0x7d, 0xe4,
        0x0f, 0x87, 0x74, 0x18, 0x00, 0x00, 0x48, 0x8d
    };

    uintptr_t address = GIVE_ITEM_NAME_HELPER_ADDRESS;
    if (!dl_iterate_phdr(GIVE_CheckMainExecutableRange, &address)) {
        fprintf(stderr,
                "[Give] Item-name helper unavailable: address is not in "
                "the main executable's code segment.\n");
        return false;
    }

    if (memcmp((const void *)address, expectedPrefix,
               sizeof(expectedPrefix)) != 0) {
        fprintf(stderr,
                "[Give] Item-name helper unavailable: this is not the "
                "inspected blockheads_server171 build.\n");
        return false;
    }

    GIVE_ItemTypeName = (GIVE_ItemTypeNameIMP)address;

    id pool = GIVE_CreatePool();
    char normalized[GIVE_MAX_ITEM_NAME];
    const char *name = GIVE_NameForItemType(1048);
    bool valid = name &&
        GIVE_NormalizeName(name, normalized, sizeof(normalized)) &&
        strcmp(normalized, "dirt") == 0;
    GIVE_DrainPool(pool);

    if (!valid) {
        GIVE_ItemTypeName = NULL;
        fprintf(stderr,
                "[Give] Item-name helper failed sanity check (item 1048 "
                "should be Dirt); using fallback table.\n");
        return false;
    }

    fprintf(stderr,
            "[Give] Verified native item-name helper at 0x%" PRIxPTR
            " (item IDs 1-%d).\n",
            address, GIVE_MAX_ITEM_TYPE);
    return true;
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

        if (GIVE_ItemTypeName) {
            if (resolved < 1 || resolved > GIVE_MAX_ITEM_TYPE) return false;

            const char *nativeName = GIVE_NameForItemType(resolved);
            if (!nativeName) return false;
            if (displayName) *displayName = nativeName;
        } else if (displayName) {
            *displayName = NULL;
            const size_t count = sizeof(GIVE_Items) / sizeof(GIVE_Items[0]);
            for (size_t i = 0; i < count; i++) {
                if (GIVE_Items[i].itemType == resolved) {
                    *displayName = GIVE_Items[i].displayName;
                    break;
                }
            }
        }

        *itemType = resolved;
        return true;
    }

    char name[GIVE_MAX_ITEM_NAME];
    char trimmed[GIVE_MAX_ITEM_NAME];
    size_t length = (size_t)(end - argument);
    if (length == 0 || length >= sizeof(trimmed)) return false;

    memcpy(trimmed, argument, length);
    trimmed[length] = '\0';

    if (!GIVE_NormalizeName(trimmed, name, sizeof(name))) return false;

    /*
     * Resolve against the server's own NSStringFromItemType helper first.
     * This enumerates the complete ItemType name mapping in this build.
     */
    if (GIVE_ItemTypeName) {
        for (int candidate = 1; candidate <= GIVE_MAX_ITEM_TYPE; candidate++) {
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

    /* Compatibility aliases and backup names when the helper has no match. */
    const size_t count = sizeof(GIVE_Items) / sizeof(GIVE_Items[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(name, GIVE_Items[i].normalizedName) == 0) {
            *itemType = GIVE_Items[i].itemType;
            if (displayName) *displayName = GIVE_Items[i].displayName;
            return true;
        }
    }

    return false;
}

static void GIVE_DropItem(
    id server,
    id clientID,
    int itemType,
    const char *displayName,
    int amount
) {
    if (amount < 1 || amount > GIVE_MAX_AMOUNT) {
        GIVE_SendMessage(server, "[Give] Amount must be between 1 and 99.");
        return;
    }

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

    /* Keep the exact native call and arguments proven by GiveTest. */
    GIVE_CreateFreeBlockIMP spawn = (GIVE_CreateFreeBlockIMP)rawImp;
    fprintf(stderr,
            "[Give] Spawning %d item(s): type=%d pos=(%d,%d) blockhead=%p world=%p\n",
            amount, itemType, position.x, position.y, blockhead, dynamicWorld);

    for (int i = 0; i < amount; i++) {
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
    }

    fprintf(stderr, "[Give] Native drop calls completed: %d item(s).\n",
            amount);

    char message[192];
    if (displayName) {
        snprintf(message, sizeof(message),
            "[Give] Dropped %d x %s (ID: %d) at (%d, %d).",
            amount, displayName, itemType, position.x, position.y);
    } else {
        snprintf(message, sizeof(message),
            "[Give] Dropped %d item(s) (ID: %d) at (%d, %d).",
            amount, itemType, position.x, position.y);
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

    fprintf(stderr, "[Give] Received command: %s (client=%p)\n",
            raw, clientID);

    id pool = GIVE_CreatePool();
    char *arguments = save ? save : (char *)"";
    while (*arguments && isspace((unsigned char)*arguments)) arguments++;

    if (!*arguments) {
        GIVE_SendMessage(self,
            "[Give] Usage: /give <item> [amount]. Examples: /give dirt, /give 1048, /give red brick 5.");
        GIVE_DrainPool(pool);
        return;
    }

    /* If there is more than one token, a final number is the amount. */
    int amount = 1;
    char *end = arguments + strlen(arguments);
    while (end > arguments && isspace((unsigned char)end[-1])) {
        *--end = '\0';
    }

    char *lastToken = end;
    while (lastToken > arguments &&
           !isspace((unsigned char)lastToken[-1])) {
        lastToken--;
    }

    if (lastToken > arguments) {
        bool numericAmount = true;
        for (char *p = lastToken; p < end; p++) {
            if (!isdigit((unsigned char)*p)) {
                numericAmount = false;
                break;
            }
        }

        if (numericAmount) {
            char amountText[24];
            size_t amountLength = (size_t)(end - lastToken);
            if (amountLength == 0 || amountLength >= sizeof(amountText)) {
                GIVE_SendMessage(self, "[Give] Invalid amount.");
                GIVE_DrainPool(pool);
                return;
            }

            memcpy(amountText, lastToken, amountLength);
            amountText[amountLength] = '\0';

            char *parseEnd = NULL;
            long parsedAmount = strtol(amountText, &parseEnd, 10);
            if (!parseEnd || *parseEnd != '\0' ||
                parsedAmount < 1 || parsedAmount > GIVE_MAX_AMOUNT) {
                GIVE_SendMessage(self,
                    "[Give] Amount must be between 1 and 99.");
                GIVE_DrainPool(pool);
                return;
            }

            amount = (int)parsedAmount;
            char *itemEnd = lastToken;
            while (itemEnd > arguments &&
                   isspace((unsigned char)itemEnd[-1])) {
                itemEnd--;
            }
            *itemEnd = '\0';
        }
    }

    while (*arguments && isspace((unsigned char)*arguments)) arguments++;
    if (!*arguments) {
        GIVE_SendMessage(self, "[Give] Missing item name or ID.");
        GIVE_DrainPool(pool);
        return;
    }

    int itemType = 0;
    const char *displayName = NULL;
    if (!GIVE_ResolveItem(arguments, &itemType, &displayName)) {
        char message[192];
        snprintf(message, sizeof(message),
            "[Give] Unknown item: %.100s. Use an item name or numeric ID.",
            arguments);
        fprintf(stderr, "[Give] Could not resolve item argument: %.100s\n",
                arguments);
        GIVE_SendMessage(self, message);
        GIVE_DrainPool(pool);
        return;
    }

    fprintf(stderr,
            "[Give] Resolved item '%s' to type %d, amount %d.\n",
            arguments, itemType, amount);
    GIVE_DropItem(self, clientID, itemType, displayName, amount);
    GIVE_DrainPool(pool);
}

static void *GIVE_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass(GIVE_SERVER_CLASS);
    Class dynamicWorldClass = objc_getClass(GIVE_DYNAMIC_WORLD_CLASS);

    bool itemNameHelperAvailable = GIVE_InstallItemTypeNameHelper();
    fprintf(stderr, "[Give] Dynamic item-name lookup: %s\n",
            itemNameHelperAvailable ? "available" :
            "unavailable; using fallback table");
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
