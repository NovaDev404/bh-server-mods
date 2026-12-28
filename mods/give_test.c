/*
 * Give Test mod
 *
 * Test command:
 *   /give test
 *
 * Drops one Dirt item at the issuing player's active Blockhead position.
 * The native DynamicWorld selector and Objective-C ABI were inspected in
 * blockheads_server171:
 *
 *   createFreeBlockAtPosition:ofType:dataA:dataB:subItems:
 *     dynamicObjectSaveDict:hovers:playSound:priorityBlockhead:
 *
 *   v68@0:8{?=ii}16i24S28S32@36@44C52i56@60
 *
 * Dirt's inventory/free-block item type is 1048 (world block ID 6 maps to it
 * in chest_dupe_plus_any_item.c).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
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
#define GIVE_DIRT_ITEM_TYPE 1048

typedef struct {
    int32_t x;
    int32_t y;
} GIVE_Position;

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

/*
 * Matches the executable's method encoding exactly:
 * v68@0:8{?=ii}16i24S28S32@36@44C52i56@60
 */
typedef void (*GIVE_CreateFreeBlockIMP)(
    id, SEL,
    GIVE_Position,       /* position: { int32_t x, int32_t y } */
    int,                 /* ofType */
    uint16_t,            /* dataA */
    uint16_t,            /* dataB */
    id,                  /* subItems */
    id,                  /* dynamicObjectSaveDict */
    unsigned char,       /* hovers */
    int,                 /* playSound */
    id                   /* priorityBlockhead */
);

static GIVE_CommandIMP GIVE_RealCommand = NULL;
static GIVE_ChatIMP GIVE_RealChat = NULL;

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
    if (!server || !message || !GIVE_RealChat) return;

    id text = GIVE_String(message);
    if (!text) return;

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

static void GIVE_RunTest(id server, id clientID) {
    if (!clientID) {
        GIVE_SendMessage(server,
            "[GiveTest] Run /give test from an online player, not the console.");
        return;
    }

    id dynamicWorld = GIVE_GetDynamicWorld(server);
    if (!dynamicWorld) {
        GIVE_SendMessage(server,
            "[GiveTest] The world's DynamicWorld is unavailable.");
        return;
    }

    id blockhead = GIVE_FindActiveBlockhead(dynamicWorld, clientID);
    if (!blockhead) {
        GIVE_SendMessage(server,
            "[GiveTest] Could not find your active online Blockhead.");
        return;
    }

    uint64_t packedPosition = 0;
    if (!GIVE_UInt64Ivar(blockhead, "pos", &packedPosition)) {
        GIVE_SendMessage(server,
            "[GiveTest] Could not read your active Blockhead's position.");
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
            "[GiveTest] Refusing to call free-block method with unexpected "
            "signature: %s\n", actual ? actual : "(unknown)");
        GIVE_SendMessage(server,
            "[GiveTest] Native drop method was missing or had an unexpected signature. Check server logs.");
        return;
    }

    IMP rawImp = method_getImplementation(spawnMethod);
    if (!rawImp) {
        GIVE_SendMessage(server,
            "[GiveTest] Native drop method had no implementation.");
        return;
    }

    GIVE_CreateFreeBlockIMP spawn = (GIVE_CreateFreeBlockIMP)rawImp;

    /*
     * Dirt's item/free-block type is 1048.
     * hovers=1 and playSound=0 match the existing item-spawner mod.
     * priorityBlockhead associates the dropped item with this Blockhead.
     */
    spawn(
        dynamicWorld,
        spawnSel,
        position,
        GIVE_DIRT_ITEM_TYPE,
        1,
        0,
        nil,
        nil,
        1,
        0,
        blockhead
    );

    char message[160];
    snprintf(message, sizeof(message),
        "[GiveTest] Attempted to drop one Dirt item at (%d, %d).",
        position.x, position.y);
    GIVE_SendMessage(server, message);
}

static void GIVE_HandleCommand(id self, SEL command,
                               id commandString, id clientID) {
    const char *raw = GIVE_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/give", 5) != 0 ||
        (raw[5] != '\0' && raw[5] != ' ' && raw[5] != '\t')) {
        if (GIVE_RealCommand) {
            GIVE_RealCommand(self, command, commandString, clientID);
        }
        return;
    }

    char buffer[128];
    snprintf(buffer, sizeof(buffer), "%s", raw);
    char *save = NULL;
    (void)strtok_r(buffer, " \t\r\n", &save);
    char *argument = strtok_r(NULL, " \t\r\n", &save);
    char *extra = strtok_r(NULL, " \t\r\n", &save);

    if (!argument || strcasecmp(argument, "test") != 0 || extra) {
        GIVE_SendMessage(self, "[GiveTest] Usage: /give test");
        return;
    }

    id pool = GIVE_CreatePool();
    GIVE_RunTest(self, clientID);
    GIVE_DrainPool(pool);
}

static void *GIVE_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass(GIVE_SERVER_CLASS);
    Class dynamicWorldClass = objc_getClass(GIVE_DYNAMIC_WORLD_CLASS);
    if (!serverClass || !dynamicWorldClass) {
        fprintf(stderr,
            "[GiveTest] BHServer or DynamicWorld class not found.\n");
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
    fprintf(stderr, "[GiveTest] Native drop method type: %s\n",
            encoding ? encoding : "(unknown)");

    if (!GIVE_ValidateDropMethod(spawnMethod)) {
        fprintf(stderr,
            "[GiveTest] Native drop method signature does not match the "
            "inspected server binary; /give test will refuse to run.\n");
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr,
            "[GiveTest] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        GIVE_RealCommand =
            (GIVE_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)GIVE_HandleCommand);
        printf("[GiveTest] /give test command hook installed.\n");
    } else {
        fprintf(stderr, "[GiveTest] BHServer command method not found.\n");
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
        fprintf(stderr, "[GiveTest] Failed to create installer thread.\n");
    }
}
