/*
 * Time mod
 *
 * Adds /time HH:MM to set the world's 24-hour time.
 * /time without an argument displays the current world time.
 * Changing the time requires moderator or admin permissions.
 *
 * The supplied blockheads_server171 binary advances World.worldTime as a
 * double. Its day/night calculation uses worldTime / 900.0; the separate
 * timeOfDayFraction float is not the running world clock.
 *
 * The world's cycle starts at sunrise, while the command presents civil-style
 * time with midnight six hours before that cycle origin. Therefore the
 * displayed clock is world-cycle time + 06:00.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include "command_hook_lock.h"

typedef void (*TIME_CommandIMP)(id, SEL, id, id);
typedef void (*TIME_ChatIMP)(id, SEL, id, unsigned char, id);
typedef id (*TIME_ObjectArgIMP)(id, SEL, id);
typedef id (*TIME_StringFactoryIMP)(id, SEL, const char *);
typedef const char *(*TIME_UTF8IMP)(id, SEL);
typedef id (*TIME_AllocIMP)(id, SEL);
typedef id (*TIME_InitIMP)(id, SEL);
typedef void (*TIME_DrainIMP)(id, SEL);
typedef void (*TIME_VoidIMP)(id, SEL);
typedef unsigned char (*TIME_BoolArgIMP)(id, SEL, id);

static TIME_CommandIMP TIME_RealCommand = NULL;
static TIME_ChatIMP TIME_RealChat = NULL;

static id TIME_CreatePool(void) {
    Class cls = objc_getClass("NSAutoreleasePool");
    if (!cls) return nil;

    SEL allocSel = sel_registerName("alloc");
    IMP allocImp = objc_msg_lookup((id)cls, allocSel);
    if (!allocImp) return nil;

    id pool = ((TIME_AllocIMP)allocImp)((id)cls, allocSel);
    if (!pool) return nil;

    SEL initSel = sel_registerName("init");
    IMP initImp = objc_msg_lookup(pool, initSel);
    return initImp ? ((TIME_InitIMP)initImp)(pool, initSel) : pool;
}

static void TIME_DrainPool(id pool) {
    if (!pool) return;

    SEL sel = sel_registerName("drain");
    IMP imp = objc_msg_lookup(pool, sel);
    if (imp) ((TIME_DrainIMP)imp)(pool, sel);
}

static id TIME_String(const char *value) {
    if (!value) return nil;

    Class cls = objc_getClass("NSString");
    if (!cls) return nil;

    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((TIME_StringFactoryIMP)imp)((id)cls, sel, value) : nil;
}

static const char *TIME_UTF8(id value) {
    if (!value) return NULL;

    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(value, sel);
    return imp ? ((TIME_UTF8IMP)imp)(value, sel) : NULL;
}

static id TIME_ObjectIvar(id object, const char *name) {
    if (!object || !name) return nil;

    Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
    if (!ivar) return nil;

    id value = nil;
    memcpy(&value, (char *)object + ivar_getOffset(ivar), sizeof(value));
    return value;
}

static id TIME_PlayerNameForID(id server, id clientID) {
    if (!server || !clientID) return nil;

    SEL sel = sel_registerName("playerNameForPlayerWithIDIncludingOldPlayers:");
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return nil;

    return ((TIME_ObjectArgIMP)method_getImplementation(method))(server, sel, clientID);
}

static bool TIME_ServerPermission(id server, const char *selectorName, id argument) {
    if (!server || !selectorName || !argument) return false;

    SEL sel = sel_registerName(selectorName);
    Method method = class_getInstanceMethod(object_getClass(server), sel);
    if (!method) return false;

    return ((TIME_BoolArgIMP)method_getImplementation(method))(server, sel, argument) != 0;
}

static bool TIME_IsModeratorOrAdmin(id server, id clientID) {
    /* Server-console commands have no client ID and use owner authority. */
    if (!clientID) return true;

    id alias = TIME_PlayerNameForID(server, clientID);
    if (TIME_ServerPermission(server, "playerIsModWithAlias:", alias)) return true;
    if (TIME_ServerPermission(server, "playerIsAdminWithAlias:", alias)) return true;
    if (TIME_ServerPermission(server, "playerIsCloudWideAdminWithAlias:", alias)) return true;
    if (TIME_ServerPermission(server, "playerIsCloudWideInvisibleAdminWithAlias:", alias)) return true;
    if (TIME_ServerPermission(server, "playerIsOwnerWithAlias:", alias)) return true;
    if (TIME_ServerPermission(server, "playerIsAdminWithID:", clientID)) return true;

    return false;
}

/*
 * The supplied server binary advances World.worldTime and derives its
 * day/night cycle from worldTime / 900.0. timeOfDayFraction is only a
 * separate float value, not the running world clock.
 */
#define TIME_DAY_DURATION_SECONDS 900.0
#define TIME_CLOCK_OFFSET_MINUTES 360

static bool TIME_ReadWorldTime(id world, double *worldTime) {
    if (!world || !worldTime) return false;

    Ivar ivar = class_getInstanceVariable(object_getClass(world), "worldTime");
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding) return false;
    while (*encoding && strchr("rnNoORV", *encoding)) encoding++;

    if (*encoding != 'd') {
        fprintf(stderr, "[Time] Expected World.worldTime to be a double, got: %s\n",
                ivar_getTypeEncoding(ivar));
        return false;
    }

    memcpy(worldTime, (const char *)world + ivar_getOffset(ivar), sizeof(*worldTime));
    return isfinite(*worldTime);
}

static double TIME_DayFraction(double worldTime) {
    double elapsed = fmod(worldTime, TIME_DAY_DURATION_SECONDS);
    if (elapsed < 0.0) elapsed += TIME_DAY_DURATION_SECONDS;
    return elapsed / TIME_DAY_DURATION_SECONDS;
}

static bool TIME_SetCachedDayFraction(id world, double fraction) {
    /* Keep the separate float cache in sync for code that reads it directly. */
    Ivar ivar = class_getInstanceVariable(object_getClass(world), "timeOfDayFraction");
    if (!ivar) return true;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding) return true;
    while (*encoding && strchr("rnNoORV", *encoding)) encoding++;

    void *address = (char *)world + ivar_getOffset(ivar);
    if (*encoding == 'f') {
        float value = (float)fraction;
        memcpy(address, &value, sizeof(value));
    } else if (*encoding == 'd') {
        memcpy(address, &fraction, sizeof(fraction));
    }

    return true;
}

static bool TIME_SetWorldTime(id world, int hours, int minutes) {
    if (!world || hours < 0 || hours > 23 || minutes < 0 || minutes > 59) {
        return false;
    }

    Ivar ivar = class_getInstanceVariable(object_getClass(world), "worldTime");
    if (!ivar) return false;

    const char *encoding = ivar_getTypeEncoding(ivar);
    if (!encoding) return false;
    while (*encoding && strchr("rnNoORV", *encoding)) encoding++;
    if (*encoding != 'd') {
        fprintf(stderr, "[Time] Expected World.worldTime to be a double, got: %s\n",
                ivar_getTypeEncoding(ivar));
        return false;
    }

    double currentWorldTime = 0.0;
    if (!TIME_ReadWorldTime(world, &currentWorldTime)) return false;

    /*
     * Keep the elapsed day count intact. Only replace the current day's
     * position in the 900-second cycle, avoiding a reset of world age.
     */
    double dayNumber = floor(currentWorldTime / TIME_DAY_DURATION_SECONDS);

    /*
     * Convert the displayed clock back to the world's sunrise-based cycle.
     * For example, displayed 06:00 maps to cycle 00:00, and displayed 00:00
     * maps to cycle 18:00.
     */
    int cycleMinutes =
        (hours * 60 + minutes - TIME_CLOCK_OFFSET_MINUTES + 1440) % 1440;
    double fraction = ((double)cycleMinutes) / 1440.0;
    double updatedWorldTime =
        dayNumber * TIME_DAY_DURATION_SECONDS +
        fraction * TIME_DAY_DURATION_SECONDS;

    if (!isfinite(updatedWorldTime)) return false;

    memcpy((char *)world + ivar_getOffset(ivar),
           &updatedWorldTime, sizeof(updatedWorldTime));

    TIME_SetCachedDayFraction(world, fraction);
    return true;
}

static bool TIME_ParseClock(const char *argument, int *hours, int *minutes) {
    if (!argument || !hours || !minutes) return false;

    while (*argument && isspace((unsigned char)*argument)) argument++;

    char value[16];
    size_t length = strlen(argument);
    while (length > 0 && isspace((unsigned char)argument[length - 1])) length--;
    if (length == 0 || length >= sizeof(value)) return false;

    memcpy(value, argument, length);
    value[length] = '\0';

    char *colon = strchr(value, ':');
    if (!colon || strchr(colon + 1, ':')) return false;

    size_t hourDigits = (size_t)(colon - value);
    size_t minuteDigits = strlen(colon + 1);
    if (hourDigits < 1 || hourDigits > 2 || minuteDigits != 2) return false;

    for (size_t i = 0; i < hourDigits; i++) {
        if (!isdigit((unsigned char)value[i])) return false;
    }
    for (size_t i = 0; i < minuteDigits; i++) {
        if (!isdigit((unsigned char)colon[1 + i])) return false;
    }

    *colon = '\0';
    int parsedHours = atoi(value);
    int parsedMinutes = atoi(colon + 1);
    if (parsedHours < 0 || parsedHours > 23 ||
        parsedMinutes < 0 || parsedMinutes > 59) {
        return false;
    }

    *hours = parsedHours;
    *minutes = parsedMinutes;
    return true;
}

static void TIME_SendMessage(id server, const char *message) {
    if (!server || !message || !TIME_RealChat) return;

    id text = TIME_String(message);
    if (text) {
        TIME_RealChat(server,
                      sel_registerName("sendChatMessage:displayNotification:sendToClients:"),
                      text, 1, nil);
    }
}

static void TIME_HandleCommand(id self, SEL command, id commandString, id clientID) {
    const char *raw = TIME_UTF8(commandString);
    if (!raw || strncasecmp(raw, "/time", 5) != 0 ||
        (raw[5] != '\0' && raw[5] != ' ' && raw[5] != '\t')) {
        if (TIME_RealCommand) {
            TIME_RealCommand(self, command, commandString, clientID);
        }
        return;
    }

    id pool = TIME_CreatePool();

    const char *argument = raw + 5;
    while (*argument == ' ' || *argument == '\t') argument++;

    id world = TIME_ObjectIvar(self, "world");
    if (!world) {
        TIME_SendMessage(self, "[Time] The world is not ready yet.");
        TIME_DrainPool(pool);
        return;
    }

    if (*argument == '\0') {
        double worldTime = 0.0;
        if (!TIME_ReadWorldTime(world, &worldTime)) {
            TIME_SendMessage(self, "[Time] Could not read the world's time.");
            TIME_DrainPool(pool);
            return;
        }

        double fraction = TIME_DayFraction(worldTime);
        int totalMinutes = (int)(fraction * 1440.0 + 0.5);
        totalMinutes = (totalMinutes + TIME_CLOCK_OFFSET_MINUTES) % 1440;

        char message[96];
        snprintf(message, sizeof(message), "[Time] Current world time: %02d:%02d.",
                 totalMinutes / 60, totalMinutes % 60);
        TIME_SendMessage(self, message);
        TIME_DrainPool(pool);
        return;
    }

    if (!TIME_IsModeratorOrAdmin(self, clientID)) {
        TIME_SendMessage(self, "[Time] You need moderator or admin permissions to change the time.");
        TIME_DrainPool(pool);
        return;
    }

    int hours = 0;
    int minutes = 0;
    if (!TIME_ParseClock(argument, &hours, &minutes)) {
        TIME_SendMessage(self, "[Time] Usage: /time HH:MM (24-hour time, e.g. /time 13:02).");
        TIME_DrainPool(pool);
        return;
    }

    if (!TIME_SetWorldTime(world, hours, minutes)) {
        TIME_SendMessage(self, "[Time] Could not set the world's time.");
        TIME_DrainPool(pool);
        return;
    }

    char message[96];
    snprintf(message, sizeof(message), "[Time] Set world time to %02d:%02d.",
             hours, minutes);
    TIME_SendMessage(self, message);
    TIME_DrainPool(pool);
}

static void *TIME_Install(void *unused) {
    (void)unused;
    sleep(1);

    Class serverClass = objc_getClass("BHServer");
    if (!serverClass) {
        fprintf(stderr, "[Time] BHServer class not found.\n");
        return NULL;
    }

    int lockFD = BH_CommandHookLock();
    if (lockFD < 0) {
        fprintf(stderr, "[Time] Could not acquire command-hook lock.\n");
        return NULL;
    }

    SEL commandSel = sel_registerName("handleCommand:issueClient:");
    Method commandMethod = class_getInstanceMethod(serverClass, commandSel);
    if (commandMethod) {
        TIME_RealCommand = (TIME_CommandIMP)method_getImplementation(commandMethod);
        method_setImplementation(commandMethod, (IMP)TIME_HandleCommand);
        printf("[Time] /time command hook installed.\n");
    } else {
        fprintf(stderr, "[Time] BHServer command method not found.\n");
    }

    BH_CommandHookUnlock(lockFD);

    Method chatMethod = class_getInstanceMethod(
        serverClass,
        sel_registerName("sendChatMessage:displayNotification:sendToClients:")
    );
    if (chatMethod) {
        TIME_RealChat = (TIME_ChatIMP)method_getImplementation(chatMethod);
    } else {
        fprintf(stderr, "[Time] BHServer chat method not found.\n");
    }

    return NULL;
}

__attribute__((constructor))
static void TIME_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, TIME_Install, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[Time] Failed to create installer thread.\n");
    }
}
