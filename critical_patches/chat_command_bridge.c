#define _GNU_SOURCE
#include <objc/runtime.h>
#include <objc/message.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>

/*
 * Player chat arrives through:
 *   GameController chatMessageRecieved:displayNotification:
 *
 * The decoded dictionary contains "message" and "playerID".  Existing mods
 * hook BHServer handleCommand:issueClient:, so this bridge forwards slash
 * commands into that existing hook chain using the sender's player ID.
 */

typedef unsigned char CCB_BOOL;
typedef void (*CCB_ChatIMP)(id, SEL, id, CCB_BOOL);
typedef void (*CCB_CommandIMP)(id, SEL, id, id);
typedef id (*CCB_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*CCB_UTF8IMP)(id, SEL);
typedef id (*CCB_ObjectForKeyIMP)(id, SEL, id);
typedef id (*CCB_ObjectGetterIMP)(id, SEL);
typedef CCB_BOOL (*CCB_ContainsIMP)(id, SEL, id);
typedef id (*CCB_AllocIMP)(id, SEL);
typedef void (*CCB_DrainIMP)(id, SEL);

static CCB_ChatIMP CCB_RealChat = NULL;
static ptrdiff_t CCB_BHServerOffset = -1;

static id CCB_CreatePool(void) {
    Class poolClass = objc_getClass("NSAutoreleasePool");
    if (!poolClass) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)poolClass, allocSel);
    if (!allocImp) return nil;

    id pool = ((CCB_AllocIMP)allocImp)((id)poolClass, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    if (!initImp) return pool;

    return ((CCB_AllocIMP)initImp)(pool, initSel);
}

static void CCB_DrainPool(id pool) {
    if (!pool) return;
    SEL drainSel = sel_registerName("drain");
    IMP drainImp = objc_msg_lookup(pool, drainSel);
    if (drainImp) ((CCB_DrainIMP)drainImp)(pool, drainSel);
}

static id CCB_String(const char *value) {
    if (!value) return nil;

    Class stringClass = objc_getClass("NSString");
    if (!stringClass) return nil;

    SEL selector = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)stringClass, selector);
    if (!imp) return nil;

    return ((CCB_StringFactoryIMP)imp)((id)stringClass, selector, value);
}

static const char *CCB_UTF8(id value) {
    if (!value) return NULL;

    SEL selector = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, selector);
    if (!imp) return NULL;

    return ((CCB_UTF8IMP)imp)(value, selector);
}

static id CCB_DictionaryValue(id dictionary, const char *key) {
    if (!dictionary || !key) return nil;

    id keyObject = CCB_String(key);
    if (!keyObject) return nil;

    SEL selector = sel_registerName("objectForKey:");
    IMP imp = objc_msg_lookup(dictionary, selector);
    if (!imp) return nil;

    return ((CCB_ObjectForKeyIMP)imp)(dictionary, selector, keyObject);
}

static bool CCB_IsConnectedPlayer(id server, id playerID) {
    if (!server || !playerID) return false;

    SEL idsSel = sel_registerName("connectedClientIDs");
    IMP idsImp = objc_msg_lookup(server, idsSel);
    if (!idsImp) return false;

    id connectedIDs = ((CCB_ObjectGetterIMP)idsImp)(server, idsSel);
    if (!connectedIDs) return false;

    SEL containsSel = sel_registerName("containsObject:");
    IMP containsImp = objc_msg_lookup(connectedIDs, containsSel);
    if (!containsImp) return false;

    return ((CCB_ContainsIMP)containsImp)(connectedIDs, containsSel, playerID) != 0;
}

static bool CCB_DispatchPlayerCommand(id gameController, id messageDictionary) {
    if (!gameController || !messageDictionary || CCB_BHServerOffset < 0) return false;

    id pool = CCB_CreatePool();

    id message = CCB_DictionaryValue(messageDictionary, "message");
    id playerID = CCB_DictionaryValue(messageDictionary, "playerID");
    const char *commandText = CCB_UTF8(message);
    const char *playerIDText = CCB_UTF8(playerID);

    /* Normal chat must continue through the original chat handler. */
    if (!commandText || commandText[0] != '/') {
        CCB_DrainPool(pool);
        return false;
    }

    /*
     * Slash commands are consumed here, even if they cannot be dispatched.
     * Passing them to CCB_RealChat as well would make the game's original
     * chat path invoke handleCommand:issueClient: a second time.
     */
    if (!playerIDText || playerIDText[0] == '\\0' ||
        strnlen(commandText, 513) > 512 ||
        strnlen(playerIDText, 129) > 128) {
        fprintf(stderr, "[ChatCommandBridge] Rejected malformed slash command.\\n");
        CCB_DrainPool(pool);
        return true;
    }

    id server = *(id *)((char *)gameController + CCB_BHServerOffset);
    if (!server || !CCB_IsConnectedPlayer(server, playerID)) {
        fprintf(stderr,
                "[ChatCommandBridge] Ignored command with no connected player: %s\\n",
                playerIDText);
        CCB_DrainPool(pool);
        return true;
    }

    Class serverClass = objc_getClass("BHServer");
    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = serverClass
        ? class_getInstanceMethod(serverClass, commandSel)
        : NULL;

    if (!commandMethod) {
        fprintf(stderr, "[ChatCommandBridge] BHServer command handler not found\\n");
        CCB_DrainPool(pool);
        return true;
    }

    /*
     * Resolve the IMP for every command so this enters the complete chain of
     * command hooks installed by the individual mods. Do not send a slash
     * command through the original chat handler afterwards.
     */
    IMP commandImp = method_getImplementation(commandMethod);
    if (commandImp) {
        fprintf(stderr, "[ChatCommandBridge] Dispatching %s from %s\\n",
                commandText, playerIDText);
        ((CCB_CommandIMP)commandImp)(server, commandSel, message, playerID);
    }

    CCB_DrainPool(pool);
    return true;
}

static void CCB_HookChat(id self, SEL command, id messageDictionary, CCB_BOOL displayNotification) {
    if (CCB_DispatchPlayerCommand(self, messageDictionary)) {
        return;
    }

    if (CCB_RealChat) {
        CCB_RealChat(self, command, messageDictionary, displayNotification);
    }
}

static void *CCB_InstallThread(void *unused) {
    /* Let the world and the individual command-mod hooks finish initialising. */
    sleep(3);

    Class gameControllerClass = objc_getClass("GameController");
    Class serverClass = objc_getClass("BHServer");

    Ivar serverIvar = gameControllerClass
        ? class_getInstanceVariable(gameControllerClass, "bhServer")
        : NULL;

    if (serverIvar) CCB_BHServerOffset = ivar_getOffset(serverIvar);

    SEL chatSel = sel_registerName("chatMessageRecieved:displayNotification:");
    Method chatMethod = gameControllerClass
        ? class_getInstanceMethod(gameControllerClass, chatSel)
        : NULL;

    if (!gameControllerClass || !serverClass || CCB_BHServerOffset < 0 || !chatMethod) {
        fprintf(stderr,
                "[ChatCommandBridge] Could not install (GameController/BHServer chat metadata missing)\n");
        return NULL;
    }

    CCB_RealChat = (CCB_ChatIMP)method_getImplementation(chatMethod);
    if (!CCB_RealChat) {
        fprintf(stderr, "[ChatCommandBridge] Original chat implementation missing\n");
        return NULL;
    }

    method_setImplementation(chatMethod, (IMP)CCB_HookChat);

    printf("[ChatCommandBridge] Installed: player chat -> BHServer command hooks\n");
    fflush(stdout);
    return NULL;
}

__attribute__((constructor))
static void CCB_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return; // no ObjC runtime in this process

    pthread_t thread;
    if (pthread_create(&thread, NULL, CCB_InstallThread, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[ChatCommandBridge] Failed to create installer thread\n");
    }
}
