#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <objc/runtime.h>

#define PLAYER_LIMIT_DEFAULT 127
#define PLAYER_LIMIT_MAX 127
#define PLAYER_LIMIT_SCAN 512

typedef void (*PlayerLimit_LoadWorldIMP)(id, SEL, id, id, id,
                                         int, int, int, int,
                                         id, id, id, BOOL, BOOL);

static PlayerLimit_LoadWorldIMP PlayerLimit_OriginalLoadWorld;
static int PlayerLimit_LoadWorldInstalled;
static int PlayerLimit_FullPatched;
static int PlayerLimit_HostPatched;

static int PlayerLimit_ReadConfiguredLimit(void) {
    const char *raw = getenv("BH_MAX_PLAYERS");
    if (!raw || !*raw) return PLAYER_LIMIT_DEFAULT;

    errno = 0;
    char *end = NULL;
    long value = strtol(raw, &end, 10);
    if (errno == ERANGE || end == raw || !end || *end != '\0' ||
        value < 1 || value > PLAYER_LIMIT_MAX) {
        fprintf(stderr,
                "[PLAYER-LIMIT] Invalid BH_MAX_PLAYERS='%s'; using %d (valid range: 1-%d).\n",
                raw, PLAYER_LIMIT_DEFAULT, PLAYER_LIMIT_MAX);
        return PLAYER_LIMIT_DEFAULT;
    }

    return (int)value;
}

static int PlayerLimit_WriteCode(uint8_t *address,
                                 const void *replacement,
                                 size_t length) {
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0 || !address || !replacement || length == 0) return 0;

    uintptr_t pageMask = (uintptr_t)pageSize - 1U;
    uintptr_t pageStart = (uintptr_t)address & ~pageMask;
    uintptr_t pageEnd = ((uintptr_t)address + length + pageMask) & ~pageMask;
    size_t span = (size_t)(pageEnd - pageStart);

    if (mprotect((void *)pageStart, span,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        fprintf(stderr, "[PLAYER-LIMIT] Could not make code writable: %s\n",
                strerror(errno));
        return 0;
    }

    memcpy(address, replacement, length);
    __builtin___clear_cache((char *)address, (char *)address + length);
    __sync_synchronize();

    if (mprotect((void *)pageStart, span, PROT_READ | PROT_EXEC) != 0) {
        fprintf(stderr,
                "[PLAYER-LIMIT] Warning: could not restore code-page permissions: %s\n",
                strerror(errno));
    }

    return 1;
}

static void PlayerLimit_LoadWorldHook(id self, SEL command,
                                      id saveDict, id saveID, id port,
                                      int maxPlayers, int saveDelay,
                                      int worldWidthMacro, int credit,
                                      id cloudSalt, id ownerName, id privacy,
                                      BOOL convertToCustomRules, BOOL noExit) {
    if (!PlayerLimit_OriginalLoadWorld) {
        fprintf(stderr,
                "[PLAYER-LIMIT] Original world-load method unavailable.\n");
        return;
    }

    int configuredLimit = PlayerLimit_ReadConfiguredLimit();
    fprintf(stderr,
            "[PLAYER-LIMIT] Applying %d players (binary requested %d).\n",
            configuredLimit, maxPlayers);

    PlayerLimit_OriginalLoadWorld(self, command, saveDict, saveID, port,
                                   configuredLimit, saveDelay,
                                   worldWidthMacro, credit, cloudSalt,
                                   ownerName, privacy, convertToCustomRules,
                                   noExit);
}

static int PlayerLimit_PatchFullCheck(Class serverClass) {
    Method method = class_getInstanceMethod(
        serverClass, sel_registerName("full"));
    if (!method || method_getNumberOfArguments(method) != 2U) return 0;

    uint8_t *code = (uint8_t *)method_getImplementation(method);
    if (!code) return 0;

    /*
     * Verified blockheads_server171 sequence in -[BHServer full]:
     * 83 7d ec 20 0f 9d c0 88 45 a7
     *
     * The comparison at byte 3 is count >= 32. Raising that immediate
     * leaves the preceding self->maxPlayers check untouched.
     */
    static const uint8_t prefix[] = {0x83, 0x7d, 0xec};
    static const uint8_t suffix[] = {
        0x0f, 0x9d, 0xc0, 0x88, 0x45, 0xa7
    };

    for (size_t i = 0; i + 10U <= PLAYER_LIMIT_SCAN; ++i) {
        if (memcmp(code + i, prefix, sizeof(prefix)) != 0 ||
            memcmp(code + i + 4U, suffix, sizeof(suffix)) != 0) {
            continue;
        }

        if (code[i + 3U] == PLAYER_LIMIT_MAX) return 1;
        if (code[i + 3U] != 32U) return 0;

        const uint8_t replacement = PLAYER_LIMIT_MAX;
        if (!PlayerLimit_WriteCode(code + i + 3U, &replacement,
                                   sizeof(replacement))) {
            return 0;
        }

        fprintf(stderr,
                "[PLAYER-LIMIT] Raised BHServer's hard-coded limit from 32 to %d.\n",
                PLAYER_LIMIT_MAX);
        return 1;
    }

    return 0;
}

static int PlayerLimit_PatchENetPeerCount(Class matchClass) {
    Method method = class_getInstanceMethod(
        matchClass, sel_registerName("startServer"));
    if (!method || method_getNumberOfArguments(method) != 2U) return 0;

    uint8_t *code = (uint8_t *)method_getImplementation(method);
    if (!code) return 0;

    /*
     * Verified blockheads_server171 sequence in -[BHNetServerMatch startServer]:
     * 48 8d 7d e0 b8 20 00 00 00 89 c6
     *
     * The immediate passed to ENet's peerCount argument is 32.
     */
    static const uint8_t prefix[] = {
        0x48, 0x8d, 0x7d, 0xe0, 0xb8
    };
    static const uint8_t suffix[] = {0x89, 0xc6};

    for (size_t i = 0; i + 11U <= PLAYER_LIMIT_SCAN; ++i) {
        if (memcmp(code + i, prefix, sizeof(prefix)) != 0 ||
            memcmp(code + i + 9U, suffix, sizeof(suffix)) != 0) {
            continue;
        }

        uint32_t current = 0;
        memcpy(&current, code + i + 5U, sizeof(current));
        if (current == PLAYER_LIMIT_MAX) return 1;
        if (current != 32U) return 0;

        const uint32_t replacement = PLAYER_LIMIT_MAX;
        if (!PlayerLimit_WriteCode(code + i + 5U, &replacement,
                                   sizeof(replacement))) {
            return 0;
        }

        fprintf(stderr,
                "[PLAYER-LIMIT] Raised ENet peer allocation from 32 to %d.\n",
                PLAYER_LIMIT_MAX);
        return 1;
    }

    return 0;
}

static int PlayerLimit_InstallLoadWorldHook(Class delegateClass) {
    SEL selector = sel_registerName(
        "loadWorldWithSaveDict:saveID:port:maxPlayers:saveDelay:"
        "worldWidthMacro:credit:cloudSalt:ownerName:privacy:"
        "convertToCustomRules:noExit:");
    Method method = class_getInstanceMethod(delegateClass, selector);
    if (!method || method_getNumberOfArguments(method) != 14U) return 0;

    IMP current = method_getImplementation(method);
    if (!current) return 0;
    if (current == (IMP)PlayerLimit_LoadWorldHook) return 1;

    PlayerLimit_OriginalLoadWorld = (PlayerLimit_LoadWorldIMP)current;
    method_setImplementation(method, (IMP)PlayerLimit_LoadWorldHook);

    fprintf(stderr,
            "[PLAYER-LIMIT] World-load hook installed; default is %d (BH_MAX_PLAYERS overrides it).\n",
            PLAYER_LIMIT_DEFAULT);
    return 1;
}

static void *PlayerLimit_InstallThread(void *unused) {
    (void)unused;

    for (int attempt = 0; attempt < 60; ++attempt) {
        Class delegateClass = objc_getClass("CommandLineDelegate");
        Class serverClass = objc_getClass("BHServer");
        Class matchClass = objc_getClass("BHNetServerMatch");

        if (!PlayerLimit_LoadWorldInstalled && delegateClass) {
            PlayerLimit_LoadWorldInstalled =
                PlayerLimit_InstallLoadWorldHook(delegateClass);
        }
        if (!PlayerLimit_FullPatched && serverClass) {
            PlayerLimit_FullPatched = PlayerLimit_PatchFullCheck(serverClass);
        }
        if (!PlayerLimit_HostPatched && matchClass) {
            PlayerLimit_HostPatched = PlayerLimit_PatchENetPeerCount(matchClass);
        }

        if (PlayerLimit_LoadWorldInstalled && PlayerLimit_FullPatched &&
            PlayerLimit_HostPatched) {
            fprintf(stderr, "[PLAYER-LIMIT] Ready: up to %d players.\n",
                    PLAYER_LIMIT_MAX);
            return NULL;
        }

        usleep(100000);
    }

    if (!PlayerLimit_LoadWorldInstalled)
        fprintf(stderr, "[PLAYER-LIMIT] Could not install the world-load hook.\n");
    if (!PlayerLimit_FullPatched)
        fprintf(stderr, "[PLAYER-LIMIT] Could not patch BHServer's 32-player check.\n");
    if (!PlayerLimit_HostPatched)
        fprintf(stderr, "[PLAYER-LIMIT] Could not patch ENet's 32-peer allocation.\n");

    return NULL;
}

__attribute__((constructor))
static void PlayerLimit_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    if (pthread_create(&thread, NULL, PlayerLimit_InstallThread, NULL) == 0) {
        pthread_detach(thread);
    } else {
        fprintf(stderr, "[PLAYER-LIMIT] Could not start initialisation thread.\n");
    }
}
