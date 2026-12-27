// Coordinate WorldEdit commands:
//   /setblock X Y BLOCK
//   /fill X1 Y1 X2 Y2 BLOCK
//   /del X Y [BLOCK]
//   /del X1 Y1 X2 Y2 [BLOCK]
//   /replace X Y OLD NEW
//   /replace X1 Y1 X2 Y2 OLD NEW
// All commands require the Coordinates mod to be enabled.
//   /replace <old_blocktype_id_or_name> <new_blocktype_id_or_name>
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>

// --- Native Includes ---
#include <objc/runtime.h>
#include "command_hook_lock.h"

#ifndef nil
#define nil (id)0
#endif

// ==========================================
// CONFIGURATION
// ==========================================

#define TARGET_SERVER_CLASS "BHServer"
#define TARGET_WORLD_CLASS  "World"
#define SYM_TILE_AT "_Z25tileAtWorldPositionLoadediiP5World"

// --- SELECTORS ---
#define SEL_DYN_WORLD   "dynamicWorld"
#define SEL_GET_PLANT   "getPlantAtPos:" 
#define SEL_REM_PLANT   "removePlantWithoutCreatingFreeblocks"

// Removers
#define SEL_REM_INT     "removeInteractionObjectAtPos:removeBlockhead:"
#define SEL_REM_BENCH   "removeWorkbenchAtPos:removeBlockhead:"
#define SEL_REM_COL     "removeColumnAtPos:"
#define SEL_REM_LAD     "removeLadderAtPos:"
#define SEL_REM_SHAFT   "removeElevatorShaftAtPos:"
#define SEL_REM_MOTOR   "removeElevatorMotorAtPos:"
#define SEL_REM_RAIL    "removeRailAtPos:"
#define SEL_REM_STAIR   "removeStairsAtPos:"
#define SEL_REM_DOOR    "removeDoorAtPos:"
#define SEL_REM_WIN     "removeWindowAtPos:"
#define SEL_REM_PAINT   "removePaintingAtPos:"
#define SEL_REM_TORCH   "removeTorchAtPos:"
#define SEL_REM_EGG     "removeEggAtPos:"
#define SEL_REM_WIRE    "removeWireAtPos:"
#define SEL_REM_WATER   "removeWaterTileAtPos:"
#define SEL_REM_BACK    "removeBackWallAtPos:removeBlockhead:"
#define SEL_REM_BG_CONT "removeAnyBackgroundContentsForTile:atPos:removeBlockhead:"
#define SEL_NUKE        "removeTileAtWorldX:worldY:createContentsFreeblockCount:createForegroundContentsFreeblockCount:removeBlockhead:onlyRemoveCOntents:onlyRemoveForegroundContents:sendWorldChangedNotifcation:dontRemoveContents:"

// Utils
#define SEL_FILL_LONG   "fillTile:atPos:withType:dataA:dataB:placedByClient:saveDict:placedByBlockhead:placedByClientName:"
#define SEL_CMD         "handleCommand:issueClient:"
#define SEL_CHAT        "sendChatMessage:displayNotification:sendToClients:"
#define SEL_UTF8        "UTF8String"
#define SEL_STR         "stringWithUTF8String:"

// Memory
#define SEL_ALLOC       "alloc"
#define SEL_INIT        "init"
#define SEL_DRAIN       "drain"

// --- CONSTANTS ---
#define WE_SAFE_ID  1 
#define WE_AIR_ID   2

// --- STRUCTS ---
typedef struct { int x; int y; } WE_IntPair;

typedef struct {
    int fgID;      
    int contentID; 
    int dataA;     
} WE_BlockDef;

// --- IMP PROTOTYPES ---
typedef id   (*WE_GetDynWorldFunc)(id, SEL);
typedef id   (*WE_GetPlantFunc)(id, SEL, WE_IntPair); 
typedef void (*WE_RemPlantFunc)(id, SEL);   
typedef void (*WE_FillTileFunc)(id, SEL, void*, unsigned long long, int, uint16_t, uint16_t, id, id, id, id);
typedef void (*WE_RemTileFunc)(id, SEL, int, int, int, int, id, BOOL, BOOL, BOOL, BOOL);
typedef void (*WE_RemWaterFunc)(id, SEL, unsigned long long);
typedef void (*WE_RemBackFunc)(id, SEL, unsigned long long, id);
typedef void (*WE_RemBgContFunc)(id, SEL, void*, unsigned long long, id);
typedef id (*WE_DynRemFunc)(id, SEL, unsigned long long); 
typedef id (*WE_DynRemObjFunc)(id, SEL, unsigned long long, id); 
typedef void (*WE_CmdFunc)(id, SEL, id, id);
typedef void (*WE_ChatFunc)(id, SEL, id, BOOL, id);
typedef id (*WE_ArrayWithObjectFunc)(id, SEL, id);
typedef const char* (*WE_StrFunc)(id, SEL);
typedef id   (*WE_StrFactoryFunc)(id, SEL, const char*);
typedef void* (*WE_TileAtFunc)(int, int, id);
typedef int (*WE_CoordinatesEnabledFunc)(void);

// Pool IMPs
typedef id   (*WE_AllocFunc)(id, SEL);
typedef id   (*WE_InitFunc)(id, SEL);
typedef void (*WE_DrainFunc)(id, SEL);

// --- GLOBAL STATE ---
static WE_FillTileFunc     WE_U_Real_Fill = NULL;
static WE_RemTileFunc      WE_U_Real_RemTile = NULL;
static WE_RemWaterFunc     WE_U_Real_RemWater = NULL;
static WE_RemBackFunc      WE_U_Real_RemBack = NULL;
static WE_RemBgContFunc    WE_U_Real_RemBgCont = NULL;
static WE_GetDynWorldFunc  WE_U_GetDynWorld = NULL;
static WE_CmdFunc          WE_U_Real_Cmd = NULL;
static WE_ChatFunc         WE_U_Real_Chat = NULL;
static __thread id          WE_U_MessageClient = NULL;
static WE_TileAtFunc       WE_U_CppTileAt = NULL;

static id WE_U_World = NULL;
static id WE_U_Server = NULL;

// --- HELPERS ---
static const char* WE_GetStr(id strObj) {
    if (!strObj) return "";
    SEL sel = sel_registerName(SEL_UTF8);
    WE_StrFunc f = (WE_StrFunc)class_getMethodImplementation(object_getClass(strObj), sel);
    return f ? f(strObj, sel) : "";
}

static id WE_MkStr(const char* text) {
    Class cls = objc_getClass("NSString");
    SEL sel = sel_registerName(SEL_STR);
    WE_StrFactoryFunc f = (WE_StrFactoryFunc)method_getImplementation(class_getClassMethod(cls, sel));
    return f ? f((id)cls, sel, text) : NULL;
}

static id WE_RecipientsForClient(id clientID) {
    if (!clientID) return nil;
    Class arrayClass = objc_getClass("NSArray");
    if (!arrayClass) return nil;
    SEL sel = sel_registerName("arrayWithObject:");
    Method method = class_getClassMethod(arrayClass, sel);
    if (!method) return nil;
    IMP imp = method_getImplementation(method);
    return imp ? ((WE_ArrayWithObjectFunc)imp)((id)arrayClass, sel, clientID) : nil;
}

static void WE_Chat(const char* fmt, ...) {
    char buffer[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    /* Console commands have no client recipient; log their reply once. */
    if (!WE_U_MessageClient) {
        fprintf(stderr, "%s\n", buffer);
        return;
    }
    if (!WE_U_Server || !WE_U_Real_Chat) {
        fprintf(stderr, "[WorldEdit] Could not deliver reply: chat method unavailable.\n");
        return;
    }

    id recipients = WE_RecipientsForClient(WE_U_MessageClient);
    id text = WE_MkStr(buffer);
    if (!recipients || !text) {
        fprintf(stderr, "[WorldEdit] Could not create private command reply.\n");
        return;
    }
    WE_U_Real_Chat(WE_U_Server, sel_registerName(SEL_CHAT), text, 1, recipients);
}

// --- FULL PARSER ---
static WE_BlockDef WE_Parse(const char* input) {
    WE_BlockDef def = {-1, 0, 0};
    if (!input || !*input) return def;

    if (isdigit((unsigned char)input[0])) {
        errno = 0;
        char *end = NULL;
        long parsed = strtol(input, &end, 10);
        if (errno == ERANGE || end == input || !end || *end != '\0' ||
            parsed < 0 || parsed > 255) return def;
        def.fgID = (int)parsed;
        return def;
    }

    // === TILE TYPES ===
    if (strcasecmp(input, "rock") == 0)             { def.fgID = 0x1; return def; }
    if (strcasecmp(input, "stone") == 0)            { def.fgID = 0x1; return def; }
    if (strcasecmp(input, "air") == 0)              { def.fgID = 0x2; return def; }
    if (strcasecmp(input, "water") == 0)            { def.fgID = 0x3; def.dataA = 255; return def; }
    if (strcasecmp(input, "ice") == 0)              { def.fgID = 0x4; return def; }
    if (strcasecmp(input, "snow") == 0)             { def.fgID = 0x5; return def; }
    if (strcasecmp(input, "dirt") == 0)             { def.fgID = 0x6; return def; }
    if (strcasecmp(input, "sand") == 0)             { def.fgID = 0x7; return def; }
    if (strcasecmp(input, "beach") == 0)            { def.fgID = 0x8; return def; }
    if (strcasecmp(input, "wood") == 0)             { def.fgID = 0x9; return def; }
    if (strcasecmp(input, "cobblestone") == 0)      { def.fgID = 0xA; return def; }
    if (strcasecmp(input, "red_brick") == 0)        { def.fgID = 0xB; return def; }
    if (strcasecmp(input, "limestone") == 0)        { def.fgID = 0xC; return def; }
    if (strcasecmp(input, "limestone_block") == 0)  { def.fgID = 0xD; return def; }
    if (strcasecmp(input, "marble") == 0)           { def.fgID = 0xE; return def; }
    if (strcasecmp(input, "marble_block") == 0)     { def.fgID = 0xF; return def; }
    if (strcasecmp(input, "tc") == 0)               { def.fgID = 0x10; return def; }
    if (strcasecmp(input, "sandstone") == 0)        { def.fgID = 0x11; return def; }
    if (strcasecmp(input, "sandstone_block") == 0)  { def.fgID = 0x12; return def; }
    if (strcasecmp(input, "red_marble") == 0)       { def.fgID = 0x13; return def; }
    if (strcasecmp(input, "red_marble_block") == 0) { def.fgID = 0x14; return def; }
    if (strcasecmp(input, "flax_mat") == 0)         { def.fgID = 0x15; return def; }
    if (strcasecmp(input, "flax_mat_yellow") == 0)  { def.fgID = 0x16; return def; }
    if (strcasecmp(input, "flax_mat_red") == 0)     { def.fgID = 0x17; return def; }
    if (strcasecmp(input, "glass") == 0)            { def.fgID = 0x18; return def; }
    if (strcasecmp(input, "gold_block") == 0)       { def.fgID = 0x1A; return def; }
    if (strcasecmp(input, "dirt_grass") == 0)       { def.fgID = 0x1B; return def; }
    if (strcasecmp(input, "dirt_grass_frozen") == 0){ def.fgID = 0x1C; return def; }
    if (strcasecmp(input, "lapis") == 0)            { def.fgID = 0x1D; return def; }
    if (strcasecmp(input, "lapis_block") == 0)      { def.fgID = 0x1E; return def; }
    if (strcasecmp(input, "lava") == 0)             { def.fgID = 0x1F; def.dataA = 255; return def; }
    if (strcasecmp(input, "wood_plat") == 0)        { def.fgID = 0x20; return def; }
    if (strcasecmp(input, "compost") == 0)          { def.fgID = 0x30; return def; }
    if (strcasecmp(input, "compost_grass") == 0)    { def.fgID = 0x31; return def; }
    if (strcasecmp(input, "basalt") == 0)           { def.fgID = 0x33; return def; }
    if (strcasecmp(input, "basalt_block") == 0)     { def.fgID = 0x34; return def; }
    if (strcasecmp(input, "copper_block") == 0)     { def.fgID = 0x35; return def; }
    if (strcasecmp(input, "tin_block") == 0)        { def.fgID = 0x36; return def; }
    if (strcasecmp(input, "bronze_block") == 0)     { def.fgID = 0x37; return def; }
    if (strcasecmp(input, "iron_block") == 0)       { def.fgID = 0x38; return def; }
    if (strcasecmp(input, "steel_block") == 0)      { def.fgID = 0x39; return def; }
    if (strcasecmp(input, "black_sand") == 0)       { def.fgID = 0x3A; return def; }
    if (strcasecmp(input, "black_glass") == 0)      { def.fgID = 0x3B; return def; }
    if (strcasecmp(input, "leaves") == 0)           { def.fgID = 0x42; return def; }
    if (strcasecmp(input, "platinum_block") == 0)   { def.fgID = 0x43; return def; }
    if (strcasecmp(input, "titanium_block") == 0)   { def.fgID = 0x44; return def; }
    if (strcasecmp(input, "carbon_fiber") == 0)     { def.fgID = 0x45; return def; }
    if (strcasecmp(input, "gravel") == 0)           { def.fgID = 0x46; return def; }
    if (strcasecmp(input, "amethyst_block") == 0)   { def.fgID = 0x47; return def; }
    if (strcasecmp(input, "sapphire_block") == 0)   { def.fgID = 0x48; return def; }
    if (strcasecmp(input, "emerald_block") == 0)    { def.fgID = 0x49; return def; }
    if (strcasecmp(input, "ruby_block") == 0)       { def.fgID = 0x4A; return def; }
    if (strcasecmp(input, "diamond_block") == 0)    { def.fgID = 0x4B; return def; }
    if (strcasecmp(input, "plaster") == 0)          { def.fgID = 0x4C; return def; }
    if (strcasecmp(input, "lum_plaster") == 0)      { def.fgID = 0x4D; return def; }

    // === TILE CONTENTS (ORES) ===
    if (strcasecmp(input, "flint") == 0)      { def.fgID = 6; def.contentID = 0x1; return def; } 
    if (strcasecmp(input, "clay") == 0)       { def.fgID = 6; def.contentID = 0x2; return def; } 
    
    if (strcasecmp(input, "ruby") == 0)       { def.fgID = 1; def.contentID = 0x33; return def; } 
    if (strcasecmp(input, "emerald") == 0)    { def.fgID = 1; def.contentID = 0x35; return def; } 
    if (strcasecmp(input, "sapphire") == 0)   { def.fgID = 1; def.contentID = 0x37; return def; } 
    if (strcasecmp(input, "amethyst") == 0)   { def.fgID = 1; def.contentID = 0x39; return def; } 
    if (strcasecmp(input, "diamond") == 0)    { def.fgID = 1; def.contentID = 0x3B; return def; } 
    if (strcasecmp(input, "copper") == 0)     { def.fgID = 1; def.contentID = 0x3D; return def; } 
    if (strcasecmp(input, "tin") == 0)        { def.fgID = 1; def.contentID = 0x3E; return def; } 
    if (strcasecmp(input, "iron") == 0)       { def.fgID = 1; def.contentID = 0x3F; return def; } 
    if (strcasecmp(input, "coal") == 0)       { def.fgID = 1; def.contentID = 0x41; return def; } 
    if (strcasecmp(input, "gold") == 0)       { def.fgID = 1; def.contentID = 0x4D; return def; } 
    if (strcasecmp(input, "platinum") == 0)   { def.fgID = 1; def.contentID = 0x6A; return def; } 
    if (strcasecmp(input, "titanium") == 0)   { def.fgID = 1; def.contentID = 0x6B; return def; } 

    // Special Ores
    if (strcasecmp(input, "oil") == 0)        { def.fgID = 12; def.contentID = 0x40; return def; } 
    if (strcasecmp(input, "charcoal") == 0)   { def.fgID = 0;  def.contentID = 0x2D; return def; } 

    // === TILE CONTENTS (Objects) ===
    if (strcasecmp(input, "ladder") == 0)     { def.fgID = 0; def.contentID = 0x42; return def; }
    if (strcasecmp(input, "door") == 0)       { def.fgID = 0; def.contentID = 0x46; return def; }
    if (strcasecmp(input, "trapdoor") == 0)   { def.fgID = 0; def.contentID = 0x4B; return def; }
    if (strcasecmp(input, "window") == 0)     { def.fgID = 0; def.contentID = 0x45; return def; }
    if (strcasecmp(input, "black_window") == 0){def.fgID = 0; def.contentID = 0x5F; return def; }
    if (strcasecmp(input, "rail") == 0)       { def.fgID = 0; def.contentID = 0x62; return def; }
    if (strcasecmp(input, "column") == 0)     { def.fgID = 0; def.contentID = 0x64; return def; }
    if (strcasecmp(input, "stairs") == 0)     { def.fgID = 0; def.contentID = 0x65; return def; }
    if (strcasecmp(input, "wire") == 0)       { def.fgID = 0; def.contentID = 0x60; return def; }
    if (strcasecmp(input, "chest") == 0)      { def.fgID = 0; def.contentID = 0x156; return def; }
    if (strcasecmp(input, "safe") == 0)       { def.fgID = 0; def.contentID = 0x12A; return def; }
    if (strcasecmp(input, "shelf") == 0)      { def.fgID = 0; def.contentID = 0x77; return def; }
    if (strcasecmp(input, "sign") == 0)       { def.fgID = 0; def.contentID = 0xB0; return def; }
    if (strcasecmp(input, "bed") == 0)        { def.fgID = 0; def.contentID = 0xC9; return def; }
    if (strcasecmp(input, "gold_bed") == 0)   { def.fgID = 0; def.contentID = 0x132; return def; }
    
    // Tech
    if (strcasecmp(input, "workbench") == 0)           { def.fgID = 0; def.contentID = 0x2E; return def; }
    if (strcasecmp(input, "portal") == 0)              { def.fgID = 0; def.contentID = 0x64; return def; }
    if (strcasecmp(input, "press") == 0)               { def.fgID = 0; def.contentID = 0x154; return def; }
    if (strcasecmp(input, "furnace") == 0)             { def.fgID = 0; def.contentID = 0x144; return def; }
    if (strcasecmp(input, "kiln") == 0)                { def.fgID = 0; def.contentID = 0x158; return def; }
    if (strcasecmp(input, "steam_generator") == 0)     { def.fgID = 0; def.contentID = 0x13B; return def; }
    if (strcasecmp(input, "electric_kiln") == 0)       { def.fgID = 0; def.contentID = 0x13D; return def; }
    if (strcasecmp(input, "electric_furnace") == 0)    { def.fgID = 0; def.contentID = 0x1DA; return def; }
    if (strcasecmp(input, "electric_stove") == 0)      { def.fgID = 0; def.contentID = 0x220; return def; }
    if (strcasecmp(input, "solar_panel") == 0)         { def.fgID = 0; def.contentID = 0x223; return def; }
    if (strcasecmp(input, "flywheel") == 0)            { def.fgID = 0; def.contentID = 0x225; return def; }
    if (strcasecmp(input, "electric_metal_bench") == 0){ def.fgID = 0; def.contentID = 0x1DC; return def; }
    if (strcasecmp(input, "egg_extractor") == 0)       { def.fgID = 0; def.contentID = 0x2E0; return def; }
    if (strcasecmp(input, "pizza_oven") == 0)          { def.fgID = 0; def.contentID = 0x2E3; return def; }
    if (strcasecmp(input, "refinery") == 0)            { def.fgID = 0; def.contentID = 0xBD; return def; } 
    
    // Lights
    if (strcasecmp(input, "torch") == 0)         { def.fgID = 0; def.contentID = 0x31; return def; }
    if (strcasecmp(input, "lantern") == 0)       { def.fgID = 0; def.contentID = 0x32; return def; }
    if (strcasecmp(input, "steel_lantern") == 0) { def.fgID = 0; def.contentID = 0x57; return def; }
    if (strcasecmp(input, "ice_torch") == 0)     { def.fgID = 0; def.contentID = 0x61; return def; }
    if (strcasecmp(input, "chandelier_ame") == 0){ def.fgID = 0; def.contentID = 0x52; return def; }
    if (strcasecmp(input, "chandelier_sap") == 0){ def.fgID = 0; def.contentID = 0x53; return def; }
    if (strcasecmp(input, "chandelier_eme") == 0){ def.fgID = 0; def.contentID = 0x54; return def; }
    if (strcasecmp(input, "chandelier_rub") == 0){ def.fgID = 0; def.contentID = 0x55; return def; }
    if (strcasecmp(input, "chandelier_dia") == 0){ def.fgID = 0; def.contentID = 0x56; return def; }
    if (strcasecmp(input, "steel_downlight") == 0){ def.fgID = 0; def.contentID = 0x66; return def; }
    if (strcasecmp(input, "steel_uplight") == 0)  { def.fgID = 0; def.contentID = 0x69; return def; }

    def.fgID = -1; return def;
}

static void* WE_GetPtr(WE_IntPair pos) {
    if (!WE_U_CppTileAt || !WE_U_World) return NULL;
    if (pos.y < 0 || pos.y > 1024) return NULL;
    return WE_U_CppTileAt(pos.x, pos.y, WE_U_World);
}

// --- CORE LOGIC: NUKE ---

static void WE_RunDynRemover(id dynWorld, const char* selName, unsigned long long packedPos) {
    SEL sel = sel_registerName(selName);
    if (!class_getInstanceMethod(object_getClass(dynWorld), sel)) return;
    WE_DynRemFunc f = (WE_DynRemFunc)method_getImplementation(class_getInstanceMethod(object_getClass(dynWorld), sel));
    if (f) f(dynWorld, sel, packedPos);
}

static void WE_RunDynRemoverObj(id dynWorld, const char* selName, unsigned long long packedPos) {
    SEL sel = sel_registerName(selName);
    if (!class_getInstanceMethod(object_getClass(dynWorld), sel)) return;
    WE_DynRemObjFunc f = (WE_DynRemObjFunc)method_getImplementation(class_getInstanceMethod(object_getClass(dynWorld), sel));
    if (f) f(dynWorld, sel, packedPos, nil);
}

static void WE_KillPlant(id dynWorld, WE_IntPair pos) {
    SEL selGet = sel_registerName(SEL_GET_PLANT);
    SEL selRem = sel_registerName(SEL_REM_PLANT);
    
    if (!class_getInstanceMethod(object_getClass(dynWorld), selGet)) return;

    WE_GetPlantFunc getFunc = (WE_GetPlantFunc)method_getImplementation(class_getInstanceMethod(object_getClass(dynWorld), selGet));
    id plantObj = getFunc(dynWorld, selGet, pos);

    if (plantObj) {
        WE_RemPlantFunc remFunc = (WE_RemPlantFunc)method_getImplementation(class_getInstanceMethod(object_getClass(plantObj), selRem));
        if (remFunc) remFunc(plantObj, selRem);
    }
}

static void WE_U_Nuke(WE_IntPair pos) {
    if (!WE_U_World) return;
    unsigned long long packedPos = ((unsigned long long)pos.y << 32) | (unsigned int)pos.x;
    
    id dynWorld = nil;
    if (WE_U_GetDynWorld) {
        dynWorld = WE_U_GetDynWorld(WE_U_World, sel_registerName(SEL_DYN_WORLD));
    }

    if (dynWorld) WE_KillPlant(dynWorld, pos);

    if (dynWorld) {
        WE_RunDynRemover(dynWorld, SEL_REM_COL, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_LAD, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_RAIL, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_STAIR, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_SHAFT, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_MOTOR, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_WIRE, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_DOOR, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_WIN, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_PAINT, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_TORCH, packedPos);
        WE_RunDynRemover(dynWorld, SEL_REM_EGG, packedPos);
        WE_RunDynRemoverObj(dynWorld, SEL_REM_BENCH, packedPos);
        WE_RunDynRemoverObj(dynWorld, SEL_REM_INT, packedPos);
    }

    void* tilePtr = WE_GetPtr(pos);
    if (WE_U_Real_RemBgCont && tilePtr) {
        WE_U_Real_RemBgCont(WE_U_World, sel_registerName(SEL_REM_BG_CONT), tilePtr, packedPos, nil);
    }
    if (WE_U_Real_RemWater) {
        WE_U_Real_RemWater(WE_U_World, sel_registerName(SEL_REM_WATER), packedPos);
    }

    if (WE_U_Real_RemBack) {
        WE_U_Real_RemBack(WE_U_World, sel_registerName(SEL_REM_BACK), packedPos, nil);
    }

    if (WE_U_Real_RemTile) {
        WE_U_Real_RemTile(WE_U_World, sel_registerName(SEL_NUKE), 
                          pos.x, pos.y, 
                          0, 0, NULL, 
                          false, false, true, false);
    }
}

static void WE_U_Place(WE_IntPair pos, WE_BlockDef def, id client, id safeStr) {
    if (!WE_U_Real_Fill || !WE_U_World) return;

    unsigned long long packedPos = ((unsigned long long)pos.y << 32) | (unsigned int)pos.x;

    WE_U_Real_Fill(WE_U_World, sel_registerName(SEL_FILL_LONG),
                   NULL, packedPos, WE_SAFE_ID, def.dataA, 0,
                   client, NULL, NULL, safeStr);

    void* tilePtr = WE_GetPtr(pos);
    if (tilePtr) {
        uint8_t* raw = (uint8_t*)tilePtr;
        raw[0] = (uint8_t)def.fgID;
        raw[3] = (uint8_t)def.contentID;
    }
}

// --- COORDINATE OPERATIONS ---

static bool WE_ParseCoordinate(const char *input, int32_t *value) {
    if (!input || !*input || !value) return false;

    errno = 0;
    char *end = NULL;
    long parsed = strtol(input, &end, 10);
    if (errno == ERANGE || end == input || !end || *end != '\0' ||
        parsed < INT32_MIN || parsed > INT32_MAX) {
        return false;
    }

    *value = (int32_t)parsed;
    return true;
}

static bool WE_CoordinatesModEnabled(void) {
    WE_CoordinatesEnabledFunc check =
        (WE_CoordinatesEnabledFunc)dlsym(RTLD_DEFAULT, "BH_Coordinates_IsEnabled");
    return check && check() == 1;
}

static id WE_GetServerWorld(id server) {
    if (!server) return nil;
    Ivar ivar = class_getInstanceVariable(object_getClass(server), "world");
    if (!ivar) return nil;

    id world = nil;
    memcpy(&world, (char *)server + ivar_getOffset(ivar), sizeof(world));
    return world;
}

static void WE_U_RunOp(int operation, WE_IntPair p1, WE_IntPair p2,
                       WE_BlockDef def1, WE_BlockDef def2, id client) {
    int32_t x1 = p1.x < p2.x ? p1.x : p2.x;
    int32_t x2 = p1.x > p2.x ? p1.x : p2.x;
    int32_t y1 = p1.y < p2.y ? p1.y : p2.y;
    int32_t y2 = p1.y > p2.y ? p1.y : p2.y;

    if (y1 < 0 || y2 > 1024) {
        WE_Chat("[WE] Error: Y coordinates must be between 0 and 1024.");
        return;
    }

    uint64_t width = (uint64_t)((int64_t)x2 - (int64_t)x1 + 1);
    uint64_t height = (uint64_t)((int64_t)y2 - (int64_t)y1 + 1);
    uint64_t totalBlocks = width * height;

    uint64_t limit = 2000000;
    if (operation == 1) limit = 25000;  // DEL limit
    if (operation == 2) limit = 5000;   // FILL limit

    if (totalBlocks == 0 || totalBlocks > limit) {
        WE_Chat("[WE] Error: Area contains %llu tiles. Maximum: %llu.",
                (unsigned long long)totalBlocks, (unsigned long long)limit);
        return;
    }

    if (!WE_U_CppTileAt) {
        WE_Chat("[WE] Error: World tile reader is unavailable.");
        return;
    }

    if (!WE_U_World) {
        WE_Chat("[WE] Error: World is not ready yet.");
        return;
    }

    WE_Chat("[WE] Processing %llu tile(s)...",
            (unsigned long long)totalBlocks);

    Class PoolClass = objc_getClass("NSAutoreleasePool");
    if (!PoolClass) {
        WE_Chat("[WE] Error: Autorelease pool is unavailable.");
        return;
    }

    SEL selAlloc = sel_registerName(SEL_ALLOC);
    SEL selInit = sel_registerName(SEL_INIT);
    SEL selDrain = sel_registerName(SEL_DRAIN);

    Method allocMethod = class_getClassMethod(PoolClass, selAlloc);
    Method initMethod = class_getInstanceMethod(PoolClass, selInit);
    Method drainMethod = class_getInstanceMethod(PoolClass, selDrain);
    if (!allocMethod || !initMethod || !drainMethod) {
        WE_Chat("[WE] Error: Could not initialise memory management.");
        return;
    }

    WE_AllocFunc impAlloc = (WE_AllocFunc)method_getImplementation(allocMethod);
    WE_InitFunc impInit = (WE_InitFunc)method_getImplementation(initMethod);
    WE_DrainFunc impDrain = (WE_DrainFunc)method_getImplementation(drainMethod);
    if (!impAlloc || !impInit || !impDrain) {
        WE_Chat("[WE] Error: Could not initialise memory management.");
        return;
    }

    id outerPool = impInit(impAlloc((id)PoolClass, selAlloc), selInit);
    if (!outerPool) {
        WE_Chat("[WE] Error: Could not create memory pool.");
        return;
    }

    id safeStr = WE_MkStr("WE");
    id innerPool = impInit(impAlloc((id)PoolClass, selAlloc), selInit);
    if (!innerPool) {
        impDrain(outerPool, selDrain);
        WE_Chat("[WE] Error: Could not create memory pool.");
        return;
    }

    int changed = 0;
    int skippedUnloaded = 0;
    uint64_t scanned = 0;

    for (int64_t x = x1; x <= x2; x++) {
        for (int64_t y = y1; y <= y2; y++) {
            if (scanned > 0 && scanned % 100 == 0) {
                impDrain(innerPool, selDrain);
                innerPool = impInit(impAlloc((id)PoolClass, selAlloc), selInit);
                if (!innerPool) {
                    WE_Chat("[WE] Error: Could not renew memory pool.");
                    goto cleanup;
                }
            }
            scanned++;

            WE_IntPair pos = {(int32_t)x, (int32_t)y};
            void *tilePtr = WE_GetPtr(pos);

            /*
             * tileAtWorldPositionLoaded returns NULL for unloaded chunks.
             * Do not mutate those coordinates: doing so can create invalid
             * tiles or corrupt chunk data.
             */
            if (!tilePtr) {
                skippedUnloaded++;
                continue;
            }

            uint8_t *raw = (uint8_t *)tilePtr;
            int currentID = raw[0];
            int currentContent = raw[3];

            if (operation == 1) { // DEL
                bool shouldDelete = false;
                if (def1.fgID == -1) {
                    shouldDelete = true;
                } else if (def1.contentID > 0) {
                    shouldDelete = currentID == def1.fgID &&
                                   currentContent == def1.contentID;
                } else {
                    shouldDelete = currentID == def1.fgID;
                }

                if (shouldDelete) {
                    WE_U_Nuke(pos);
                    changed++;
                }
            } else if (operation == 2) { // FILL / SETBLOCK
                WE_U_Nuke(pos);
                WE_U_Place(pos, def1, client, safeStr);
                changed++;
            } else if (operation == 3) { // REPLACE
                bool matches = false;
                if (def1.contentID > 0) {
                    matches = currentID == def1.fgID &&
                              currentContent == def1.contentID;
                } else {
                    matches = currentID == def1.fgID;
                }

                if (matches) {
                    if (currentID != WE_AIR_ID) WE_U_Nuke(pos);
                    WE_U_Place(pos, def2, client, safeStr);
                    changed++;
                }
            }
        }
    }

cleanup:
    if (innerPool) impDrain(innerPool, selDrain);
    impDrain(outerPool, selDrain);

    if (skippedUnloaded > 0) {
        WE_Chat("[WE] Done. Modified %d tile(s); skipped %d unloaded tile(s).",
                changed, skippedUnloaded);
    } else {
        WE_Chat("[WE] Done. Modified %d tile(s).", changed);
    }
}

// --- COMMAND HOOKS ---

static bool WE_IsWorldEditCommand(const char *command) {
    return command &&
        (strcasecmp(command, "/setblock") == 0 ||
         strcasecmp(command, "/fill") == 0 ||
         strcasecmp(command, "/del") == 0 ||
         strcasecmp(command, "/replace") == 0);
}

static void WE_U_Hook_Fill(id self, SEL _cmd, void *tilePtr,
                           unsigned long long packedPos, int type,
                           uint16_t dA, uint16_t dB, id client,
                           id saveDict, id bh, id clientName) {
    if (!WE_U_World) WE_U_World = self;

    if (WE_U_Real_Fill) {
        WE_U_Real_Fill(self, _cmd, tilePtr, packedPos, type, dA, dB,
                       client, saveDict, bh, clientName);
    }
}

static void WE_U_Hook_Cmd(id self, SEL _cmd, id commandStr, id client) {
    WE_U_Server = self;

    const char *raw = WE_GetStr(commandStr);
    if (!raw) {
        if (WE_U_Real_Cmd) WE_U_Real_Cmd(self, _cmd, commandStr, client);
        return;
    }

    char text[256];
    strncpy(text, raw, sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';

    char *argv[8];
    int argc = 0;
    char *savePtr = NULL;
    for (char *token = strtok_r(text, " \t\r\n", &savePtr);
         token && argc < 8;
         token = strtok_r(NULL, " \t\r\n", &savePtr)) {
        argv[argc++] = token;
    }

    if (argc == 0 || !WE_IsWorldEditCommand(argv[0])) {
        if (WE_U_Real_Cmd) WE_U_Real_Cmd(self, _cmd, commandStr, client);
        return;
    }

    WE_U_MessageClient = client;

    if (!WE_CoordinatesModEnabled()) {
        WE_Chat("[WE] The Coordinates mod must be enabled to use WorldEdit.");
        return;
    }

    if (!WE_U_World) WE_U_World = WE_GetServerWorld(self);

    const char *command = argv[0];
    int32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    WE_IntPair p1, p2;
    WE_BlockDef def1 = {-1, 0, 0};
    WE_BlockDef def2 = {-1, 0, 0};

    if (strcasecmp(command, "/setblock") == 0) {
        if (argc != 4 ||
            !WE_ParseCoordinate(argv[1], &x1) ||
            !WE_ParseCoordinate(argv[2], &y1)) {
            WE_Chat("[WE] Usage: /setblock X Y BLOCK");
            return;
        }

        def1 = WE_Parse(argv[3]);
        if (def1.fgID < 0) {
            WE_Chat("[WE] Error: Unknown block '%s'.", argv[3]);
            return;
        }

        p1 = (WE_IntPair){x1, y1};
        p2 = p1;
        WE_U_RunOp(2, p1, p2, def1, def2, client);
        return;
    }

    if (strcasecmp(command, "/fill") == 0) {
        if (argc != 6 ||
            !WE_ParseCoordinate(argv[1], &x1) ||
            !WE_ParseCoordinate(argv[2], &y1) ||
            !WE_ParseCoordinate(argv[3], &x2) ||
            !WE_ParseCoordinate(argv[4], &y2)) {
            WE_Chat("[WE] Usage: /fill X1 Y1 X2 Y2 BLOCK");
            return;
        }

        def1 = WE_Parse(argv[5]);
        if (def1.fgID < 0) {
            WE_Chat("[WE] Error: Unknown block '%s'.", argv[5]);
            return;
        }

        p1 = (WE_IntPair){x1, y1};
        p2 = (WE_IntPair){x2, y2};
        WE_U_RunOp(2, p1, p2, def1, def2, client);
        return;
    }

    if (strcasecmp(command, "/del") == 0) {
        bool single = argc == 3 || argc == 4;
        bool area = argc == 5 || argc == 6;
        if (!single && !area) {
            WE_Chat("[WE] Usage: /del X Y [BLOCK] or /del X1 Y1 X2 Y2 [BLOCK]");
            return;
        }

        if (!WE_ParseCoordinate(argv[1], &x1) ||
            !WE_ParseCoordinate(argv[2], &y1)) {
            WE_Chat("[WE] Error: Invalid coordinates.");
            return;
        }

        const char *blockArg = NULL;
        if (single) {
            x2 = x1;
            y2 = y1;
            if (argc == 4) blockArg = argv[3];
        } else {
            if (!WE_ParseCoordinate(argv[3], &x2) ||
                !WE_ParseCoordinate(argv[4], &y2)) {
                WE_Chat("[WE] Error: Invalid coordinates.");
                return;
            }
            if (argc == 6) blockArg = argv[5];
        }

        if (blockArg) {
            def1 = WE_Parse(blockArg);
            if (def1.fgID < 0) {
                WE_Chat("[WE] Error: Unknown block '%s'.", blockArg);
                return;
            }
        }

        p1 = (WE_IntPair){x1, y1};
        p2 = (WE_IntPair){x2, y2};
        WE_U_RunOp(1, p1, p2, def1, def2, client);
        return;
    }

    if (strcasecmp(command, "/replace") == 0) {
        bool single = argc == 5;
        bool area = argc == 7;
        if (!single && !area) {
            WE_Chat("[WE] Usage: /replace X Y OLD NEW or /replace X1 Y1 X2 Y2 OLD NEW");
            return;
        }

        if (!WE_ParseCoordinate(argv[1], &x1) ||
            !WE_ParseCoordinate(argv[2], &y1)) {
            WE_Chat("[WE] Error: Invalid coordinates.");
            return;
        }

        const char *oldArg = NULL;
        const char *newArg = NULL;
        if (single) {
            x2 = x1;
            y2 = y1;
            oldArg = argv[3];
            newArg = argv[4];
        } else {
            if (!WE_ParseCoordinate(argv[3], &x2) ||
                !WE_ParseCoordinate(argv[4], &y2)) {
                WE_Chat("[WE] Error: Invalid coordinates.");
                return;
            }
            oldArg = argv[5];
            newArg = argv[6];
        }

        def1 = WE_Parse(oldArg);
        def2 = WE_Parse(newArg);
        if (def1.fgID < 0) {
            WE_Chat("[WE] Error: Unknown block '%s'.", oldArg);
            return;
        }
        if (def2.fgID < 0) {
            WE_Chat("[WE] Error: Unknown block '%s'.", newArg);
            return;
        }

        p1 = (WE_IntPair){x1, y1};
        p2 = (WE_IntPair){x2, y2};
        WE_U_RunOp(3, p1, p2, def1, def2, client);
        return;
    }
}


static void* WE_U_Init(void* arg) {
    sleep(1);
    void* handle = dlopen(NULL, RTLD_LAZY);
    if (handle) {
        WE_U_CppTileAt = (WE_TileAtFunc)dlsym(handle, SYM_TILE_AT);
        dlclose(handle);
    }
    
    Class clsWorld = objc_getClass(TARGET_WORLD_CLASS);
    if (clsWorld) {
        Method mFill = class_getInstanceMethod(clsWorld, sel_registerName(SEL_FILL_LONG));
        if (mFill) {
            WE_U_Real_Fill = (WE_FillTileFunc)method_getImplementation(mFill);
            method_setImplementation(mFill, (IMP)WE_U_Hook_Fill);
        }
        
        Method mNuke = class_getInstanceMethod(clsWorld, sel_registerName(SEL_NUKE));
        if (mNuke) WE_U_Real_RemTile = (WE_RemTileFunc)method_getImplementation(mNuke);
        
        Method mWater = class_getInstanceMethod(clsWorld, sel_registerName(SEL_REM_WATER));
        if (mWater) WE_U_Real_RemWater = (WE_RemWaterFunc)method_getImplementation(mWater);

        Method mBack = class_getInstanceMethod(clsWorld, sel_registerName(SEL_REM_BACK));
        if (mBack) WE_U_Real_RemBack = (WE_RemBackFunc)method_getImplementation(mBack);

        Method mBgCont = class_getInstanceMethod(clsWorld, sel_registerName(SEL_REM_BG_CONT));
        if (mBgCont) WE_U_Real_RemBgCont = (WE_RemBgContFunc)method_getImplementation(mBgCont);

        Method mDyn = class_getInstanceMethod(clsWorld, sel_registerName(SEL_DYN_WORLD));
        if (mDyn) WE_U_GetDynWorld = (WE_GetDynWorldFunc)method_getImplementation(mDyn);

    }
    
    Class clsServer = objc_getClass(TARGET_SERVER_CLASS);
    if (clsServer) {
        int hook_lock_fd = BH_CommandHookLock();
        if (hook_lock_fd >= 0) {
            Method mCmd = class_getInstanceMethod(clsServer, sel_registerName(SEL_CMD));
            if (mCmd) {
                WE_U_Real_Cmd = (WE_CmdFunc)method_getImplementation(mCmd);
                method_setImplementation(mCmd, (IMP)WE_U_Hook_Cmd);
                printf("[WE] Command hook installed.\n");
            } else {
                printf("[WE] Command method not found.\n");
            }
            BH_CommandHookUnlock(hook_lock_fd);
        }
        Method mChat = class_getInstanceMethod(clsServer, sel_registerName(SEL_CHAT));
        WE_U_Real_Chat = (WE_ChatFunc)method_getImplementation(mChat);
    }
    return NULL;
}

__attribute__((constructor)) static void WE_U_Entry() {
    if (!dlsym(RTLD_DEFAULT, "objc_getClass")) return; // no ObjC runtime in this process

    pthread_t t; pthread_create(&t, NULL, WE_U_Init, NULL);
}
