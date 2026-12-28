/*
 * IronDome - revised Blockheads server input hardening
 *
 * This version hardens the Objective-C packet parsing and world block-request
 * hooks and a build-verified ENet connection filter for blockheads_server171.
 *
 * The ENet detour is deliberately specific to this non-PIE x86-64 executable:
 * it verifies both target function prologues, relocates the complete 16-byte
 * enet_host_service prologue into an RX trampoline, and installs a 16-byte
 * aligned detour with CMPXCHG16B. The code patch is never removed/reapplied
 * around calls to the original function.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <cpuid.h>
#include <sys/mman.h>
#include <unistd.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <dlfcn.h>

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

#define IRON_PC_PLIST_CLASS       "NSPropertyListSerialization"
#define IRON_PC_DICT_CLASS        "NSMutableDictionary"
#define IRON_NS_DICT_CLASS        "NSDictionary"
#define IRON_NS_DATA_CLASS        "NSData"
#define IRON_NS_STRING_CLASS      "NSString"
#define IRON_WORLD_CLASS          "World"

#define IRON_MAX_PLIST_SIZE       (2UL * 1024UL * 1024UL)
#define IRON_MAX_MESSAGE_LENGTH   4096UL
#define IRON_MAX_ALIAS_LENGTH     64UL

/* Exact addresses and byte signatures from NovaDev404/blockheads-server's
 * blockheads_server171 (ELF64 x86-64 ET_EXEC, ENet 1.3.7). */
#define IRON_ENET_HOST_SERVICE_ADDRESS        ((uintptr_t)0x4dd270)
#define IRON_ENET_PEER_DISCONNECT_NOW_ADDRESS ((uintptr_t)0x4db810)
#define IRON_ENET_PROLOGUE_SIZE               16U
#define IRON_IP_TRACK_SIZE                    128U
#define IRON_IP_WINDOW_MS                     1000ULL
#define IRON_IP_MAX_CONNECTS                  20U
#define IRON_IP_LOG_COOLDOWN_MS               30000ULL

/* Request layout verified against the Blockheads server reconstruction. */
typedef struct {
    uint32_t macroIndex;
    uint8_t createIfNotCreated;
    uint8_t padding[3];
} IronDome_ClientMacroBlockRequest;

typedef struct {
    uint32_t host;
    uint16_t port;
} IronDome_ENetAddress;

typedef struct {
    int type;
    void *peer;
    uint8_t channelID;
    uint32_t data;
    void *packet;
} IronDome_ENetEvent;

typedef struct {
    uint8_t dispatchList[16];
    void *host;
    uint16_t outgoingPeerID;
    uint16_t incomingPeerID;
    uint32_t connectID;
    uint8_t outgoingSessionID;
    uint8_t incomingSessionID;
    uint8_t padding[2];
    IronDome_ENetAddress address;
} IronDome_ENetPeer;

_Static_assert(sizeof(void *) == 8, "IronDome ENet hook requires x86-64");
_Static_assert(offsetof(IronDome_ENetEvent, peer) == 8,
               "Unexpected ENetEvent peer offset");
_Static_assert(offsetof(IronDome_ENetEvent, packet) == 24,
               "Unexpected ENetEvent packet offset");
_Static_assert(offsetof(IronDome_ENetPeer, address) == 36,
               "Unexpected ENetPeer address offset");

/* ------------------------------------------------------------------------- */
/* Objective-C IMP signatures                                                */
/* ------------------------------------------------------------------------- */

typedef id (*IronDome_Plist_IMP)(id, SEL, id, unsigned long,
                                 unsigned long *, id *);
typedef id (*IronDome_DictFactory_IMP)(id, SEL);
typedef unsigned long (*IronDome_Length_IMP)(id, SEL);
typedef BOOL (*IronDome_IsKind_IMP)(id, SEL, Class);
typedef id (*IronDome_Copy_IMP)(id, SEL);
typedef id (*IronDome_Autorelease_IMP)(id, SEL);
typedef id (*IronDome_ObjectForKey_IMP)(id, SEL, id);
typedef void (*IronDome_SetObjectForKey_IMP)(id, SEL, id, id);
typedef id (*IronDome_Alloc_IMP)(id, SEL);
typedef id (*IronDome_InitString_IMP)(id, SEL, const char *);
typedef void (*IronDome_GetBytes_IMP)(id, SEL, void *, unsigned long);
typedef void (*IronDome_RequestForBlock_IMP)(id, SEL,
                                              IronDome_ClientMacroBlockRequest,
                                              id);
typedef int (*IronDome_ENetHostService_IMP)(void *, IronDome_ENetEvent *,
                                            uint32_t);
typedef void (*IronDome_ENetDisconnectNow_IMP)(void *, uint32_t);

/* ------------------------------------------------------------------------- */
/* Original implementations and cached Foundation objects                    */
/* ------------------------------------------------------------------------- */

static IronDome_Plist_IMP IronDome_Real_PlistWithData = NULL;
static IronDome_RequestForBlock_IMP IronDome_Real_RequestForBlock = NULL;

/* These four strings are created once and intentionally retained for the
 * lifetime of the shared object. This avoids allocating new NSString objects
 * for every packet or malformed field. */
static id IronDome_KeyMessage = nil;
static id IronDome_KeyAlias = nil;
static id IronDome_EmptyString = nil;
static id IronDome_UnknownString = nil;

static bool IronDome_PlistHookInstalled = false;
static bool IronDome_WorldHookInstalled = false;
static bool IronDome_GetBytesAvailable = false;
static bool IronDome_ENetHookInstalled = false;
static void *IronDome_ENetTrampoline = NULL;
static IronDome_ENetHostService_IMP IronDome_Real_ENetHostService = NULL;
static IronDome_ENetDisconnectNow_IMP IronDome_ENetDisconnectNow =
    (IronDome_ENetDisconnectNow_IMP)IRON_ENET_PEER_DISCONNECT_NOW_ADDRESS;
static pthread_mutex_t IronDome_StringMutex = PTHREAD_MUTEX_INITIALIZER;

static volatile unsigned long IronDome_RejectedInputCount = 0;
static volatile unsigned long IronDome_ExcessConnectCount = 0;

static void IronDome_LogRejectedInput(const char *reason) {
    unsigned long count = __sync_add_and_fetch(&IronDome_RejectedInputCount, 1);
    if (count <= 3UL || count % 100UL == 0UL) {
        printf("[IronDome] Rejected suspicious input (%s; total=%lu).\\n",
               reason, count);
    }
}

/* ------------------------------------------------------------------------- */
/* Runtime helpers                                                            */
/* ------------------------------------------------------------------------- */

static bool IronDome_IsKindOfClass(id object, Class expectedClass) {
    if (!object || !expectedClass) return false;

    SEL selector = sel_registerName("isKindOfClass:");
    Class runtimeClass = object_getClass(object);
    if (!runtimeClass) return false;

    Method method = class_getInstanceMethod(runtimeClass, selector);
    if (!method) return false;

    IronDome_IsKind_IMP implementation =
        (IronDome_IsKind_IMP)method_getImplementation(method);
    return implementation && implementation(object, selector, expectedClass);
}

static unsigned long IronDome_ObjectLength(id object) {
    if (!object) return 0;

    SEL selector = sel_registerName("length");
    Class runtimeClass = object_getClass(object);
    if (!runtimeClass) return 0;

    Method method = class_getInstanceMethod(runtimeClass, selector);
    if (!method) return 0;

    IronDome_Length_IMP implementation =
        (IronDome_Length_IMP)method_getImplementation(method);
    return implementation ? implementation(object, selector) : 0;
}

static id IronDome_CreateRetainedString(const char *value) {
    Class stringClass = objc_getClass(IRON_NS_STRING_CLASS);
    if (!stringClass || !value) return nil;

    SEL allocSelector = sel_registerName("alloc");
    SEL initSelector = sel_registerName("initWithUTF8String:");

    Method allocMethod = class_getClassMethod(stringClass, allocSelector);
    Method initMethod = class_getInstanceMethod(stringClass, initSelector);
    if (!allocMethod || !initMethod) return nil;

    IronDome_Alloc_IMP allocImplementation =
        (IronDome_Alloc_IMP)method_getImplementation(allocMethod);
    IronDome_InitString_IMP initImplementation =
        (IronDome_InitString_IMP)method_getImplementation(initMethod);

    if (!allocImplementation || !initImplementation) return nil;

    id allocated = allocImplementation((id)stringClass, allocSelector);
    if (!allocated) return nil;

    id result = initImplementation(allocated, initSelector, value);
    return result;
}

static bool IronDome_InitialiseCachedStrings(void) {
    pthread_mutex_lock(&IronDome_StringMutex);

    if (!IronDome_KeyMessage)
        IronDome_KeyMessage = IronDome_CreateRetainedString("message");
    if (!IronDome_KeyAlias)
        IronDome_KeyAlias = IronDome_CreateRetainedString("alias");
    if (!IronDome_EmptyString)
        IronDome_EmptyString = IronDome_CreateRetainedString("");
    if (!IronDome_UnknownString)
        IronDome_UnknownString = IronDome_CreateRetainedString("Unknown");

    bool ready = IronDome_KeyMessage && IronDome_KeyAlias &&
                 IronDome_EmptyString && IronDome_UnknownString;
    pthread_mutex_unlock(&IronDome_StringMutex);
    return ready;
}

static id IronDome_GetSafeEmptyMutableDictionary(void) {
    Class dictionaryClass = objc_getClass(IRON_PC_DICT_CLASS);
    if (!dictionaryClass) return nil;

    SEL selector = sel_registerName("dictionary");
    Method method = class_getClassMethod(dictionaryClass, selector);
    if (!method) return nil;

    IronDome_DictFactory_IMP implementation =
        (IronDome_DictFactory_IMP)method_getImplementation(method);
    return implementation ? implementation((id)dictionaryClass, selector) : nil;
}

static id IronDome_AutoreleaseObject(id object) {
    if (!object) return nil;

    SEL selector = sel_registerName("autorelease");
    Class runtimeClass = object_getClass(object);
    Method method = runtimeClass
        ? class_getInstanceMethod(runtimeClass, selector)
        : NULL;

    if (!method) return object;

    IronDome_Autorelease_IMP implementation =
        (IronDome_Autorelease_IMP)method_getImplementation(method);
    return implementation ? implementation(object, selector) : object;
}

/* ------------------------------------------------------------------------- */
/* ENet connection filter and verified trampoline                           */
/* ------------------------------------------------------------------------- */

#if defined(__x86_64__)
static const uint8_t IronDome_ENetExpectedPrologue[IRON_ENET_PROLOGUE_SIZE] = {
    0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x70,
    0x48, 0x89, 0x7d, 0xf0, 0x48, 0x89, 0x75, 0xe8
};

static const uint8_t IronDome_ENetDisconnectExpected[16] = {
    0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x50,
    0x48, 0x89, 0x7d, 0xf8, 0x89, 0x75, 0xf4, 0x48
};

typedef struct {
    uint32_t ip;
    uint64_t windowStartedMs;
    uint64_t lastLogMs;
    unsigned int count;
} IronDome_IPTrack;

static IronDome_IPTrack IronDome_IPHistory[IRON_IP_TRACK_SIZE];
static unsigned int IronDome_IPHead = 0;
static pthread_mutex_t IronDome_IPMutex = PTHREAD_MUTEX_INITIALIZER;

static uint64_t IronDome_MonotonicMilliseconds(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return ((uint64_t)now.tv_sec * 1000ULL) +
           ((uint64_t)now.tv_nsec / 1000000ULL);
}

/* Returns 0 for allow, 1 for quiet block, and 2 for block + rate-limited log. */
static int IronDome_CheckIPStatus(uint32_t ip) {
    const uint64_t now = IronDome_MonotonicMilliseconds();
    int status = 0;

    pthread_mutex_lock(&IronDome_IPMutex);
    IronDome_IPTrack *entry = NULL;
    for (unsigned int i = 0; i < IRON_IP_TRACK_SIZE; ++i) {
        if (IronDome_IPHistory[i].ip == ip) {
            entry = &IronDome_IPHistory[i];
            break;
        }
    }

    if (!entry) {
        entry = &IronDome_IPHistory[IronDome_IPHead];
        IronDome_IPHead = (IronDome_IPHead + 1U) % IRON_IP_TRACK_SIZE;
        entry->ip = ip;
        entry->windowStartedMs = now;
        entry->lastLogMs = 0;
        entry->count = 1;
    } else if (now < entry->windowStartedMs ||
               now - entry->windowStartedMs >= IRON_IP_WINDOW_MS) {
        entry->windowStartedMs = now;
        entry->count = 1;
    } else if (entry->count < UINT32_MAX) {
        ++entry->count;
    }

    if (entry->count > IRON_IP_MAX_CONNECTS) {
        status = 1;
        if (entry->lastLogMs == 0 || now < entry->lastLogMs ||
            now - entry->lastLogMs >= IRON_IP_LOG_COOLDOWN_MS) {
            entry->lastLogMs = now;
            status = 2;
        }
    }

    pthread_mutex_unlock(&IronDome_IPMutex);
    return status;
}

static bool IronDome_HasCMPXCHG16B(void) {
    unsigned int eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    return (ecx & bit_CMPXCHG16B) != 0;
}

/* Installing while a server thread is already executing an ENet entry point
 * could leave that thread part-way through the prologue being replaced. The
 * constructor therefore only installs this binary patch while it is the sole
 * process thread. It must run before other preloaded plugins create worker
 * threads; the server manager orders this library first at constructor time.
 * A late dlopen deliberately leaves the ENet hook disabled rather than risk
 * a live-code race. */
static bool IronDome_IsSingleThreaded(void) {
    DIR *tasks = opendir("/proc/self/task");
    if (!tasks) return false;

    unsigned int count = 0;
    struct dirent *entry;
    while ((entry = readdir(tasks)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        if (++count > 1U) break;
    }

    closedir(tasks);
    return count == 1U;
}

/* Obtain the existing mapping permissions so the executable page can be
 * returned to its original protection immediately after the atomic patch. */
static bool IronDome_GetMappingProtection(uintptr_t address,
                                          uintptr_t length,
                                          int *protection,
                                          uintptr_t *mappingStart,
                                          uintptr_t *mappingEnd) {
    if (!protection || !mappingStart || !mappingEnd || length == 0) return false;

    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;

    char line[512];
    bool found = false;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long start = 0, end = 0;
        char permissions[5] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, permissions) != 3)
            continue;
        if (address < (uintptr_t)start || address > (uintptr_t)end ||
            length > (uintptr_t)end - address)
            continue;

        int result = 0;
        if (permissions[0] == 'r') result |= PROT_READ;
        if (permissions[1] == 'w') result |= PROT_WRITE;
        if (permissions[2] == 'x') result |= PROT_EXEC;
        *protection = result;
        *mappingStart = (uintptr_t)start;
        *mappingEnd = (uintptr_t)end;
        found = true;
        break;
    }

    fclose(maps);
    return found;
}

static void IronDome_WriteAbsoluteJump(uint8_t output[16], uintptr_t destination) {
    /* mov r11, imm64 ; jmp r11 ; nop ; nop ; nop */
    output[0] = 0x49;
    output[1] = 0xbb;
    memcpy(output + 2, &destination, sizeof(destination));
    output[10] = 0x41;
    output[11] = 0xff;
    output[12] = 0xe3;
    output[13] = 0x90;
    output[14] = 0x90;
    output[15] = 0x90;
}

/* The destination is 16-byte aligned and the CPU feature is checked before
 * use. The lock-prefixed instruction changes the entire detour in one atomic
 * operation, so other threads cannot observe a partially written jump. */
static bool IronDome_AtomicReplace16(void *address,
                                    const uint8_t expected[16],
                                    const uint8_t replacement[16]) {
    if (((uintptr_t)address & 0x0fU) != 0) return false;

    uint64_t expectedLow, expectedHigh, replacementLow, replacementHigh;
    memcpy(&expectedLow, expected, sizeof(expectedLow));
    memcpy(&expectedHigh, expected + 8, sizeof(expectedHigh));
    memcpy(&replacementLow, replacement, sizeof(replacementLow));
    memcpy(&replacementHigh, replacement + 8, sizeof(replacementHigh));

    unsigned char exchanged = 0;
    __asm__ __volatile__(
        "lock cmpxchg16b %1\n\t"
        "setz %0"
        : "=q"(exchanged),
          "+m"(*(volatile __int128 *)address),
          "+a"(expectedLow),
          "+d"(expectedHigh)
        : "b"(replacementLow),
          "c"(replacementHigh)
        : "cc", "memory");

    return exchanged != 0;
}

static int IronDome_Hook_ENetHostService(void *host,
                                         IronDome_ENetEvent *event,
                                         uint32_t timeout) {
    if (!IronDome_Real_ENetHostService) return -1;

    int result = IronDome_Real_ENetHostService(host, event, timeout);
    if (result <= 0 || !event || event->type != 1 || !event->peer)
        return result;

    IronDome_ENetPeer *peer = (IronDome_ENetPeer *)event->peer;
    const uint32_t ip = peer->address.host;
    const int status = IronDome_CheckIPStatus(ip);
    if (status == 0) return result;

    if (status == 2) {
        const unsigned char b[4] = {
            (unsigned char)(ip & 0xffU),
            (unsigned char)((ip >> 8) & 0xffU),
            (unsigned char)((ip >> 16) & 0xffU),
            (unsigned char)((ip >> 24) & 0xffU)
        };
        unsigned long count =
            __sync_add_and_fetch(&IronDome_ExcessConnectCount, 1);
        if (count <= 3UL || count % 100UL == 0UL) {
            printf("[IronDome] Rejected excessive ENet connections from "
                   "%u.%u.%u.%u (total=%lu).\\n",
                   b[0], b[1], b[2], b[3], count);
        }
    }

    /* ENet_EVENT_TYPE_CONNECT is 1. Disconnect before the game layer sees it. */
    IronDome_ENetDisconnectNow(event->peer, 0);
    event->type = 0;
    event->peer = NULL;
    event->channelID = 0;
    event->data = 0;
    event->packet = NULL;
    return 0;
}

static bool IronDome_SetupENetHook(void) {
    if (IronDome_ENetHookInstalled) return true;

    if (!IronDome_HasCMPXCHG16B()) {
        printf("[IronDome] ENet filter unavailable: CPU lacks CMPXCHG16B.\n");
        return false;
    }
    if (!IronDome_IsSingleThreaded()) {
        printf("[IronDome] ENet filter unavailable: server already has multiple threads; ensure anti_dos_attacks.so initialises before thread-creating plugins.\n");
        return false;
    }

    const uintptr_t target = IRON_ENET_HOST_SERVICE_ADDRESS;
    const uintptr_t disconnect = IRON_ENET_PEER_DISCONNECT_NOW_ADDRESS;
    uint8_t current[IRON_ENET_PROLOGUE_SIZE];
    uint8_t disconnectCurrent[sizeof(IronDome_ENetDisconnectExpected)];
    int targetProtection = 0, disconnectProtection = 0;
    uintptr_t targetMapStart = 0, targetMapEnd = 0;
    uintptr_t disconnectMapStart = 0, disconnectMapEnd = 0;

    if (!IronDome_GetMappingProtection(target, sizeof(current),
                                      &targetProtection,
                                      &targetMapStart, &targetMapEnd) ||
        !(targetProtection & PROT_READ) || !(targetProtection & PROT_EXEC) ||
        !IronDome_GetMappingProtection(disconnect, sizeof(disconnectCurrent),
                                       &disconnectProtection,
                                       &disconnectMapStart, &disconnectMapEnd) ||
        !(disconnectProtection & PROT_READ) || !(disconnectProtection & PROT_EXEC)) {
        printf("[IronDome] ENet filter unavailable: expected binary mappings not found.\n");
        return false;
    }

    memcpy(current, (const void *)target, sizeof(current));
    memcpy(disconnectCurrent, (const void *)disconnect, sizeof(disconnectCurrent));
    if (memcmp(current, IronDome_ENetExpectedPrologue, sizeof(current)) != 0 ||
        memcmp(disconnectCurrent, IronDome_ENetDisconnectExpected,
               sizeof(disconnectCurrent)) != 0) {
        printf("[IronDome] ENet filter unavailable: blockheads_server171 signature mismatch.\n");
        return false;
    }

    const long pageSizeValue = sysconf(_SC_PAGESIZE);
    if (pageSizeValue <= 0) return false;
    const uintptr_t pageSize = (uintptr_t)pageSizeValue;
    const uintptr_t pageStart = target & ~(pageSize - 1U);
    if ((target & (pageSize - 1U)) + IRON_ENET_PROLOGUE_SIZE > pageSize ||
        target < targetMapStart || target + sizeof(current) > targetMapEnd) {
        printf("[IronDome] ENet filter unavailable: target alignment/range is unexpected.\n");
        return false;
    }

    void *trampoline = mmap(NULL, pageSize, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (trampoline == MAP_FAILED) {
        perror("[IronDome] ENet trampoline mmap failed");
        return false;
    }

    memcpy(trampoline, current, sizeof(current));
    IronDome_WriteAbsoluteJump((uint8_t *)trampoline + sizeof(current),
                               target + sizeof(current));
    __builtin___clear_cache((char *)trampoline,
                            (char *)trampoline + sizeof(current) + 16U);

    if (mprotect(trampoline, pageSize, PROT_READ | PROT_EXEC) != 0) {
        perror("[IronDome] ENet trampoline mprotect failed");
        munmap(trampoline, pageSize);
        return false;
    }

    uint8_t detour[IRON_ENET_PROLOGUE_SIZE];
    IronDome_WriteAbsoluteJump(detour,
                               (uintptr_t)&IronDome_Hook_ENetHostService);

    if (mprotect((void *)pageStart, pageSize,
                 targetProtection | PROT_WRITE) != 0) {
        perror("[IronDome] ENet target mprotect failed");
        munmap(trampoline, pageSize);
        return false;
    }

    const bool installed = IronDome_AtomicReplace16((void *)target,
                                                    current, detour);
    if (installed) {
        __builtin___clear_cache((char *)target,
                                (char *)target + IRON_ENET_PROLOGUE_SIZE);
    }
    const int restoreResult = mprotect((void *)pageStart, pageSize,
                                       targetProtection);
    if (restoreResult != 0) {
        perror("[IronDome] WARNING: could not restore ENet text-page permissions");
    }

    if (!installed) {
        printf("[IronDome] ENet filter not installed: target bytes changed during setup.\n");
        munmap(trampoline, pageSize);
        return false;
    }

    IronDome_ENetTrampoline = trampoline;
    IronDome_Real_ENetHostService =
        (IronDome_ENetHostService_IMP)IronDome_ENetTrampoline;
    IronDome_ENetHookInstalled = true;
    return true;
}
#else
static bool IronDome_SetupENetHook(void) {
    printf("[IronDome] ENet filter unavailable: this plugin requires x86-64.\n");
    return false;
}
#endif

/* ------------------------------------------------------------------------- */
/* Packet field validation                                                   */
/* ------------------------------------------------------------------------- */

static void IronDome_ReplaceDictionaryValue(
    id dictionary,
    IronDome_SetObjectForKey_IMP setImplementation,
    SEL setSelector,
    id replacement,
    id key
) {
    if (!dictionary || !setImplementation || !replacement || !key) return;
    setImplementation(dictionary, setSelector, replacement, key);
}

static void IronDome_SanitisePacketDictionary(id dictionary) {
    if (!dictionary) return;

    Class dictionaryClass = objc_getClass(IRON_NS_DICT_CLASS);
    Class stringClass = objc_getClass(IRON_NS_STRING_CLASS);
    if (!dictionaryClass || !stringClass) return;
    if (!IronDome_IsKindOfClass(dictionary, dictionaryClass)) return;
    if (!IronDome_InitialiseCachedStrings()) return;

    Class runtimeClass = object_getClass(dictionary);
    if (!runtimeClass) return;

    SEL getSelector = sel_registerName("objectForKey:");
    SEL setSelector = sel_registerName("setObject:forKey:");

    Method getMethod = class_getInstanceMethod(runtimeClass, getSelector);
    Method setMethod = class_getInstanceMethod(runtimeClass, setSelector);
    if (!getMethod || !setMethod) return;

    IronDome_ObjectForKey_IMP getImplementation =
        (IronDome_ObjectForKey_IMP)method_getImplementation(getMethod);
    IronDome_SetObjectForKey_IMP setImplementation =
        (IronDome_SetObjectForKey_IMP)method_getImplementation(setMethod);
    if (!getImplementation || !setImplementation) return;

    /* message: must be a string and must remain within the server-side limit. */
    id message = getImplementation(dictionary, getSelector,
                                   IronDome_KeyMessage);
    if (message &&
        (!IronDome_IsKindOfClass(message, stringClass) ||
         IronDome_ObjectLength(message) > IRON_MAX_MESSAGE_LENGTH)) {
        IronDome_ReplaceDictionaryValue(dictionary, setImplementation,
                                        setSelector, IronDome_EmptyString,
                                        IronDome_KeyMessage);
    }

    /* alias: a separate, shorter limit is appropriate for display names. */
    id alias = getImplementation(dictionary, getSelector, IronDome_KeyAlias);
    if (alias &&
        (!IronDome_IsKindOfClass(alias, stringClass) ||
         IronDome_ObjectLength(alias) > IRON_MAX_ALIAS_LENGTH)) {
        IronDome_ReplaceDictionaryValue(dictionary, setImplementation,
                                        setSelector, IronDome_UnknownString,
                                        IronDome_KeyAlias);
    }
}

/* ------------------------------------------------------------------------- */
/* Objective-C hooks                                                         */
/* ------------------------------------------------------------------------- */

/* Preserve the previous compatibility fallback, but guard the input type
 * and every runtime lookup before calling an IMP. */
static void IronDome_Patch_GetBytesLength(
    id self, SEL command, void *buffer, unsigned long length
) {
    if (!self || (!buffer && length != 0)) return;

    SEL utf8Selector = sel_registerName("UTF8String");
    Class runtimeClass = object_getClass(self);
    if (!runtimeClass) return;

    Method method = class_getInstanceMethod(runtimeClass, utf8Selector);
    if (!method) return;

    typedef const char *(*IronDome_UTF8_IMP)(id, SEL);
    IronDome_UTF8_IMP implementation =
        (IronDome_UTF8_IMP)method_getImplementation(method);
    if (!implementation) return;

    const char *source = implementation(self, utf8Selector);
    if (!source) return;

    size_t sourceLength = strlen(source);
    size_t copyLength = sourceLength < (size_t)length
        ? sourceLength
        : (size_t)length;

    if (copyLength != 0) memcpy(buffer, source, copyLength);
    if (copyLength < (size_t)length) {
        memset((char *)buffer + copyLength, 0,
               (size_t)length - copyLength);
    }
}

static id IronDome_Hook_PlistWithData(
    id self, SEL command, id data, unsigned long options,
    unsigned long *format, id *error
) {
    if (!data || !IronDome_Real_PlistWithData) return nil;

    Class dataClass = objc_getClass(IRON_NS_DATA_CLASS);
    if (!dataClass || !IronDome_IsKindOfClass(data, dataClass)) {
        IronDome_LogRejectedInput("property-list type");
        return nil;
    }

    unsigned long dataLength = IronDome_ObjectLength(data);
    if (dataLength > IRON_MAX_PLIST_SIZE) {
        IronDome_LogRejectedInput("oversized property list");
        return IronDome_GetSafeEmptyMutableDictionary();
    }

    id parsed = IronDome_Real_PlistWithData(self, command, data,
                                             options, format, error);
    if (!parsed) {
        IronDome_LogRejectedInput("malformed property list");
        return IronDome_GetSafeEmptyMutableDictionary();
    }

    /* Do not assume every valid property list has a dictionary root. */
    Class dictionaryClass = objc_getClass(IRON_NS_DICT_CLASS);
    if (!dictionaryClass || !IronDome_IsKindOfClass(parsed, dictionaryClass)) {
        return parsed;
    }

    SEL mutableCopySelector = sel_registerName("mutableCopy");
    Class parsedClass = object_getClass(parsed);
    Method mutableCopyMethod = parsedClass
        ? class_getInstanceMethod(parsedClass, mutableCopySelector)
        : NULL;
    if (!mutableCopyMethod) return parsed;

    IronDome_Copy_IMP mutableCopyImplementation =
        (IronDome_Copy_IMP)method_getImplementation(mutableCopyMethod);
    if (!mutableCopyImplementation) return parsed;

    id mutableDictionary = mutableCopyImplementation(parsed,
                                                       mutableCopySelector);
    if (!mutableDictionary) return parsed;

    IronDome_SanitisePacketDictionary(mutableDictionary);

    /* mutableCopy follows the +1 ownership convention; the original parser
     * returns an autoreleased object, so preserve that return convention. */
    return IronDome_AutoreleaseObject(mutableDictionary);
}

/* The request is a struct passed by value. This matches the layout/signature
 * defined by the server's ClientMacroBlockRequest; the old version treated it as a uint32_t,
 * which can corrupt argument interpretation on x86-64. */
static int IronDome_GetWorldWidthMacro(id worldObject) {
    if (!worldObject) return 0;

    Ivar widthIvar = class_getInstanceVariable(object_getClass(worldObject),
                                               "worldWidthMacro");
    if (!widthIvar) return 0;

    ptrdiff_t offset = ivar_getOffset(widthIvar);
    if (offset < 0) return 0;

    int width = 0;
    memcpy(&width, (const char *)worldObject + offset, sizeof(width));
    return width > 0 ? width : 0;
}

static void IronDome_Hook_RequestForBlock(
    id self, SEL command, IronDome_ClientMacroBlockRequest request,
    id clientID
) {
    if (!IronDome_Real_RequestForBlock) return;

    int worldWidthMacro = IronDome_GetWorldWidthMacro(self);
    if (worldWidthMacro > 0) {
        /* The same world-width-derived bound used by the existing crash
         * nullifier, with wide arithmetic to avoid signed overflow. */
        uint64_t safeLimit = (uint64_t)(unsigned int)worldWidthMacro * 32ULL
                           + 1000ULL;
        if (safeLimit > UINT32_MAX) safeLimit = UINT32_MAX;

        if (request.macroIndex > (uint32_t)safeLimit) {
            return; /* Invalid/out-of-world request: drop without log spam. */
        }
    }

    /* If the world-size ivar is unavailable, do not guess a limit and risk
     * blocking legitimate requests. The original implementation still runs. */
    IronDome_Real_RequestForBlock(self, command, request, clientID);
}

/* ------------------------------------------------------------------------- */
/* Hook installation                                                          */
/* ------------------------------------------------------------------------- */

static bool IronDome_InstallGetBytesFallback(void) {
    Class stringClass = objc_getClass(IRON_NS_STRING_CLASS);
    if (!stringClass) return false;

    SEL selector = sel_registerName("getBytes:length:");
    if (class_getInstanceMethod(stringClass, selector)) {
        return true; /* The server/Foundation already provides this selector. */
    }

    return class_addMethod(stringClass, selector,
                           (IMP)IronDome_Patch_GetBytesLength,
                           "v@:^vL");
}

static bool IronDome_InstallPlistHook(void) {
    if (!IronDome_InitialiseCachedStrings()) return false;

    Class plistClass = objc_getClass(IRON_PC_PLIST_CLASS);
    if (!plistClass) return false;

    SEL selector = sel_registerName(
        "propertyListWithData:options:format:error:");
    Method method = class_getClassMethod(plistClass, selector);
    if (!method) return false;

    IMP current = method_getImplementation(method);
    if (current == (IMP)IronDome_Hook_PlistWithData) {
        IronDome_PlistHookInstalled = true;
        return true;
    }
    if (!current) return false;

    IronDome_Real_PlistWithData = (IronDome_Plist_IMP)current;
    method_setImplementation(method, (IMP)IronDome_Hook_PlistWithData);
    IronDome_PlistHookInstalled = true;
    return true;
}

static bool IronDome_InstallWorldRequestHook(void) {
    Class worldClass = objc_getClass(IRON_WORLD_CLASS);
    if (!worldClass) return false;

    SEL selector = sel_registerName("requestForBlock:fromClient:");
    Method method = class_getInstanceMethod(worldClass, selector);
    if (!method) return false;

    IMP current = method_getImplementation(method);
    if (current == (IMP)IronDome_Hook_RequestForBlock) {
        IronDome_WorldHookInstalled = true;
        return true;
    }
    if (!current) return false;

    IronDome_Real_RequestForBlock = (IronDome_RequestForBlock_IMP)current;
    method_setImplementation(method, (IMP)IronDome_Hook_RequestForBlock);
    IronDome_WorldHookInstalled = true;
    return true;
}

static void *IronDome_Loader(void *argument) {
    (void)argument;

    /* Classes may not all be registered at the exact moment the shared
     * object constructor runs. Retry briefly rather than sleeping a fixed
     * second and reporting success regardless of what was installed. */
    const struct timespec retryDelay = { .tv_sec = 0, .tv_nsec = 100000000L };

    for (unsigned int attempt = 0; attempt < 30; ++attempt) {
        IronDome_InitialiseCachedStrings();

        if (!IronDome_GetBytesAvailable) {
            IronDome_GetBytesAvailable = IronDome_InstallGetBytesFallback();
        }
        if (!IronDome_PlistHookInstalled) {
            IronDome_PlistHookInstalled = IronDome_InstallPlistHook();
        }
        if (!IronDome_WorldHookInstalled) {
            IronDome_WorldHookInstalled = IronDome_InstallWorldRequestHook();
        }

        if (IronDome_GetBytesAvailable && IronDome_PlistHookInstalled &&
            IronDome_WorldHookInstalled) {
            break;
        }

        nanosleep(&retryDelay, NULL);
    }

    printf("[IronDome] Protections: plist=%s, world-bounds=%s, ENet=%s, NSString fallback=%s.\n",
           IronDome_PlistHookInstalled ? "ACTIVE" : "UNAVAILABLE",
           IronDome_WorldHookInstalled ? "ACTIVE" : "UNAVAILABLE",
           IronDome_ENetHookInstalled ? "ACTIVE" : "UNAVAILABLE",
           IronDome_GetBytesAvailable ? "AVAILABLE" : "UNAVAILABLE");

    if (!IronDome_PlistHookInstalled && !IronDome_WorldHookInstalled &&
        !IronDome_GetBytesAvailable && !IronDome_ENetHookInstalled) {
        printf("[IronDome] WARNING: No protections were installed.\n");
    }

    return NULL;
}

__attribute__((constructor)) static void IronDome_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return; // no ObjC runtime in this process

    /* Install the ENet detour synchronously from the shared-object constructor,
     * before starting our loader thread. This is intended for startup loading
     * (for example LD_PRELOAD), before the server begins servicing peers. */
    IronDome_SetupENetHook();

    pthread_t loaderThread;
    int result = pthread_create(&loaderThread, NULL, IronDome_Loader, NULL);
    if (result != 0) {
        printf("[IronDome] Failed to start loader thread (error %d).\n", result);
        return;
    }

    result = pthread_detach(loaderThread);
    if (result != 0) {
        printf("[IronDome] Warning: could not detach loader thread (%d).\n",
               result);
    }
}
