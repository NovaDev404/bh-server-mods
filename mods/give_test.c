/*
 * Give Test mod
 *
 * Test command:
 *   /give test
 *
 * Attempts to create one Dirt inventory item (InventoryItem type 1048)
 * and insert it into the issuing player's active Blockhead using the
 * game's native addItemToInventory: method.
 *
 * This is intentionally a test-only command. It does not support giving
 * items to other players or arbitrary item IDs.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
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
#define GIVE_ITEM_CLASS "InventoryItem"
#define GIVE_DIRT_ITEM_ID 1048

typedef void (*GIVE_CommandIMP)(id, SEL, id, id);
typedef void (*GIVE_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*GIVE_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*GIVE_UTF8IMP)(id, SEL);
typedef id (*GIVE_AllocIMP)(id, SEL);
typedef id (*GIVE_InitItemIMP)(id, SEL, int, uint16_t, uint16_t, id, id);
typedef void (*GIVE_ReleaseIMP)(id, SEL);
typedef unsigned long (*GIVE_CountIMP)(id, SEL);
typedef id (*GIVE_ObjectAtIndexIMP)(id, SEL, unsigned long);
typedef unsigned char (*GIVE_EqualIMP)(id, SEL, id);
typedef unsigned char (*GIVE_BoolGetterIMP)(id, SEL);
typedef void (*GIVE_DrainIMP)(id, SEL);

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
    return initImp ? ((id (*)(id, SEL))initImp)(pool, initSel) : pool;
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

static bool GIVE_StringEquals(id left, id right) {
    if (!left || !right) return false;
    SEL sel = sel_registerName("isEqualToString:");
    IMP imp = objc_msg_lookup(left, sel);
    return imp && ((GIVE_EqualIMP)imp)(left, sel, right) != 0;
}

static void GIVE_SendMessage(id server, const char *message) {
    if (!server || !message) return;

    id text = GIVE_String(message);
    if (!text) return;

    SEL sel = sel_registerName(
        "sendChatMessage:displayNotification:sendToClients:"
    );
    IMP imp = objc_msg_lookup(server, sel);
    if (imp && GIVE_RealChat) {
        GIVE_RealChat(server, sel, text, 1, nil);
    } else if (imp) {
        ((GIVE_ChatIMP)imp)(server, sel, text, 1, nil);
    }
}

static id GIVE_FindActiveBlockhead(id server, id clientID) {
    if (!server || !clientID) return nil;

    id world = GIVE_ObjectIvar(server, "world");
    id dynamicWorld = GIVE_ObjectIvar(world, "dynamicWorld");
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

static void GIVE_Release(id object) {
    if (!object) return;
    SEL sel = sel_registerName("release");
    IMP imp = objc_msg_lookup(object, sel);
    if (imp) ((GIVE_ReleaseIMP)imp)(object, sel);
}

static id GIVE_CreateDirtItem(void) {
    Class itemClass = objc_getClass(GIVE_ITEM_CLASS);
    if (!itemClass) return nil;

    SEL allocSel = sel_registerName("alloc");
    SEL initSel = sel_registerName(
        "initWithType:dataA:dataB:subItems:dynamicObjectSaveDict:"
    );

    Method allocMethod = class_getClassMethod(itemClass, allocSel);
    Method initMethod = class_getInstanceMethod(itemClass, initSel);
    if (!allocMethod || !initMethod) return nil;

    GIVE_AllocIMP allocImp =
        (GIVE_AllocIMP)method_getImplementation(allocMethod);
    GIVE_InitItemIMP initImp =
        (GIVE_InitItemIMP)method_getImplementation(initMethod);
    if (!allocImp || !initImp) return nil;

    id item = allocImp((id)itemClass, allocSel);
    if (!item) return nil;

    id created = initImp(item, initSel, GIVE_DIRT_ITEM_ID, 0, 0, nil, nil);
    if (!created) GIVE_Release(item);
    return created;
}

static char GIVE_BaseType(const char *encoding) {
    if (!encoding) return '\0';
    while (*encoding &&
           strchr("rnNoORV", *encoding) != NULL) {
        encoding++;
    }
    return *encoding;
}

/*
 * Calls only the one-argument native selector and verifies its runtime
 * signature before invocation. Return types are handled according to their
 * encoded scalar type; unsupported signatures are not called.
 */
static bool GIVE_InsertNative(id blockhead, id item,
                              bool *hasResult, bool *accepted) {
    if (hasResult) *hasResult = false;
    if (accepted) *accepted = false;
    if (!blockhead || !item) return false;

    SEL sel = sel_registerName("addItemToInventory:");
    Method method = class_getInstanceMethod(object_getClass(blockhead), sel);
    if (!method) return false;

    if (method_getNumberOfArguments(method) != 3) return false;

    char *argType = method_copyArgumentType(method, 2);
    char *returnType = method_copyReturnType(method);
    char argBase = GIVE_BaseType(argType);
    char returnBase = GIVE_BaseType(returnType);
    free(argType);
    free(returnType);

    if (argBase != '@') return false;

    IMP imp = method_getImplementation(method);
    if (!imp) return false;

    if (returnBase == 'v') {
        ((void (*)(id, SEL, id))imp)(blockhead, sel, item);
        return true;
    }

    if (!hasResult || !accepted) return false;

    switch (returnBase) {
        case 'B': {
            _Bool result = ((_Bool (*)(id, SEL, id))imp)(
                blockhead, sel, item
            );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'c': {
            signed char result = ((signed char (*)(id, SEL, id))imp)(
                blockhead, sel, item
            );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'C': {
            unsigned char result = ((unsigned char (*)(id, SEL, id))imp)(
                blockhead, sel, item
            );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 's': {
            short result = ((short (*)(id, SEL, id))imp)(
                blockhead, sel, item
            );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'S': {
            unsigned short result = ((unsigned short (*)(id, SEL, id))imp)(
                blockhead, sel, item
            );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'i': {
            int result = ((int (*)(id, SEL, id))imp)(blockhead, sel, item);
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'I': {
            unsigned int result =
                ((unsigned int (*)(id, SEL, id))imp)(blockhead, sel, item);
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'l':
        case 'q': {
            long long result =
                ((long long (*)(id, SEL, id))imp)(blockhead, sel, item);
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        case 'L':
        case 'Q': {
            unsigned long long result =
                ((unsigned long long (*)(id, SEL, id))imp)(
                    blockhead, sel, item
                );
            *hasResult = true;
            *accepted = result != 0;
            return true;
        }
        default:
            return false;
    }
}

static void GIVE_RunTest(id server, id clientID) {
    if (!clientID) {
        GIVE_SendMessage(server,
            "[GiveTest] Run /give test from an online player, not the console.");
        return;
    }

    id blockhead = GIVE_FindActiveBlockhead(server, clientID);
    if (!blockhead) {
        GIVE_SendMessage(server,
            "[GiveTest] Could not find your active Blockhead.");
        return;
    }

    id item = GIVE_CreateDirtItem();
    if (!item) {
        GIVE_SendMessage(server,
            "[GiveTest] Could not create the Dirt inventory item.");
        return;
    }

    bool hasResult = false;
    bool accepted = false;
    bool invoked = GIVE_InsertNative(
        blockhead, item, &hasResult, &accepted
    );

    GIVE_Release(item);

    if (!invoked) {
        GIVE_SendMessage(server,
            "[GiveTest] Native addItemToInventory: was unavailable or had an unsupported signature. Check server logs.");
        return;
    }

    if (hasResult) {
        GIVE_SendMessage(server, accepted
            ? "[GiveTest] Native inventory method accepted the Dirt item."
            : "[GiveTest] Native inventory method rejected the Dirt item (possibly full inventory).");
    } else {
        GIVE_SendMessage(server,
            "[GiveTest] Called native inventory insertion for Dirt. Check your inventory to confirm.");
    }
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
    Class itemClass = objc_getClass(GIVE_ITEM_CLASS);
    if (!serverClass || !itemClass) {
        fprintf(stderr,
            "[GiveTest] BHServer or InventoryItem class not found.\n");
        return NULL;
    }

    SEL chatSel = sel_registerName(
        "sendChatMessage:displayNotification:sendToClients:"
    );
    Method chatMethod = class_getInstanceMethod(serverClass, chatSel);
    if (chatMethod) {
        GIVE_RealChat = (GIVE_ChatIMP)method_getImplementation(chatMethod);
    }

    SEL itemAddSel = sel_registerName("addItemToInventory:");
    Method addMethod = class_getInstanceMethod(
        objc_getClass("Blockhead"), itemAddSel
    );
    if (addMethod) {
        const char *encoding = method_getTypeEncoding(addMethod);
        fprintf(stderr, "[GiveTest] addItemToInventory: type: %s\n",
                encoding ? encoding : "(unknown)");
    } else {
        fprintf(stderr,
            "[GiveTest] Blockhead addItemToInventory: selector not found.\n");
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
