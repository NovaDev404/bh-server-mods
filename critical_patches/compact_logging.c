/*
 * CompactLogging - trims redundant GNUstep NSLog prefixes.
 *
 * GNUstep builds a timestamp/process/PID[/TID] prefix before forwarding an
 * NSLog message through _NSLog_printf_handler. This patch replaces that
 * handler under GSLogLock(), removes the process label, omits the date by
 * default, and collapses PID:TID when both values are identical.
 *
 * The original GNUstep handler is still used for the final write, preserving
 * its configured descriptor, syslog behaviour, and output routing.
 *
 * Set BH_LOG_FULL_DATE=1 to retain YYYY-MM-DD in compact output.
 * Lines that do not match the expected GNUstep prefix are passed through
 * unchanged. printf()/fprintf() output is intentionally not modified.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>

#define COMPACT_LOG_RETRIES       200U
#define COMPACT_LOG_RETRY_NS      10000000L
#define COMPACT_LOG_MAX_BYTES     (4U * 1024U * 1024U)

typedef void (*Compact_NSLogHandler)(id);
typedef id (*Compact_GSLogLockFn)(void);
typedef void (*Compact_LockIMP)(id, SEL);
typedef const char *(*Compact_UTF8IMP)(id, SEL);
typedef id (*Compact_AllocIMP)(id, SEL);
typedef id (*Compact_InitUTF8IMP)(id, SEL, const char *);
typedef void (*Compact_ReleaseIMP)(id, SEL);

static Compact_NSLogHandler *Compact_HandlerSlot = NULL;
static Compact_NSLogHandler Compact_OriginalHandler = NULL;
static bool Compact_KeepDate = false;

static bool Compact_IsDigits(const char *text, size_t length) {
    if (!text || length == 0) return false;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return true;
}

/*
 * Recognise GNUstep's standard:
 * YYYY-MM-DD HH:MM:SS.mmm process[PID]
 * and the Linux variant seen on the server:
 * YYYY-MM-DD HH:MM:SS.mmm process[PID:TID]
 *
 * A timezone token between the timestamp and process name is retained.
 */
static bool Compact_FormatLine(const char *input, char **output) {
    if (!input || !output) return false;
    *output = NULL;

    size_t inputLength = strnlen(input, COMPACT_LOG_MAX_BYTES);
    if (inputLength == 0 || inputLength >= COMPACT_LOG_MAX_BYTES) return false;

    /* Validate the fixed date and clock prefix before changing anything. */
    if (inputLength < 20U ||
        input[4] != '-' || input[7] != '-' || input[10] != ' ' ||
        input[13] != ':' || input[16] != ':' ||
        !Compact_IsDigits(input, 4U) ||
        !Compact_IsDigits(input + 5U, 2U) ||
        !Compact_IsDigits(input + 8U, 2U) ||
        !Compact_IsDigits(input + 11U, 2U) ||
        !Compact_IsDigits(input + 14U, 2U) ||
        !Compact_IsDigits(input + 17U, 2U)) {
        return false;
    }

    const char *timestampStart = input + 11U;
    const char *openBracket = strchr(timestampStart, '[');
    if (!openBracket) return false;

    const char *closeBracket = strchr(openBracket + 1, ']');
    if (!closeBracket) return false;

    /* Find the start of the process token immediately preceding [PID:TID]. */
    const char *processStart = openBracket;
    while (processStart > timestampStart &&
           processStart[-1] != ' ' && processStart[-1] != '\t') {
        --processStart;
    }
    if (processStart == timestampStart) return false;

    const char *timestampEnd = processStart;
    while (timestampEnd > timestampStart &&
           (timestampEnd[-1] == ' ' || timestampEnd[-1] == '\t')) {
        --timestampEnd;
    }
    if (timestampEnd <= timestampStart) return false;

    const char *identifierStart = openBracket + 1;
    size_t identifierLength = (size_t)(closeBracket - identifierStart);
    if (identifierLength == 0) return false;

    const char *colon = memchr(identifierStart, ':', identifierLength);
    const char *identifierEnd = closeBracket;

    if (colon) {
        size_t pidLength = (size_t)(colon - identifierStart);
        size_t tidLength = (size_t)(closeBracket - colon - 1);
        if (!Compact_IsDigits(identifierStart, pidLength) ||
            !Compact_IsDigits(colon + 1, tidLength)) {
            return false;
        }

        /* Keep distinct thread IDs; remove only a redundant PID:TID pair. */
        if (pidLength == tidLength &&
            memcmp(identifierStart, colon + 1, pidLength) == 0) {
            identifierEnd = colon;
        }
    } else if (!Compact_IsDigits(identifierStart, identifierLength)) {
        return false;
    }

    const char *messageStart = closeBracket + 1;
    if (messageStart < input + inputLength && *messageStart == ' ') {
        ++messageStart;
    }

    const char *prefixStart = Compact_KeepDate ? input : timestampStart;
    size_t timestampLength = (size_t)(timestampEnd - prefixStart);
    size_t identifierOutLength = (size_t)(identifierEnd - identifierStart);
    size_t messageLength = (size_t)((input + inputLength) - messageStart);

    /* Enough space for " [" + identifier + "] " + the original message. */
    if (timestampLength > SIZE_MAX - identifierOutLength - messageLength - 5U) {
        return false;
    }

    size_t outputLength = timestampLength + identifierOutLength +
                          messageLength + 4U;
    char *formatted = malloc(outputLength + 1U);
    if (!formatted) return false;

    char *cursor = formatted;
    memcpy(cursor, prefixStart, timestampLength);
    cursor += timestampLength;
    memcpy(cursor, " [", 2U);
    cursor += 2U;
    memcpy(cursor, identifierStart, identifierOutLength);
    cursor += identifierOutLength;
    memcpy(cursor, "] ", 2U);
    cursor += 2U;
    memcpy(cursor, messageStart, messageLength);
    cursor += messageLength;
    *cursor = '\0';

    *output = formatted;
    return true;
}

static void Compact_LoggingHandler(id message) {
    if (!Compact_OriginalHandler) return;
    if (!message) {
        Compact_OriginalHandler(message);
        return;
    }

    SEL utf8Selector = sel_registerName("UTF8String");
    IMP utf8Lookup = objc_msg_lookup(message, utf8Selector);
    if (!utf8Lookup) {
        Compact_OriginalHandler(message);
        return;
    }

    const char *source = ((Compact_UTF8IMP)utf8Lookup)(message, utf8Selector);
    char *formatted = NULL;
    if (!source || !Compact_FormatLine(source, &formatted)) {
        Compact_OriginalHandler(message);
        return;
    }

    Class stringClass = objc_getClass("NSString");
    if (!stringClass) {
        free(formatted);
        Compact_OriginalHandler(message);
        return;
    }

    SEL allocSelector = sel_registerName("alloc");
    SEL initSelector = sel_registerName("initWithUTF8String:");
    SEL releaseSelector = sel_registerName("release");

    IMP allocLookup = objc_msg_lookup((id)stringClass, allocSelector);
    IMP initLookup = objc_msg_lookup((id)stringClass, initSelector);
    if (!allocLookup || !initLookup) {
        free(formatted);
        Compact_OriginalHandler(message);
        return;
    }

    id allocated = ((Compact_AllocIMP)allocLookup)((id)stringClass,
                                                   allocSelector);
    id rewritten = allocated
        ? ((Compact_InitUTF8IMP)initLookup)(allocated, initSelector, formatted)
        : (id)0;
    free(formatted);

    if (!rewritten) {
        Compact_OriginalHandler(message);
        return;
    }

    Compact_OriginalHandler(rewritten);

    IMP releaseLookup = objc_msg_lookup(rewritten, releaseSelector);
    if (releaseLookup) {
        ((Compact_ReleaseIMP)releaseLookup)(rewritten, releaseSelector);
    }
}

static bool Compact_InstallLoggingHandler(void) {
    void *handlerAddress = dlsym(RTLD_DEFAULT, "_NSLog_printf_handler");
    void *lockAddress = dlsym(RTLD_DEFAULT, "GSLogLock");
    if (!handlerAddress || !lockAddress) return false;

    Compact_HandlerSlot = (Compact_NSLogHandler *)handlerAddress;
    Compact_GSLogLockFn getLogLock = (Compact_GSLogLockFn)lockAddress;
    id logLock = getLogLock();
    if (!logLock) return false;

    SEL lockSelector = sel_registerName("lock");
    SEL unlockSelector = sel_registerName("unlock");
    IMP lockLookup = objc_msg_lookup(logLock, lockSelector);
    IMP unlockLookup = objc_msg_lookup(logLock, unlockSelector);
    if (!lockLookup || !unlockLookup) return false;

    Compact_LockIMP lock = (Compact_LockIMP)lockLookup;
    Compact_LockIMP unlock = (Compact_LockIMP)unlockLookup;
    lock(logLock, lockSelector);

    Compact_NSLogHandler current = *Compact_HandlerSlot;
    if (current == Compact_LoggingHandler) {
        unlock(logLock, unlockSelector);
        return Compact_OriginalHandler != NULL;
    }

    if (!current) {
        unlock(logLock, unlockSelector);
        return false;
    }

    Compact_OriginalHandler = current;
    *Compact_HandlerSlot = Compact_LoggingHandler;
    unlock(logLock, unlockSelector);
    return true;
}

static void *Compact_Initialise(void *argument) {
    (void)argument;

    const char *keepDate = getenv("BH_LOG_FULL_DATE");
    Compact_KeepDate = keepDate && strcmp(keepDate, "1") == 0;

    const struct timespec retryDelay = {
        .tv_sec = 0,
        .tv_nsec = COMPACT_LOG_RETRY_NS
    };

    bool installed = false;
    for (unsigned int attempt = 0;
         attempt < COMPACT_LOG_RETRIES && !installed;
         ++attempt) {
        installed = Compact_InstallLoggingHandler();
        if (!installed) nanosleep(&retryDelay, NULL);
    }

    fprintf(stderr, "[CompactLogging] GNUstep NSLog formatter: %s\n",
            installed
                ? (Compact_KeepDate ? "ACTIVE (date retained)" : "ACTIVE")
                : "UNAVAILABLE");
    return NULL;
}

__attribute__((constructor))
static void Compact_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;

    pthread_t thread;
    int result = pthread_create(&thread, NULL, Compact_Initialise, NULL);
    if (result != 0) {
        fprintf(stderr,
                "[CompactLogging] Failed to start initialisation thread: %d\n",
                result);
        return;
    }

    result = pthread_detach(thread);
    if (result != 0) {
        fprintf(stderr,
                "[CompactLogging] Warning: could not detach thread: %d\n",
                result);
    }
}
