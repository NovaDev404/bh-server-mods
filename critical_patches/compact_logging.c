/*
 * CompactLogging - compacts GNUstep prefixes and normalises server events.
 *
 * GNUstep builds a timestamp/process/PID[/TID] prefix before forwarding an
 * NSLog message through _NSLog_printf_handler. This patch replaces that
 * handler under GSLogLock(), removes the process label, omits the date by
 * default, and collapses PID:TID when both values are identical.
 *
 * The original GNUstep handler is still used for the final write, preserving
 * its configured descriptor, syslog behaviour, and output routing.
 * Known Blockheads events are rewritten to consistent INFO/WARN/ERROR lines;
 * unknown NSLog messages are preserved with heuristic severity classification.
 *
 * Timestamps are always YYYY-MM-DD HH:MM:SS; milliseconds are omitted.
 * Colours: automatic on a terminal; BH_LOG_COLOR=always/never overrides it.
 * Rewritten log messages always end with exactly one newline.
 * Lines that do not match the expected GNUstep prefix are passed through
 * unchanged. printf()/fprintf() output is intentionally not modified.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <limits.h>
#include <unistd.h>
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
typedef id (*Compact_StringWithUTF8IMP)(id, SEL, const char *);

static Compact_NSLogHandler *Compact_HandlerSlot = NULL;
static Compact_NSLogHandler Compact_OriginalHandler = NULL;
static bool Compact_ColourEnabled = false;


#define COMPACT_WORLD_NAME_MAX 512U

static pthread_mutex_t Compact_StateMutex = PTHREAD_MUTEX_INITIALIZER;
static char Compact_CurrentWorldName[COMPACT_WORLD_NAME_MAX] = {0};

static void Compact_SetCurrentWorldName(const char *name, size_t length) {
    pthread_mutex_lock(&Compact_StateMutex);
    if (name && length > 0 && length < sizeof(Compact_CurrentWorldName)) {
        memcpy(Compact_CurrentWorldName, name, length);
        Compact_CurrentWorldName[length] = '\0';
    } else {
        Compact_CurrentWorldName[0] = '\0';
    }
    pthread_mutex_unlock(&Compact_StateMutex);
}

static char *Compact_CreateWorldLoadedMessage(void) {
    char worldName[COMPACT_WORLD_NAME_MAX];
    pthread_mutex_lock(&Compact_StateMutex);
    memcpy(worldName, Compact_CurrentWorldName, sizeof(worldName));
    worldName[sizeof(worldName) - 1U] = '\0';
    pthread_mutex_unlock(&Compact_StateMutex);

    size_t capacity = strlen(worldName) + 64U;
    char *message = malloc(capacity);
    if (!message) return NULL;

    if (worldName[0]) {
        snprintf(message, capacity, "World loaded: \"%s\"", worldName);
    } else {
        snprintf(message, capacity, "World loaded.");
    }
    return message;
}



static bool Compact_ContainsCaseInsensitive(const char *text,
                                             const char *needle) {
    if (!text || !needle || !*needle) return false;
    size_t needleLength = strlen(needle);

    for (const char *p = text; *p; ++p) {
        size_t i = 0;
        while (i < needleLength && p[i]) {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];
            if (tolower(a) != tolower(b)) break;
            ++i;
        }
        if (i == needleLength) return true;
    }
    return false;
}

static void Compact_TrimSpan(const char **start, size_t *length) {
    while (*length && (**start == ' ' || **start == '\t')) {
        ++(*start);
        --(*length);
    }
    while (*length &&
           ((*start)[*length - 1] == ' ' ||
            (*start)[*length - 1] == '\t' ||
            (*start)[*length - 1] == '\r' ||
            (*start)[*length - 1] == '\n')) {
        --(*length);
    }
}

static char *Compact_CopyFormatted(const char *format,
                                   const char *a, size_t aLength,
                                   unsigned long number,
                                   const char *b, size_t bLength,
                                   const char *c, size_t cLength) {
    size_t capacity = aLength + bLength + cLength + 256U;
    char *result = malloc(capacity);
    if (!result) return NULL;

    if (strcmp(format, "world") == 0) {
        /* On-demand servers bind an offset port; BH_PUBLIC_PORT carries the
         * port players actually connect to through the UDP proxy. */
        unsigned long displayPort = number;
        const char *publicPort = getenv("BH_PUBLIC_PORT");
        if (publicPort) {
            char *end = NULL;
            unsigned long parsed = strtoul(publicPort, &end, 10);
            if (end != publicPort && *end == '\0' && parsed > 0 && parsed <= 65535UL) {
                displayPort = parsed;
            }
        }
        snprintf(result, capacity,
                 "World loading: \"%.*s\" (port=%lu, id=%.*s)",
                 (int)aLength, a, displayPort, (int)bLength, b);
    } else if (strcmp(format, "settings") == 0) {
        snprintf(result, capacity,
                 "World configuration: size=%.*s expert_mode=%.*s",
                 (int)aLength, a, (int)bLength, b);
    } else if (strcmp(format, "seed") == 0) {
        snprintf(result, capacity, "World seed: %.*s",
                 (int)aLength, a);
    } else if (strcmp(format, "save") == 0) {
        snprintf(result, capacity, "Save interval: %.*ss",
                 (int)aLength, a);
    } else if (strcmp(format, "player") == 0) {
        snprintf(result, capacity,
                 "Player connected: %.*s (ip=%.*s, id=%.*s)",
                 (int)aLength, a, (int)bLength, b,
                 (int)cLength, c);
    } else {
        free(result);
        return NULL;
    }

    return result;
}

/*
 * NSLog has no severity argument. Severity is inferred conservatively from
 * recognisable message words; otherwise the message is treated as INFO.
 * Known server startup/connection messages are also rewritten into a stable,
 * key=value style without throwing away their original identifiers.
 */
static bool Compact_NormaliseMessage(const char *input,
                                     char **output,
                                     const char **level) {
    if (!input || !output || !level) return false;
    *output = NULL;
    *level = "INFO";

    size_t length = strnlen(input, COMPACT_LOG_MAX_BYTES);
    if (length >= COMPACT_LOG_MAX_BYTES) return false;

    /* Avoid adding a second severity prefix if the caller already supplied one. */
    if (strncmp(input, "INFO ", 5U) == 0) {
        input += 5U;
        length -= 5U;
        *level = "INFO";
    } else if (strncmp(input, "WARN ", 5U) == 0) {
        input += 5U;
        length -= 5U;
        *level = "WARN";
    } else if (strncmp(input, "ERROR ", 6U) == 0) {
        input += 6U;
        length -= 6U;
        *level = "ERROR";
    } else if (strncmp(input, "DEBUG ", 6U) == 0) {
        input += 6U;
        length -= 6U;
        *level = "DEBUG";
    }

    /* Specific error indicators take precedence over warning indicators. */
    if (Compact_ContainsCaseInsensitive(input, "fatal") ||
        Compact_ContainsCaseInsensitive(input, "exception") ||
        Compact_ContainsCaseInsensitive(input, "crash") ||
        Compact_ContainsCaseInsensitive(input, "failed") ||
        Compact_ContainsCaseInsensitive(input, "error")) {
        *level = "ERROR";
    } else if (Compact_ContainsCaseInsensitive(input, "warning") ||
               Compact_ContainsCaseInsensitive(input, "rejected") ||
               Compact_ContainsCaseInsensitive(input, "invalid") ||
               Compact_ContainsCaseInsensitive(input, "unavailable") ||
               Compact_ContainsCaseInsensitive(input, "refused")) {
        *level = "WARN";
    }

    const char *worldPrefix = "Loading world named \"";
    size_t worldPrefixLength = strlen(worldPrefix);
    if (strncmp(input, worldPrefix, worldPrefixLength) == 0) {
        const char *worldStart = input + worldPrefixLength;
        const char *worldEnd = strchr(worldStart, '"');
        if (worldEnd) {
            const char *portMarker = strstr(worldEnd + 1, "on port ");
            if (portMarker) {
                const char *portStart = portMarker + 8;
                char *portEnd = NULL;
                unsigned long port = strtoul(portStart, &portEnd, 10);
                if (portEnd != portStart && port <= 65535UL) {
                    while (*portEnd == ' ') ++portEnd;
                    const char *idMarker = "with id:";
                    size_t idMarkerLength = strlen(idMarker);
                    if (strncmp(portEnd, idMarker, idMarkerLength) == 0) {
                        const char *idStart = portEnd + idMarkerLength;
                        size_t idLength = strlen(idStart);
                        Compact_TrimSpan(&idStart, &idLength);
                        size_t worldLength = (size_t)(worldEnd - worldStart);
                        Compact_SetCurrentWorldName(worldStart, worldLength);
                        char *rewritten = Compact_CopyFormatted(
                            "world", worldStart, worldLength, port,
                            idStart, idLength, NULL, 0);
                        if (rewritten) {
                            *output = rewritten;
                            *level = "INFO";
                            return true;
                        }
                    }
                }
            }
        }
    }

    const char *settingsPrefix = "loading world with size:";
    size_t settingsPrefixLength = strlen(settingsPrefix);
    if (strncmp(input, settingsPrefix, settingsPrefixLength) == 0) {
        const char *sizeStart = input + settingsPrefixLength;
        const char *space = strchr(sizeStart, ' ');
        if (space && strncmp(space, " expertMode:", 12U) == 0) {
            const char *modeStart = space + 12U;
            size_t sizeLength = (size_t)(space - sizeStart);
            size_t modeLength = strcspn(modeStart, " \t\r\n");
            const char *modeValue = modeStart;
            size_t modeValueLength = modeLength;
            if (modeLength == 1U && modeStart[0] == '0') {
                modeValue = "false";
                modeValueLength = 5U;
            } else if (modeLength == 1U && modeStart[0] == '1') {
                modeValue = "true";
                modeValueLength = 4U;
            }
            if (sizeLength && modeLength) {
                char *rewritten = Compact_CopyFormatted(
                    "settings", sizeStart, sizeLength, 0,
                    modeValue, modeValueLength, NULL, 0);
                if (rewritten) {
                    *output = rewritten;
                    *level = "INFO";
                    return true;
                }
            }
        }
    }

    const char *seedPrefix = "using seed:";
    size_t seedPrefixLength = strlen(seedPrefix);
    if (strncmp(input, seedPrefix, seedPrefixLength) == 0) {
        const char *seed = input + seedPrefixLength;
        size_t seedLength = strlen(seed);
        Compact_TrimSpan(&seed, &seedLength);
        char *rewritten = Compact_CopyFormatted(
            "seed", seed, seedLength, 0, NULL, 0, NULL, 0);
        if (rewritten) {
            *output = rewritten;
            *level = "INFO";
            return true;
        }
    }

    const char *savePrefix = "save delay:";
    size_t savePrefixLength = strlen(savePrefix);
    if (strncmp(input, savePrefix, savePrefixLength) == 0) {
        const char *delay = input + savePrefixLength;
        size_t delayLength = strlen(delay);
        Compact_TrimSpan(&delay, &delayLength);
        char *rewritten = Compact_CopyFormatted(
            "save", delay, delayLength, 0, NULL, 0, NULL, 0);
        if (rewritten) {
            *output = rewritten;
            *level = "INFO";
            return true;
        }
    }

    if (strcmp(input, "World load complete.") == 0) {
        *output = Compact_CreateWorldLoadedMessage();
        *level = "INFO";
        return *output != NULL;
    }

    const char *playerMarker = " - Player Connected ";
    const char *playerStart = strstr(input, playerMarker);
    if (playerStart) {
        playerStart += strlen(playerMarker);
        const char *firstPipe = strchr(playerStart, '|');
        const char *secondPipe = firstPipe ? strchr(firstPipe + 1, '|') : NULL;
        if (firstPipe && secondPipe) {
            const char *name = playerStart;
            size_t nameLength = (size_t)(firstPipe - name);
            const char *ip = firstPipe + 1;
            size_t ipLength = (size_t)(secondPipe - ip);
            const char *playerID = secondPipe + 1;
            size_t playerIDLength = strlen(playerID);
            Compact_TrimSpan(&name, &nameLength);
            Compact_TrimSpan(&ip, &ipLength);
            Compact_TrimSpan(&playerID, &playerIDLength);
            char *rewritten = Compact_CopyFormatted(
                "player", name, nameLength, 0,
                ip, ipLength, playerID, playerIDLength);
            if (rewritten) {
                *output = rewritten;
                *level = "INFO";
                return true;
            }
        }
    }

    /* Unrecognised messages remain intact, with an inferred severity label. */
    *output = malloc(length + 1U);
    if (!*output) return false;
    memcpy(*output, input, length);
    (*output)[length] = '\0';
    return true;
}




static bool Compact_ShouldUseColour(void) {
    const char *setting = getenv("BH_LOG_COLOR");
    if (setting) {
        if (strcmp(setting, "always") == 0 || strcmp(setting, "1") == 0) {
            return true;
        }
        if (strcmp(setting, "never") == 0 || strcmp(setting, "0") == 0) {
            return false;
        }
    }

    if (getenv("NO_COLOR")) return false;

    /* GNUstep NSLog normally writes to stderr. Do not colour redirected logs. */
    return isatty(STDERR_FILENO) == 1;
}

static const char *Compact_ColourForLevel(const char *level) {
    if (!Compact_ColourEnabled || !level) return "";
    if (strcmp(level, "INFO") == 0) return "\033[36m";       /* cyan */
    if (strcmp(level, "WARN") == 0) return "\033[1;33m";    /* bold yellow */
    if (strcmp(level, "ERROR") == 0) return "\033[1;31m";   /* bold red */
    if (strcmp(level, "DEBUG") == 0) return "\033[90m";     /* grey */
    return "";
}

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

    /*
     * Normalisers intentionally trim fields such as the world ID. Strip any
     * terminal line ending from the complete message too, then add exactly
     * one newline after formatting. The GNUstep printf handler writes the
     * supplied string as-is, so omitting this newline joins consecutive logs.
     */
    size_t rawMessageLength = (size_t)((input + inputLength) - messageStart);
    while (rawMessageLength > 0 &&
           (messageStart[rawMessageLength - 1U] == '\n' ||
            messageStart[rawMessageLength - 1U] == '\r')) {
        --rawMessageLength;
    }

    char *cleanMessage = malloc(rawMessageLength + 1U);
    if (!cleanMessage) return false;
    memcpy(cleanMessage, messageStart, rawMessageLength);
    cleanMessage[rawMessageLength] = '\0';

    char *normalisedMessage = NULL;
    const char *severity = "INFO";
    bool normalised = Compact_NormaliseMessage(
        cleanMessage, &normalisedMessage, &severity);
    free(cleanMessage);

    if (!normalised || !normalisedMessage) return false;

    /*
     * Keep the full calendar date and whole-second time, but omit GNUstep's
     * fractional seconds. Input layout is YYYY-MM-DD HH:MM:SS.mmm ...
     */
    const size_t timestampLength = 19U;
    size_t identifierOutLength = (size_t)(identifierEnd - identifierStart);
    size_t messageLength = strlen(normalisedMessage);
    size_t severityLength = strlen(severity);

    const char *colour = Compact_ColourForLevel(severity);
    const char *reset = *colour ? "\033[0m" : "";
    size_t colourLength = strlen(colour);
    size_t resetLength = strlen(reset);

    /* Prefix separators + five-column level + message separator + newline. */
    const size_t fixedLength = 11U;
    size_t extraLength = fixedLength + colourLength + resetLength;
    if (timestampLength > SIZE_MAX - identifierOutLength ||
        timestampLength + identifierOutLength > SIZE_MAX - messageLength ||
        timestampLength + identifierOutLength + messageLength >
            SIZE_MAX - extraLength) {
        free(normalisedMessage);
        return false;
    }

    size_t outputLength = timestampLength + identifierOutLength +
                          messageLength + extraLength;
    char *formatted = malloc(outputLength + 1U);
    if (!formatted) {
        free(normalisedMessage);
        return false;
    }

    char *cursor = formatted;
    memcpy(cursor, input, 10U);       /* YYYY-MM-DD */
    cursor += 10U;
    *cursor++ = ' ';
    memcpy(cursor, input + 11U, 8U); /* HH:MM:SS */
    cursor += 8U;
    memcpy(cursor, " [", 2U);
    cursor += 2U;
    memcpy(cursor, identifierStart, identifierOutLength);
    cursor += identifierOutLength;
    memcpy(cursor, "] ", 2U);
    cursor += 2U;

    if (colourLength) {
        memcpy(cursor, colour, colourLength);
        cursor += colourLength;
    }

    memcpy(cursor, severity, severityLength);
    cursor += severityLength;
    while (severityLength++ < 5U) *cursor++ = ' ';

    if (resetLength) {
        memcpy(cursor, reset, resetLength);
        cursor += resetLength;
    }

    *cursor++ = ' ';
    if (messageLength) {
        memcpy(cursor, normalisedMessage, messageLength);
        cursor += messageLength;
    }
    *cursor++ = '\n';
    *cursor = '\0';

    free(normalisedMessage);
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

    /*
     * NSString is a class cluster. On GNUstep, +alloc returns a
     * GSPlaceholderString, which does not implement -initWithUTF8String:.
     * Use the class factory so GNUstep can return its concrete string type.
     */
    SEL stringSelector = sel_registerName("stringWithUTF8String:");
    IMP stringLookup = objc_msg_lookup((id)stringClass, stringSelector);
    if (!stringLookup) {
        free(formatted);
        Compact_OriginalHandler(message);
        return;
    }

    id rewritten = ((Compact_StringWithUTF8IMP)stringLookup)(
        (id)stringClass, stringSelector, formatted);
    free(formatted);

    if (!rewritten) {
        Compact_OriginalHandler(message);
        return;
    }

    /* The class factory returns an autoreleased NSString; the original
       handler consumes it synchronously, within the caller's log context. */
    Compact_OriginalHandler(rewritten);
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

    Compact_ColourEnabled = Compact_ShouldUseColour();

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
            installed ? "ACTIVE" : "UNAVAILABLE");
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
