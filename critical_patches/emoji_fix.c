/*
 * EmojiFix: repair GNUstep's legacy uppercase Unicode escapes at every chat
 * boundary. In particular, \\UD83D\\UDE42 is UTF-16 for 🙂 but is not valid
 * JSON syntax (JSON requires lowercase \\u). It can otherwise leak into the
 * saved chat history and appear as literal text after a reconnect.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef EMOJIFIX_TEST
#include <stdio.h>
#include <time.h>
#include <pthread.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <strings.h>
#endif

#define EF_MAX_CHAT (64U * 1024U)
#define EF_MAX_DATA (8U * 1024U * 1024U)
#define EF_RETRIES 1000U
#define EF_RETRY_NS 10000000L

static int EF_Hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static bool EF_HexValue(const unsigned char *s, size_t n, size_t p,
                        size_t digits, uint32_t *out) {
    if (!s || !out || p > n || digits > n - p) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < digits; ++i) {
        int h = EF_Hex(s[p + i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return true;
}
static bool EF_EscapedSlash(const unsigned char *s, size_t p) {
    size_t count = 0;
    while (p > count && s[p - count - 1U] == '\\') ++count;
    return (count & 1U) != 0;
}
static size_t EF_AppendScalar(unsigned char *o, size_t p, uint32_t c) {
    if (c <= 0x7fU) o[p++] = (unsigned char)c;
    else if (c <= 0x7ffU) {
        o[p++] = (unsigned char)(0xc0U | (c >> 6));
        o[p++] = (unsigned char)(0x80U | (c & 0x3fU));
    } else if (c <= 0xffffU) {
        o[p++] = (unsigned char)(0xe0U | (c >> 12));
        o[p++] = (unsigned char)(0x80U | ((c >> 6) & 0x3fU));
        o[p++] = (unsigned char)(0x80U | (c & 0x3fU));
    } else {
        o[p++] = (unsigned char)(0xf0U | (c >> 18));
        o[p++] = (unsigned char)(0x80U | ((c >> 12) & 0x3fU));
        o[p++] = (unsigned char)(0x80U | ((c >> 6) & 0x3fU));
        o[p++] = (unsigned char)(0x80U | (c & 0x3fU));
    }
    return p;
}
static bool EF_ReadUTF8(const unsigned char *s, size_t n,
                        uint32_t *cp, size_t *used) {
    if (!s || !n || !cp || !used) return false;
    unsigned char c = s[0];
    if (c < 0x80U) { *cp = c; *used = 1; return true; }
    unsigned int extra;
    uint32_t v;
    if (c >= 0xc2U && c <= 0xdfU) { extra = 1; v = c & 0x1fU; }
    else if (c >= 0xe0U && c <= 0xefU) { extra = 2; v = c & 0x0fU; }
    else if (c >= 0xf0U && c <= 0xf4U) { extra = 3; v = c & 0x07U; }
    else { *used = 1; return false; }
    if (n < (size_t)extra + 1U) { *used = n; return false; }
    for (unsigned int i = 1; i <= extra; ++i) {
        if ((s[i] & 0xc0U) != 0x80U) { *used = 1; return false; }
        v = (v << 6) | (uint32_t)(s[i] & 0x3fU);
    }
    if ((extra == 2U && v < 0x800U) || (extra == 3U && v < 0x10000U) ||
        (v >= 0xd800U && v <= 0xdfffU) || v > 0x10ffffU) {
        *used = 1; return false;
    }
    *cp = v; *used = (size_t)extra + 1U; return true;
}

/* json=true changes legacy \\Uhhhh escapes to valid JSON \\uhhhh escapes.
 * Chat/property-list strings are decoded to actual UTF-8 code points. */
static unsigned char *EF_Normalise(const unsigned char *s, size_t n,
                                   size_t *outN, bool *changed, bool json) {
    if ((!s && n) || !outN || !changed || n > (SIZE_MAX - 16U) / 3U)
        return NULL;
    unsigned char *o = malloc(n * 3U + 16U);
    if (!o) return NULL;
    size_t i = 0, p = 0; bool did = false;
    while (i < n) {
        bool slash = s[i] == '\\' && i + 1U < n && !EF_EscapedSlash(s, i);
        unsigned char marker = slash ? s[i + 1U] : 0;
        if (slash && (json ? marker == 'U' : (marker == 'U' || marker == 'u'))) {
            uint32_t cp = 0;
            /* Also accept an unambiguous eight-digit Unicode scalar. */
            if (EF_HexValue(s, n, i + 2U, 8U, &cp) && cp != 0U &&
                cp <= 0x10ffffU && !(cp >= 0xd800U && cp <= 0xdfffU) &&
                (i + 10U == n || EF_Hex(s[i + 10U]) < 0)) {
                p = EF_AppendScalar(o, p, cp); i += 10U; did = true; continue;
            }
            uint32_t hi = 0;
            if (EF_HexValue(s, n, i + 2U, 4U, &hi)) {
                size_t consumed = 6U; uint32_t scalar = hi;
                bool valid = !(hi >= 0xd800U && hi <= 0xdfffU);
                bool pair = false;
                if (hi >= 0xd800U && hi <= 0xdbffU && i + 12U <= n &&
                    s[i + 6U] == '\\' &&
                    (s[i + 7U] == 'U' || s[i + 7U] == 'u') &&
                    !EF_EscapedSlash(s, i + 6U)) {
                    uint32_t lo = 0;
                    if (EF_HexValue(s, n, i + 8U, 4U, &lo) &&
                        lo >= 0xdc00U && lo <= 0xdfffU) {
                        scalar = 0x10000U + (((hi - 0xd800U) << 10) |
                                             (lo - 0xdc00U));
                        consumed = 12U; valid = true; pair = true;
                    }
                }
                if (valid) {
                    if (json) {
                        o[p++] = '\\'; o[p++] = 'u';
                        memcpy(o + p, s + i + 2U, 4U); p += 4U;
                        if (pair) {
                            o[p++] = '\\'; o[p++] = 'u';
                            memcpy(o + p, s + i + 8U, 4U); p += 4U;
                        }
                    } else p = EF_AppendScalar(o, p, scalar);
                    i += consumed; did = true; continue;
                }
            }
        }
        uint32_t cp = 0; size_t used = 1U;
        if (EF_ReadUTF8(s + i, n - i, &cp, &used)) {
            memcpy(o + p, s + i, used); p += used; i += used;
        } else {
            p = EF_AppendScalar(o, p, 0xfffdU);
            i += used ? used : 1U; did = true;
        }
    }
    o[p] = 0; *outN = p; *changed = did; return o;
}

#ifndef EMOJIFIX_TEST
typedef void (*EF_ChatIMP)(id, SEL, id, unsigned char, id);
typedef void (*EF_ReceiveIMP)(id, SEL, id, unsigned char);
typedef id (*EF_JSONIMP)(id, SEL, id, unsigned long, id *);
typedef id (*EF_PlistReadIMP)(id, SEL, id, unsigned long, unsigned long *, id *);
typedef id (*EF_PlistWriteIMP)(id, SEL, id, unsigned long, unsigned long, id *);
typedef const char *(*EF_UTF8IMP)(id, SEL);
typedef const void *(*EF_BytesIMP)(id, SEL);
typedef unsigned long (*EF_LengthIMP)(id, SEL);
typedef id (*EF_DataFactoryIMP)(id, SEL, const void *, unsigned long);
typedef unsigned char (*EF_IsKindIMP)(id, SEL, Class);

static EF_ChatIMP EF_RealChat;
static EF_ReceiveIMP EF_RealReceive;
static EF_JSONIMP EF_RealJSONRead, EF_RealJSONWrite;
static EF_PlistReadIMP EF_RealPlistRead;
static EF_PlistWriteIMP EF_RealPlistWrite;
static bool EF_ChatOn, EF_ReceiveOn, EF_JSONReadOn, EF_JSONWriteOn;
static bool EF_PlistReadOn, EF_PlistWriteOn;

static bool EF_IsKind(id obj, const char *name) {
    Class cls = name ? objc_getClass(name) : Nil;
    if (!obj || !cls) return false;
    SEL sel = sel_registerName("isKindOfClass:");
    IMP imp = objc_msg_lookup(obj, sel);
    return imp && ((EF_IsKindIMP)imp)(obj, sel, cls) != 0;
}
static id EF_MakeString(const unsigned char *s) {
    Class cls = objc_getClass("NSString");
    if (!cls || !s) return nil;
    SEL sel = sel_registerName("stringWithUTF8String:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((id (*)(id, SEL, const char *))imp)((id)cls, sel,
                                                      (const char *)s) : nil;
}
static id EF_CleanString(id obj) {
    if (!EF_IsKind(obj, "NSString")) return obj;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(obj, sel);
    const char *s = imp ? ((EF_UTF8IMP)imp)(obj, sel) : NULL;
    if (!s) return obj;
    size_t n = strnlen(s, EF_MAX_CHAT + 1U);
    if (!n || n > EF_MAX_CHAT) return obj;
    size_t m = 0; bool changed = false;
    unsigned char *bytes = EF_Normalise((const unsigned char *)s, n,
                                         &m, &changed, false);
    if (!bytes) return obj;
    id result = changed ? EF_MakeString(bytes) : obj;
    free(bytes);
    return result ? result : obj;
}
static id EF_Autorelease(id obj) {
    if (!obj) return nil;
    SEL sel = sel_registerName("autorelease"); IMP imp = objc_msg_lookup(obj, sel);
    return imp ? ((id (*)(id, SEL))imp)(obj, sel) : obj;
}
static void EF_Release(id obj) {
    if (!obj) return;
    SEL sel = sel_registerName("release"); IMP imp = objc_msg_lookup(obj, sel);
    if (imp) ((void (*)(id, SEL))imp)(obj, sel);
}

/* Match only chat-related dictionary keys. The recursive scanner can walk
 * unrelated containers to find nested chat records, but never rewrites their
 * other strings (world names, signs, player metadata, and so on). */
static bool EF_IsChatKey(id key) {
    if (!EF_IsKind(key, "NSString")) return false;
    SEL sel = sel_registerName("UTF8String");
    IMP imp = objc_msg_lookup(key, sel);
    const char *name = imp ? ((EF_UTF8IMP)imp)(key, sel) : NULL;
    if (!name) return false;
    return strcasecmp(name, "message") == 0 || strcasestr(name, "chat") != NULL;
}
static id EF_CleanTree(id obj, unsigned depth, size_t *budget,
                       bool chatContext) {
    if (!obj || !budget || !*budget || depth > 32U) return obj;
    if (EF_IsKind(obj, "NSString"))
        return chatContext ? EF_CleanString(obj) : obj;
    bool dictionary = EF_IsKind(obj, "NSDictionary");
    bool array = !dictionary && EF_IsKind(obj, "NSArray");
    if (!dictionary && !array) return obj;

    SEL countSel = sel_registerName("count");
    SEL indexSel = sel_registerName("objectAtIndex:");
    SEL copySel = sel_registerName("mutableCopy");
    IMP countImp = objc_msg_lookup(obj, countSel);
    if (!countImp) return obj;
    unsigned long count = ((unsigned long (*)(id, SEL))countImp)(obj, countSel);
    id keys = nil;
    IMP keyIndexImp = NULL, valueImp = NULL;
    if (dictionary) {
        SEL allKeysSel = sel_registerName("allKeys");
        IMP allKeysImp = objc_msg_lookup(obj, allKeysSel);
        keys = allKeysImp ? ((id (*)(id, SEL))allKeysImp)(obj, allKeysSel) : nil;
        if (!keys) return obj;
        keyIndexImp = objc_msg_lookup(keys, indexSel);
        valueImp = objc_msg_lookup(obj, sel_registerName("objectForKey:"));
        if (!keyIndexImp || !valueImp) return obj;
        IMP keysCountImp = objc_msg_lookup(keys, countSel);
        if (!keysCountImp) return obj;
        count = ((unsigned long (*)(id, SEL))keysCountImp)(keys, countSel);
    } else {
        keyIndexImp = objc_msg_lookup(obj, indexSel);
        if (!keyIndexImp) return obj;
    }

    id copy = nil; IMP setImp = NULL;
    SEL setSel = sel_registerName("setObject:forKey:");
    SEL replaceSel = sel_registerName("replaceObjectAtIndex:withObject:");
    for (unsigned long i = 0; i < count && *budget; ++i) {
        --(*budget);
        id key = dictionary
            ? ((id (*)(id, SEL, unsigned long))keyIndexImp)(keys, indexSel, i)
            : nil;
        id value = dictionary
            ? ((id (*)(id, SEL, id))valueImp)(obj,
                  sel_registerName("objectForKey:"), key)
            : ((id (*)(id, SEL, unsigned long))keyIndexImp)(obj, indexSel, i);
        bool childContext = chatContext || (dictionary && EF_IsChatKey(key));
        id clean = EF_CleanTree(value, depth + 1U, budget, childContext);
        if (clean == value) continue;
        if (!copy) {
            IMP copyImp = objc_msg_lookup(obj, copySel);
            if (!copyImp) return obj;
            copy = ((id (*)(id, SEL))copyImp)(obj, copySel);
            if (!copy) return obj;
            setImp = objc_msg_lookup(copy, dictionary ? setSel : replaceSel);
            if (!setImp) { EF_Release(copy); return obj; }
        }
        if (dictionary)
            ((void (*)(id, SEL, id, id))setImp)(copy, setSel, clean, key);
        else
            ((void (*)(id, SEL, unsigned long, id))setImp)(copy, replaceSel,
                                                            i, clean);
    }
    return copy ? EF_Autorelease(copy) : obj;
}
static id EF_CleanRoot(id obj) {
    size_t budget = 65536U;
    return EF_CleanTree(obj, 0U, &budget, false);
}
static id EF_MakeData(const unsigned char *s, size_t n) {
    Class cls = objc_getClass("NSData"); if (!cls || !s) return nil;
    SEL sel = sel_registerName("dataWithBytes:length:");
    IMP imp = objc_msg_lookup((id)cls, sel);
    return imp ? ((EF_DataFactoryIMP)imp)((id)cls, sel, s, (unsigned long)n) : nil;
}
static id EF_CleanJSONData(id data) {
    if (!data) return data;
    SEL bs = sel_registerName("bytes"), ls = sel_registerName("length");
    IMP bi = objc_msg_lookup(data, bs), li = objc_msg_lookup(data, ls);
    if (!bi || !li) return data;
    const void *bytes = ((EF_BytesIMP)bi)(data, bs);
    unsigned long n = ((EF_LengthIMP)li)(data, ls);
    if (!bytes || !n || n > EF_MAX_DATA) return data;
    size_t m = 0; bool changed = false;
    unsigned char *normal = EF_Normalise(bytes, (size_t)n, &m, &changed, true);
    if (!normal) return data;
    id result = changed ? EF_MakeData(normal, m) : data;
    free(normal);
    return result ? result : data;
}

static void EF_HookChat(id self, SEL cmd, id message,
                        unsigned char display, id clients) {
    EF_RealChat(self, cmd, EF_CleanString(message), display, clients);
}
static void EF_HookReceive(id self, SEL cmd, id message,
                           unsigned char display) {
    EF_RealReceive(self, cmd, EF_CleanString(message), display);
}
static id EF_HookPlistRead(id self, SEL cmd, id data, unsigned long options,
                           unsigned long *format, id *error) {
    return EF_CleanRoot(EF_RealPlistRead(self, cmd, data, options, format, error));
}
static id EF_HookPlistWrite(id self, SEL cmd, id object, unsigned long format,
                            unsigned long options, id *error) {
    return EF_RealPlistWrite(self, cmd, EF_CleanRoot(object), format, options,
                             error);
}
static id EF_HookJSONRead(id self, SEL cmd, id data, unsigned long options,
                          id *error) {
    id parsed = EF_RealJSONRead(self, cmd, EF_CleanJSONData(data), options, error);
    return EF_CleanRoot(parsed);
}
static id EF_HookJSONWrite(id self, SEL cmd, id object, unsigned long options,
                           id *error) {
    id data = EF_RealJSONWrite(self, cmd, EF_CleanRoot(object), options, error);
    return EF_CleanJSONData(data);
}
static bool EF_HookInstance(Class cls, const char *name, IMP hook,
                            unsigned int argc, IMP *original) {
    if (!cls) return false;
    Method method = class_getInstanceMethod(cls, sel_registerName(name));
    if (!method || method_getNumberOfArguments(method) != argc) return false;
    IMP current = method_getImplementation(method);
    if (current == hook) return *original != NULL;
    if (!current) return false;
    *original = method_setImplementation(method, hook);
    return *original != NULL;
}
static bool EF_HookClass(Class cls, const char *name, IMP hook,
                         unsigned int argc, IMP *original) {
    if (!cls) return false;
    Method method = class_getClassMethod(cls, sel_registerName(name));
    if (!method || method_getNumberOfArguments(method) != argc) return false;
    IMP current = method_getImplementation(method);
    if (current == hook) return *original != NULL;
    if (!current) return false;
    *original = method_setImplementation(method, hook);
    return *original != NULL;
}
static void *EF_Init(void *unused) {
    (void)unused;
    const struct timespec delay = {0, EF_RETRY_NS};
    for (unsigned int i = 0; i < EF_RETRIES; ++i) {
        Class server = objc_getClass("BHServer");
        if (!EF_ChatOn)
            EF_ChatOn = EF_HookInstance(server,
                "sendChatMessage:displayNotification:sendToClients:",
                (IMP)EF_HookChat, 5U, (IMP *)&EF_RealChat);
        if (!EF_ReceiveOn)
            EF_ReceiveOn = EF_HookInstance(server,
                "chatMessageRecieved:displayNotification:",
                (IMP)EF_HookReceive, 4U, (IMP *)&EF_RealReceive);
        Class plist = objc_getClass("NSPropertyListSerialization");
        if (!EF_PlistReadOn)
            EF_PlistReadOn = EF_HookClass(plist,
                "propertyListWithData:options:format:error:",
                (IMP)EF_HookPlistRead, 6U, (IMP *)&EF_RealPlistRead);
        if (!EF_PlistWriteOn)
            EF_PlistWriteOn = EF_HookClass(plist,
                "dataWithPropertyList:format:options:error:",
                (IMP)EF_HookPlistWrite, 6U, (IMP *)&EF_RealPlistWrite);
        Class json = objc_getClass("NSJSONSerialization");
        if (!EF_JSONReadOn)
            EF_JSONReadOn = EF_HookClass(json, "JSONObjectWithData:options:error:",
                (IMP)EF_HookJSONRead, 5U, (IMP *)&EF_RealJSONRead);
        if (!EF_JSONWriteOn)
            EF_JSONWriteOn = EF_HookClass(json, "dataWithJSONObject:options:error:",
                (IMP)EF_HookJSONWrite, 5U, (IMP *)&EF_RealJSONWrite);
        if (EF_ChatOn && EF_PlistReadOn && EF_PlistWriteOn) break;
        nanosleep(&delay, NULL);
    }
    fprintf(stderr, "[EmojiFix] chat(send/receive)=%s/%s plist(read/write)=%s/%s JSON(read/write)=%s/%s\n",
        EF_ChatOn ? "ACTIVE" : "UNAVAILABLE",
        EF_ReceiveOn ? "ACTIVE" : "not present",
        EF_PlistReadOn ? "ACTIVE" : "UNAVAILABLE",
        EF_PlistWriteOn ? "ACTIVE" : "UNAVAILABLE",
        EF_JSONReadOn ? "ACTIVE" : "UNAVAILABLE",
        EF_JSONWriteOn ? "ACTIVE" : "UNAVAILABLE");
    return NULL;
}
__attribute__((constructor)) static void EF_Entry(void) {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, EF_Init, NULL) == 0) pthread_detach(thread);
    else fprintf(stderr, "[EmojiFix] init thread could not start\n");
}
#endif
