// V Ultra spellbook pool mod (config-driven).
// The spellbook spell pool = the set of skills enabled in vultramod.ini [spellbook_pool].
// Normal spellbook spells are skills 0..15; Portal(17), Telekinesis(25), Psychic Push(26) are
// otherwise-disabled higher-slot spells that this mod can re-add. When the game rolls a spellbook
// spell, the hook replaces it with a uniform pick from the enabled pool (disabled spells never
// appear; enabled high-slot spells do). The game's own level-gate still re-rolls per requirement.
//
// Hooks are resident; behavior is gated on g_pool so an in-game overlay can change the pool live
// (applies to the next spellbook generated; no restart). First install requires the game closed.
// Injected via a proxy openal32.dll that forwards all exports to openal32_real.dll.

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>
#include <intrin.h>
#include "exports.h"
#pragma comment(lib, "user32.lib")   // GetAsyncKeyState

static const uintptr_t RVA_SET_SKILL          = 0x00223680;
static const uintptr_t RVA_SET_SKILL_CAP      = 0x002236b1;
// The ONE random-roll call site, inside generateNewRandomSpellBook's gate-retry loop
// (`call setSkill`). Redirecting only this site means the pool re-roll happens at
// generation time; Item::load / setEntityState / pickup re-apply the already-stored
// skill unchanged, so dropping & re-grabbing a book keeps its spell.
static const uintptr_t RVA_GEN_SETSKILL_CALL  = 0x00243d3e;
// The `call setSkill` inside setNameAndDescription that re-derives a book's skill from its
// randIndex on every refresh. Redirected to a sanitizer so widening can't misread old books.
static const uintptr_t RVA_NAMEDESC_SETSKILL_CALL = 0x0022255c;
// ImGui (statically linked in vagante.exe; __cdecl). Used for the in-game overlay.
static const uintptr_t RVA_IM_RENDER     = 0x00084c00;
static const uintptr_t RVA_IM_BEGIN      = 0x00087cd0;
static const uintptr_t RVA_IM_END        = 0x0008a700;
static const uintptr_t RVA_IM_CHECKBOX   = 0x0008fa60;
static const uintptr_t RVA_IM_TEXT       = 0x0008b8c0;
static const uintptr_t RVA_IM_SEPARATOR  = 0x0009abd0;
static const int       OVERLAY_HOTKEY    = VK_F10;
// New Game Plus / "The Cycle" looping. GameSave::initGameState(GameEngine*) reads
// GameSave.m_newGamePlus (+0x3a6) and, when set, applies the harder NG+ scaling via
// LevelGenerator::setNewGamePlus. Forcing the flag here turns the run into NG+.
static const uintptr_t RVA_INIT_GAMESTATE = 0x001d1a10; // GameSave::initGameState(GameEngine*) const
static const size_t    OFF_NEWGAMEPLUS    = 0x3a6;      // GameSave::m_newGamePlus (byte)
static const size_t    OFF_GE_NEWGAMEPLUS = 0x2f4;      // GameEngine::newGamePlus (live, byte)
// Win-path tracer targets (logging only) to capture the win->restart transition.
static const uintptr_t RVA_CREATE_SAVESTATE = 0x001d0180; // GameSave::createSaveState(GameEngine*)
static const uintptr_t RVA_NEWGAME          = 0x001c1570; // GameEngine::newGame(...)
static const uintptr_t RVA_STEP_GOOD_ENDING = 0x00057150; // Credits::stepGoodEnding (true ending)
static const uintptr_t RVA_CREDITS_STEP     = 0x00055df0; // Credits::step (any credits/ending)
static const uintptr_t RVA_TRANSITION_LEVEL = 0x001c4e70; // GameEngine::transitionLevel
static const uintptr_t RVA_STEP_INTERMISSION = 0x001c5e80; // GameEngine::stepIntermission (ecx=GameEngine)
static const size_t    OFF_FLOORINDEX        = 0x3c0;      // GameEngine::floorIndex (int)
static const uintptr_t RVA_LOADNEXTLEVEL     = 0x001c23b0; // GameEngine::loadNextLevel(Level*)
// Same-character loop primitive, lifted from the devs' own debug warp in Client::handleDebugInput:
//   mov byte [Client+0x3ee],1 ; push 0 ; mov ecx,Client ; call Client::loadNextLevel(NULL)
// Client+0x3ee == GameEngine+0x3ca is the level-transition "mode" byte the loadNextLevel selector
// reads to regenerate the next dungeon floor *on the live party* (players persist across floor
// transitions, so this is a true same-character restart). We add: floorIndex=start + NG+.
static const uintptr_t RVA_CLIENT_LOADNEXTLEVEL = 0x00150a00; // Client::loadNextLevel(Level*) thiscall, ret 4
static const uintptr_t RVA_CLIENT_STEP          = 0x0015e500; // Client::step (per-frame, ecx=Client)
static const size_t    OFF_GE_LOBBY             = 0x3c8;      // GameEngine+0x3c8 (=Client+0x3ec) the level is the lobby (which has WARPMODE set too)
static const size_t    OFF_GE_WARPMODE          = 0x3ca;      // GameEngine+0x3ca (=Client+0x3ee) warp/advance byte
static const size_t    OFF_GE_NETWORKED         = 0x851;      // GameEngine::networked: any multiplayer game (host or client)
static const size_t    OFF_CLIENT_GE            = 0x24;       // GameEngine subobject within Client
// Multiplayer: the HOST runs a separate authoritative Server (own thread) whose level transitions
// net-sync every client. The client-side loop only warps the local view, so MP needs the loop driven
// from the server. Server::step runs on the server thread (ecx=Server); Server::loadNextLevel(no-arg
// thiscall) regenerates the floor on the server GameEngine (Server+0xd20) AND syncs all clients.
static const uintptr_t RVA_SERVER_STEP          = 0x00364460; // Server::step (server thread, ecx=Server)
// Inside Server::step, immediately AFTER the server's GameEngine::step returns (the call @0x764496
// that sets gameComplete on the boss-win) and BEFORE the later sendGameState broadcast. ebx=Server
// here. Stealing the 7-byte `cmp byte[ebx+0x10ef],0` lets us catch the win pre-broadcast.
static const uintptr_t RVA_SERVER_POST_GESTEP   = 0x0036449b; // Server::step, just after GE::step
static const uintptr_t RVA_SERVER_LOADNEXTLEVEL = 0x00364120; // Server::loadNextLevel() thiscall, no args
static const size_t    OFF_SERVER_GE            = 0xd20;      // GameEngine subobject within Server
// Cutscene::trigger(Scene) __thiscall(ecx=this, [esp+4]=scene). BossFinal::hurt calls this to play the
// final-boss-defeat ending cutscene, which is the ONLY thing that sets Level::endOfCampaign (+0x1126)
// -> credits. Scene enum: 1=ELEVATOR, 2=FINAL_BOSS_DEFEATED, 3=FINAL_BOSS_DEFEATED_FINAL_FORM.
static const uintptr_t RVA_CUTSCENE_TRIGGER     = 0x0005ced0; // Cutscene::trigger(Scene)
static const int CUTSCENE_FINAL_BOSS_DEFEATED            = 2;
static const int CUTSCENE_FINAL_BOSS_DEFEATED_FINAL_FORM = 3;
static const int       LOOP_TEST_HOTKEY         = VK_F11;     // mid-run warp test (ini [loop] test_warp)
// NG+ difficulty scaling lives on the LevelGenerator (a GameEngine subobject), armed by
// LevelGenerator::setNewGamePlus() (sets this+0x50=1). initGameState normally calls it; the warp
// skips initGameState, so we call it directly so looped floors actually spawn harder.
static const uintptr_t RVA_SET_NEWGAMEPLUS      = 0x00295780; // LevelGenerator::setNewGamePlus() thiscall, no args
static const size_t    OFF_GE_LEVELGEN          = 0x2a4;      // LevelGenerator subobject within GameEngine
static const size_t    OFF_CLIENT_GAMESAVE      = 0xa744;     // GameSave subobject within Client
// The TRUE win signal: Client::step gates the ending on `cmp byte[Credits+0xf3b],0` (Credits* is
// at Client+0xab0c). This flag is set only when the boss is beaten / the ending begins — NOT at
// the pre-boss intermission (which shares floorIndex 12), so it's the unambiguous "won" trigger.
static const size_t    OFF_CLIENT_CREDITS       = 0xab0c;     // Credits* within Client
static const size_t    OFF_CREDITS_ACTIVE       = 0xf3b;      // Credits "ending active" flag (byte)
static const size_t    OFF_CREDITS_ACTIVE2      = 0xf3d;      // secondary ending flag checked after step
// Boss-win "victory" state to clear on loop so players aren't stuck invincible / auto-walking.
// Player::step enters the invincible victory walk when Player.gameOver(+0x800) is set; the win
// also sets GameEngine.gameOver/gameComplete/gameOverTimer. Players live in a vector<shared_ptr>
// at GameEngine+0x874..0x878 (8-byte elements; the Player* is the first 4 bytes of each).
static const size_t    OFF_GE_GAMEOVER          = 0x43a;
static const size_t    OFF_GE_GAMECOMPLETE       = 0x43b;
static const size_t    OFF_GE_GAMEOVERTIMER      = 0x43c;
static const size_t    OFF_GE_PLAYERS_BEGIN      = 0x874;
static const size_t    OFF_GE_PLAYERS_END        = 0x878;
static const size_t    OFF_GE_LEVEL              = 0x870;   // current Level*
static const size_t    PLAYER_VEC_STRIDE         = 8;
static const size_t    OFF_PLAYER_GAMEOVER        = 0x800;  // victory-walk flag (set every frame by GE::step)
static const size_t    OFF_PLAYER_INVULFRAMES     = 0x78d8; // hurt() skips damage while != 0
static const size_t    OFF_PLAYER_INCORPOREAL     = 0x78dc; // hurt() skips damage while != 0
static const size_t    OFF_PLAYER_IMMORTAL        = 0x13e;  // Entity::immortal: boss-death victory-walk immunity
// GameEngine::step's victory block re-stamps every player's gameOver each frame while the current
// level's victory-trigger byte (Level+0x1126) is set. Clearing that + the immunity timers ends it.
static const size_t    OFF_LEVEL_VICTORY          = 0x1126;
// Background re-enable (Wisp Curse, cut from the character-select list).
static const uintptr_t RVA_GET_AVAIL_BG  = 0x003bdcb0; // Stats::getAvailableBackgrounds(int,bool)
static const uintptr_t RVA_OP_NEW        = 0x004ccfa2; // operator new(size_t)
static const uintptr_t RVA_OP_DELETE     = 0x004ce566; // operator delete(void*)
static const int       BG_WISPCURSE      = 12;
static const uint32_t  ITEMTYPE_SPELLBOOK = 0xD8;
static const size_t    OFF_ITEMTYPE = 0x20C;
static const int       STEAL = 5;

static uintptr_t  g_base = 0;
static uintptr_t  g_realSetSkill = 0;   // VA of the genuine (un-hooked) Item::setSkill

// ---- the configurable spell set ----------------------------------------
struct SpellDef { int id; const char* key; const char* name; int def; };
static SpellDef g_spells[] = {
    {  0, "dash",            "Dash",            1 },
    {  1, "fire_shield",     "Fire Shield",     1 },
    {  2, "teleport",        "Teleport",        1 },
    {  3, "ice_bolt",        "Ice Bolt",        1 },
    {  4, "fireball",        "Fireball",        1 },
    {  5, "lightning",       "Lightning",       1 },
    {  6, "chain_lightning", "Chain Lightning", 1 },
    {  7, "spirits",         "Spirits",         1 },
    {  8, "magic_missile",   "Magic Missile",   1 },
    {  9, "shockwave",       "Shockwave",       1 },
    { 10, "elec_lance",      "Elec Lance",      1 },
    { 11, "frost_nova",      "Frost Nova",      1 },
    { 12, "flame_pillar",    "Flame Pillar",    1 },
    { 13, "dark_metamorph",  "Evil Transformation", 1 },
    { 14, "charm",           "Charm",           1 },
    { 15, "summon_monster",  "Summon Monster",  1 },
    { 17, "portal",          "Portal",          1 },  // re-enabled higher-slot spell
    { 25, "telekinesis",     "Telekinesis",     1 },  // re-enabled higher-slot spell
    { 26, "psychic_push",    "Psychic Push",    1 },  // re-enabled higher-slot spell
};
static const int N_SPELLS = sizeof(g_spells) / sizeof(g_spells[0]);

static bool g_enabled[N_SPELLS];   // mirrors g_spells, by index
static int  g_pool[N_SPELLS];      // enabled skill ids
static int  g_poolN = 0;
static char g_iniPath[MAX_PATH] = {0};
static bool g_wideningApplied = false;

static void host_dir_file(const char* fname, char* out) {
    GetModuleFileNameA(GetModuleHandleW(nullptr), out, MAX_PATH);
    char* slash = strrchr(out, '\\');
    if (slash) strcpy(slash + 1, fname); else strcpy(out, fname);
}
static char g_logTag[16] = "";   // test harness co-op runs: "[host] " / "[client] ", since both games share vultra.log
static void logmsg(const char* fmt, ...) {
    char path[MAX_PATH]; host_dir_file("vultra.log", path);
    FILE* f = fopen(path, "a"); if (!f) return;
    if (g_logTag[0]) fputs(g_logTag, f);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}
static void rebuild_pool() {
    g_poolN = 0;
    for (int i = 0; i < N_SPELLS; i++) if (g_enabled[i]) g_pool[g_poolN++] = g_spells[i].id;
}

static uint32_t g_rng = 0;
static inline uint32_t rng_next() {
    if (!g_rng) g_rng = (uint32_t)__rdtsc() | 1u;
    uint32_t x = g_rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; g_rng = x; return x;
}

// ---- the hook -----------------------------------------------------------
// Only the generation call site is redirected here (NOT setSkill's entry), so the
// re-roll happens exactly once, when a spellbook is generated. The chosen skill is
// stored in the item's randIndex; every later setSkill (load, pickup, setEntityState)
// re-applies that stored value verbatim -> drop & re-grab keeps the same spell.
static void reload_if_ini_changed();   // defined below
static void apply_random_tree_count(); // defined below

// Replacement for the rolled skill: a uniform pick from the enabled pool.
static int __cdecl pick_pool_skill(int rolled) {
    reload_if_ini_changed();   // pick up live edits from the manager / hand-edited ini
    int picked = (g_poolN > 0) ? g_pool[rng_next() % (uint32_t)g_poolN] : rolled;
    logmsg("[roll] gen spellbook: rolled=%d poolN=%d -> picked=%d", rolled, g_poolN, picked);  // DIAG
    return picked;
}

// ---- DIAGNOSTIC: log-only entry hook on setSkill (set DIAG 0 to remove) ----
#define DIAG 0       // set to 1 to log every setSkill (caller, before/after) for debugging
#define DIAG_WIN 1   // set to 1 to trace the win/new-game/save path (for wiring looping)
#if DIAG
typedef void (__fastcall *setSkill_t)(void* self, void* edx, int skill);
static setSkill_t g_ssTramp = nullptr;
static void __fastcall det_log_setSkill(void* self, void* edx, int skill) {
    void* ret = _ReturnAddress();
    uint8_t* s = reinterpret_cast<uint8_t*>(self);
    uint8_t ri = s ? s[0x280] : 0;
    uint32_t ty = s ? *reinterpret_cast<uint32_t*>(s + 0x20c) : 0;
    g_ssTramp(self, edx, skill);
    uint8_t after = s ? s[0x280] : ri;
    if (s && after != ri)
        logmsg("[ss] *CHANGED* item=%p caller_rva=0x%x type=0x%x randIndex 0x%02x->0x%02x  (skill4 %d->%d, skill5 %d->%d) new_arg=%d",
               self, (unsigned)((uintptr_t)ret - g_base), ty, ri, after, ri & 0xf, after & 0xf, ri & 0x1f, after & 0x1f, skill);
    else
        logmsg("[ss] same    item=%p caller_rva=0x%x randIndex=0x%02x skill4=%d skill5=%d new_arg=%d",
               self, (unsigned)((uintptr_t)ret - g_base), ri, ri & 0xf, ri & 0x1f, skill);
}
// Mark every Item::drop so we can correlate the drop event with any setSkill change by item ptr.
static void* g_dropTramp = nullptr;
static void __cdecl log_item_drop(void* item) {
    uint8_t* it = reinterpret_cast<uint8_t*>(item);
    logmsg("[drop] Item::drop item=%p type=0x%x randIndex=0x%02x (skill4=%d skill5=%d)",
           item, it ? *reinterpret_cast<uint32_t*>(it + 0x20c) : 0,
           it ? it[0x280] : 0, it ? it[0x280] & 0xf : 0, it ? it[0x280] & 0x1f : 0);
}
__declspec(naked) static void det_log_drop() {
    __asm {
        pushad
        push ecx                 // this (Item)
        call log_item_drop
        add  esp, 4
        popad
        jmp  dword ptr [g_dropTramp]
    }
}
#endif

// Stands in for `call setSkill` at RVA_GEN_SETSKILL_CALL.
// On entry: ecx = item (this), [esp+4] = rolled skill, [esp] = return addr (0x243d43).
// We overwrite the stack skill arg with the pool pick, then tail-jmp the real setSkill
// so it cleans its own arg (ret 4) and returns to the original caller.
__declspec(naked) static void thunk_genSetSkill() {
    __asm {
        pushad
        mov  eax, [esp+0x24]      // rolled skill (pushed before the call)
        push eax
        call pick_pool_skill
        add  esp, 4
        mov  [esp+0x24], eax      // replace with the pool pick
        popad
        jmp  dword ptr [g_realSetSkill]
    }
}

// ---- bulletproofing: sanitize the spellbook's re-derived skill ----------
// With 5-bit widening on (a high-slot spell enabled), the book's appearance bit (0x10)
// can collide with the widened skill read, so a book NOT generated under widening (old
// save / pre-toggle) could be misread as a higher spell number. setNameAndDescription
// re-derives the skill from randIndex on every refresh; we route that through here so an
// invalid 5-bit read falls back to the real 4-bit skill (the game then rewrites it clean).
static bool is_valid_skill5(int s) {
    if (s >= 0 && s < 16) return true;                       // ordinary spellbook spells
    for (int i = 0; i < N_SPELLS; i++) if (g_spells[i].id == s) return true;  // 17/25/26
    return false;
}
static int __cdecl sanitize_skill(int randIndex) {
    if (!g_wideningApplied) return randIndex & 0xf;          // 4-bit world: no high slots
    int low5 = randIndex & 0x1f;
    return is_valid_skill5(low5) ? low5 : (randIndex & 0xf);
}

// Stands in for `call setSkill` inside setNameAndDescription (RVA_NAMEDESC_SETSKILL_CALL).
// On entry: ecx = item (this), [esp+4] = the skill the game derived, [esp] = return addr.
// We recompute a sanitized skill from item->randIndex, overwrite the arg, tail-jmp setSkill.
__declspec(naked) static void thunk_nameDescSetSkill() {
    __asm {
        pushad
        mov  eax, [ecx+0x280]     // item->randIndex (ecx = this, still valid)
        push eax
        call sanitize_skill       // SAFE: idempotent; never changes an in-use book's spell
        add  esp, 4
        mov  [esp+0x24], eax      // overwrite the derived skill with the sanitized one
        popad
        jmp  dword ptr [g_realSetSkill]
    }
}

// ---- creation-only pool filter for shop / chest / boss spellbooks --------
// Floor spellbooks are pooled by the roll loop inside generateNewRandomSpellBook (hooked at
// RVA_GEN_SETSKILL_CALL). The other drop paths -- generateNewShopItem, generateNewRandomChestItem,
// generateNewBossRewardItem -- all funnel through ItemGenerator::generateNewRandomItemOfType but
// SKIP that loop, so their spellbook keeps an unfiltered random spell. We hook the single exit of
// generateNewRandomItemOfType: if it just built a spellbook (item type 0xd8), re-pick its spell
// from the pool -- exactly what the floor loop does, but on the freshly-built item only (never an
// in-use/carried book), so it can't desync a book mid-action the way the old display-path remap did.
// At the exit (0x243c4b) esi = the shared_ptr<Item> return buffer, so *(esi) = Item* (raw ptr).
typedef void (__fastcall *setSkill_fp)(void* self, void* edx, int skill);
static const uint32_t ITEM_TYPE_SPELLBOOK = 0xd8;   // Item type field at +0x20c
static uintptr_t g_genRandItemResume = 0;           // = g_base + 0x243c50 (instr after the stolen bytes)

static void __cdecl pool_filter_new_item(void* item) {
    if (!item || g_poolN <= 0) return;
    uint8_t* it = static_cast<uint8_t*>(item);
    if (*reinterpret_cast<uint32_t*>(it + 0x20c) != ITEM_TYPE_SPELLBOOK) return;  // only spellbooks
    int rolled = sanitize_skill(it[0x280]);                  // current effective spell id (for the log)
    int picked = pick_pool_skill(rolled);                    // uniform pool pick, same as the floor loop
    reinterpret_cast<setSkill_fp>(g_realSetSkill)(item, 0, picked);  // setSkill(item, picked) -- refreshes name/desc too
}

__declspec(naked) static void det_genRandItem() {
    __asm {
        pushad
        mov  eax, [esi]                 // Item* from the returned shared_ptr (esi = return buffer)
        push eax
        call pool_filter_new_item
        add  esp, 4
        popad
        mov  eax, esi                   // -- original stolen bytes --
        mov  ecx, dword ptr [ebp-0xc]
        jmp  dword ptr [g_genRandItemResume]
    }
}

// ---- patch helpers ------------------------------------------------------
static bool patch_jmp(uint8_t* at, void* dest) {
    DWORD oldp;
    if (!VirtualProtect(at, STEAL, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    at[0] = 0xE9;
    *reinterpret_cast<int32_t*>(at + 1) = static_cast<int32_t>(reinterpret_cast<uint8_t*>(dest) - (at + 5));
    VirtualProtect(at, STEAL, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), at, STEAL);
    return true;
}
static bool patch_site(const char* name, uintptr_t rva, const uint8_t* expect, int len, int off, uint8_t newb) {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + rva);
    if (memcmp(p, expect, len) != 0) { logmsg("[vultra] %s: mismatch @ %p - skipped", name, p); return false; }
    DWORD oldp;
    if (!VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    p[off] = newb;
    VirtualProtect(p, len, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return true;
}
// Replace `len` bytes at rva with newb[], but only if they currently match expect[].
static bool patch_replace(const char* name, uintptr_t rva, const uint8_t* expect, const uint8_t* newb, int len) {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + rva);
    if (memcmp(p, expect, len) != 0) { logmsg("[vultra] %s: mismatch @ %p - skipped", name, p); return false; }
    DWORD oldp;
    if (!VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    memcpy(p, newb, len);
    VirtualProtect(p, len, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return true;
}

// True when the player has that background, as their own or as one of their extra picks (see
// "Backgrounds: several per player").
static bool player_has_bg(const void* player, int type);

// Mage option flags (read from the ini at startup in load_config; used by the detours below).
static bool g_wandSkillTree = false;     // mage: give the Wand skill tree instead of the Rod skill tree
static bool g_randomWandWeapon = false;  // mage: start with a random Wand weapon instead of the Rod
static bool g_wandZeroCharges = false;   // mage: the starting wand begins with 0 charges (more balanced)
static volatile bool g_randWeaponMatch = false;  // [player] random_match_weapon: Random char start weapon = first weapon skill tree
static volatile bool g_randNoTreeDefault = true; // [player] random_no_tree_default: no weapon tree -> default weapon (off = fists)
static volatile bool g_randArcheryBow = true;    // [player] random_archery_bow: Archery skill tree also grants a bow + 30 arrows
static volatile bool g_randHealth = false;       // [player] random_health: Random char starts with a randomized max HP (60..100)
// The Woodsman: a new class (Player::PlayerClass 7) that borrows the Houndmaster's look. See "Woodsman class".
static const int CLASS_BEASTMASTER = 4;          // the Houndmaster ("Ranger" in the game's files)
static const int CLASS_WOODSMAN    = 7;          // one past CLASS_RANDOM (6); the net state has 4 bits for it
static volatile int g_woodsmanAxeLevel = 0;      // [player] woodsman_axe_level: Axe tree starts at this level (0-4, testing)
static volatile int g_woodsmanBomberLevel = 0;   // [player] woodsman_bomber_level: Bomber tree starts at this level (0-4, testing)
static volatile int g_woodsmanBrutalistLevel = 0; // [player] woodsman_brutalist_level: Brutalist tree start level (0-4, testing)
static volatile int g_woodsmanScavengerLevel = 0; // [player] woodsman_scavenger_level: Scavenger tree start level (0-3, testing)
static volatile int g_startSkillPoints = 0;      // [player] start_skill_points: every new character starts with this many skill points (testing)
static volatile bool g_sayRollLobby = false;    // [player] say_random_roll: say your Random roll in chat in the lobby (testing)
static volatile bool g_sayRollStart = false;    // [player] say_random_roll_start: say it again when the run starts (testing)
static volatile bool g_startRegens = false;      // [player] start_regens: 999 Potions of Regeneration at creation (testing)
static volatile bool g_startAllBooks = false;    // [player] start_all_spellbooks: one spellbook of each spell (testing)
static volatile uint32_t g_startWeaponCats = 0;  // [player] start_weapons_*: one of each weapon in those categories (bit per WEAPON_KIT entry, testing)
// Debug weapon kit categories: ini key, log name, item types (0-terminated). Bows also get 99 arrows.
static const struct WeaponKit { const char* key; const char* name; int types[10]; } WEAPON_KIT[] = {
    { "start_weapons_daggers", "daggers",        { 45, 46, 47 } },
    { "start_weapons_swords",  "swords",         { 49, 50, 51, 52, 53 } },
    { "start_weapons_clubs",   "clubs/hammers",  { 55, 56, 57, 58, 59, 60, 61, 62 } },     // + flail
    { "start_weapons_axes",    "axes",           { 64, 65 } },
    { "start_weapons_fists",   "fist weapons",   { 85, 86, 87 } },                         // caestus, claw, qatar
    { "start_weapons_bows",    "bows",           { 93, 94, 95 } },                         // short, long, crossbow
    { "start_weapons_wands",   "wands",          { 68, 69, 70, 71, 72, 73, 74, 75 } },
    { "start_weapons_rods",    "rods",           { 79, 80, 81 } },
    { "start_weapons_special", "special",        { 89, 90, 83, 96 } },                     // blink dagger, Thunder God hammer, spear, arm cannon
};
static const int N_WEAPON_KIT = sizeof(WEAPON_KIT) / sizeof(WEAPON_KIT[0]);
static volatile bool g_randWoodsmanTrees = true;  // [player] random_woodsman_trees: Random chars can roll the Woodsman's trees
static const int ITEMTYPE_AXE_BROWN = 64;        // ITEMTYPE_AXE (the low-tier axe; AXE2 = 65 is the upgrade)
// [player] random_tree_count: how many skill trees (affinities) a Random character rolls. Stock is a
// hardcoded 4 in PlayerMenu::randomizeAffinities (it shuffles a 16-entry pool of distinct affinity
// types -- 0,1,2,3,5,11,12,13,14,15,16,18,19,20,21,25 -- and takes the first N). We rewrite that site,
// so 0..16 is valid. The roll happens on the machine of the player who picks Random, using THAT
// machine's ini; the rolled list is then sent to the host (Client::sendInputToServer: count byte +
// one byte per type), and the character is built from the list on both machines. For 0 trees see
// AFFINITY_NO_TREES below. The character-select UI is laid out for 4 slots (>4 is cosmetic only).
static volatile int g_randomTreeCount = 4;

// ---- Multiplayer: never stop new players from joining (and spectating) mid-game ----------
// Server::onClientBeginAuthentication has two overloads (the host picks one via byte[Server+0x78]).
// Each first rejects when the lobby is full ("Server is full."), then branches on the game-started
// flag byte[Server+0xd21] (= gameEngine+1): in the lobby it assigns every connector a fresh slot;
// once the run starts it only matches an existing SteamID (reconnect) and otherwise rejects a new
// joiner with "That game has already started.". We turn that one rejection into "assign a free slot"
// by redirecting each overload's reject-builder entry to its own assign-free-slot path. Reconnect
// matching is left untouched, so the existing rejoin still works; a brand-new joiner lands in a slot
// with no character = spectator (the behavior that already happens by accident in the join race).
// Applied at startup only (not live-toggleable): set the ini and restart the host.
static volatile bool g_midgameSpectators = false;  // [multiplayer] allow_midgame_spectators
// Keep the lobby advertised as joinable so non-modded clients still see the JOIN button mid-run.
// Server::updateLobbyInformation publishes lobby-data "joinable"="1" only while both [Server+0x10e8]
// and [Server+0x10e9] are set; once the run starts one clears and it publishes "joinable"="" (stock
// clients' lobby browser then hides JOIN). NOP the two je's that take the empty-string path so the
// host always advertises "joinable"="1". Host-side + respects the host's public/friends privacy
// (SetLobbyType is unchanged); a genuinely full lobby still answers "Server is full." on join.
static volatile bool g_keepLobbyJoinable = false;  // [multiplayer] keep_lobby_joinable
static volatile bool g_portalCoop = true;          // [multiplayer] portal_coop (declared early; used in load_config)
static volatile bool g_portalTwoWay = true;        // [multiplayer] portal_two_way (both ends interactable, teleport to the opposite end); default on
static void* g_specPathA1 = nullptr;   // overload1 assign-free-slot entry (g_base + 0x36b3dd)
static void* g_specPathA2 = nullptr;   // overload2 assign-free-slot entry (g_base + 0x36bc52)
static volatile long g_specLogged1 = 0, g_specLogged2 = 0;
static void __cdecl spec_admit_log(int which) {
    if (which == 1) { if (g_specLogged1) return; g_specLogged1 = 1; }
    else            { if (g_specLogged2) return; g_specLogged2 = 1; }
    logmsg("[midspec] admitted a new mid-game joiner to a free slot via auth overload %d "
           "(was 'That game has already started.')", which);
}
// overload1's reject builder is reached with ebx=Server; its path A re-inits its own slot index, so
// we just jump there. (eax is clobbered, but path A overwrites eax with its first instruction.)
__declspec(naked) static void stub_spec_ov1() {
    __asm {
        pushad
        push 1
        call spec_admit_log
        add  esp, 4
        popad
        mov  eax, dword ptr [g_specPathA1]
        jmp  eax
    }
}
// overload2's reject builder is reached with edi=Server and esi = the slot-scan index it left off at;
// its path A expects esi=0, so zero it before jumping. (eax clobber is safe, same as above.)
__declspec(naked) static void stub_spec_ov2() {
    __asm {
        pushad
        push 2
        call spec_admit_log
        add  esp, 4
        popad
        xor  esi, esi
        mov  eax, dword ptr [g_specPathA2]
        jmp  eax
    }
}

// ---- Mage Rod->Wand options (all LIVE-toggleable; see sync_mage_patches) -
// All three apply at the NEXT character creation. The detour reads its flag live; the two byte-patch
// options are (re)applied/reverted to match the live flag in sync_mage_patches(), which runs whenever
// the ini changes -- so toggling in the manager + re-creating the mage works with no game restart.

// (1) Random Wand weapon. setStartingItems builds the mage's (class 0x10) weapon as
// `mov dword[ebp-0x6c], ITEMTYPE_ROD(0x4f)` @0x30b3b1. The detour (installed unconditionally) writes
// either a random wand type or, when the flag is off, ITEMTYPE_ROD(0x4f) -- so it's vanilla when off.
static uintptr_t g_mageWandResume = 0;
static int __cdecl pick_mage_weapon_type() {
    if (!g_randomWandWeapon) return 0x4f;          // ITEMTYPE_ROD (vanilla mage weapon)
    static uint32_t s = 0;
    if (!s) s = GetTickCount() ^ 0x9e3779b9u;
    s = s * 1103515245u + 12345u;
    return 0x44 + (int)((s >> 16) % 8);            // ITEMTYPE_WAND(68) .. ITEMTYPE_WAND8(75)
}
// ---- Random-class: start with the weapon for your first weapon skill tree ----
// When a "Random" character is rolled the game resolves it to a concrete class (Player+0x350
// randomizedClass=1) and hands out that class's fixed starting weapon. With g_randWeaponMatch on,
// we instead give the weapon matching the player's FIRST weapon affinity (skill tree). Each class
// branch of setStartingItems writes its weapon ItemType to a frame local just before make_shared;
// we detour that write (mage-style) and substitute the affinity weapon. The affinities live in a
// std::vector<Affinity*> at Player+0x870(begin)/+0x874(end); Affinity::affinityType is at +0x4.
// Wand tree start weapon: any of the 7 wands except the Wand of Healing (75).
static int random_start_wand() {
    static uint32_t s = 0;
    if (!s) s = GetTickCount() ^ 0x85ebca6bu;
    s = s * 1103515245u + 12345u;
    return 68 + (int)((s >> 16) % 7);              // ITEMTYPE_WAND(68) .. ITEMTYPE_WAND7(74)
}
static int affinity_to_weapon_type(int at) {
    switch (at) {
        // ARCHERY(2) is handled separately (bow + arrows, additive) -- see give_bow_and_arrows.
        case 12: return 45;   // DAGGER  -> ITEMTYPE_DAGGER
        case 13: return 49;   // SWORD   -> ITEMTYPE_SWORD
        case 14: return random_start_wand();   // WAND -> any wand but Healing
        case 18: return 85;   // CQC     -> ITEMTYPE_CAESTUS (fists)
        case 21: return 79;   // ROD     -> ITEMTYPE_ROD
        case 25: return 55;   // CLUB    -> ITEMTYPE_CLUB
        case 26: return 64;   // AXE (the mod's tree) -> ITEMTYPE_AXE
        default: return -1;   // not a weapon skill tree
    }
}
// Weapon ItemType of the player's first weapon skill tree, or -1 if they rolled none.
static int first_weapon_affinity_type(void* player) {
    void** begin = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(player) + 0x870);
    void** end   = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(player) + 0x874);
    if (!begin || !end || end <= begin) return -1;
    for (void** p = begin; p < end; ++p) {
        void* a = *p;
        if (!a) continue;
        int wt = affinity_to_weapon_type(*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(a) + 4));
        if (wt >= 0) return wt;   // first weapon skill tree wins
    }
    return -1;
}
// Returns the weapon ItemType to actually create. Off / non-random / no weapon affinity -> defaultType.
static int __cdecl pick_random_class_weapon(void* player, int defaultType) {
    if (!g_randWeaponMatch || !player) return defaultType;
    if (*reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(player) + 0x350) == 0) return defaultType; // not a Random char
    int wt = first_weapon_affinity_type(player);
    if (wt >= 0) {
        logmsg("[randwpn] random-class weapon: default=%d -> %d", defaultType, wt);
        return wt;
    }
    // No weapon skill tree: use the class default weapon, or (toggle off) start with fists.
    int noTree = g_randNoTreeDefault ? defaultType : 85;   // 85 = ITEMTYPE_CAESTUS (fists)
    logmsg("[randwpn] random-class no weapon tree: default=%d -> %d", defaultType, noTree);
    return noTree;
}

__declspec(naked) static void det_mageWand() {
    __asm {
        push eax
        push ecx
        push edx
        call pick_mage_weapon_type            // eax = ITEMTYPE_ROD or a random wand type (the default)
        push eax                              // defaultType
        push dword ptr [ebp+8]                // player (this)
        call pick_random_class_weapon         // eax = affinity weapon (random char) or the default
        add  esp, 8
        mov  dword ptr [ebp-0x6c], eax         // overwrite the weapon type in the game's frame
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_mageWandResume]      // resume just past the replaced 7-byte mov
    }
}
// The other concrete classes hand out a fixed weapon; with the toggle on, a Random character of that
// class gets their first-weapon-affinity weapon instead. Each detour reads the player (setStartingItems
// arg at [ebp+8]), passes the class's vanilla weapon as the default, and writes the chosen type back to
// that branch's frame local before resuming past the replaced mov.
static uintptr_t g_knightWpnResume = 0, g_rogueWpnResume = 0, g_deprivedWpnResume = 0, g_beastWpnResume = 0;
__declspec(naked) static void det_knightWeapon() {        // KNIGHT: mov [ebp-0x84], 0x31 (SWORD), 10 bytes
    __asm {
        push eax
        push ecx
        push edx
        push 0x31
        push dword ptr [ebp+8]
        call pick_random_class_weapon
        add  esp, 8
        mov  dword ptr [ebp-0x84], eax
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_knightWpnResume]
    }
}
__declspec(naked) static void det_rogueWeapon() {         // ROGUE: mov [ebp-0x8c], 0x2d (DAGGER), 10 bytes
    __asm {
        push eax
        push ecx
        push edx
        push 0x2d
        push dword ptr [ebp+8]
        call pick_random_class_weapon
        add  esp, 8
        mov  dword ptr [ebp-0x8c], eax
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_rogueWpnResume]
    }
}
__declspec(naked) static void det_deprivedWeapon() {      // DEPRIVED: mov [ebp-0x6c], 0x55 (CAESTUS), 7 bytes
    __asm {
        push eax
        push ecx
        push edx
        push 0x55
        push dword ptr [ebp+8]
        call pick_random_class_weapon
        add  esp, 8
        mov  dword ptr [ebp-0x6c], eax
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_deprivedWpnResume]
    }
}
__declspec(naked) static void det_beastWeapon() {         // BEASTMASTER: mov [ebp-0x6c], 0x37 (CLUB), 7 bytes
    __asm {
        push eax
        push ecx
        push edx
        push 0x37
        push dword ptr [ebp+8]
        call pick_random_class_weapon
        add  esp, 8
        mov  dword ptr [ebp-0x6c], eax
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_beastWpnResume]
    }
}
// addRandomizedPlayer builds the character via initializePlayer (which runs setStartingItems and creates
// the weapon) and only sets randomizedClass (Player+0x350)=1 AFTERWARD, so our weapon detours never saw
// the flag. We redirect that `call initializePlayer` (@0x308a3f, player ptr in edi) through this thunk,
// which sets the flag FIRST, then tail-jmps to the real initializePlayer (same stack -> returns directly
// to addRandomizedPlayer). The game re-sets +0x350 later, so this is just an earlier, harmless write.
// It also rolls the Random menu's extra backgrounds from the rolled class's unlocked list (bg_random_roll,
// in "Backgrounds: several per player").
static uintptr_t g_initPlayerReal = 0;
static int __cdecl bg_random_roll(const uint8_t* pcm, int idx, int rolled, const uint8_t* lb, const uint8_t* le);
__declspec(naked) static void det_initRandomized() {
    __asm {
        mov  byte ptr [edi+0x350], 1
        push eax
        push ecx
        push dword ptr [ebp-0x40]      // end of the rolled class's unlocked types (vector<BackgroundType>)
        push dword ptr [ebp-0x44]      // its begin
        push edx                       // the rolled background (dl)
        push dword ptr [ebp+8]         // addRandomizedPlayer's menu index
        push dword ptr [ebp-0x14]      // its PlayerCustomizeMenu
        call bg_random_roll
        add  esp, 0x14
        mov  edx, eax
        pop  ecx
        pop  eax
        jmp  dword ptr [g_initPlayerReal]
    }
}
// ---- Random-class: randomized max HP (60..100), forced every frame after Player::updateStats ----
// Earlier attempts (writing maxHp once at creation, or editing the base vitality stat) didn't stick: the
// real gameplay player object is (re)built with default class stats after our creation hooks, and the
// per-frame Player::updateStats (rva 0x2cb380, __thiscall(self,a,b)) recomputes maxHp (Entity+0x110) each
// frame. The reliable approach is to WRAP updateStats and overwrite maxHp afterwards for a Random char.
// We roll a target HP once per player object (first time we see it), keep it for the run, and pin maxHp to
// it every frame; hp is set to full only on the first roll, then clamped to <= maxHp. randomizedClass
// (+0x350) is set on the gameplay player too (confirmed via probe), so this targets only Random chars.
// Tradeoff: a leveled-up vitality point won't raise the cap (we pin it) -- it's a fixed random max per run.
struct HpSlot { void* player; float target; int fillFrames; };
static HpSlot g_hpSlots[8] = {};
static float roll_rand_hp() {
    static uint32_t s = 0;
    if (!s) s = GetTickCount() ^ 0x9e3779b9u;
    s = s * 1103515245u + 12345u;
    return (float)(60 + (int)((s >> 16) % 41));      // 60..100 inclusive (1-HP granularity)
}
// Returns the slot for this player, rolling a fresh target (and a short hp-fill window) the first time.
static HpSlot* hp_slot_for(void* player) {
    for (HpSlot& sl : g_hpSlots) if (sl.player == player) return &sl;
    HpSlot* sl = nullptr;
    for (HpSlot& s2 : g_hpSlots) if (s2.player == nullptr) { sl = &s2; break; }
    if (!sl) sl = &g_hpSlots[(reinterpret_cast<uintptr_t>(player) >> 4) & 7];  // table full: evict by hash
    sl->player = player;
    sl->target = roll_rand_hp();
    sl->fillFrames = 8;                              // re-fill hp for a few frames to beat spawn ordering
    logmsg("[randhp] rolled random-class maxHp=%.0f for player=%p", sl->target, player);
    return sl;
}
typedef void (__thiscall *updateStats_t)(void* self, int a, int b);
static updateStats_t g_updateStatsTramp = nullptr;   // trampoline to the real Player::updateStats
static float woodsman_stats_pre(uint8_t* p);         // Momentum bonus off before the rebuild (below)
static void woodsman_stats(uint8_t* p, float lifted); // and back on after it
static void __fastcall det_updateStats(void* self, void* /*edx*/, int a, int b) {
    const float lifted = self ? woodsman_stats_pre(static_cast<uint8_t*>(self)) : 0.0f;
    g_updateStatsTramp(self, a, b);                  // run the real stat recompute first
    if (!self) return;
    woodsman_stats(static_cast<uint8_t*>(self), lifted);
    int cls = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(self) + 0x34c);
    if (cls < 0 || cls > 7) return;                                           // sanity: a real player
    float* maxHp = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(self) + 0x110);
    if (*maxHp < 5.0f) return;                                                // skip uninitialized/doll objects
    if (g_randHealth && *(reinterpret_cast<uint8_t*>(self) + 0x350) != 0 && cls <= 6) {   // Random chars only
        HpSlot* sl = hp_slot_for(self);
        *maxHp = sl->target;                                                  // pin max HP every frame
        float* hp = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(self) + 0x10c);
        if (sl->fillFrames > 0) { *hp = sl->target; sl->fillFrames--; }       // start full (re-fill window)
        else if (*hp > sl->target) *hp = sl->target;                         // otherwise just clamp to max
    }
}
// The DEPRIVED branch only builds its weapon (caestus) when background(+0x824)==0x12; otherwise it
// `jne 0x70b667` and the deprived ends up unarmed -- so for most backgrounds there's no weapon for our
// type-detour to override. We replace that jne: for a Random char (with match on) always fall through
// and create the weapon (our det_deprivedWeapon then sets the affinity type); otherwise keep vanilla
// behavior (jump when background != 0x12). The C helper recomputes the branch so we don't juggle flags.
static uintptr_t g_deprivedGateResume = 0;   // 0x30c145: create the weapon
static uintptr_t g_deprivedGateSkip   = 0;   // 0x70b667: original "skip" target
static volatile long g_depJump = 0;
static int __cdecl should_jump_deprived(void* player) {
    if (g_randWeaponMatch && player && *(reinterpret_cast<uint8_t*>(player) + 0x350) != 0) {
        if (first_weapon_affinity_type(player) >= 0) return 0;   // has a weapon tree -> create it
        // No weapon tree: the deprived's true default IS no weapon, so "use default" leaves it unarmed
        // (jump/skip). Only the explicit fists fallback (toggle off) creates the caestus.
        return g_randNoTreeDefault ? 1 : 0;
    }
    if (!player) return 1;
    return player_has_bg(player, 0x12) ? 0 : 1;                                                         // vanilla
}
__declspec(naked) static void det_deprivedGate() {
    __asm {
        pushad
        mov  eax, [ebp+8]            // player
        push eax
        call should_jump_deprived
        add  esp, 4
        mov  g_depJump, eax
        popad
        cmp  dword ptr g_depJump, 0
        jne  dep_skip
        jmp  dword ptr [g_deprivedGateResume]
    dep_skip:
        jmp  dword ptr [g_deprivedGateSkip]
    }
}

// The Deprived branch then gives whatever weapon it made three ItemAttributes (elec 0x29, fire 0x2b,
// ice 0x2a, via Item::addAttribute) -- meant for the enchanted-caestus background (0x12), but a Random
// char's matched weapon (sword, wand, axe...) got them too. Detour at 0x30c1b2 (the first attribute's
// `push 0xd0`): keep them only for background 0x12 with the Caestus, else jump past all three (0x30c236).
static uintptr_t g_depEnchKeep = 0, g_depEnchSkip = 0;
static volatile long g_depEnch = 0;
static int __cdecl keep_deprived_enchants(void* player, void* item) {
    if (!player || !item) return 1;
    const bool bg = player_has_bg(player, 0x12);
    const int type = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(item) + 0x20c);
    if (bg && type == 85) return 1;                       // ITEMTYPE_CAESTUS: the background's own weapon
    logmsg("[randwpn] deprived: no elemental enchants on weapon type %d (background %d)", type,
           *(reinterpret_cast<uint8_t*>(player) + 0x824));
    return 0;
}
__declspec(naked) static void det_deprivedEnchants() {
    __asm {
        pushad
        push ebx                     // the weapon Item*
        push dword ptr [ebp+8]       // player
        call keep_deprived_enchants
        add  esp, 8
        mov  g_depEnch, eax
        popad
        cmp  dword ptr g_depEnch, 0
        je   ench_skip
        push 0xd0                    // the stolen instruction
        jmp  dword ptr [g_depEnchKeep]
    ench_skip:
        jmp  dword ptr [g_depEnchSkip]
    }
}

// (2) Wand skill tree. setStartingAffinities builds AffinityRod; AffinityWand is built identically
// (same 0x1e8 size, same base ctor) so we swap four values. The vtable is an ABSOLUTE address the
// loader RELOCATES, so compare/write it relative to g_base. Idempotent + reversible: writes whichever
// of the two known states matches `wand`, only if currently in the other recognized state.
static void set_mage_affinity(bool wand) {
    uint8_t* p32c = reinterpret_cast<uint8_t*>(g_base + 0x0030a32c);  // push <ctor arg2>
    uint8_t* p32e = reinterpret_cast<uint8_t*>(g_base + 0x0030a32e);  // push <affinity type>
    uint8_t* p33b = reinterpret_cast<uint8_t*>(g_base + 0x0030a33b);  // mov [edi], <vtable>
    uint8_t* p341 = reinterpret_cast<uint8_t*>(g_base + 0x0030a341);  // push <tail arg>
    uint32_t rodVtbl  = static_cast<uint32_t>(g_base + 0x00716604);
    uint32_t wandVtbl = static_cast<uint32_t>(g_base + 0x0071a820);
    if (p33b[0] != 0xC7 || p33b[1] != 0x07) return;                  // not the construction site
    uint32_t cur = *reinterpret_cast<uint32_t*>(p33b + 2);
    if (cur != rodVtbl && cur != wandVtbl) return;                   // unrecognized -> never touch
    if ((cur == wandVtbl) == wand) return;                           // already in the target state
    DWORD o;
    uint8_t* r = reinterpret_cast<uint8_t*>(g_base + 0x0030a32c);
    if (!VirtualProtect(r, 0x1c, PAGE_EXECUTE_READWRITE, &o)) return;
    if (wand) { p32c[1]=0x04; p32e[1]=0x0E; *reinterpret_cast<uint32_t*>(p33b+2)=wandVtbl; p341[1]=0x0A; }
    else      { p32c[1]=0x05; p32e[1]=0x15; *reinterpret_cast<uint32_t*>(p33b+2)=rodVtbl;  p341[1]=0x14; }
    VirtualProtect(r, 0x1c, o, &o);
    FlushInstructionCache(GetCurrentProcess(), r, 0x1c);
}

// (3) Zero starting charges, for wands only. The mage's weapon is filled to full at 0x30b467 via
// `mov al,[edi+0x52d](maxWandCharges)` (edi = the item). Swapped for a call to mage_fill_charges, which gives
// a wand (ITEMTYPE 68-76) 0 and anything else (the Rod) its usual full charges. Flags are kept (the jne after
// it reads the cmp before it). Idempotent + reversible.
__declspec(naked) static void mage_fill_charges() {
    __asm {
        pushfd
        push ecx
        mov  ecx, dword ptr [edi + 0x20c]   // Item::itemType
        mov  al, byte ptr [edi + 0x52d]     // maxWandCharges
        cmp  ecx, 67
        jle  done
        cmp  ecx, 77
        jge  done
        mov  al, 0                          // a wand: starts empty
    done:
        pop  ecx
        popfd
        ret
    }
}
static void set_mage_wand_zero(bool zero) {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + 0x0030b467);
    bool isFill = (p[0]==0x8A && p[1]==0x87 && p[2]==0x2D);          // mov al,[edi+0x52d]
    bool isOld  = (p[0]==0xB0 && p[1]==0x00);                        // mov al,0 (older builds' patch)
    bool isCall = (p[0]==0xE8 && p[5]==0x90);                        // call mage_fill_charges
    if (!isFill && !isOld && !isCall) return;                       // unrecognized -> never touch
    if (isCall == zero && !isOld) return;                           // already in target state
    DWORD o;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &o)) return;
    if (zero) {
        p[0] = 0xE8;
        *reinterpret_cast<int32_t*>(p + 1) = (int32_t)(reinterpret_cast<uintptr_t>(&mage_fill_charges) - reinterpret_cast<uintptr_t>(p + 5));
        p[5] = 0x90;
    } else { const uint8_t n[]={0x8A,0x87,0x2D,0x05,0x00,0x00}; memcpy(p,n,6); }
    VirtualProtect(p, 6, o, &o);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
}

// Re-sync the two byte-patch mage options to the current flags (the weapon detour reads its flag live).
// Called at install and on every live ini reload, so manager toggles take effect on the next mage.
static void sync_mage_patches() {
    set_mage_affinity(g_wandSkillTree);
    set_mage_wand_zero(g_wandZeroCharges);
}

// Repoint an existing `call rel32` (opcode E8) to a new target, after verifying its
// current target is the expected function. Keeps the opcode (still a call), so the
// callee returns to the original site.
static bool redirect_call(uintptr_t rva, uintptr_t expectTarget, void* newTarget) {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + rva);
    if (p[0] != 0xE8) { logmsg("[vultra] redirect_call: %p is not a call (0x%02X)", p, p[0]); return false; }
    uintptr_t cur = reinterpret_cast<uintptr_t>(p + 5) + *reinterpret_cast<int32_t*>(p + 1);
    if (cur != expectTarget) { logmsg("[vultra] redirect_call: %p targets %p, expected %p", p, (void*)cur, (void*)expectTarget); return false; }
    DWORD oldp;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    *reinterpret_cast<int32_t*>(p + 1) = static_cast<int32_t>(reinterpret_cast<uint8_t*>(newTarget) - (p + 5));
    VirtualProtect(p, 5, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}
static volatile bool g_cfgVanilla = false;   // a client of a host without the mod (see "Unmodded host" below)
// In an unmodded host's lobby the 5-bit read is put back to the game's 4 bits: that host's books use bit 0x10
// for their look, so its Dash, Shockwave and Elec Lance books would read as 17, 25 and 26.
static void undo_widening() {
    if (!g_wideningApplied) return;
    const uint8_t cap_e[] = {0x83,0xFF,0x1D}, chk_e[] = {0x24,0x1F};
    const uint8_t rnd_e[] = {0x81,0xE1,0x1F,0x00,0x00,0x80}, sgn_e[] = {0x83,0xC9,0xE0}, snd_e[] = {0x24,0x1F};
    bool ok = true;
    ok &= patch_site("skill cap undo",       RVA_SET_SKILL_CAP, cap_e, 3, 2, 0x0F);
    ok &= patch_site("setSkill mask undo",   0x00223796,        chk_e, 2, 1, 0x0F);
    ok &= patch_site("store randmask undo",  0x002237a5,        rnd_e, 6, 2, 0x0F);
    ok &= patch_site("store signfix undo",   0x002237ae,        sgn_e, 3, 2, 0xF0);
    ok &= patch_site("setNameDesc mask undo",0x00222556,        snd_e, 2, 1, 0x0F);
    g_wideningApplied = false;
    logmsg("[vultra] skill-field widening %s", ok ? "undone" : "undo FAILED");
}
static void apply_widening_if_needed() {
    if (g_cfgVanilla) { undo_widening(); return; }
    if (g_wideningApplied) return;
    bool need = false;
    for (int i = 0; i < N_SPELLS; i++) if (g_enabled[i] && g_spells[i].id >= 16) need = true;
    if (!need) return;
    const uint8_t cap_e[] = {0x83,0xFF,0x0F}, chk_e[] = {0x24,0x0F};
    const uint8_t rnd_e[] = {0x81,0xE1,0x0F,0x00,0x00,0x80}, sgn_e[] = {0x83,0xC9,0xF0}, snd_e[] = {0x24,0x0F};
    bool ok = true;
    ok &= patch_site("skill cap",       RVA_SET_SKILL_CAP, cap_e, 3, 2, 0x1D);
    ok &= patch_site("setSkill mask",   0x00223796,        chk_e, 2, 1, 0x1F);
    ok &= patch_site("store randmask",  0x002237a5,        rnd_e, 6, 2, 0x1F);
    ok &= patch_site("store signfix",   0x002237ae,        sgn_e, 3, 2, 0xE0);
    ok &= patch_site("setNameDesc mask",0x00222556,        snd_e, 2, 1, 0x1F);
    g_wideningApplied = ok;
    logmsg("[vultra] skill-field widening %s", ok ? "applied" : "FAILED");
}

// ---- config -------------------------------------------------------------
static bool g_wispCurse = true;          // re-enable the Wisp Curse background
static int  g_replaceBg = 5;             // sacrifice background to overwrite (5 = Illiterate)
static volatile int g_maxBackgrounds = 1; // [backgrounds] max_backgrounds: picks per character (0 = no limit)
static volatile bool g_woodsmanOn = true;       // [player] woodsman_class: the Woodsman is in the class list
static volatile bool g_modBgOn[4] = { true, true, true, true };   // [backgrounds] bg_*: the mod's own types from 32 up are offered
static volatile uint64_t g_bgRandPool = ~0ull;       // [random_backgrounds]: bit t = local Random may roll type t
static volatile bool g_forceWispCurse = false;  // force the Wisp Curse floor effect for everyone (host)
static volatile int  g_wispDamage = 5000;       // damage each curse wisp hit deals (vanilla rolls 1000..9998)
static volatile int  g_wispDamagePerLoop = 20;  // [loop] wisp_damage_per_loop: added per loop completed
static volatile int  g_fairyMode = 0;           // caged fairy: 0=Default(2/5/8/11), 1=None, 2=All levels
static bool g_loop = false;              // force New Game Plus ("The Cycle") scaling
static int  g_startDifficulty = 2;       // run starts at this difficulty tier: 1=normal first playthrough,
                                         // 2=first loop (NG+ on), 3+=NG+ plus our extra scaling. Default 2.
static bool g_loopTestWarp = false;      // F11 = warp-restart now (mechanism test; off in releases)
static int  g_loopStartFloor = 0;        // floorIndex the loop restarts at (0 = start)
static int  g_warpFloor = 0;             // F11 warp destination floor (separate from the loop restart)
// What a loop carries over (host-side: the authoritative GameEngine is the host's, so vanilla clients follow).
static bool g_loopResetShop    = true;   // the shopkeepers forgive you (no more attack on sight)
static volatile bool g_gentleShrineBreak = false;  // [npc] breaking a Shackled / Scholar shrine costs 8 / 6 favor, not 200
static volatile bool g_keepEnchants = true;   // [mage] self-enchant buffs (fire/ice/electric) survive the campfire
static bool g_loopResetShopSize = true;  // shops go back to 2 items (their size grows with gold spent this run)
static bool g_loopResetShrines = true;   // gods whose shrine you broke stop being angry (negative piety -> 0)
static bool g_loopKeepFairies  = true;   // rescued fairies stay with you (off: the next loop starts with none)
static bool g_loopLoseGold     = false;  // the party's gold goes to 0
// (mage option flags g_wandSkillTree / g_randomWandWeapon / g_wandZeroCharges declared earlier)
static float g_harderByPct = 50.0f;      // escalating loops: extra monster HP & damage % added per difficulty tier (host-side)
static int  g_scalingStartsAt = 3;       // difficulty tier where the extra (beyond-NG+) monster scaling begins
static volatile int g_spawnIncreasePct      = 0;  // +N% enemies per level per loop: DUPLICATE each enemy (host)
static volatile int g_spawnIncreaseStartsAt = 3;  // loop number both enemy increases begin at
static volatile int g_spawnIncreaseMaxPct   = 0;  // cap on the escalated DUPLICATE increase (0 = no cap)
static volatile int g_spawnSpreadPct        = 0;  // +N% per loop: SPREAD via cheaper spawn weight (more distinct spawns)
static volatile int g_spawnSpreadStartsAt   = 3;  // loop number the SPREAD increase begins at (independent of duplicate)
static volatile int g_spawnSpreadMaxPct     = 0;  // cap on the escalated SPREAD increase (0 = no cap)
static volatile bool g_cursedBomb           = false;  // [player] god_cursed_bomb: spawn each player with a cursed bomb
// [challenges] restriction rules (synced from the host like the rest). See "Challenge rules" below.
static volatile bool g_ruleNoArmor = false, g_ruleNoWeapons = false, g_ruleStartUnequipped = false;
static volatile bool g_ruleNoStartItems = false, g_ruleNoPotions = false, g_ruleNoBooks = false;
static volatile bool g_ruleNoStartSpells = false, g_ruleNoScrolls = false, g_ruleNoSkillTrees = false;
static volatile bool g_ruleNoBombs = false, g_ruleNoBows = false, g_ruleNoKeys = false, g_ruleNoFood = false;
static volatile bool g_ruleNoCarrying = false, g_ruleNoFairies = false, g_ruleBombsOnly = false;
static volatile bool g_ruleNoBackgrounds = false;   // every character is built with No Background and no extras
static volatile bool g_fixThorHammer        = true;   // [player] fix_thor_hammer: club tree + lightning on every hit, reaching the target
static volatile bool g_clearBrokenTileArt   = true;   // [cosmetic] clear_broken_tile_art: a destroyed tile takes its back art with it
static volatile bool g_uniqueBooks         = true;   // [cosmetic] unique_spell_books: every spell gets its own book art
static volatile int  g_stagesPerAct         = 3;      // [difficulty] stages_per_act: floors in each act (1-10, stock 3)
static volatile bool g_allElite             = false;  // [difficulty] all_elite_enemies: every enemy is its champion version
static volatile int  g_bossesPerAct         = 1;      // [difficulty] bosses_per_act: bosses in each act's boss fight (1-10)
static volatile bool g_newElites            = true;   // [difficulty] new_elites: the Flame Tortoise and Mechanical Spider are in the random elite pool
static volatile int  g_keysPerLevel         = 1;      // [difficulty] keys_per_level: treasure keys a boss level's bosses drop in all (0-10)
// g_randWeaponMatch declared up with the mage weapon flags (used by det_mageWand)
static volatile long g_loopCount = 0;    // loops completed THIS run (0 on a fresh run); loop number = g_loopCount + 1
static volatile int  g_fairyStack = 0;        // stack campfire fairy blessings: +5 max HP per FAIRY, not per biome
static volatile long g_fairyBlessCount = 0;   // total fairies blessed THIS run; drives the campfire bonus when stacking
static volatile int  g_fairyHeal = 5;         // max HP each fairy adds at the campfire (vanilla 5)
static volatile int  g_fairyHealDelta = 0;    // = g_fairyHeal - 5; added per fairy after the vanilla *5 (0 = vanilla)
// Loop numbering: 1 = first playthrough, 2 = first loop (after one boss-win), 3 = second loop, ...
// g_loopCount = loops completed (0 on a fresh run), so the current loop number is g_loopCount + 1.
// The two difficulty thresholds are independent loop numbers: NG+ turns on at g_startDifficulty, the
// extra monster scaling at g_scalingStartsAt. Defaults (2 / 3): loop 1 normal, loop 2 NG+, loop 3+ scaling.
static long current_loop_number() { return (long)g_loopCount + 1; }
static bool ngplus_active()        { return current_loop_number() >= (long)g_startDifficulty; }
static FILETIME g_iniMtime = {0, 0};
static bool ini_mtime(FILETIME* out) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(g_iniPath, GetFileExInfoStandard, &d)) return false;
    *out = d.ftLastWriteTime; return true;
}
// ---- Host settings sync: config overrides --------------------------------
// In multiplayer the host publishes its settings in the Steam lobby (see "Host settings sync" below),
// and a modded client with the same VULTRA_VERSION uses them in place of its own ini. The client's
// ini file is never written. Every setting load_config reads goes through cfg_int / cfg_str:
//   - while overrides are active (client in a modded host's lobby), a synced key returns the host's
//     value; everything else still comes from the local ini.
//   - every read is also recorded into g_cfgSnap (key -> effective value), which is exactly what a
//     host publishes. So the synced-key list is "whatever load_config reads", minus g_cfgNoSync.
//   Keys are unique across sections (the manager relies on that too), so overrides key on name only.
static volatile DWORD g_lastServerStep = 0;   // updated every Server::step; recent => this instance is the MP host
static void* volatile g_lastServer = nullptr;  // the Server that ran that step (its GameEngine is the authoritative one)
// Builds sync with each other when their major.minor match (vultra_compat): 1.6.0 and 1.6.3 do. A client
// only takes the host keys its own build reads (parse_host_cfg), so a key one side lacks stays the client's
// own. Bump the minor (1.7.0) on any change that an older build can't follow (a new net format, a key whose
// meaning changed).
static const char* const VULTRA_VERSION = "1.6.2";
static bool vultra_compat(const char* v) {
    int a = -1, b = -1, x = -2, y = -2;
    if (!v || sscanf_s(v, "%d.%d", &a, &b) != 2) return false;
    sscanf_s(VULTRA_VERSION, "%d.%d", &x, &y);
    return a == x && b == y;
}
struct CfgKV { char key[40]; char val[24]; };
static const int CFG_MAX = 128;
static CfgKV g_cfgSnap[CFG_MAX]; static int g_cfgSnapN = 0;   // last load_config's effective values
static const char* g_cfgSnapSec[CFG_MAX];                     // each one's ini section (for vultra_synced.ini)
static CfgKV g_cfgOvr[CFG_MAX];  static int g_cfgOvrN = 0;    // host's values (client only)
static volatile bool g_cfgOvrActive = false;
static SRWLOCK g_cfgLock = SRWLOCK_INIT;                      // guards load_config + both tables
static volatile bool g_hostSync = true;                       // [multiplayer] host_settings_sync
// Never synced: debug hotkeys, host-only startup options, and the sync switch itself.
static const char* const g_cfgNoSync[] = {
    "test_warp", "warp_floor", "allow_midgame_spectators", "keep_lobby_joinable", "host_settings_sync",
    "clear_broken_tile_art",   // cosmetic, each player's own choice
    "unique_spell_books",      // cosmetic, each player's own choice
};
static bool cfg_is_synced(const char* key) {
    for (const char* k : g_cfgNoSync) if (_stricmp(k, key) == 0) return false;
    return true;
}
// ---- Unmodded host -------------------------------------------------------
// As a client of a host without the mod (g_cfgVanilla) every setting reads as the normal game's value, whatever
// host_settings_sync says, so nothing here can disagree with the host. Kept: the [cosmetic] settings, and the
// host-only options that are read at startup. The ini isn't changed, and its values are back on leaving.
// Only values that aren't 0 are listed. Loop tiers are 100 so none starts, even with a loop count left over
// from an earlier run.
static const struct { const char* key; const char* val; } g_cfgStock[] = {
    { "dash", "1" }, { "fire_shield", "1" }, { "teleport", "1" }, { "ice_bolt", "1" }, { "fireball", "1" },
    { "lightning", "1" }, { "chain_lightning", "1" }, { "spirits", "1" }, { "magic_missile", "1" },
    { "shockwave", "1" }, { "elec_lance", "1" }, { "frost_nova", "1" }, { "flame_pillar", "1" },
    { "dark_metamorph", "1" }, { "charm", "1" }, { "summon_monster", "1" },
    { "replace_bg", "5" }, { "max_backgrounds", "1" },
    { "wisp_damage", "5000" },              // not used: det_wispDamage leaves the game's own roll
    { "fairy_heal", "5" }, { "stages_per_act", "3" }, { "bosses_per_act", "1" }, { "keys_per_level", "1" },
    { "start_difficulty", "100" }, { "scaling_starts_at", "100" },
    { "spawn_increase_starts_at", "100" }, { "spawn_spread_starts_at", "100" },
    { "random_no_tree_default", "1" }, { "random_tree_count", "4" },
};
static const char* cfg_stock_find(const char* key) {
    if (!g_cfgVanilla) return nullptr;
    if (!cfg_is_synced(key) && _stricmp(key, "test_warp") != 0) return nullptr;   // kept
    for (const auto& e : g_cfgStock) if (_stricmp(e.key, key) == 0) return e.val;
    return "0";
}
static const char* cfg_ovr_find(const char* key) {
    if (const char* v = cfg_stock_find(key)) return v;
    if (!g_cfgOvrActive || !cfg_is_synced(key)) return nullptr;
    for (int i = 0; i < g_cfgOvrN; i++) if (_stricmp(g_cfgOvr[i].key, key) == 0) return g_cfgOvr[i].val;
    return nullptr;
}
static void cfg_snap_put(const char* sec, const char* key, const char* val) {
    if (!cfg_is_synced(key) || g_cfgSnapN >= CFG_MAX) return;
    g_cfgSnapSec[g_cfgSnapN] = sec;
    CfgKV& e = g_cfgSnap[g_cfgSnapN++];
    strncpy_s(e.key, key, _TRUNCATE); strncpy_s(e.val, val, _TRUNCATE);
}
// Same argument order as GetPrivateProfileIntA / GetPrivateProfileStringA, so load_config reads alike.
static UINT cfg_int(const char* sec, const char* key, int def, const char* path) {
    const char* o = cfg_ovr_find(key);
    int v = o ? atoi(o) : (int)GetPrivateProfileIntA(sec, key, def, path);
    char b[16]; sprintf_s(b, "%d", v); cfg_snap_put(sec, key, b);
    return (UINT)v;
}
static void cfg_str(const char* sec, const char* key, const char* def, char* out, DWORD n, const char* path) {
    const char* o = cfg_ovr_find(key);
    if (o) strncpy_s(out, n, o, _TRUNCATE);
    else   GetPrivateProfileStringA(sec, key, def, out, n, path);
    cfg_snap_put(sec, key, out);
}

// [random_backgrounds] keys by background type (12, Wisp Curse, has none).
static const char* const RBG_KEYS[36] = { "rbg_none", "rbg_strong", "rbg_experienced", "rbg_bookworm",
    "rbg_survivor", "rbg_illiterate", "rbg_raised_by_merchant", "rbg_wanted", "rbg_farsighted",
    "rbg_ascetic", "rbg_snake_eater", "rbg_nimble", nullptr, "rbg_demolitionist", "rbg_deaths_acolyte",
    "rbg_heirloom", "rbg_crossbow", "rbg_armored", "rbg_will_of_the_elements", "rbg_flail_wielder",
    "rbg_potion_addict", "rbg_stoic", "rbg_tinkerer", "rbg_boomerang", "rbg_mimic_whisperer",
    "rbg_bloody_adherent", "rbg_disciple_of_the_smith", "rbg_disciple_of_the_scholar",
    "rbg_cursed_adherent", "rbg_acolyte_of_light", "rbg_acolyte_of_chaos", "rbg_faithless_heathen",
    "rbg_well_read", "rbg_dasher", "rbg_made_for_bloodshed", "rbg_more_experienced" };

// ---- Challenges: the settings they need ----------------------------------
// The vanilla challenges need the normal game: each of these settings within lo..hi, and Random's whole stock background
// pool on. Left out are the settings that do nothing then (what a loop carries over), keeping Enchant buffs at the
// campfire (quality of life) and the cosmetic, other chat and lobby ones. The modded challenges need the same with
// the changes in CHAL_SET_NEEDS. load_config sets g_chalUnmet from the values in use, so a client is judged by the
// host's. The Challenges page's button writes `set` for the ones that are off (chal_settings_apply).
struct ChalNeed { const char* sec; const char* key; int lo, hi; const char* set; };
static const ChalNeed CHAL_NEEDS[] = {
    { "spellbook_pool", "dash", 1, 1, "1" }, { "spellbook_pool", "fire_shield", 1, 1, "1" }, { "spellbook_pool", "teleport", 1, 1, "1" },
    { "spellbook_pool", "ice_bolt", 1, 1, "1" }, { "spellbook_pool", "fireball", 1, 1, "1" }, { "spellbook_pool", "lightning", 1, 1, "1" },
    { "spellbook_pool", "chain_lightning", 1, 1, "1" }, { "spellbook_pool", "spirits", 1, 1, "1" }, { "spellbook_pool", "magic_missile", 1, 1, "1" },
    { "spellbook_pool", "shockwave", 1, 1, "1" }, { "spellbook_pool", "elec_lance", 1, 1, "1" }, { "spellbook_pool", "frost_nova", 1, 1, "1" },
    { "spellbook_pool", "flame_pillar", 1, 1, "1" }, { "spellbook_pool", "dark_metamorph", 1, 1, "1" }, { "spellbook_pool", "charm", 1, 1, "1" },
    { "spellbook_pool", "summon_monster", 1, 1, "1" },
    { "spellbook_pool", "portal", 0, 0, "0" }, { "spellbook_pool", "telekinesis", 0, 0, "0" }, { "spellbook_pool", "psychic_push", 0, 0, "0" },
    { "backgrounds", "wisp_curse", 0, 0, "0" }, { "backgrounds", "max_backgrounds", 1, 1, "1" }, { "backgrounds", "force_wisp_curse", 0, 0, "0" },
    { "backgrounds", "wisp_damage", 0, 99999, "5000" },
    { "backgrounds", "bg_well_read", 0, 0, "0" }, { "backgrounds", "bg_dasher", 0, 0, "0" },
    { "backgrounds", "bg_made_for_bloodshed", 0, 0, "0" }, { "backgrounds", "bg_more_experienced", 0, 0, "0" },
    // Looping off is always loop 1, so what starts at loop 2 or later never does.
    { "loop", "new_game_plus", 0, 0, "0" }, { "loop", "loop_start_floor", 0, 12, "0" }, { "loop", "start_difficulty", 2, 1000, "2" }, { "loop", "scaling_starts_at", 2, 1000, "3" },
    { "loop", "spawn_increase_starts_at", 2, 1000, "3" }, { "loop", "spawn_spread_starts_at", 2, 1000, "3" },
    { "npc", "fairy_mode", 0, 0, "0" }, { "npc", "fairy_stack_blessing", 0, 0, "0" }, { "npc", "fairy_heal", 5, 5, "5" },
    { "npc", "gentle_shrine_break", 0, 0, "0" },
    { "difficulty", "stages_per_act", 3, 3, "3" }, { "difficulty", "all_elite_enemies", 0, 0, "0" }, { "difficulty", "bosses_per_act", 1, 1, "1" },
    { "difficulty", "keys_per_level", 1, 1, "1" }, { "difficulty", "new_elites", 0, 0, "0" },
    { "mage", "wand_skill_tree", 0, 0, "0" }, { "mage", "random_wand_weapon", 0, 0, "0" }, { "mage", "wand_zero_charges", 0, 0, "0" },
    { "player", "woodsman_class", 0, 0, "0" }, { "player", "god_cursed_bomb", 0, 0, "0" }, { "player", "fix_thor_hammer", 0, 0, "0" },
    { "player", "random_match_weapon", 0, 0, "0" }, { "player", "random_archery_bow", 0, 0, "0" }, { "player", "random_health", 0, 0, "0" },
    { "player", "random_woodsman_trees", 0, 0, "0" }, { "player", "random_tree_count", 4, 4, "4" },
    { "player", "say_random_roll", 0, 0, "0" },   // tells you what Random rolled while you can still roll again
    { "player", "start_skill_points", 0, 0, "0" }, { "player", "start_regens", 0, 0, "0" }, { "player", "start_all_spellbooks", 0, 0, "0" },
    { "player", "start_weapons_daggers", 0, 0, "0" }, { "player", "start_weapons_swords", 0, 0, "0" }, { "player", "start_weapons_clubs", 0, 0, "0" },
    { "player", "start_weapons_axes", 0, 0, "0" }, { "player", "start_weapons_fists", 0, 0, "0" }, { "player", "start_weapons_bows", 0, 0, "0" },
    { "player", "start_weapons_wands", 0, 0, "0" }, { "player", "start_weapons_rods", 0, 0, "0" }, { "player", "start_weapons_special", 0, 0, "0" },
    { "challenges", "no_equip_equipment", 0, 0, "0" }, { "challenges", "no_equip_items", 0, 0, "0" }, { "challenges", "weapons_start_unequipped", 0, 0, "0" },
    { "challenges", "no_starting_items", 0, 0, "0" }, { "challenges", "no_potions", 0, 0, "0" }, { "challenges", "no_spellbooks", 0, 0, "0" },
    { "challenges", "no_starting_spells", 0, 0, "0" }, { "challenges", "no_scrolls", 0, 0, "0" }, { "challenges", "no_skill_trees", 0, 0, "0" },
    { "challenges", "no_backgrounds", 0, 0, "0" }, { "challenges", "no_bombs", 0, 0, "0" }, { "challenges", "no_bows", 0, 0, "0" },
    { "challenges", "no_keys", 0, 0, "0" }, { "challenges", "no_food", 0, 0, "0" }, { "challenges", "no_carrying", 0, 0, "0" },
    { "challenges", "no_fairy_pickup", 0, 0, "0" }, { "challenges", "bombs_only_damage", 0, 0, "0" },
};
static const unsigned UNMET_SHARED = 1, UNMET_LOCAL = 2;   // local: never the host's (the F11 warp, Random's pool)
// The sets of settings a challenge can need (ChallengeDef's set).
enum ChalSet { CS_VANILLA, CS_MODDED, CS_WOODSMAN, CS_WISP, CS_LOOP,
               // the ones with a restriction rule on (chal_rule_on), in the order of their challenges
               CS_NO_ARMOR, CS_NO_WEAPONS, CS_NO_RANGED, CS_NO_CONSUMABLES, CS_NO_SPELLS, CS_NO_TREES, CS_NO_BACKGROUNDS,
               CS_NO_KEYS, CS_NO_CARRYING, CS_BOMBS_ONLY, CS_COUNT };
static const int CS_RULES_FIRST = CS_NO_ARMOR, N_CS_RULES = CS_COUNT - CS_RULES_FIRST;
static const unsigned CS_ALL_RULES = (1u << CS_COUNT) - (1u << CS_RULES_FIRST);
static const unsigned CS_ALL_MODDED = (1u << CS_COUNT) - (1u << CS_MODDED);
// Where the modded sets differ from CHAL_NEEDS. The last row that fits a set counts. CS_FREE: any value is fine.
static const int CS_FREE = -1;
struct ChalSetNeed { unsigned sets; const char* key; int lo, hi; const char* set; };
static const ChalSetNeed CHAL_SET_NEEDS[] = {
    { CS_ALL_MODDED, "woodsman_class", CS_FREE }, { CS_ALL_MODDED, "random_woodsman_trees", CS_FREE }, { CS_ALL_MODDED, "fix_thor_hammer", CS_FREE },
    { CS_ALL_MODDED, "new_elites", CS_FREE },
    { CS_ALL_MODDED, "bg_well_read", CS_FREE }, { CS_ALL_MODDED, "bg_dasher", CS_FREE },
    { CS_ALL_MODDED, "bg_made_for_bloodshed", CS_FREE }, { CS_ALL_MODDED, "bg_more_experienced", CS_FREE },
    { 1u << CS_WOODSMAN, "woodsman_class", 1, 1, "1" },
    { 1u << CS_WISP, "force_wisp_curse", 1, 1, "1" }, { 1u << CS_WISP, "wisp_damage", 5000, 99999, "5000" },
    // Looping from the first floor, New Game+ from the second loop at the latest. More monsters or scaling only make it harder.
    { 1u << CS_LOOP, "new_game_plus", 1, 1, "1" }, { 1u << CS_LOOP, "loop_start_floor", 0, 0, "0" }, { 1u << CS_LOOP, "start_difficulty", 1, 2, "2" },
    { 1u << CS_LOOP, "scaling_starts_at", CS_FREE }, { 1u << CS_LOOP, "spawn_increase_starts_at", CS_FREE }, { 1u << CS_LOOP, "spawn_spread_starts_at", CS_FREE },
    // A restriction rule's challenge needs its own rule. More rules only make the run harder, so several can be done at once.
    { CS_ALL_RULES, "no_equip_equipment", CS_FREE }, { CS_ALL_RULES, "no_equip_items", CS_FREE }, { CS_ALL_RULES, "weapons_start_unequipped", CS_FREE },
    { CS_ALL_RULES, "no_starting_items", CS_FREE }, { CS_ALL_RULES, "no_potions", CS_FREE }, { CS_ALL_RULES, "no_spellbooks", CS_FREE },
    { CS_ALL_RULES, "no_starting_spells", CS_FREE }, { CS_ALL_RULES, "no_scrolls", CS_FREE }, { CS_ALL_RULES, "no_skill_trees", CS_FREE },
    { CS_ALL_RULES, "no_backgrounds", CS_FREE }, { CS_ALL_RULES, "no_bombs", CS_FREE }, { CS_ALL_RULES, "no_bows", CS_FREE },
    { CS_ALL_RULES, "no_keys", CS_FREE }, { CS_ALL_RULES, "no_food", CS_FREE }, { CS_ALL_RULES, "no_carrying", CS_FREE },
    { CS_ALL_RULES, "no_fairy_pickup", CS_FREE }, { CS_ALL_RULES, "bombs_only_damage", CS_FREE },
    { 1u << CS_NO_ARMOR, "no_equip_equipment", 1, 1, "1" }, { 1u << CS_NO_WEAPONS, "no_equip_items", 1, 1, "1" },
    { 1u << CS_NO_RANGED, "no_bows", 1, 1, "1" }, { 1u << CS_NO_RANGED, "no_bombs", 1, 1, "1" },
    { 1u << CS_NO_CONSUMABLES, "no_potions", 1, 1, "1" }, { 1u << CS_NO_CONSUMABLES, "no_scrolls", 1, 1, "1" },
    { 1u << CS_NO_SPELLS, "no_spellbooks", 1, 1, "1" }, { 1u << CS_NO_SPELLS, "no_starting_spells", 1, 1, "1" },
    { 1u << CS_NO_TREES, "no_skill_trees", 1, 1, "1" }, { 1u << CS_NO_BACKGROUNDS, "no_backgrounds", 1, 1, "1" },
    { 1u << CS_NO_KEYS, "no_keys", 1, 1, "1" },
    { 1u << CS_NO_CARRYING, "no_carrying", 1, 1, "1" }, { 1u << CS_NO_CARRYING, "no_fairy_pickup", 1, 1, "1" },
    { 1u << CS_BOMBS_ONLY, "bombs_only_damage", 1, 1, "1" }, { 1u << CS_BOMBS_ONLY, "god_cursed_bomb", 1, 1, "1" }, { 1u << CS_BOMBS_ONLY, "no_bombs", 0, 0, "0" },
};
static ChalNeed chal_need(const ChalNeed& c, int set) {   // what the set needs of it (lo CS_FREE: anything)
    ChalNeed n = c;
    for (const ChalSetNeed& x : CHAL_SET_NEEDS)
        if ((x.sets >> set & 1) && !strcmp(x.key, c.key)) { n.lo = x.lo; n.hi = x.hi; if (x.set) n.set = x.set; }
    return n;
}
static bool chal_fits(const ChalNeed& n, int v) { return n.lo == CS_FREE || (v >= n.lo && v <= n.hi); }
static volatile unsigned g_chalUnmet[CS_COUNT] = {};
static volatile bool g_chalSaved = false;        // the player's own settings are put aside (vultra_your_settings.ini)
static volatile bool g_menusStale = false;       // the Woodsman or a new background was turned on or off (menus_refresh_tick)
static bool rbg_required(int t) { return t < 32 && RBG_KEYS[t] && t != 0; }
static void chal_saved_path(char* out) { host_dir_file("vultra_your_settings.ini", out); }
static void chal_needs_eval() {   // the end of load_config
    unsigned shared[CS_COUNT] = {}, un = 0;
    for (const ChalNeed& c : CHAL_NEEDS)
        for (int i = 0; i < g_cfgSnapN; i++)
            if (_stricmp(g_cfgSnap[i].key, c.key) == 0) {
                const int v = atoi(g_cfgSnap[i].val);
                for (int s = 0; s < CS_COUNT; s++) if (!chal_fits(chal_need(c, s), v)) shared[s] = UNMET_SHARED;
                break;
            }
    if (g_loopTestWarp) un |= UNMET_LOCAL;
    if (!g_cfgVanilla)   // an unmodded host: Random rolls as normal whatever the pool says
        for (int t = 0; t < 36; t++) if (rbg_required(t) && !(g_bgRandPool >> t & 1)) un |= UNMET_LOCAL;
    for (int s = 0; s < CS_COUNT; s++) g_chalUnmet[s] = shared[s] | un;
    char saved[MAX_PATH]; chal_saved_path(saved);
    g_chalSaved = GetFileAttributesA(saved) != INVALID_FILE_ATTRIBUTES;
}

static void load_config() {
    const bool wasWoods = g_woodsmanOn, wasBg[4] = { g_modBgOn[0], g_modBgOn[1], g_modBgOn[2], g_modBgOn[3] };
    g_cfgSnapN = 0;
    host_dir_file("vultramod.ini", g_iniPath);
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, g_iniPath);  // flush Win ini cache -> read fresh
    for (int i = 0; i < N_SPELLS; i++)
        g_enabled[i] = cfg_int("spellbook_pool", g_spells[i].key, g_spells[i].def, g_iniPath) != 0;
    g_wispCurse = cfg_int("backgrounds", "wisp_curse", 0, g_iniPath) != 0;  // opt-in
    g_replaceBg = (int)cfg_int("backgrounds", "replace_bg", 5, g_iniPath);
    {
        int mb = (int)cfg_int("backgrounds", "max_backgrounds", 1, g_iniPath);
        g_maxBackgrounds = mb < 0 ? 1 : mb > 255 ? 255 : mb;
    }
    g_modBgOn[0] = cfg_int("backgrounds", "bg_well_read", 1, g_iniPath) != 0;            // kModBgs types 32..35
    g_modBgOn[1] = cfg_int("backgrounds", "bg_dasher", 1, g_iniPath) != 0;
    g_modBgOn[2] = cfg_int("backgrounds", "bg_made_for_bloodshed", 1, g_iniPath) != 0;
    g_modBgOn[3] = cfg_int("backgrounds", "bg_more_experienced", 1, g_iniPath) != 0;
    {   // Each lobby menu rolls locally. Clients send the rolled extras to the host in bg_send_swap.
        uint64_t pool = ~0ull;                         // types past the list: always in
        for (int t = 0; t < 36; t++)
            if (RBG_KEYS[t] && GetPrivateProfileIntA("random_backgrounds", RBG_KEYS[t], t ? 1 : 0, g_iniPath) == 0) pool &= ~(1ull << t);   // No Background defaults off
        g_bgRandPool = pool;
    }
    g_forceWispCurse = cfg_int("backgrounds", "force_wisp_curse", 0, g_iniPath) != 0;  // opt-in (host)
    {
        int d = (int)cfg_int("backgrounds", "wisp_damage", 5000, g_iniPath);           // per curse wisp hit
        g_wispDamage = d < 0 ? 0 : d > 99999 ? 99999 : d;
        int pl = (int)cfg_int("loop", "wisp_damage_per_loop", 20, g_iniPath);         // + per loop completed
        g_wispDamagePerLoop = pl < 0 ? 0 : pl > 99999 ? 99999 : pl;
    }
    g_fairyMode = (int)cfg_int("npc", "fairy_mode", 0, g_iniPath);             // 0=Default, 1=None, 2=All levels
    g_fairyStack = cfg_int("npc", "fairy_stack_blessing", 0, g_iniPath) != 0;  // +5 max HP per fairy (host)
    g_fairyHeal = (int)cfg_int("npc", "fairy_heal", 5, g_iniPath);              // max HP each fairy adds (host)
    if (g_fairyHeal < 0)    g_fairyHeal = 0;
    if (g_fairyHeal > 1000) g_fairyHeal = 1000;
    g_fairyHealDelta = g_fairyHeal - 5;
    g_loop = cfg_int("loop", "new_game_plus", 0, g_iniPath) != 0;            // opt-in
    g_startDifficulty = (int)cfg_int("loop", "start_difficulty", 2, g_iniPath);  // run starts at this tier (1..100)
    if (g_startDifficulty < 1)   g_startDifficulty = 1;
    if (g_startDifficulty > 100) g_startDifficulty = 100;
    g_loopTestWarp  = cfg_int("loop", "test_warp", 0, g_iniPath) != 0;       // dev/test only (F11 warp)
    g_loopStartFloor = (int)cfg_int("loop", "loop_start_floor", 0, g_iniPath);  // where the loop restarts
    g_warpFloor      = (int)cfg_int("loop", "warp_floor", 0, g_iniPath);        // F11 destination
    g_loopResetShop    = cfg_int("loop", "loop_reset_shop", 1, g_iniPath) != 0;
    g_gentleShrineBreak = cfg_int("npc", "gentle_shrine_break", 0, g_iniPath) != 0;
    {
        int sp = (int)cfg_int("difficulty", "stages_per_act", 3, g_iniPath);
        g_stagesPerAct = sp < 1 ? 1 : sp > 10 ? 10 : sp;
        g_allElite = cfg_int("difficulty", "all_elite_enemies", 0, g_iniPath) != 0;
        int bp = (int)cfg_int("difficulty", "bosses_per_act", 1, g_iniPath);
        g_bossesPerAct = bp < 1 ? 1 : bp > 10 ? 10 : bp;
        g_newElites = cfg_int("difficulty", "new_elites", 1, g_iniPath) != 0;
        int kp = (int)cfg_int("difficulty", "keys_per_level", 1, g_iniPath);
        g_keysPerLevel = kp < 0 ? 0 : kp > 10 ? 10 : kp;
    }
    g_keepEnchants = cfg_int("mage", "keep_enchants_at_campfire", 1, g_iniPath) != 0;
    g_loopResetShopSize = cfg_int("loop", "loop_reset_shop_size", 1, g_iniPath) != 0;
    g_loopResetShrines = cfg_int("loop", "loop_reset_shrines", 1, g_iniPath) != 0;
    g_loopKeepFairies  = cfg_int("loop", "loop_keep_fairies", 1, g_iniPath) != 0;
    g_loopLoseGold     = cfg_int("loop", "loop_lose_gold", 0, g_iniPath) != 0;
    {   // escalating loops: "harder by" is a float percent; read as a string and parse
        char buf[32];
        cfg_str("loop", "loop_scale_pct", "50", buf, sizeof(buf), g_iniPath);
        g_harderByPct = (float)atof(buf);
        if (g_harderByPct < 0.0f)    g_harderByPct = 0.0f;
        if (g_harderByPct > 1000.0f) g_harderByPct = 1000.0f;
    }
    g_scalingStartsAt = (int)cfg_int("loop", "scaling_starts_at", 3, g_iniPath);  // tier the extra scaling begins
    if (g_scalingStartsAt < 1)   g_scalingStartsAt = 1;
    if (g_scalingStartsAt > 100) g_scalingStartsAt = 100;
    g_spawnIncreasePct = (int)cfg_int("loop", "spawn_increase_pct", 0, g_iniPath);   // +N% enemies/level/loop
    if (g_spawnIncreasePct < 0)     g_spawnIncreasePct = 0;
    if (g_spawnIncreasePct > 10000) g_spawnIncreasePct = 10000;
    g_spawnIncreaseStartsAt = (int)cfg_int("loop", "spawn_increase_starts_at", 3, g_iniPath);
    if (g_spawnIncreaseStartsAt < 1)   g_spawnIncreaseStartsAt = 1;
    if (g_spawnIncreaseStartsAt > 100) g_spawnIncreaseStartsAt = 100;
    g_spawnIncreaseMaxPct = (int)cfg_int("loop", "spawn_increase_max_pct", 0, g_iniPath);  // 0 = no cap
    if (g_spawnIncreaseMaxPct < 0)      g_spawnIncreaseMaxPct = 0;
    if (g_spawnIncreaseMaxPct > 100000) g_spawnIncreaseMaxPct = 100000;
    g_spawnSpreadPct = (int)cfg_int("loop", "spawn_spread_pct", 0, g_iniPath);  // spread-out density
    if (g_spawnSpreadPct < 0)     g_spawnSpreadPct = 0;
    if (g_spawnSpreadPct > 10000) g_spawnSpreadPct = 10000;
    g_spawnSpreadStartsAt = (int)cfg_int("loop", "spawn_spread_starts_at", 3, g_iniPath);
    if (g_spawnSpreadStartsAt < 1)   g_spawnSpreadStartsAt = 1;
    if (g_spawnSpreadStartsAt > 100) g_spawnSpreadStartsAt = 100;
    g_spawnSpreadMaxPct = (int)cfg_int("loop", "spawn_spread_max_pct", 0, g_iniPath);  // 0 = no cap
    if (g_spawnSpreadMaxPct < 0)      g_spawnSpreadMaxPct = 0;
    if (g_spawnSpreadMaxPct > 100000) g_spawnSpreadMaxPct = 100000;
    g_cursedBomb = cfg_int("player", "god_cursed_bomb", 0, g_iniPath) != 0;   // spawn loadout (host)
    g_fixThorHammer = cfg_int("player", "fix_thor_hammer", 1, g_iniPath) != 0;  // live-toggleable
    g_clearBrokenTileArt = cfg_int("cosmetic", "clear_broken_tile_art", 1, g_iniPath) != 0;  // live-toggleable, local only
    g_uniqueBooks = cfg_int("cosmetic", "unique_spell_books", 1, g_iniPath) != 0;  // live-toggleable, local only
    g_randWeaponMatch = cfg_int("player", "random_match_weapon", 0, g_iniPath) != 0;  // live-toggleable
    g_randNoTreeDefault = cfg_int("player", "random_no_tree_default", 1, g_iniPath) != 0;  // 1=default weapon, 0=fists
    g_randArcheryBow = cfg_int("player", "random_archery_bow", 1, g_iniPath) != 0;  // Archery tree -> +bow +30 arrows
    g_randHealth = cfg_int("player", "random_health", 0, g_iniPath) != 0;  // random max HP 60..100 for Random chars
    g_woodsmanOn = cfg_int("player", "woodsman_class", 1, g_iniPath) != 0;  // read as a lobby's class list is built
    g_woodsmanAxeLevel = (int)cfg_int("player", "woodsman_axe_level", 0, g_iniPath);  // testing: Woodsman's Axe tree starts at 0-4
    if (g_woodsmanAxeLevel < 0) g_woodsmanAxeLevel = 0;
    if (g_woodsmanAxeLevel > 4) g_woodsmanAxeLevel = 4;
    g_woodsmanBomberLevel = (int)cfg_int("player", "woodsman_bomber_level", 0, g_iniPath);  // testing: Bomber tree starts at 0-4
    if (g_woodsmanBomberLevel < 0) g_woodsmanBomberLevel = 0;
    if (g_woodsmanBomberLevel > 4) g_woodsmanBomberLevel = 4;
    g_woodsmanBrutalistLevel = (int)cfg_int("player", "woodsman_brutalist_level", 0, g_iniPath);
    if (g_woodsmanBrutalistLevel < 0) g_woodsmanBrutalistLevel = 0;
    if (g_woodsmanBrutalistLevel > 4) g_woodsmanBrutalistLevel = 4;
    g_woodsmanScavengerLevel = (int)cfg_int("player", "woodsman_scavenger_level", 0, g_iniPath);
    if (g_woodsmanScavengerLevel < 0) g_woodsmanScavengerLevel = 0;
    if (g_woodsmanScavengerLevel > 3) g_woodsmanScavengerLevel = 3;
    g_startSkillPoints = (int)cfg_int("player", "start_skill_points", 0, g_iniPath);  // testing: skill points at creation
    if (g_startSkillPoints < 0) g_startSkillPoints = 0;
    if (g_startSkillPoints > 99) g_startSkillPoints = 99;
    g_startRegens     = cfg_int("player", "start_regens", 0, g_iniPath) != 0;
    g_sayRollLobby    = cfg_int("player", "say_random_roll", 0, g_iniPath) != 0;
    g_sayRollStart    = cfg_int("player", "say_random_roll_start", 0, g_iniPath) != 0;
    g_startAllBooks   = cfg_int("player", "start_all_spellbooks", 0, g_iniPath) != 0;
    {
        uint32_t cats = 0;
        for (int i = 0; i < N_WEAPON_KIT; i++)
            if (cfg_int("player", WEAPON_KIT[i].key, 0, g_iniPath) != 0) cats |= 1u << i;
        g_startWeaponCats = cats;
    }
    g_randWoodsmanTrees = cfg_int("player", "random_woodsman_trees", 1, g_iniPath) != 0;  // on by default
    g_randomTreeCount = (int)cfg_int("player", "random_tree_count", 4, g_iniPath);  // # skill trees a Random char rolls (stock 4)
    if (g_randomTreeCount < 0)  g_randomTreeCount = 0;
    if (g_randomTreeCount > 16) g_randomTreeCount = 16;   // candidate pool is 16 distinct affinity types
    g_midgameSpectators = cfg_int("multiplayer", "allow_midgame_spectators", 0, g_iniPath) != 0;  // applied at startup (host)
    g_keepLobbyJoinable = cfg_int("multiplayer", "keep_lobby_joinable", 0, g_iniPath) != 0;       // applied at startup (host)
    g_portalCoop = cfg_int("multiplayer", "portal_coop", 1, g_iniPath) != 0;  // any player can use placed portals (both need the mod); live-toggleable
    g_portalTwoWay = cfg_int("multiplayer", "portal_two_way", 1, g_iniPath) != 0;  // interact on either portal end to teleport to the other; live-toggleable
    g_wandSkillTree    = cfg_int("mage", "wand_skill_tree",    0, g_iniPath) != 0;  // live: sync_mage_patches re-applies it to the next mage built
    g_randomWandWeapon = cfg_int("mage", "random_wand_weapon", 0, g_iniPath) != 0;  // live: sync_mage_patches re-applies it to the next mage built
    g_wandZeroCharges  = cfg_int("mage", "wand_zero_charges",  0, g_iniPath) != 0;  // live: sync_mage_patches re-applies it to the next mage built
    g_ruleNoArmor         = cfg_int("challenges", "no_equip_equipment", 0, g_iniPath) != 0;
    g_ruleNoWeapons       = cfg_int("challenges", "no_equip_items", 0, g_iniPath) != 0;
    g_ruleStartUnequipped = cfg_int("challenges", "weapons_start_unequipped", 0, g_iniPath) != 0;
    g_ruleNoStartItems    = cfg_int("challenges", "no_starting_items", 0, g_iniPath) != 0;
    g_ruleNoPotions       = cfg_int("challenges", "no_potions", 0, g_iniPath) != 0;
    g_ruleNoBooks         = cfg_int("challenges", "no_spellbooks", 0, g_iniPath) != 0;
    g_ruleNoStartSpells   = cfg_int("challenges", "no_starting_spells", 0, g_iniPath) != 0;
    g_ruleNoScrolls       = cfg_int("challenges", "no_scrolls", 0, g_iniPath) != 0;
    g_ruleNoSkillTrees    = cfg_int("challenges", "no_skill_trees", 0, g_iniPath) != 0;
    g_ruleNoBackgrounds   = cfg_int("challenges", "no_backgrounds", 0, g_iniPath) != 0;
    g_ruleNoBombs         = cfg_int("challenges", "no_bombs", 0, g_iniPath) != 0;
    g_ruleNoBows          = cfg_int("challenges", "no_bows", 0, g_iniPath) != 0;
    g_ruleNoKeys          = cfg_int("challenges", "no_keys", 0, g_iniPath) != 0;
    g_ruleNoFood          = cfg_int("challenges", "no_food", 0, g_iniPath) != 0;
    g_ruleNoCarrying      = cfg_int("challenges", "no_carrying", 0, g_iniPath) != 0;
    g_ruleNoFairies       = cfg_int("challenges", "no_fairy_pickup", 0, g_iniPath) != 0;
    g_ruleBombsOnly       = cfg_int("challenges", "bombs_only_damage", 0, g_iniPath) != 0;
    g_hostSync = GetPrivateProfileIntA("multiplayer", "host_settings_sync", 1, g_iniPath) != 0;  // never synced (local choice)
    if (wasWoods != g_woodsmanOn) g_menusStale = true;
    for (int i = 0; i < 4; i++) if (wasBg[i] != g_modBgOn[i]) g_menusStale = true;
    chal_needs_eval();
    rebuild_pool();
    ini_mtime(&g_iniMtime);
}
// Re-read the config (ini + any host overrides) and re-apply everything that can change live.
// Caller holds g_cfgLock exclusively.
static void host_publish_locked(const char* why);   // defined with the sync events below
static void client_clear_overrides(const char* why);   // defined with the sync events below
static void apply_config_now(const char* why) {
    load_config();
    apply_widening_if_needed();
    sync_mage_patches();                 // re-apply/revert the mage Rod<->Wand options
    apply_random_tree_count();           // re-apply the Random-character skill-tree count
    logmsg("[vultra] config applied (%s); pool size %d, host overrides %s%s",
           why, g_poolN, g_cfgOvrActive ? "ON" : "off", g_cfgVanilla ? ", unmodded host: cosmetics only" : "");
    host_publish_locked(why);            // MP host: push the change to the lobby right away
}
// The Challenges page's buttons. "Use Required Settings" puts the player's vultramod.ini aside as
// vultra_your_settings.ini (kept as it is if there is one already) and changes the settings that don't fit. Going
// from one set to another, what the first one changed and this one allows goes back to the player's own.
// "Return Your Settings" moves it back, and the X beside it deletes it. The manager's banner has both. The new ini is made beside the old one
// and swapped in whole, so nothing ever reads a half written one.
static void chal_settings_reload(const char* why) {
    AcquireSRWLockExclusive(&g_cfgLock);
    apply_config_now(why);
    ReleaseSRWLockExclusive(&g_cfgLock);
}
static void chal_settings_apply(int set) {
    char own[MAX_PATH], next[MAX_PATH]; chal_saved_path(own); host_dir_file("vultramod_new.ini", next);
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, g_iniPath);
    if (!CopyFileA(g_iniPath, next, FALSE)) { logmsg("[chal] couldn't copy vultramod.ini (%lu)", GetLastError()); return; }
    bool ok = true;
    auto need = [&](const char* sec, const char* key, int lo, int hi, const char* set) {
        const int v = (int)GetPrivateProfileIntA(sec, key, -1, next);   // a missing key is written too
        if (v < lo || v > hi) ok = WritePrivateProfileStringA(sec, key, set, next) && ok;
    };
    const bool had = GetFileAttributesA(own) != INVALID_FILE_ATTRIBUTES;
    for (const ChalNeed& c : CHAL_NEEDS) {
        const ChalNeed n = chal_need(c, set);
        const int v = (int)GetPrivateProfileIntA(c.sec, c.key, -1, next), mine = had ? (int)GetPrivateProfileIntA(c.sec, c.key, -1, own) : -1;
        const bool otherRule = n.lo == CS_FREE && !strcmp(c.sec, "challenges");   // a rule only another challenge needs
        if (had && mine >= 0 && mine != v && chal_fits(n, mine) && (v == atoi(c.set) || !chal_fits(n, v) || otherRule)) {
            char val[16]; snprintf(val, sizeof(val), "%d", mine);
            ok = WritePrivateProfileStringA(c.sec, c.key, val, next) && ok;
        } else if (!chal_fits(n, v)) ok = WritePrivateProfileStringA(c.sec, c.key, n.set, next) && ok;
    }
    need("loop", "test_warp", 0, 0, "0");
    for (int t = 0; t < 36; t++) if (rbg_required(t)) need("random_backgrounds", RBG_KEYS[t], 1, 1, "1");
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, next);   // flush
    if (!ok || (!had && !CopyFileA(g_iniPath, own, TRUE))) {
        logmsg("[chal] couldn't write the challenge settings (%lu)", GetLastError());
        DeleteFileA(next);
        return;
    }
    if (!MoveFileExA(next, g_iniPath, MOVEFILE_REPLACE_EXISTING)) {
        logmsg("[chal] couldn't replace vultramod.ini (%lu)", GetLastError());
        DeleteFileA(next);
        if (!had) DeleteFileA(own);
        return;
    }
    chal_settings_reload("challenge settings");
}
static void chal_settings_return() {
    char own[MAX_PATH]; chal_saved_path(own);
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, g_iniPath);
    if (!MoveFileExA(own, g_iniPath, MOVEFILE_REPLACE_EXISTING)) logmsg("[chal] couldn't put your settings back (%lu)", GetLastError());
    chal_settings_reload("your settings returned");
}
static void chal_settings_keep() {   // the X: the settings in use are the player's own now
    char own[MAX_PATH]; chal_saved_path(own);
    if (!DeleteFileA(own) && GetLastError() != ERROR_FILE_NOT_FOUND) { logmsg("[chal] couldn't delete your settings (%lu)", GetLastError()); return; }
    g_chalSaved = false;
    logmsg("[chal] your settings deleted, the ones in use are kept");
}
// Event-driven ini reload: a background thread waits on a folder change notification and flags the
// ini as possibly changed; the game thread then compares the file's timestamp. Other files in the
// folder (like vultra.log) also wake it, but they don't change the ini's timestamp. If the watch
// can't be set up, reload_if_ini_changed falls back to checking the timestamp every frame.
static volatile LONG g_iniDirty = 1;     // set by ini_watch_thread on a folder change
static volatile bool g_iniWatchOk = false;
static DWORD WINAPI ini_watch_thread(LPVOID) {
    char dir[MAX_PATH]; strcpy_s(dir, g_iniPath);
    char* slash = strrchr(dir, '\\'); if (slash) *slash = 0;
    HANDLE h = FindFirstChangeNotificationA(dir, FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (h == INVALID_HANDLE_VALUE) { logmsg("[vultra] ini watch failed; checking every frame"); return 0; }
    g_iniWatchOk = true;
    for (;;) {
        if (WaitForSingleObject(h, INFINITE) != WAIT_OBJECT_0) break;
        InterlockedExchange(&g_iniDirty, 1);
        if (!FindNextChangeNotification(h)) break;
    }
    g_iniWatchOk = false;
    FindCloseChangeNotification(h);
    return 0;
}
// Live reload: if vultramod.ini changed on disk (e.g. the manager's "Save changes"),
// re-read it so a running game picks up the new pool on the next spellbook it rolls.
static void reload_if_ini_changed() {
    if (g_iniWatchOk && InterlockedExchange(&g_iniDirty, 0) == 0) return;   // no change notification
    if (g_chalSaved) {   // the manager's X deletes the player's settings and leaves the ini as it is
        char own[MAX_PATH]; chal_saved_path(own);
        if (GetFileAttributesA(own) == INVALID_FILE_ATTRIBUTES) g_chalSaved = false;
    }
    FILETIME t;
    if (!ini_mtime(&t)) return;
    if (t.dwLowDateTime == g_iniMtime.dwLowDateTime && t.dwHighDateTime == g_iniMtime.dwHighDateTime) return;
    AcquireSRWLockExclusive(&g_cfgLock);
    apply_config_now("ini changed");
    ReleaseSRWLockExclusive(&g_cfgLock);
    if (!g_hostSync && g_cfgOvrActive) client_clear_overrides("sync turned off");   // client opted out
}

// ---- Challenges: a run that used debug cheats -----------------------------
// A run that used one of the debug cheats that help (the F11 warp being on, or the start kit: start skill
// points, regens, spellbooks, weapons) records no challenges: the completion toast still shows, red, saying
// so. The "say the Random roll" options aren't debug cheats here (the lobby one is in CHAL_NEEDS).
// The flag is cleared in the lobby and set again as the run starts, so nothing done in the main menu or the
// lobby counts except the start kit the characters carry into the run (see chal_run_tick). A multiplayer
// host also puts lobby-data vultra_cheat (the mask) for its run, and a modded client's challenges go
// unrecorded while the host's says one was used (a Steam lobby only). The flag is a mask of which cheats
// (CHEAT_*), so the toast can name them.
static const unsigned CHEAT_WARP = 1, CHEAT_SKILL = 2, CHEAT_REGENS = 4, CHEAT_BOOKS = 8, CHEAT_WEAPONS = 16, CHEAT_BOMBS = 32;
static const unsigned CHEAT_DEBUG = 63;          // all of those
static const unsigned CHEAT_SETTINGS = 64;       // not a cheat: the run had settings the vanilla challenges don't allow (g_chalUnmet)
static const unsigned CHEAT_SETS = ((1u << CS_COUNT) - 1) * CHEAT_SETTINGS;   // CHEAT_SETTINGS << set: the same for each ChalSet
static const unsigned CHEAT_ALL = CHEAT_DEBUG | CHEAT_SETS;
static volatile unsigned g_chalCheats = 0;       // the cheats this game's run used
static volatile unsigned g_chalHostCheats = 0;   // a client: the ones the host's lobby says its run used
static volatile bool g_chalCheatDirty = false;   // a host: vultra_cheat to publish
static int g_chalRun = 1;                        // counts runs (the unrecorded toast shows once a run)
static unsigned g_chalKitCheats = 0;             // the start kit given in the lobby: the next run's cheats
static void chal_cheat(unsigned bits, const char* what) {
    if ((g_chalCheats | bits) == g_chalCheats) return;
    g_chalCheats |= bits;
    g_chalCheatDirty = true;
    logmsg("[chal] %s: this run's challenges won't be recorded (0x%x)", what, bits);
}
static unsigned chal_run_cheats() { return (g_chalCheats | g_chalHostCheats) & CHEAT_ALL; }
static unsigned chal_debug_bits(int set) { return set == CS_BOMBS_ONLY ? CHEAT_DEBUG & ~CHEAT_BOMBS : CHEAT_DEBUG; }   // that set needs the unlimited bombs
static unsigned chal_run_cheats(int set) {   // the ones that count for a challenge of that set, the settings as plain CHEAT_SETTINGS
    const unsigned c = chal_run_cheats();
    return (c & chal_debug_bits(set)) | (c & CHEAT_SETTINGS << set ? CHEAT_SETTINGS : 0);
}

// ---- Host settings sync: Steam lobby glue --------------------------------
// Vagante runs multiplayer through a Steam lobby. The host stores two lobby-data keys:
//   vultra_ver = VULTRA_VERSION      vultra_cfg = "key=value;key=value;..." (its effective settings)
// and re-publishes whenever they change (e.g. the manager saves mid-lobby or mid-run). Each modded
// client stores member-data vultra_ver, so the host can tell who has the mod and which version.
// A modded client whose version matches applies vultra_cfg as overrides (see cfg_int), live, the
// moment it changes. On a version mismatch or leaving the lobby, it drops the overrides and goes back to its own
// ini. With an unmodded host everything but the cosmetics turns off (client_vanilla_host). Unmodded players never read these keys, so they're unaffected.
//   We call steam_api.dll's flat C API directly (the game's own copy). Lobby IDs come from the game:
// Server+0xd10 (host; see Server::updateLobbyInformation) and Client+0x1f1a (client; unaligned, see
// Client::onSteamLobbyJoined).
static const size_t OFF_SERVER_LOBBY = 0xd10;    // Server: CSteamID of the hosted lobby (uint64)
static const size_t OFF_CLIENT_LOBBY = 0x1f1a;   // Client: CSteamID of the joined lobby (uint64, unaligned)
typedef void*       (__cdecl *SteamMM_t)();
typedef bool        (__cdecl *SetLobbyData_t)(void*, uint64_t, const char*, const char*);
typedef const char* (__cdecl *GetLobbyData_t)(void*, uint64_t, const char*);
typedef void        (__cdecl *SetLobbyMemberData_t)(void*, uint64_t, const char*, const char*);
typedef const char* (__cdecl *GetLobbyMemberData_t)(void*, uint64_t, uint64_t, const char*);
typedef int         (__cdecl *GetNumLobbyMembers_t)(void*, uint64_t);
typedef uint64_t    (__cdecl *GetLobbyMemberByIndex_t)(void*, uint64_t, int);
typedef uint64_t    (__cdecl *GetLobbyOwner_t)(void*, uint64_t);
static struct {
    bool tried = false, ok = false;
    SteamMM_t mm; SetLobbyData_t setData; GetLobbyData_t getData;
    SetLobbyMemberData_t setMember; GetLobbyMemberData_t getMember;
    GetNumLobbyMembers_t numMembers; GetLobbyMemberByIndex_t memberAt; GetLobbyOwner_t owner;
} g_sl;
static bool steam_lobby_api() {
    if (g_sl.tried) return g_sl.ok;
    g_sl.tried = true;
    HMODULE h = GetModuleHandleA("steam_api.dll");
    if (!h) { logmsg("[sync] steam_api.dll not loaded; host settings sync disabled"); return false; }
    g_sl.mm         = (SteamMM_t)              GetProcAddress(h, "SteamAPI_SteamMatchmaking_v009");
    g_sl.setData    = (SetLobbyData_t)         GetProcAddress(h, "SteamAPI_ISteamMatchmaking_SetLobbyData");
    g_sl.getData    = (GetLobbyData_t)         GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetLobbyData");
    g_sl.setMember  = (SetLobbyMemberData_t)   GetProcAddress(h, "SteamAPI_ISteamMatchmaking_SetLobbyMemberData");
    g_sl.getMember  = (GetLobbyMemberData_t)   GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetLobbyMemberData");
    g_sl.numMembers = (GetNumLobbyMembers_t)   GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers");
    g_sl.memberAt   = (GetLobbyMemberByIndex_t)GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex");
    g_sl.owner      = (GetLobbyOwner_t)        GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetLobbyOwner");
    g_sl.ok = g_sl.mm && g_sl.setData && g_sl.getData && g_sl.setMember && g_sl.getMember &&
              g_sl.numMembers && g_sl.memberAt && g_sl.owner;
    logmsg("[sync] steam lobby api %s (version %s)", g_sl.ok ? "ready" : "MISSING EXPORTS", VULTRA_VERSION);
    return g_sl.ok;
}
// A lobby we're actually in (Steam reports 0 members for lobbies we aren't a member of).
static void* lobby_mm(uint64_t lobby) {
    if (!lobby || !steam_lobby_api()) return nullptr;
    void* m = g_sl.mm();
    return (m && g_sl.numMembers(m, lobby) > 0) ? m : nullptr;
}

// ---- Host settings sync: events ------------------------------------------
// Everything here is driven by events, not timers:
//   host   - publishes when its lobby is ready (Server::onSteamLobbyCreated / updateLobbyInformation)
//            and whenever its settings are re-applied (apply_config_now, i.e. the ini changed).
//   client - reads the host's settings once on join (Client::onSteamLobbyJoined), then again only
//            when Steam reports the lobby data changed (LobbyDataUpdate_t callback). It drops the
//            overrides on Client::disconnect.
// Mid-game changes need nothing extra: every feature already reads its setting live, so a new value
// takes effect the next time that code runs (next spellbook, next boss win, next floor, ...).
static volatile uint64_t g_hostLobby = 0;          // lobby we host (from the Server)
static volatile uint64_t g_hostPublishedLobby = 0; // lobby we last published to
static volatile uint64_t g_clientLobby = 0;        // lobby we joined as a client
static volatile bool     g_bgHostOk = false;       // a client: the host's lobby says it runs this build

// Host: write version + settings to the lobby if they changed. Caller holds g_cfgLock (any mode).
static void host_publish_locked(const char* why) {
    uint64_t lobby = g_hostLobby;
    void* m = lobby_mm(lobby);
    if (!m) return;
    static char lastCfg[4096] = {0};
    char cfg[4096] = {0};
    if (g_hostSync) {
        size_t len = 0;
        for (int i = 0; i < g_cfgSnapN; i++) {
            int w = sprintf_s(cfg + len, sizeof(cfg) - len, "%s%s=%s", len ? ";" : "", g_cfgSnap[i].key, g_cfgSnap[i].val);
            if (w < 0) break;
            len += (size_t)w;
        }
    }
    if (lobby == g_hostPublishedLobby && strcmp(cfg, lastCfg) == 0) return;   // nothing new
    if (!g_sl.setData(m, lobby, "vultra_ver", VULTRA_VERSION)) return;     // not the owner (yet)
    g_sl.setData(m, lobby, "vultra_bgp", "1");   // reads extra backgrounds in the lobby input (older builds don't)
    g_sl.setData(m, lobby, "vultra_cfg", cfg);                              // "" = host turned sync off
    strcpy_s(lastCfg, cfg);
    g_hostPublishedLobby = lobby;
    logmsg("[sync] host published %s settings (%u bytes) to lobby %llx (%s)",
           cfg[0] ? "its" : "NO", (unsigned)strlen(cfg), lobby, why);
}
static void client_clear_overrides(const char* why);
// Host: the Server's lobby exists or changed. Called after the game updates its lobby info.
static void host_on_lobby(void* server) {
    if (!server) return;
    uint64_t lobby = *reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(server) + OFF_SERVER_LOBBY);
    if (!lobby || (lobby == g_hostLobby && lobby == g_hostPublishedLobby)) return;   // already done
    g_hostLobby = lobby;
    if (g_clientLobby == lobby) g_clientLobby = 0;   // our own client joined first: it isn't a client of ours
    client_clear_overrides("hosting");       // a host plays with its own settings
    AcquireSRWLockShared(&g_cfgLock);
    host_publish_locked("lobby ready");
    ReleaseSRWLockShared(&g_cfgLock);
}
// Host: a member's data changed (a client announced its version). Log who has the mod.
static void host_on_member(uint64_t lobby, uint64_t member) {
    void* m = lobby_mm(lobby);
    if (!m || member == g_sl.owner(m, lobby)) return;
    const char* v = g_sl.getMember(m, lobby, member, "vultra_ver");
    if (!v || !*v)                         logmsg("[sync] member %llx does NOT have VUltra", member);
    else if (vultra_compat(v))             logmsg("[sync] member %llx has VUltra %.20s, host has %s (in sync)", member, v, VULTRA_VERSION);
    else logmsg("[sync] member %llx has VUltra %.20s, host has %s (NOT synced)", member, v, VULTRA_VERSION);
}

// Client: vultra_synced.ini, next to vultramod.ini, is the client's own ini with every synced key set to the
// value in use. It exists only while the host's settings are applied, or the normal game's in an unmodded host's
// lobby ([host] host_without_mod = 1): the manager shows those values and a banner saying which while it is
// there, and the client's own again once it is gone.
static void synced_file_path(char* out) { host_dir_file("vultra_synced.ini", out); }
static void synced_file_write() {   // caller holds g_cfgLock, right after apply_config_now with the overrides
    char path[MAX_PATH]; synced_file_path(path);
    if (!CopyFileA(g_iniPath, path, FALSE)) { logmsg("[sync] couldn't write vultra_synced.ini (%lu)", GetLastError()); return; }
    for (int i = 0; i < g_cfgSnapN; i++)
        if (g_cfgSnapSec[i]) WritePrivateProfileStringA(g_cfgSnapSec[i], g_cfgSnap[i].key, g_cfgSnap[i].val, path);
    if (g_cfgVanilla) {   // the manager shows its "host does not have mod" banner instead
        WritePrivateProfileStringA("loop", "test_warp", "0", path);   // not in the snapshot (never synced)
        WritePrivateProfileStringA("host", "host_without_mod", "1", path);
    }
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, path);   // flush
}
static void synced_file_delete() {
    char path[MAX_PATH]; synced_file_path(path);
    DeleteFileA(path);
}
// Client: drop the host's overrides (or an unmodded host's normal game values) and go back to the local ini.
static void client_clear_overrides(const char* why) {
    if (!g_cfgOvrActive && !g_cfgVanilla) return;
    AcquireSRWLockExclusive(&g_cfgLock);
    g_cfgVanilla = false;
    g_cfgOvrActive = false;
    g_cfgOvrN = 0;
    apply_config_now(why);
    ReleaseSRWLockExclusive(&g_cfgLock);
    synced_file_delete();
}
// Client: the host has no VUltra. Everything but the cosmetics plays as the normal game until we leave.
static void client_vanilla_host(const char* why) {
    if (g_cfgVanilla) return;
    if (GetTickCount() - g_lastServerStep < 500) return;   // our own lobby, before the host side has published to it
    AcquireSRWLockExclusive(&g_cfgLock);
    g_cfgOvrActive = false;
    g_cfgOvrN = 0;
    g_cfgVanilla = true;
    apply_config_now("host has no VUltra");
    synced_file_write();
    ReleaseSRWLockExclusive(&g_cfgLock);
    logmsg("[sync] host has no VUltra (%s): everything but the cosmetics is off", why);
}
// Parse "k=v;k=v" strictly: a key must be one this build reads (it's in our own snapshot) and a
// value must be a plain number. Anything else is skipped. load_config clamps the ranges afterwards.
static int parse_host_cfg(const char* s, CfgKV* out, int max) {
    int n = 0;
    while (*s && n < max) {
        const char* end = strchr(s, ';');
        size_t len = end ? (size_t)(end - s) : strlen(s);
        const char* eq = (const char*)memchr(s, '=', len);
        if (eq) {
            size_t kl = (size_t)(eq - s), vl = len - kl - 1;
            bool ok = kl > 0 && kl < sizeof(out[0].key) && vl > 0 && vl < sizeof(out[0].val);
            for (size_t i = 0; ok && i < kl; i++) ok = isalnum((unsigned char)s[i]) || s[i] == '_';
            for (size_t i = 0; ok && i < vl; i++) ok = isdigit((unsigned char)eq[1 + i]) || strchr("-+.", eq[1 + i]);
            if (ok) {
                memcpy(out[n].key, s, kl); out[n].key[kl] = 0;
                memcpy(out[n].val, eq + 1, vl); out[n].val[vl] = 0;
                bool known = false;
                for (int i = 0; i < g_cfgSnapN && !known; i++) known = _stricmp(g_cfgSnap[i].key, out[n].key) == 0;
                if (known && cfg_is_synced(out[n].key)) n++;
            }
        }
        if (!end) break;
        s = end + 1;
    }
    return n;
}
static void bgx_client_read(void* m, uint64_t lobby);   // (Backgrounds: several per player, below)
static void bg_clear_slots();
// Client: read the host's lobby data and apply it if it changed.
static void client_apply_from_lobby(const char* why) {
    uint64_t lobby = g_clientLobby;
    void* m = lobby_mm(lobby);
    if (!m) return;
    bgx_client_read(m, lobby);   // each player's extra backgrounds (game state, so whatever the sync setting)
    {   // the host's run used debug cheats (game state too, so whatever the sync setting)
        const char* ch = g_sl.getData(m, lobby, "vultra_cheat");
        const unsigned hc = ch ? (unsigned)strtoul(ch, nullptr, 10) & CHEAT_ALL : 0;
        if (hc != g_chalHostCheats) { g_chalHostCheats = hc; logmsg("[chal] the host's run used debug cheats 0x%x", hc); }
    }
    const char* ver = g_sl.getData(m, lobby, "vultra_ver");
    if (!ver || !*ver) { client_vanilla_host(why); return; }   // whatever the sync setting
    if (!g_hostSync) { client_clear_overrides("sync turned off"); return; }
    const char* cfg = g_sl.getData(m, lobby, "vultra_cfg");
    char note[64] = {0};
    if (!vultra_compat(ver))                 sprintf_s(note, "host has VUltra %.20s, we have %s", ver, VULTRA_VERSION);
    else if (!cfg || !*cfg)                  strcpy_s(note, "host turned sync off");
    if (note[0]) {
        logmsg("[sync] not syncing (%s): %s", why, note);
        client_clear_overrides(note);
        return;
    }
    static char lastCfg[4096] = {0};
    if (g_cfgOvrActive && strcmp(cfg, lastCfg) == 0) return;   // nothing new for us
    static CfgKV parsed[CFG_MAX];
    AcquireSRWLockExclusive(&g_cfgLock);
    int n = parse_host_cfg(cfg, parsed, CFG_MAX);
    memcpy(g_cfgOvr, parsed, sizeof(CfgKV) * n);
    g_cfgOvrN = n;
    g_cfgVanilla = false;
    g_cfgOvrActive = true;
    apply_config_now("host settings");
    synced_file_write();
    ReleaseSRWLockExclusive(&g_cfgLock);
    strncpy_s(lastCfg, cfg, _TRUNCATE);
    logmsg("[sync] applied %d host settings (VUltra %.20s) from lobby %llx (%s)", n, ver, lobby, why);
}
// Client: we entered a lobby. Announce our version, then do the one-time initial read.
static void client_on_joined(uint64_t lobby) {
    if (!lobby) return;
    if (lobby == g_hostLobby) return;          // our own hosted lobby: nothing to take
    g_hostLobby = 0;                           // no longer hosting anything
    g_bgHostOk = false;                        // until this host's lobby says it runs this build
    bg_clear_slots();                          // the last game's extra backgrounds
    g_clientLobby = lobby;
    void* m = lobby_mm(lobby);
    if (!m) { logmsg("[sync] joined lobby %llx but the Steam lobby api is unavailable", lobby); return; }
    g_sl.setMember(m, lobby, "vultra_ver", VULTRA_VERSION);
    logmsg("[sync] joined lobby %llx; announced VUltra %s", lobby, VULTRA_VERSION);
    client_apply_from_lobby("joined");
}
static void client_on_left() {
    if (!g_clientLobby && !g_cfgOvrActive) return;
    logmsg("[sync] left lobby %llx", (uint64_t)g_clientLobby);
    g_clientLobby = 0;
    g_bgHostOk = false;
    g_chalHostCheats = 0;
    bg_clear_slots();
    client_clear_overrides("left lobby");
}

// Steam LobbyDataUpdate_t (callback 505): fires when lobby data (member == lobby) or a member's
// data (member == that player) changes. We register our own listener with SteamAPI_RegisterCallback.
// The class mirrors the Steamworks SDK's CCallbackBase exactly (same virtuals, same order), so MSVC
// lays out the same vtable steam_api expects.
#pragma pack(push, 8)
struct LobbyDataUpdate_t { uint64_t lobby; uint64_t member; uint8_t success; };
#pragma pack(pop)
class SteamCallbackBase {
public:
    virtual void Run(void* pvParam) = 0;
    virtual void Run(void* pvParam, bool bIOFailure, uint64_t hSteamAPICall) = 0;
    virtual int GetCallbackSizeBytes() = 0;
    uint8_t m_nCallbackFlags = 0;
    int m_iCallback = 0;
};
class LobbyDataListener : public SteamCallbackBase {
public:
    void Run(void* p) override {
        const LobbyDataUpdate_t* u = static_cast<const LobbyDataUpdate_t*>(p);
        if (!u || !u->success) return;
        if (u->lobby == g_clientLobby && u->lobby != g_hostLobby && u->member == u->lobby)
            client_apply_from_lobby("host changed settings");
        else if (u->lobby == g_hostLobby && u->member != u->lobby) host_on_member(u->lobby, u->member);
    }
    void Run(void* p, bool, uint64_t) override { Run(p); }
    int GetCallbackSizeBytes() override { return (int)sizeof(LobbyDataUpdate_t); }
};
static LobbyDataListener g_lobbyDataListener;
static const int CB_LOBBY_DATA_UPDATE = 505;   // k_iSteamMatchmakingCallbacks (500) + 5
static bool register_lobby_listener() {
    HMODULE h = GetModuleHandleA("steam_api.dll");
    typedef void (__cdecl *RegisterCallback_t)(void*, int);
    RegisterCallback_t reg = h ? (RegisterCallback_t)GetProcAddress(h, "SteamAPI_RegisterCallback") : nullptr;
    if (!reg) return false;
    g_lobbyDataListener.m_iCallback = CB_LOBBY_DATA_UPDATE;
    reg(&g_lobbyDataListener, CB_LOBBY_DATA_UPDATE);
    return true;
}

// Game hooks feeding the events above.
static const uintptr_t RVA_CLIENT_LOBBY_JOINED   = 0x0014cc50;  // Client::onSteamLobbyJoined(LobbyEnter_t*, bool)
static const uintptr_t RVA_CLIENT_DISCONNECT     = 0x0015de80;  // Client::disconnect()
static const uintptr_t RVA_SERVER_LOBBY_CREATED  = 0x0036ae20;  // Server::onSteamLobbyCreated(LobbyCreated_t*, bool)
static const uintptr_t RVA_SERVER_UPDATE_LOBBY   = 0x0036aaa0;  // Server::updateLobbyInformation()
typedef void (__fastcall *thisArg2_t)(void* self, void* edx, void* p, int io);
typedef void (__fastcall *thisArg0_t)(void* self, void* edx);
static thisArg2_t g_lobbyJoinedTramp = nullptr, g_lobbyCreatedTramp = nullptr;
static thisArg0_t g_clientDisconnectTramp = nullptr, g_updateLobbyTramp = nullptr;
static void __fastcall det_lobbyJoined(void* self, void* edx, void* p, int io) {
    g_lobbyJoinedTramp(self, edx, p, io);
    // LobbyEnter_t: m_ulSteamIDLobby @+0, m_EChatRoomEnterResponse @+0x10 (1 = success)
    if (p && *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(p) + 0x10) == 1)
        client_on_joined(*reinterpret_cast<uint64_t*>(p));
}
static void __fastcall det_clientDisconnect(void* self, void* edx) {
    g_chalKitCheats = 0;   // Discard kits from the lobby we just left.
    client_on_left();
    g_clientDisconnectTramp(self, edx);
}
static void __fastcall det_lobbyCreated(void* self, void* edx, void* p, int io) {
    g_lobbyCreatedTramp(self, edx, p, io);
    host_on_lobby(self);
}
static void __fastcall det_updateLobby(void* self, void* edx) {
    g_updateLobbyTramp(self, edx);
    host_on_lobby(self);
}

// ---- Chat command: /lobby ------------------------------------------------
// Server::processChatCommand(std::string msg, int slot, std::string& reply) runs every chat line that
// starts with '/' (msg keeps the '/'): /help, /kick, /publiclobby, /privatelobby. Returning true sends
// the reply to everyone, false only to the sender. ClientData+0 is the "is host" byte (the /kick check).
// We add /lobby: the host sends the whole party back to the lobby. It sets GameEngine::doNewGame, the
// flag GameEngine::loadNextLevel itself uses. The top of Server::step then calls Server::newGame, the
// same reset the game-over screen runs (fresh run on floor 0, level data resent to every client), so
// only the host needs the mod. The original runs first (it frees msg, a by-value string, and answers
// "invalid command!"), then we replace its reply with ours via the game's own std::string::assign.
struct MsvcString { union { char buf[16]; char* ptr; }; uint32_t size; uint32_t cap; };   // MSVC x86 std::string
static const uintptr_t RVA_SERVER_CHAT_COMMAND = 0x003709d0;   // Server::processChatCommand (ret 0x20)
static const size_t    OFF_SERVER_CLIENTDATA   = 0x1610;       // Server::clientData vector<ClientData*>
static const size_t    OFF_GE_DONEWGAME        = 0x3cf;        // GameEngine::doNewGame (byte)
typedef bool (__fastcall *chatCmd_t)(void* self, void* edx, MsvcString msg, int slot, MsvcString* reply);
static chatCmd_t g_chatCmdTramp = nullptr;
static const char* msvc_str(const MsvcString* s) { return s->cap >= 16 ? s->ptr : s->buf; }
static void chat_reply(MsvcString* reply, const char* text) {
    typedef void* (__fastcall *assign_t)(void* s, void* edx, const char* p, size_t n);
    reinterpret_cast<assign_t>(g_base + 0x0000b2b0)(reply, nullptr, text, strlen(text));   // std::string::assign
}
static bool chat_cmd_lobby(void* server, int slot, MsvcString* reply) {
    uint8_t* s = static_cast<uint8_t*>(server);
    void** cdBegin = *reinterpret_cast<void***>(s + OFF_SERVER_CLIENTDATA);
    void** cdEnd   = *reinterpret_cast<void***>(s + OFF_SERVER_CLIENTDATA + 4);
    uint8_t* me = (cdBegin && slot >= 0 && slot < cdEnd - cdBegin) ? static_cast<uint8_t*>(cdBegin[slot]) : nullptr;
    if (!me || !me[0]) { chat_reply(reply, "Only the host can return to the lobby."); return false; }
    uint8_t* ge = s + OFF_SERVER_GE;
    if (*reinterpret_cast<int*>(ge + OFF_FLOORINDEX) == 0) { chat_reply(reply, "You are already in the lobby."); return false; }
    ge[OFF_GE_DONEWGAME] = 1;   // Server::step -> Server::newGame next frame
    logmsg("[chat] /lobby from slot %d on floor %d -> back to the lobby", slot, *reinterpret_cast<int*>(ge + OFF_FLOORINDEX));
    chat_reply(reply, "The host is returning everyone to the lobby.");
    return true;
}
static bool __fastcall det_chatCmd(void* self, void* edx, MsvcString msg, int slot, MsvcString* reply) {
    // First word of the message, before the original frees it.
    char word[16] = {};
    const char* p = msvc_str(&msg);
    uint32_t n = 0;
    while (n < msg.size && p[n] != ' ' && n < sizeof(word) - 1) { word[n] = p[n]; n++; }
    const bool isLobby = (n == msg.size || p[n] == ' ') && _stricmp(word, "/lobby") == 0;
    bool r = g_chatCmdTramp(self, edx, msg, slot, reply);
    if (!reply) return r;
    if (isLobby) return chat_cmd_lobby(self, slot, reply);
    // /help: add ours to the end of "List of commands: \nhelp, kick, ..."
    static const char kHelp[] = "List of commands: ";
    if (reply->size >= sizeof(kHelp) - 1 && reply->size < 1000 && memcmp(msvc_str(reply), kHelp, sizeof(kHelp) - 1) == 0) {
        char buf[1024];
        memcpy(buf, msvc_str(reply), reply->size);
        strcpy(buf + reply->size, ", lobby");
        chat_reply(reply, buf);
    }
    return r;
}

static void save_config() {
    for (int i = 0; i < N_SPELLS; i++)
        WritePrivateProfileStringA("spellbook_pool", g_spells[i].key, g_enabled[i] ? "1" : "0", g_iniPath);
}
static void apply_changes() { rebuild_pool(); apply_widening_if_needed(); save_config(); }

// Overlay/runtime API (same process):
extern "C" __declspec(dllexport) int  VUltra_Count()        { return N_SPELLS; }
extern "C" __declspec(dllexport) const char* VUltra_Name(int i)  { return (i>=0&&i<N_SPELLS)?g_spells[i].name:""; }
extern "C" __declspec(dllexport) const char* VUltra_Key(int i)   { return (i>=0&&i<N_SPELLS)?g_spells[i].key:""; }
extern "C" __declspec(dllexport) int  VUltra_Get(int i)     { return (i>=0&&i<N_SPELLS)?(g_enabled[i]?1:0):0; }
extern "C" __declspec(dllexport) void VUltra_Set(int i,int v){ if(i>=0&&i<N_SPELLS) g_enabled[i]=(v!=0); }
extern "C" __declspec(dllexport) void VUltra_Apply() { apply_changes(); logmsg("[vultra] applied: pool size %d", g_poolN); }

// ---- in-game ImGui overlay (#2) ----------------------------------------
typedef bool (__cdecl *ImBegin_t)(const char*, bool*, int);
typedef void (__cdecl *ImEnd_t)();
typedef bool (__cdecl *ImCheckbox_t)(const char*, bool*);
typedef void (__cdecl *ImText_t)(const char*, ...);
typedef void (__cdecl *ImSeparator_t)();
typedef void (__cdecl *ImRender_t)();
static ImBegin_t imBegin = nullptr; static ImEnd_t imEnd = nullptr;
static ImCheckbox_t imCheckbox = nullptr; static ImText_t imText = nullptr; static ImSeparator_t imSeparator = nullptr;
static ImRender_t g_renderTramp = nullptr;
static bool g_overlayShown = false;

static void draw_overlay() {
    if (imBegin("V Ultra", &g_overlayShown, 0)) {
        bool changed = false;
        imText("Spellbook pool. Changes apply to the next room/level.");
        imSeparator();
        imText("Standard spells");
        for (int i = 0; i < N_SPELLS; i++)
            if (g_spells[i].id < 16 && imCheckbox(g_spells[i].name, &g_enabled[i])) changed = true;
        imSeparator();
        imText("Re-enabled (cut) spells");
        for (int i = 0; i < N_SPELLS; i++)
            if (g_spells[i].id >= 16 && imCheckbox(g_spells[i].name, &g_enabled[i])) changed = true;
        imSeparator();
        imText("F10 toggles this window.");
        if (changed) apply_changes();
    }
    imEnd();   // ImGui requires End() regardless of Begin()'s return
}

static void __cdecl det_Render() {
    static bool prev = false;
    bool down = (GetAsyncKeyState(OVERLAY_HOTKEY) & 0x8000) != 0;
    if (down && !prev) g_overlayShown = !g_overlayShown;
    prev = down;
    if (g_overlayShown && imBegin) draw_overlay();
    g_renderTramp();   // original ImGui::Render
}

// Generic inline detour (steal >= 5). Returns trampoline (orig prologue + jmp back), or null.
static void* install_detour(uintptr_t rva, void* detour, int steal, const uint8_t* expect, int expectLen) {
    uint8_t* target = reinterpret_cast<uint8_t*>(g_base + rva);
    if (expect && memcmp(target, expect, expectLen) != 0) { logmsg("[vultra] detour %p prologue mismatch", target); return nullptr; }
    uint8_t* tramp = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, steal + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;
    memcpy(tramp, target, steal);
    tramp[steal] = 0xE9;
    *reinterpret_cast<int32_t*>(tramp + steal + 1) = static_cast<int32_t>((target + steal) - (tramp + steal + 5));
    DWORD oldp;
    if (!VirtualProtect(target, steal, PAGE_EXECUTE_READWRITE, &oldp)) return nullptr;
    target[0] = 0xE9;
    *reinterpret_cast<int32_t*>(target + 1) = static_cast<int32_t>(reinterpret_cast<uint8_t*>(detour) - (target + 5));
    for (int i = 5; i < steal; i++) target[i] = 0x90;   // pad to instruction boundary
    VirtualProtect(target, steal, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), target, steal);
    return tramp;
}

static void install_overlay() {
    imBegin     = reinterpret_cast<ImBegin_t>(g_base + RVA_IM_BEGIN);
    imEnd       = reinterpret_cast<ImEnd_t>(g_base + RVA_IM_END);
    imCheckbox  = reinterpret_cast<ImCheckbox_t>(g_base + RVA_IM_CHECKBOX);
    imText      = reinterpret_cast<ImText_t>(g_base + RVA_IM_TEXT);
    imSeparator = reinterpret_cast<ImSeparator_t>(g_base + RVA_IM_SEPARATOR);
    const uint8_t render_pro[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};  // push ebp; mov ebp,esp; and esp,~7
    g_renderTramp = reinterpret_cast<ImRender_t>(install_detour(RVA_IM_RENDER, (void*)&det_Render, 6, render_pro, 6));
    logmsg("[vultra] overlay %s (F10)", g_renderTramp ? "installed" : "FAILED");
}

// ---- Cosmetic: broken tiles take their wall art with them -----------------------------------------
// Every tile draws up to five art layers (Tile: background +0x8, farground +0xa, midground +0xc,
// foreground +0xe, closeground +0x10, each a sheet index or -1). Level::destroyTiles (bombs, explosions,
// breakable walls) only clears the type and the midground, so the foreground art laid over a wall (the
// Forest's leaves and vines, trims elsewhere) stays floating where the wall was. With
// clear_broken_tile_art on, the foreground goes too. The background and farground stay: they are the
// back wall that open space shows as well (in-game probe: clearing them leaves a dark hole).
//   Host / offline: Level::destroyTiles(x0, y0, x1, y1) breaks every tile in the box (clamped to
//     1..w-2 / 1..h-2) whose type is 1 or 6 and that isn't indestructible, unless Level::clientSide.
//     We clear the foreground of exactly those tiles first; the stock code then rebuilds the vertex
//     arrays (Level::updateDisplayIndices) so the change shows.
//   Client: the host sends each break as a tile update and Client::onReceiveTileUpdate calls
//     Level::setTileSolid(x, y, solid = false, refresh = true). We repoint that one call and clear the
//     foreground first when it breaks a type 1/6 tile (door and platform changes use other paths).
static const uintptr_t RVA_LEVEL_DESTROY_TILES = 0x00255f80;   // Level::destroyTiles(int,int,int,int), ret 0x10
static const uintptr_t RVA_LEVEL_SET_TILE_SOLID = 0x00256750;  // Level::setTileSolid(int,int,bool,bool), ret 0x10
static const uintptr_t RVA_CLIENT_TILE_UPDATE_SOLID = 0x0014f403;  // its call in Client::onReceiveTileUpdate
static const size_t OFF_LEVEL_W = 0x9c, OFF_LEVEL_H = 0xa0, OFF_LEVEL_TILES = 0xf5c, OFF_LEVEL_CLIENTSIDE = 0x225;
static const size_t TILE_SIZE = 0x28, OFF_TILE_INDESTRUCTIBLE = 0x12, OFF_TILE_FOREGROUND = 0xe;
typedef unsigned (__thiscall *destroyTiles_t)(void* level, int x0, int y0, int x1, int y1);
typedef void (__thiscall *setTileSolid_t)(void* level, int x, int y, int solid, int refresh);
static destroyTiles_t g_destroyTilesTramp = nullptr;

static uint8_t* level_tile(void* level, int x, int y) {
    uint8_t* lv = static_cast<uint8_t*>(level);
    if (x < 0 || y < 0 || x >= *reinterpret_cast<int*>(lv + OFF_LEVEL_W) || y >= *reinterpret_cast<int*>(lv + OFF_LEVEL_H))
        return nullptr;
    uint8_t** cols = *reinterpret_cast<uint8_t***>(lv + OFF_LEVEL_TILES);
    return cols && cols[x] ? cols[x] + y * TILE_SIZE : nullptr;
}
// The same test destroyTiles uses to pick the tiles it breaks.
static bool tile_breakable(const uint8_t* t) { return t && (t[0] == 1 || t[0] == 6) && !t[OFF_TILE_INDESTRUCTIBLE]; }
static void clear_tile_foreground(uint8_t* t) { *reinterpret_cast<int16_t*>(t + OFF_TILE_FOREGROUND) = -1; }

static unsigned __fastcall det_destroyTiles(void* level, void*, int x0, int y0, int x1, int y1) {
    if (g_clearBrokenTileArt && level && !static_cast<uint8_t*>(level)[OFF_LEVEL_CLIENTSIDE]) {
        const int w = *reinterpret_cast<int*>(static_cast<uint8_t*>(level) + OFF_LEVEL_W);
        const int h = *reinterpret_cast<int*>(static_cast<uint8_t*>(level) + OFF_LEVEL_H);
        const int ax = x0 < 1 ? 1 : x0, ay = y0 < 1 ? 1 : y0;
        const int bx = x1 > w - 2 ? w - 2 : x1, by = y1 > h - 2 ? h - 2 : y1;
        for (int x = ax; x <= bx; x++)
            for (int y = ay; y <= by; y++) {
                uint8_t* t = level_tile(level, x, y);
                if (tile_breakable(t)) clear_tile_foreground(t);
            }
    }
    return g_destroyTilesTramp(level, x0, y0, x1, y1);
}

static void __fastcall det_clientTileSolid(void* level, void*, int x, int y, int solid, int refresh) {
    if (g_clearBrokenTileArt && !(solid & 0xff) && (refresh & 0xff)) {
        uint8_t* t = level_tile(level, x, y);
        if (tile_breakable(t)) clear_tile_foreground(t);
    }
    reinterpret_cast<setTileSolid_t>(g_base + RVA_LEVEL_SET_TILE_SOLID)(level, x, y, solid, refresh);
}

static void install_broken_tile_art() {
    const uint8_t dt_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};   // push ebp; mov ebp,esp; push -1
    g_destroyTilesTramp = reinterpret_cast<destroyTiles_t>(
        install_detour(RVA_LEVEL_DESTROY_TILES, (void*)&det_destroyTiles, 5, dt_pro, 5));
    const bool cl = redirect_call(RVA_CLIENT_TILE_UPDATE_SOLID, g_base + RVA_LEVEL_SET_TILE_SOLID, (void*)&det_clientTileSolid);
    logmsg("[cosmetic] broken tile art hooks: destroyTiles %s, client tile update %s (clear_broken_tile_art=%d)",
           g_destroyTilesTramp ? "installed" : "FAILED", cl ? "installed" : "FAILED", (int)g_clearBrokenTileArt);
}

// ---- Backgrounds: is the game's server ours? -------------------------------------------------------
// Several picks, Random's rolled extras and the new types (32..255) need the server to run this build:
// hosting, playing offline (the local server), or a client of a host whose lobby says the same
// VULTRA_VERSION (g_bgHostOk, read on joining). As a client of a vanilla host they all turn off and the
// lobby is the stock one, so nothing the host can't read is ever sent.
static bool bg_server_ours() { return g_hostLobby || !g_clientLobby || g_bgHostOk; }

// ---- New background types (32..255) ---------------------------------------------------------------
// The table the picker, the background's name and description, and the picker icon read for types the
// game doesn't have. The player state, the save, the reconnect data and the client's message to the host
// all carry the type as a byte or more, so 32..255 reach every game (see "Backgrounds: several per
// player"). What a new background does is up to its own hooks, which test player_has_bg(player, type).
//   type     32..255
//   iconOf   an existing background whose picker icon it shows when it has no icon of its own (see
//            "Background picker icons for the mod's own backgrounds")
//   classes  bit per class it is offered to (bit 0 Knight, 1 Rogue, 2 Mage, 3 Wildling, 4 Houndmaster,
//            7 Woodsman). Random never has a list.
//   good     the green lines under the description, '\n' between lines, or null
//   bad      the red lines, the same way
// Their effects are in "The new backgrounds' effects" (below).
static const int BG_WELL_READ = 32, BG_DASHER = 33, BG_BLOODSHED = 34, BG_MORE_EXPERIENCED = 35;
struct ModBg { uint8_t type; uint8_t iconOf; uint32_t classes; const char* name; const char* desc; const char* good; const char* bad; };
static const ModBg kModBgs[] = {
    { BG_WELL_READ, 3, 0x9f, "Well Read", "Every unique spell you learn sharpens your mind.",
      "+1 INT per unique spell learned", nullptr },
    { BG_DASHER, 11, 0x9f, "Dasher", "Quick on your feet, slow with the books.",
      "+Spell: Dash", "Can't learn other spells" },
    { BG_BLOODSHED, 25, 0x9f, "Made For Bloodshed", "The Bloody asks less of you, and takes it faster.",
      "Sacrifices 25 HP, not 33\nSacrifices twice as fast\n+1 VIT per fairy sacrificed", nullptr },
    { BG_MORE_EXPERIENCED, 2, 0x9f, "More Experienced", "You've seen even more than the experienced.",
      "+2 Starting Levels", "-3 LUK\n-2 DEF" },
};
// Turned off in [backgrounds], a type is left out of the lists (so Random can't roll it either). A character
// that already has it keeps it.
static bool mod_bg_on(int type) { return type < 32 || type >= 32 + (int)(sizeof(g_modBgOn) / sizeof(g_modBgOn[0])) || g_modBgOn[type - 32]; }
static const ModBg* mod_bg(int type) {
    if (type < 32 || type > 255) return nullptr;
    for (const ModBg& b : kModBgs) if (b.type == type && b.name) return &b;
    return nullptr;
}

// ---- Wisp Curse background re-enable ------------------------------------
typedef void* (__cdecl *opnew_t)(size_t);
typedef void  (__cdecl *opdel_t)(void*);
static opnew_t g_opnew = nullptr;
static opdel_t g_opdel = nullptr;
static void*   g_origGetBg = nullptr;   // trampoline to original getAvailableBackgrounds

// The Woodsman's own background, the way each class has one (Mage, Rogue, Knight, Wildling, Houndmaster:
// types 15-19, offered only to that class). It reuses BG_SYNCHRONIZED (13), a cut background: the game
// never offers it (getAvailableBackgrounds skips 13) and it has no entry in the background table, so it has
// no effect of its own. PlayerMenu::updateClassBackgrounds locks it, which is patched out at install. The picker builds a card straight from the
// type (as it does for Wisp Curse), and Background::updateNameAndDescription is hooked to rename it.
// Picked by a Woodsman, it starts the run with Explosion Master gloves (give_explosion_gloves).
static const int BG_WOODSMAN = 13;
static const int ATTRIBUTE_EXPLOSION_AFFINITY = 75;   // "Explosion Master"
static const char kWoodsmanBgName[] = "Demolitionist";
static const char kWoodsmanBgDesc[] = "You never leave home without your favorite gloves.";
static const char kWoodsmanBgItem[] = "+Item: Explosion Master Gloves";
// Inserted at index 12, the middle of the picker's 5x5 grid, where every other class has its own (the
// Knight's list is 1-11, 14, then 17 at index 12).
static const size_t BG_CLASS_SLOT = 12;
static void bg_vec_insert(uint8_t** v, uint8_t type, uint8_t unlocked) {   // vector<pair<BackgroundType,bool>>
    if (!g_opnew || !g_opdel) return;
    if (v[1] == v[2]) {                                // full: grow (the game's own operator new/delete)
        const size_t n = v[0] ? (size_t)(v[1] - v[0]) : 0;
        const size_t cap = n ? n * 2 : 16;
        uint8_t* nb = static_cast<uint8_t*>(g_opnew(cap));
        if (!nb) return;
        if (n) memcpy(nb, v[0], n);
        if (v[0]) g_opdel(v[0]);
        v[0] = nb; v[1] = nb + n; v[2] = nb + cap;
    }
    const size_t n = (size_t)(v[1] - v[0]) / 2;
    uint8_t* at = v[0] + 2 * (n < BG_CLASS_SLOT ? n : BG_CLASS_SLOT);
    memmove(at + 2, at, (size_t)(v[1] - at));
    at[0] = type; at[1] = unlocked; v[1] += 2;
}
// In the returned vector<pair<BackgroundType,bool>> (2-byte elems), overwrite the sacrifice
// background's type with BG_WISPCURSE (reuse its slot). For the Woodsman, add its own background.
static void __cdecl append_wisp(void* vp, int cls) {
    reload_if_ini_changed();   // pick up live toggles from the manager while at the menu
    if (!vp) return;
    uint8_t** v = reinterpret_cast<uint8_t**>(vp);     // v[0]=first, v[1]=last, v[2]=end
    if (cls == CLASS_WOODSMAN) {
        bool have = false;
        for (uint8_t* p = v[0]; p && p + 2 <= v[1]; p += 2) if (p[0] == BG_WOODSMAN) have = true;
        if (!have) bg_vec_insert(v, (uint8_t)BG_WOODSMAN, 1);
    }
    if (cls == 6) {                                    // Random has no list (stock): its backgrounds are rolled
        if (v[0]) v[1] = v[0];
        return;
    }
    if (cls >= 0 && cls < 32 && v[0] && bg_server_ours()) {   // new background types, after the stock ones
        for (const ModBg& b : kModBgs) {
            const bool offered = cls == 6 ? (b.classes & 0x1f) == 0x1f : (b.classes & (1u << cls)) != 0;
            if (!mod_bg(b.type) || !mod_bg_on(b.type) || !offered) continue;
            bool have = false;
            for (uint8_t* p = v[0]; p + 2 <= v[1]; p += 2) if (p[0] == b.type) have = true;
            if (have) continue;
            if (v[1] == v[2]) {                        // full: grow (the game's own operator new/delete)
                const size_t n = (size_t)(v[1] - v[0]), cap = n ? n * 2 : 16;
                uint8_t* nb = g_opnew ? static_cast<uint8_t*>(g_opnew(cap)) : nullptr;
                if (!nb) break;
                memcpy(nb, v[0], n);
                g_opdel(v[0]);
                v[0] = nb; v[1] = nb + n; v[2] = nb + cap;
            }
            v[1][0] = b.type; v[1][1] = 1; v[1] += 2;
        }
    }
    if (!g_wispCurse) return;
    uint8_t* first = v[0], *last = v[1];
    if (!first) return;
    for (uint8_t* p = first; p + 2 <= last; p += 2) {
        if (p[0] == (uint8_t)g_replaceBg) {
            p[0] = (uint8_t)BG_WISPCURSE; p[1] = 1;
            logmsg("[vultra] replaced background %d with Wisp Curse in list", g_replaceBg);
            return;
        }
    }
}

// Detour: ABI is ecx=return-vector ptr, edx=class int, [stack]=bool, returns eax=ret ptr, no cleanup.
__declspec(naked) static void det_getBg() {
    __asm {
        push ebp
        mov  ebp, esp
        sub  esp, 8
        mov  [ebp-4], ecx           // save return-vector ptr
        mov  [ebp-8], edx           // save the class
        push dword ptr [ebp+8]      // forward bool arg
        mov  ecx, [ebp-4]           // ecx = ret ptr  (edx still = class int)
        mov  eax, g_origGetBg
        call eax                    // run original; eax = ret ptr
        add  esp, 4                 // (original does not clean the stack arg)
        push dword ptr [ebp-8]
        push dword ptr [ebp-4]
        call append_wisp            // Wisp Curse, the Woodsman's background
        add  esp, 8
        mov  eax, [ebp-4]           // return the vector ptr
        mov  esp, ebp
        pop  ebp
        ret
    }
}

// Background::updateNameAndDescription (thiscall, no args): +0 type, +4 name, +0x1c description (std::string).
typedef void (__fastcall *bgUpdateName_t)(void* self, void* edx);
static bgUpdateName_t g_bgUpdateNameTramp = nullptr;
static void __fastcall det_bgUpdateName(void* self, void* edx) {
    g_bgUpdateNameTramp(self, edx);
    uint8_t* b = static_cast<uint8_t*>(self);
    if (!b) return;
    const char* name = nullptr, *desc = nullptr, *item = nullptr;
    const ModBg* mb = nullptr;
    if (b[0] == BG_WOODSMAN) { name = kWoodsmanBgName; desc = kWoodsmanBgDesc; item = kWoodsmanBgItem; }
    else if ((mb = mod_bg(b[0])) != nullptr) { name = mb->name; desc = mb->desc; }
    if (!name) return;
    typedef void* (__fastcall *assign_t)(void* s, void* edx, const char* p, size_t n);
    assign_t assign = reinterpret_cast<assign_t>(g_base + 0x0000b2b0);   // std::string::assign(const char*, size_t)
    assign(b + 0x04, nullptr, name, strlen(name));
    if (desc) assign(b + 0x1c, nullptr, desc, strlen(desc));
    if (mb) {   // a new type's lines: +0x34 the green ones, +0x40 the red ones (vector<std::string>, 0x18 a string)
        typedef void (__fastcall *strCopy_t)(void* dst, void* edx, const void* src);              // copy-construct, ret 4
        typedef void (__fastcall *strGrow_t)(void* vec, void* edx, void* where, const void* src);   // _Emplace_reallocate, ret 8
        typedef void (__fastcall *strTidy_t)(void* s, void* edx);                                   // ~basic_string
        const char* lists[2] = { mb->good, mb->bad };
        for (int l = 0; l < 2; l++) {
            uint8_t** v = reinterpret_cast<uint8_t**>(b + (l ? 0x40 : 0x34));
            for (const char* p = lists[l]; p && *p; ) {
                const char* e = strchr(p, '\n');
                const size_t n = e ? static_cast<size_t>(e - p) : strlen(p);
                __declspec(align(4)) uint8_t s[0x18] = {};
                *reinterpret_cast<uint32_t*>(s + 0x14) = 15;   // empty, inline buffer
                assign(s, nullptr, p, n);
                if (v[1] != v[2]) { reinterpret_cast<strCopy_t>(g_base + 0x0000a810)(v[1], nullptr, s); v[1] += 0x18; }
                else reinterpret_cast<strGrow_t>(g_base + 0x00014a40)(v, nullptr, v[1], s);
                reinterpret_cast<strTidy_t>(g_base + 0x0000b070)(s, nullptr);
                p = e ? e + 1 : p + n;
            }
        }
        return;
    }
    if (!item) return;
    // The green "+Item:" line under the description, like the other class backgrounds: the function's own
    // helper (0x4fbe90: ecx = &this, a std::string by value, ret 0x18) pushes it onto the list at +0x34.
    __declspec(align(4)) uint8_t sbuf[0x18] = {};
    *reinterpret_cast<uint32_t*>(sbuf + 0x14) = 15;                           // empty, inline buffer
    assign(sbuf, nullptr, item, strlen(item));
    void* capture = b;
    void** cp = &capture;
    const uintptr_t fn = g_base + 0x000fbe90;
    __asm {
        sub  esp, 0x18
        mov  edi, esp
        lea  esi, sbuf
        mov  ecx, 6
        rep  movsd                  // the string moves to the argument (the helper frees it)
        mov  ecx, cp
        call fn
    }
}

// ---- Backgrounds: several per player, a scrolling picker -------------------------------------------
// One check for all of them. The game tests a player's background in about 50 places, each a
// `cmp byte ptr [reg+0x824], imm8` (the type byte of Player::background) followed by a je, jne, sete or
// cmovne, plus four places that load the byte into a register and compare it once later, plus
// Player::haveBackground. Every one goes through player_has_bg: the type byte matches, or the type is one
// of the player's extra picks. A player with no extra picks gets exactly the old answer.
//   Each cmp becomes a call to a small stub made at install (bg_emit_stub). The stub keeps every register,
// xmm0-7 included (some sites hold floats across the compare), and leaves ZF set when the player has the
// background. What follows each listed site only reads ZF (checked site by site). The loads become "the
// type if the player has it, else 0", with the flags kept. The Wildling's caestus gate (0x30c138) is
// already the mod's own (should_jump_deprived), so it isn't in the list.
//
// Where the picks live. The picker keeps the picked list indices for each PlayerMenu (g_bgPick).
// GameEngine::newGame builds each player with getNewPlayer, one menu at a time (esi = the menu's index,
// menus at GameEngine+0x310). A thunk on that call notes the menu's picks, and the hook on
// PlayerCustomizer::initializePlayer (every player goes through it, and it gives the starting stats and
// items) files them under the new Player, and under the menu's slot (+0x3c, which PlayerMenu::setPlayer
// copies to Player::playerIndex +0x364, and which the player state carries to every game).
//   Players built any other way (a client's copies, the host's client-side copies) have no picks of
// their own and use their slot's, once Player::playerIndex is set. While such a copy is being built
// its slot isn't known yet, so it counts only its own background then.
//   The host publishes the slot table as lobby data vultra_bgx ("slot:type,type|slot:type"), and
// modded clients read it with the host's settings. Every player's picks reach the host's server inside
// the lobby input (see "Extra picks to the host"), so the server's menus have them too.
//
// The scrolling picker. PlayerMenu draws the list as a 5x5 grid of 24px cells, cell i at column i%5, row
// i/5, at (x + 9, y + 122) from the menu's draw position, and the cursor's rows 2-6 are the grid. A longer
// list scrolls a row at a time: each menu has a first row shown, PlayerMenu::up/down move it when the
// cursor is already on the top or bottom row, and while the stock attack and draw run, the list's begin
// pointer is moved to that row (and its end clamped to 25 cells for the draw), so they see only the rows
// shown. A scroll bar is drawn right of the grid. Lists are 25 or shorter until new types are added.
//
// Picking several. PlayerMenu::attack on a cell toggles one selected index (+0x33a8). The hook lets it
// run, works out which cell was pressed from the change, and toggles that cell in the menu's own list,
// up to [backgrounds] max_backgrounds (0 = no limit, 1 = the stock picker). The first pick stays in
// +0x33a8, so it is the background the game itself knows about. The draw's two "is this the selected
// cell" compares ask the list instead, so every pick is lit.
static const size_t BGP_OFF_PLR_BG   = 0x824;    // Player::background, its first byte is the type
static const size_t BGP_OFF_PLR_SLOT = 0x364;    // Player::playerIndex
static const size_t BGP_OFF_PM_SLOT  = 0x3c;     // PlayerMenu::playerIndex (byte)
static const size_t BGP_OFF_PM_CURY  = 0x2e78;   // PlayerMenu::customizeCursor y (x at 0x2e74)
static const size_t BGP_OFF_PM_HIDE  = 0x3331;   // drawCustomizeMenu draws nothing while set
static const size_t BGP_OFF_PM_AREA  = 0x3359;   // PlayerMenu::inClassSelectionArea
static const size_t BGP_OFF_PM_EDIT  = 0x335a;   // the cursor is on the customize rows
static const size_t BGP_OFF_PM_LIST  = 0x338c;   // availableBackgrounds: vector<pair<BackgroundType,bool>>
static const size_t BGP_OFF_PM_SEL   = 0x33a8;   // selectedBackgroundIndex (-1 = none)
static const size_t BGP_OFF_GE_MENUS = 0x310;    // GameEngine: vector<shared_ptr<PlayerMenu>>
static const int    BGP_COLS = 5, BGP_ROWS = 5, BGP_CELL = 24, BGP_SHOWN = BGP_COLS * BGP_ROWS;
static const int    BGP_TOP_ROW = 2, BGP_BOTTOM_ROW = BGP_TOP_ROW + BGP_ROWS - 1;
static const int    BG_SLOTS = 8;
static const uintptr_t BGP_RVA_GET_NEW_PLAYER = 0x00309940;   // PlayerCustomizer::getNewPlayer
static const uintptr_t BGP_RVA_RT_DRAW_VERTS  = 0x00413d80;   // sf::RenderTarget::draw(const Vertex*, size_t, PrimitiveType, const RenderStates&)
static const uintptr_t BGP_RVA_RENDERSTATES   = 0x0078d648;   // sf::RenderStates::Default

struct BgMask { uint32_t w[8]; };
static bool bgm_has(const BgMask& m, int t) { return t >= 0 && t < 256 && ((m.w[t >> 5] >> (t & 31)) & 1u) != 0; }
static void bgm_add(BgMask& m, int t) { if (t >= 0 && t < 256) m.w[t >> 5] |= 1u << (t & 31); }
static bool bgm_any(const BgMask& m) { for (uint32_t x : m.w) if (x) return true; return false; }

struct BgOwner { const void* player; bool bySlot; BgMask extra; };
static BgOwner g_bgOwners[32];                  // a ring: an old entry falls back on its slot's picks
static int     g_bgOwnerNext = 0;
static BgMask  g_bgSlots[BG_SLOTS];
static SRWLOCK g_bgLock = SRWLOCK_INIT;
static volatile bool g_bgAny = false;          // any extra picks anywhere (skips the lookups when not)
static volatile bool g_bgSlotsDirty = false;   // the host has a new slot table to publish
static volatile long g_bgGen = 0;              // bumped when anyone's extra picks change (name caches)
static thread_local const void* t_bgBuilding = nullptr;
static thread_local bool   t_bgPending = false;
static thread_local BgMask t_bgPendingMask;
static thread_local int    t_bgPendingSlot = -1;

static bool player_has_bg(const void* player, int type) {
    if (!player) return false;
    const uint8_t* p = static_cast<const uint8_t*>(player);
    if (p[BGP_OFF_PLR_BG] == static_cast<uint8_t>(type)) return true;
    if (!g_bgAny || type < 0 || type > 255) return false;
    bool r = false;
    AcquireSRWLockShared(&g_bgLock);
    const BgOwner* o = nullptr;
    for (const BgOwner& e : g_bgOwners) if (e.player == player) { o = &e; break; }
    if (o && !o->bySlot) r = bgm_has(o->extra, type);
    else if (t_bgBuilding != player && p[BGP_OFF_PLR_SLOT] < BG_SLOTS) r = bgm_has(g_bgSlots[p[BGP_OFF_PLR_SLOT]], type);
    ReleaseSRWLockShared(&g_bgLock);
    return r;
}
static int __cdecl bg_check(const void* player, int type) { return player_has_bg(player, type) ? 1 : 0; }
static void bg_set_owner(const void* player, bool bySlot, const BgMask& extra) {
    AcquireSRWLockExclusive(&g_bgLock);
    BgOwner* o = nullptr;
    for (BgOwner& e : g_bgOwners) if (e.player == player) { o = &e; break; }
    if (!o) { o = &g_bgOwners[g_bgOwnerNext]; g_bgOwnerNext = (g_bgOwnerNext + 1) % 32; }
    o->player = player; o->bySlot = bySlot; o->extra = extra;
    if (bgm_any(extra)) g_bgAny = true;
    g_bgGen++;
    ReleaseSRWLockExclusive(&g_bgLock);
}
static void bg_set_slot(int slot, const BgMask& m) {
    if (slot < 0 || slot >= BG_SLOTS) return;
    AcquireSRWLockExclusive(&g_bgLock);
    if (memcmp(&g_bgSlots[slot], &m, sizeof m) != 0) { g_bgSlots[slot] = m; g_bgSlotsDirty = true; g_bgGen++; }
    if (bgm_any(m)) g_bgAny = true;
    ReleaseSRWLockExclusive(&g_bgLock);
}

static void bg_clear_slots() {
    const BgMask none = {};
    for (int s = 0; s < BG_SLOTS; s++) bg_set_slot(s, none);
    g_bgSlotsDirty = false;
}

// -- The picker's state, per menu --
struct BgPick { const uint8_t* menu; const uint8_t* list; int n; int scroll; int cnt; int sel[256]; uint8_t type[256]; };
static BgPick g_bgPick[8];
static int    g_bgPickNext = 0;
static int bg_max_picks() {
    int mx = g_maxBackgrounds;
    if (!bg_server_ours()) mx = 1;              // a vanilla host: the stock picker
    return mx < 0 ? 1 : mx;
}
static int bgp_rows(int n) { return (n + BGP_COLS - 1) / BGP_COLS; }
static int bgp_max_scroll(int n) { const int r = bgp_rows(n) - BGP_ROWS; return r > 0 ? r : 0; }
static BgPick* bgpick_find(const uint8_t* m) {
    for (BgPick& p : g_bgPick) if (p.menu == m) return &p;
    return nullptr;
}
// The menu's state, brought in line with the menu. Picks are kept by background type, so a new list (a
// class change, or Random taking its rolled class's list) keeps every pick it still has. A selected index
// the game changed itself (a reset, a roll that isn't the first pick) becomes the only pick.
static BgPick* bgpick_for(const uint8_t* m) {
    BgPick* st = bgpick_find(m);
    if (!st) {
        st = &g_bgPick[g_bgPickNext];
        g_bgPickNext = (g_bgPickNext + 1) % 8;
        st->menu = m; st->list = nullptr; st->n = -1; st->scroll = 0; st->cnt = -1;
    }
    uint8_t** v = reinterpret_cast<uint8_t**>(const_cast<uint8_t*>(m) + BGP_OFF_PM_LIST);
    if (v[1] > v[0] && !bg_server_ours()
        && reinterpret_cast<int (__fastcall*)(const void*, void*)>(g_base + 0x0031e430)(m, nullptr) == 6) {
        v[1] = v[0];                                   // Random under a vanilla host: no list, no pick (stock)
        *reinterpret_cast<int*>(const_cast<uint8_t*>(m) + BGP_OFF_PM_SEL) = -1;
    }
    const int n = (v[0] && v[1] > v[0]) ? static_cast<int>((v[1] - v[0]) / 2) : 0;
    bool moved = st->list != v[0] || st->n != n;
    for (int i = 0; !moved && i < st->cnt; i++)        // the same address can hold a new list
        if (st->sel[i] >= n || v[0][st->sel[i] * 2] != st->type[i]) moved = true;
    if (moved) {
        if (st->n != n) st->scroll = 0;
        st->list = v[0]; st->n = n;
        int k = 0;
        for (int i = 0; i < st->cnt; i++)
            for (int j = 0; j < n; j++)
                if (v[0][j * 2] == st->type[i] && v[0][j * 2 + 1]) { st->sel[k] = j; st->type[k] = st->type[i]; k++; break; }
        if (st->cnt >= 0) st->cnt = k;
    }
    const int cur = *reinterpret_cast<const int*>(m + BGP_OFF_PM_SEL);
    if (st->cnt < 0 || cur != (st->cnt > 0 ? st->sel[0] : -1)) {
        st->cnt = 0;
        if (cur >= 0 && cur < n) { st->sel[0] = cur; st->type[0] = v[0][cur * 2]; st->cnt = 1; }
    }
    const int mx = bg_max_picks();
    if (mx > 0 && st->cnt > mx) st->cnt = mx;
    if (st->scroll > bgp_max_scroll(n)) st->scroll = bgp_max_scroll(n);
    if (st->scroll < 0) st->scroll = 0;
    return st;
}
static void bgpick_toggle(BgPick* st, int idx) {
    if (idx < 0 || idx >= st->n || !st->list) return;
    for (int i = 0; i < st->cnt; i++) {
        if (st->sel[i] != idx) continue;
        for (int j = i + 1; j < st->cnt; j++) { st->sel[j - 1] = st->sel[j]; st->type[j - 1] = st->type[j]; }
        st->cnt--;
        return;
    }
    const uint8_t t = st->list[idx * 2];
    const int mx = bg_max_picks();
    if (mx == 1) { st->sel[0] = idx; st->type[0] = t; st->cnt = 1; return; }   // the stock picker: the new pick replaces it
    if ((mx > 0 && st->cnt >= mx) || st->cnt >= 256) {                       // full: the newest pick gives way
        st->sel[st->cnt - 1] = idx; st->type[st->cnt - 1] = t;
        return;
    }
    st->sel[st->cnt] = idx; st->type[st->cnt] = t; st->cnt++;
}
// Random can't pick: its extras are rolled with the character (bg_random_roll), kept per menu, and used
// while the menu is still on Random. The first background is the game's own roll, so it isn't kept here.
struct BgRandom { const uint8_t* menu; int cnt; uint8_t type[256]; };
static BgRandom g_bgRandom[8];
static int      g_bgRandomNext = 0;
static bool bg_menu_is_random(const uint8_t* m) {
    return m && reinterpret_cast<int (__fastcall*)(const void*, void*)>(g_base + 0x0031e430)(m, nullptr) == 6;
}
static const BgRandom* bg_random_find(const uint8_t* m) {
    if (!bg_menu_is_random(m)) return nullptr;
    for (const BgRandom& r : g_bgRandom) if (r.menu == m) return &r;
    return nullptr;
}
// The menu's extra backgrounds (not the first): Random's rolled ones, else the picker's.
static int bg_menu_extras(const uint8_t* m, uint8_t* out) {
    int k = 0;
    if (bg_menu_is_random(m)) {
        if (const BgRandom* r = bg_random_find(m)) for (int i = 0; i < r->cnt; i++) out[k++] = r->type[i];
        return k;
    }
    if (const BgPick* st = bgpick_find(m)) for (int i = 1; i < st->cnt; i++) out[k++] = st->type[i];
    return k;
}
static BgMask bgpick_mask(const uint8_t* m) {
    BgMask r = {};
    bgpick_for(m);
    uint8_t ex[256];
    const int k = bg_menu_extras(m, ex);
    for (int i = 0; i < k; i++) bgm_add(r, ex[i]);   // the extras: the first is the player's own
    return r;
}
// PlayerCustomizeMenu::addRandomizedPlayer rolls a class and then one of its unlocked backgrounds (lb..le,
// one type a byte). With max_backgrounds above 1, the rest are rolled from the same list, no repeats.
// With no limit (0), how many is rolled too (1 to all of them). Backgrounds turned off in
// [random_backgrounds] are left out, the game's own roll included (unless the whole list is off).
static uint32_t bg_rand() {
    static uint32_t s = 0;
    if (!s) s = (GetTickCount() ^ static_cast<uint32_t>(__rdtsc())) | 1u;
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}
static int __cdecl bg_random_roll(const uint8_t* pcm, int idx, int rolled, const uint8_t* lb, const uint8_t* le) {
    if (!pcm || idx < 0 || !bg_server_ours()) return rolled;
    uint8_t* const* menus = *reinterpret_cast<uint8_t* const* const*>(pcm + 0x34);   // vector<shared_ptr<PlayerMenu>>
    if (!menus || !menus[0] || idx >= static_cast<int>((menus[1] - menus[0]) / 8)) return rolled;
    const uint8_t* m = *reinterpret_cast<uint8_t* const*>(menus[0] + idx * 8);
    if (!m) return rolled;
    BgRandom* r = nullptr;
    for (BgRandom& e : g_bgRandom) if (e.menu == m) { r = &e; break; }
    if (!r) { r = &g_bgRandom[g_bgRandomNext]; g_bgRandomNext = (g_bgRandomNext + 1) % 8; }
    r->menu = m; r->cnt = 0;
    uint8_t pool[256];
    int n = 0;
    const uint64_t on = g_bgRandPool;                  // [random_backgrounds]: the ones turned off are never rolled
    for (const uint8_t* p = lb; p && p < le && n < 256; ++p) if (*p >= 64 || (on >> *p & 1)) pool[n++] = *p;
    if (!n) {                                          // all of its list is off: the stock roll and list
        for (const uint8_t* p = lb; p && p < le && n < 256; ++p) pool[n++] = *p;
    } else if ((rolled & 0xff) < 64 && !(on >> (rolled & 0xff) & 1)) {   // the game rolled one that's off: roll again from the rest
        rolled = pool[bg_rand() % static_cast<uint32_t>(n)];
    }
    for (int i = 0; i < n; ) if (pool[i] == static_cast<uint8_t>(rolled)) pool[i] = pool[--n]; else i++;
    const int mx = bg_max_picks();
    int want = mx == 0 ? static_cast<int>(bg_rand() % static_cast<uint32_t>(n + 1)) : mx - 1;
    if (want > n) want = n;
    for (int i = 0; i < want; i++) {                   // a partial shuffle: the first `want` are the picks
        const int j = i + static_cast<int>(bg_rand() % static_cast<uint32_t>(n - i));
        const uint8_t t = pool[i]; pool[i] = pool[j]; pool[j] = t;
        r->type[r->cnt++] = pool[i];
    }
    logmsg("[bgplus] Random roll: background %d and %d more", rolled & 0xff, r->cnt);
    BgMask mask = {};                                  // the character built next (initializePlayer) gets them
    for (int i = 0; i < r->cnt; i++) bgm_add(mask, r->type[i]);
    t_bgPendingMask = mask;
    t_bgPendingSlot = m[BGP_OFF_PM_SLOT];
    t_bgPending = true;
    return rolled;
}

// -- The new backgrounds' effects --
// Player::stats (+0x7704) is int[7]: STR DEX VIT SPD STA INT LUK, as setStartingAttributes sets them.
// +0x7fc affinityPoints (the game's Experienced adds 1 and shows it as "+1 Starting Level"). +0xa70 is
// the permanent DEF bonus (Player+0x974 +0xfc, what AffinityDefense::levelUp raises). Player::updateStats
// (thiscall, two bools, ret 8) works the rest out from them. Skills: Player+0x87c vector<Skill*>, the
// SkillType a byte at +2 (Dash is 0). A new skill is operator new(0x72c), Skill::Skill(SkillType) and
// Player::addNewSkill(Skill*, bool), as initializePlayer gives the Mage hers.
//   Well Read: Item::use teaches a spellbook's spell with addNewSkill when the player doesn't know it yet
// (a known one only levels up). That call is redirected: each spell type, once per character, +1 INT.
//   Dasher: starts with Dash. Reading a spellbook of any other spell the player doesn't know is refused
// at Inventory::useItemAt (with the challenge rules), so the book stays in the pack.
//   Made For Bloodshed: the Blood shrine's sacrifice (a lambda in Shrine::stepBlood) adds the HP taken to
// the Bloody's blood and pays out at 33 (`cmp [eax+4], 0x21`, then `add [eax+4], -0x21`). Both use 25
// when the sacrificing player has it. The sacrifice is the doors animation (Shrine sprite 1, while
// accepting +0x368) and the god's reaction after it (sprite 2, while animating +0x36a). Each gets one
// more Sprite::step a frame for that player, so it runs twice as fast whatever its own speed.
//   More Experienced: +2 affinity points, -3 LUK, -2 DEF.
static const size_t OFF_PLR_STATS = 0x7704, OFF_PLR_AFF_POINTS = 0x7fc, OFF_PLR_DEF_BONUS = 0xa70, OFF_PLR_SKILLS = 0x87c;
static const int STAT_INT = 5, STAT_LUK = 6, SKILL_DASH = 0;
static int* player_stats(uint8_t* p) { return *reinterpret_cast<int**>(p + OFF_PLR_STATS); }
static void player_update_stats(uint8_t* p, int a, int b) {
    reinterpret_cast<void (__fastcall*)(void*, void*, int, int)>(g_base + 0x002cb380)(p, nullptr, a, b);
}
static bool player_has_skill(const uint8_t* p, int type) {
    void* const* const* sv = reinterpret_cast<void* const* const*>(p + OFF_PLR_SKILLS);
    for (void* const* it = sv[0]; it && it < sv[1]; ++it)
        if (*it && static_cast<const uint8_t*>(*it)[2] == type) return true;
    return false;
}
static void player_give_skill(uint8_t* p, int type) {
    void* sk = g_opnew ? g_opnew(0x72c) : nullptr;
    if (!sk) return;
    reinterpret_cast<void* (__fastcall*)(void*, void*, int)>(g_base + 0x0038b150)(sk, nullptr, type);
    reinterpret_cast<void (__fastcall*)(void*, void*, void*, int)>(g_base + 0x002fd0d0)(p, nullptr, sk, 0);
}
struct WellRead { const void* player; uint32_t seen[8]; };   // the spell types that already gave INT
static WellRead g_wellRead[16];
static int      g_wellReadNext = 0;
static SRWLOCK  g_wellReadLock = SRWLOCK_INIT;
static void wellread_forget(const void* player) {
    AcquireSRWLockExclusive(&g_wellReadLock);
    for (WellRead& e : g_wellRead) if (e.player == player) e.player = nullptr;
    ReleaseSRWLockExclusive(&g_wellReadLock);
}
static void __fastcall det_learnSkill(void* player, void* edx, void* skill, int flag) {   // Item::use's addNewSkill
    const int type = skill ? static_cast<const uint8_t*>(skill)[2] : -1;
    reinterpret_cast<void (__fastcall*)(void*, void*, void*, int)>(g_base + 0x002fd0d0)(player, edx, skill, flag);
    if (type < 0 || !player || !player_has_bg(player, BG_WELL_READ)) return;
    bool fresh = false;
    AcquireSRWLockExclusive(&g_wellReadLock);
    WellRead* w = nullptr;
    for (WellRead& e : g_wellRead) if (e.player == player) { w = &e; break; }
    if (!w) { w = &g_wellRead[g_wellReadNext]; g_wellReadNext = (g_wellReadNext + 1) % 16; *w = WellRead{ player, {} }; }
    if (!(w->seen[type >> 5] >> (type & 31) & 1)) { w->seen[type >> 5] |= 1u << (type & 31); fresh = true; }
    ReleaseSRWLockExclusive(&g_wellReadLock);
    uint8_t* p = static_cast<uint8_t*>(player);
    int* st = player_stats(p);
    if (!fresh || !st) return;
    st[STAT_INT]++;
    player_update_stats(p, 0, 0);
    logmsg("[bgnew] Well Read: player %p learned spell %d, INT now %d", player, type, st[STAT_INT]);
}
// Inventory::useItemAt: a Dasher can't read a spellbook of a spell it doesn't know, other than Dash.
static const char* bg_blocks_item(const uint8_t* inv, const uint8_t* item) {
    if (*reinterpret_cast<const int*>(item + 0x20c) != 216) return nullptr;            // ITEMTYPE_SPELL_BOOK
    const uint8_t* sk = *reinterpret_cast<const uint8_t* const*>(item + 0x540);         // the book's Skill
    if (!sk || sk[2] == SKILL_DASH) return nullptr;
    const uint8_t* p = inv - 0x4a0;                                                     // Player+0x4a0 is the Inventory
    if (!player_has_bg(p, BG_DASHER) || player_has_skill(p, sk[2])) return nullptr;
    return "Dasher";
}
// A new character's start (bg_init_end, after initializePlayer). The DEF bonus is only set here, since
// nothing the game re-runs resets it.
static void bg_new_start(uint8_t* p) {
    wellread_forget(p);
    if (player_has_bg(p, BG_MORE_EXPERIENCED)) {
        *reinterpret_cast<int*>(p + OFF_PLR_DEF_BONUS) -= 2;
        player_update_stats(p, 0, 0);
    }
    if (player_has_bg(p, BG_DASHER) && !player_has_skill(p, SKILL_DASH)) player_give_skill(p, SKILL_DASH);
}
// PlayerCustomizer::setStartingAttributes(shared_ptr<Player> by value, the callee releases it): sets the
// class's stats, zeroes the affinity points, then applies Experienced (+1 point, -3 LUK) and the rest, and
// calls updateStats(1, 1). The game runs it again later for every player (updateAllPlayerStats), which
// starts the points and stats over, so More Experienced's points and LUK go here, after Experienced's.
static void release_shared_block(void* ctrl);   // (below)
typedef void (__cdecl *setStartAttr_t)(void* player, void* ctrl);
static setStartAttr_t g_setStartAttrTramp = nullptr;
static void __cdecl det_setStartAttr(void* player, void* ctrl) {
    if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));   // the original's copy
    g_setStartAttrTramp(player, ctrl);
    uint8_t* p = static_cast<uint8_t*>(player);
    if (p && player_has_bg(p, BG_MORE_EXPERIENCED)) {
        *reinterpret_cast<int*>(p + OFF_PLR_AFF_POINTS) += 2;
        if (int* st = player_stats(p)) st[STAT_LUK] -= 3;
        player_update_stats(p, 1, 1);
    }
    release_shared_block(ctrl);                                                                   // ours
}
// The Blood shrine lambda branches on [[ebx]]'s entity type at +0x50. Only type 0 (Player)
// reaches the payout compare and subtraction. The creature branch gets its player from the shrine.
// Mid-function calls must preserve all eight XMM registers. Restore without disturbing flags.
#define BLOOD_SAVE_XMM \
    __asm sub esp, 128 \
    __asm movups [esp+0], xmm0 \
    __asm movups [esp+16], xmm1 \
    __asm movups [esp+32], xmm2 \
    __asm movups [esp+48], xmm3 \
    __asm movups [esp+64], xmm4 \
    __asm movups [esp+80], xmm5 \
    __asm movups [esp+96], xmm6 \
    __asm movups [esp+112], xmm7
#define BLOOD_RESTORE_XMM \
    __asm movups xmm0, [esp+0] \
    __asm movups xmm1, [esp+16] \
    __asm movups xmm2, [esp+32] \
    __asm movups xmm3, [esp+48] \
    __asm movups xmm4, [esp+64] \
    __asm movups xmm5, [esp+80] \
    __asm movups xmm6, [esp+96] \
    __asm movups xmm7, [esp+112] \
    __asm lea esp, [esp+128]
static int __cdecl blood_need(const void* player) { return player && player_has_bg(player, BG_BLOODSHED) ? 25 : 33; }
static void chal_blood_used(const uint8_t* player, const uint8_t* shrine);   // (Challenge tracking, below)
static int __cdecl blood_paid(const uint8_t* player, const uint8_t* shrine) {   // the payout: the same, and the challenges count it
    if (player && shrine) chal_blood_used(player, shrine);
    return blood_need(player);
}
static uintptr_t g_bloodCmpBack = 0, g_bloodCmpLess = 0, g_bloodSubBack = 0, g_bloodTakeBack = 0, g_fairyVitBack = 0;
// Shrine::activate builds the sacrifice: the HP taken is min(33, HP - 1) (`mov ecx, 0x21`, ecx the Player
// before it, xmm0 its HP). For the player with Made For Bloodshed it is 25.
__declspec(naked) static void stub_bloodTake() {
    BLOOD_SAVE_XMM
    __asm {
        push eax
        push edx
        push ecx
        call blood_need
        add  esp, 4
        mov  ecx, eax
        pop  edx
        pop  eax
    }
    BLOOD_RESTORE_XMM
    __asm jmp dword ptr [g_bloodTakeBack]
}
// A carried creature sacrificed (the lambda's other branch) gives the sacrificing player (Shrine+0x350)
// +1 STR, DEX, INT and LUK in Player::statBonuses (+0x450, int[7] like stats), then updateStats. A fairy
// (entity type 6) sacrificed by a player with Made For Bloodshed also gives +1 VIT.
static void __cdecl blood_fairy_bonus(const uint8_t* shrine, const uint8_t* unit) {
    uint8_t* p = shrine ? *reinterpret_cast<uint8_t* const*>(shrine + 0x350) : nullptr;
    if (!p || !unit || unit[0x50] != 6 || !player_has_bg(p, BG_BLOODSHED)) return;
    int* sb = *reinterpret_cast<int**>(p + 0x450);
    if (!sb) return;
    sb[2]++;
    logmsg("[bgnew] Made For Bloodshed: player %p sacrificed a fairy, +1 VIT", p);
}
__declspec(naked) static void stub_fairyVit() {   // was: inc dword ptr [eax+0x18] / mov ecx, [ebx+4]
    __asm {
        inc  dword ptr [eax+0x18]
        pushfd
    }
    BLOOD_SAVE_XMM
    __asm {
        pushad
        mov  eax, [ebx]
        push dword ptr [eax]           // the sacrificed creature
        push dword ptr [ebx+4]         // the shrine
        call blood_fairy_bonus
        add  esp, 8
        popad
    }
    BLOOD_RESTORE_XMM
    __asm {
        popfd
        mov  ecx, [ebx+4]
        jmp  dword ptr [g_fairyVitBack]
    }
}
__declspec(naked) static void stub_bloodCmp() {   // was: cmp dword ptr [eax+4], 0x21 / jl
    BLOOD_SAVE_XMM
    __asm {
        push ecx
        push edx
        push eax
        mov  ecx, [ebx]
        push dword ptr [ecx]
        call blood_need
        add  esp, 4
        mov  ecx, eax
        pop  eax
        cmp  dword ptr [eax+4], ecx
        pop  edx
        pop  ecx
    }
    BLOOD_RESTORE_XMM
    __asm {
        jl   less
        jmp  dword ptr [g_bloodCmpBack]
    less:
        jmp  dword ptr [g_bloodCmpLess]
    }
}
__declspec(naked) static void stub_bloodSub() {   // was: add dword ptr [eax+4], -0x21 / mov eax, [ebx+4]
    BLOOD_SAVE_XMM
    __asm {
        push ecx
        push edx
        push eax
        push dword ptr [ebx+4]         // the shrine
        mov  ecx, [ebx]
        push dword ptr [ecx]
        call blood_paid
        add  esp, 8
        mov  ecx, eax
        pop  eax
        sub  dword ptr [eax+4], ecx
        pop  edx
        pop  ecx
        mov  eax, [ebx+4]
    }
    BLOOD_RESTORE_XMM
    __asm jmp dword ptr [g_bloodSubBack]
}
#undef BLOOD_SAVE_XMM
#undef BLOOD_RESTORE_XMM
typedef void (__fastcall *shrineStep_t)(void* self, void* edx);
static shrineStep_t g_stepBloodTramp = nullptr;
static void __fastcall det_stepBlood(void* self, void* edx) {   // Shrine::stepBlood, every frame per Blood shrine
    uint8_t* s = static_cast<uint8_t*>(self);
    uint8_t* const* ev = reinterpret_cast<uint8_t* const*>(s + 0x36c);     // shrineEvents, the player at +8
    if (ev[0] && ev[1] > ev[0] && (s[0x368] || s[0x36a])) {
        const void* pl = *reinterpret_cast<void* const*>(ev[0] + 8);
        uint8_t* const* spr = *reinterpret_cast<uint8_t* const* const*>(s + 0x340);   // vector<Sprite*>
        uint8_t* const* sprEnd = *reinterpret_cast<uint8_t* const* const*>(s + 0x344);
        if (pl && spr && sprEnd - spr >= 3 && player_has_bg(pl, BG_BLOODSHED)) {
            uint8_t* sp = spr[s[0x368] ? 1 : 2];
            if (sp && !sp[0x137]) {                                         // not finished yet
                int off[2] = { 0, 0 };
                float scale[2] = { 1.f, 1.f };
                reinterpret_cast<void (__fastcall*)(void*, void*, const int*, const float*)>(g_base + 0x003b9720)(sp, nullptr, off, scale);
            }
        }
    }
    g_stepBloodTramp(self, edx);
}
static void install_bg_new() {
    const bool wr = redirect_call(0x00225765, g_base + 0x002fd0d0, (void*)&det_learnSkill);
    const uint8_t cmpWas[10] = {0x83, 0x78, 0x04, 0x21, 0x0F, 0x8C, 0xC4, 0x03, 0x00, 0x00};
    g_bloodCmpBack = g_base + 0x00386120; g_bloodCmpLess = g_base + 0x003864e4;
    const bool bc = install_detour(0x00386116, (void*)&stub_bloodCmp, 10, cmpWas, 10) != nullptr;
    const uint8_t subWas[7] = {0x83, 0x40, 0x04, 0xDF, 0x8B, 0x43, 0x04};
    g_bloodSubBack = g_base + 0x00386377;
    const bool bs = install_detour(0x00386370, (void*)&stub_bloodSub, 7, subWas, 7) != nullptr;
    const uint8_t takeWas[5] = {0xB9, 0x21, 0x00, 0x00, 0x00};
    g_bloodTakeBack = g_base + 0x0038037c;
    const bool bt = install_detour(0x00380377, (void*)&stub_bloodTake, 5, takeWas, 5) != nullptr;
    const uint8_t vitWas[6] = {0xFF, 0x40, 0x18, 0x8B, 0x4B, 0x04};
    g_fairyVitBack = g_base + 0x00386c42;
    const bool fv = install_detour(0x00386c3c, (void*)&stub_fairyVit, 6, vitWas, 6) != nullptr;
    logmsg("[bgnew] Made For Bloodshed: HP taken %s, fairy VIT %s", bt ? "ok" : "FAILED", fv ? "ok" : "FAILED");
    const uint8_t sbPro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_stepBloodTramp = reinterpret_cast<shrineStep_t>(install_detour(0x00385a20, (void*)&det_stepBlood, 5, sbPro, 5));
    g_setStartAttrTramp = reinterpret_cast<setStartAttr_t>(install_detour(0x0030c7d0, (void*)&det_setStartAttr, 5, sbPro, 5));
    logmsg("[bgnew] Well Read %s, Blood shrine need %s/%s, speed %s, More Experienced %s", wr ? "ok" : "FAILED",
           bc ? "ok" : "FAILED", bs ? "ok" : "FAILED", g_stepBloodTramp ? "ok" : "FAILED", g_setStartAttrTramp ? "ok" : "FAILED");
}

// -- Building players --
static bool bg_recv_mask(const uint8_t* menu, BgMask* out);   // (Extra picks to the host, below)
static void __cdecl bg_newgame_player(uint8_t* ge, int idx) {
    t_bgPending = false;
    if (!ge || idx < 0) return;
    uint8_t* const* v = reinterpret_cast<uint8_t* const*>(ge + BGP_OFF_GE_MENUS);
    if (!v[0] || idx >= static_cast<int>((v[1] - v[0]) / 8)) return;
    const uint8_t* m = *reinterpret_cast<uint8_t* const*>(v[0] + idx * 8);
    if (!m) return;
    if (idx == 0) {                                // a new run: forget the last one's slots
        const BgMask none = {};
        for (int s = 0; s < BG_SLOTS; s++) bg_set_slot(s, none);
    }
    if (!bg_recv_mask(m, &t_bgPendingMask)) t_bgPendingMask = bgpick_mask(m);   // a server menu: what its input said
    t_bgPendingSlot = m[BGP_OFF_PM_SLOT];
    t_bgPending = true;
}
// PlayerCustomizeMenu::addPlayer builds the lobby character from the menu's class and first background
// (the one that plays the run), so its extras go on it the same way.
static void __cdecl bg_lobby_player(const uint8_t* pcm, int idx) {
    t_bgPending = false;
    if (!pcm || idx < 0) return;
    uint8_t* const* menus = *reinterpret_cast<uint8_t* const* const*>(pcm + 0x34);   // vector<shared_ptr<PlayerMenu>>
    if (!menus || !menus[0] || idx >= static_cast<int>((menus[1] - menus[0]) / 8)) return;
    const uint8_t* m = *reinterpret_cast<uint8_t* const*>(menus[0] + idx * 8);
    if (!m) return;
    if (!bg_recv_mask(m, &t_bgPendingMask)) t_bgPendingMask = bgpick_mask(m);
    t_bgPendingSlot = m[BGP_OFF_PM_SLOT];
    t_bgPending = true;
}
static uintptr_t g_bgGetNewPlayerVA = 0;
__declspec(naked) static void thunk_bgNewGamePlayer() {   // newGame's `call getNewPlayer` (ecx, edx, xmm2, xmm3 are its args)
    __asm {
        push eax
        push ecx
        push edx
        sub  esp, 0x80
        movdqu [esp], xmm0
        movdqu [esp+0x10], xmm1
        movdqu [esp+0x20], xmm2
        movdqu [esp+0x30], xmm3
        movdqu [esp+0x40], xmm4
        movdqu [esp+0x50], xmm5
        movdqu [esp+0x60], xmm6
        movdqu [esp+0x70], xmm7
        push esi                       // the menu's index
        push ebx                       // GameEngine
        call bg_newgame_player
        add  esp, 8
        movdqu xmm0, [esp]
        movdqu xmm1, [esp+0x10]
        movdqu xmm2, [esp+0x20]
        movdqu xmm3, [esp+0x30]
        movdqu xmm4, [esp+0x40]
        movdqu xmm5, [esp+0x50]
        movdqu xmm6, [esp+0x60]
        movdqu xmm7, [esp+0x70]
        add  esp, 0x80
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_bgGetNewPlayerVA]
    }
}
__declspec(naked) static void thunk_bgLobbyPlayer() {   // addPlayer's `call getNewPlayer` (ebx = the menu, esi = the index)
    __asm {
        push eax
        push ecx
        push edx
        sub  esp, 0x80
        movdqu [esp], xmm0
        movdqu [esp+0x10], xmm1
        movdqu [esp+0x20], xmm2
        movdqu [esp+0x30], xmm3
        movdqu [esp+0x40], xmm4
        movdqu [esp+0x50], xmm5
        movdqu [esp+0x60], xmm6
        movdqu [esp+0x70], xmm7
        push esi
        push ebx
        call bg_lobby_player
        add  esp, 8
        movdqu xmm0, [esp]
        movdqu xmm1, [esp+0x10]
        movdqu xmm2, [esp+0x20]
        movdqu xmm3, [esp+0x30]
        movdqu xmm4, [esp+0x40]
        movdqu xmm5, [esp+0x50]
        movdqu xmm6, [esp+0x60]
        movdqu xmm7, [esp+0x70]
        add  esp, 0x80
        pop  edx
        pop  ecx
        pop  eax
        jmp  dword ptr [g_bgGetNewPlayerVA]
    }
}
static void __cdecl bg_init_begin(void* player) {
    if (!player) return;
    if (t_bgPending && g_ruleNoBackgrounds) t_bgPendingMask = BgMask{};   // No backgrounds rule: no extras either
    if (t_bgPending) {
        t_bgPending = false;
        bg_set_owner(player, false, t_bgPendingMask);
        bg_set_slot(t_bgPendingSlot, t_bgPendingMask);
        if (bgm_any(t_bgPendingMask)) {
            char list[256] = {0};
            size_t len = 0;
            for (int t = 0; t < 256 && len + 8 < sizeof list; t++)
                if (bgm_has(t_bgPendingMask, t)) len += sprintf_s(list + len, sizeof list - len, "%s%d", len ? "," : "", t);
            logmsg("[bgplus] player=%p slot %d backgrounds %s", player, t_bgPendingSlot, list);
        }
        return;
    }
    const BgMask none = {};
    bg_set_owner(player, true, none);
    t_bgBuilding = player;
}
static void rule_strip_start_spells(void* player);   // Challenge rules (below)
static void __cdecl bg_init_end(void* player) {
    if (t_bgBuilding == player) t_bgBuilding = nullptr;
    if (player) bg_new_start(static_cast<uint8_t*>(player));
    rule_strip_start_spells(player);
}
// PlayerCustomizer::initializePlayer: 7 dwords by value (the callee frees them), caller cleans, edx = the
// background type. Copies the arguments and calls the real one, so bg_init_end runs after.
static void* g_bgInitTramp = nullptr;
__declspec(naked) static void det_bgInitPlayer() {
    __asm {
        push ecx
        push edx
        push dword ptr [esp+0x0c]      // the Player (the shared_ptr's pointer)
        call bg_init_begin
        add  esp, 4
        pop  edx
        pop  ecx
        cmp  byte ptr [g_ruleNoBackgrounds], 0
        je   keep_bg
        xor  edx, edx                  // No backgrounds rule: built with No Background
    keep_bg:
        push dword ptr [esp+0x1c]      // the 7 argument dwords, last first
        push dword ptr [esp+0x1c]
        push dword ptr [esp+0x1c]
        push dword ptr [esp+0x1c]
        push dword ptr [esp+0x1c]
        push dword ptr [esp+0x1c]
        push dword ptr [esp+0x1c]
        call dword ptr [g_bgInitTramp]
        add  esp, 0x1c
        push eax
        push dword ptr [esp+8]
        call bg_init_end
        add  esp, 4
        pop  eax
        ret
    }
}
static bool __fastcall det_bgHaveBackground(void* self, void*, int type) {   // Player::haveBackground (ret 4)
    return player_has_bg(self, type & 0xff);
}

// -- Lobby: the host's slot table for its clients --
// The table as text: "slot:type,type|slot:type" (slots with no extras left out).
static void bgx_table_string(char* s, size_t cap) {
    s[0] = 0;
    size_t len = 0;
    AcquireSRWLockShared(&g_bgLock);
    for (int slot = 0; slot < BG_SLOTS; slot++) {
        if (!bgm_any(g_bgSlots[slot])) continue;
        if (len + 8 >= cap) break;
        len += sprintf_s(s + len, cap - len, "%s%d:", len ? "|" : "", slot);
        bool first = true;
        for (int t = 0; t < 256 && len + 8 < cap; t++) {
            if (!bgm_has(g_bgSlots[slot], t)) continue;
            len += sprintf_s(s + len, cap - len, "%s%d", first ? "" : ",", t);
            first = false;
        }
    }
    ReleaseSRWLockShared(&g_bgLock);
}
static void bgx_host_publish() {
    if (!g_bgSlotsDirty || !g_hostLobby) return;
    void* m = lobby_mm(g_hostLobby);
    if (!m) return;
    char s[2048];
    bgx_table_string(s, sizeof s);
    if (!g_sl.setData(m, g_hostLobby, "vultra_bgx", s)) return;   // not the owner (yet): try again later
    g_bgSlotsDirty = false;
    logmsg("[bgplus] host published slot backgrounds \"%s\"", s);
}
// A client: every slot's extras from the host's table (bgx_table_string's text). Returns a bit per slot
// whose extras changed.
static unsigned bgx_apply_table(const char* s) {
    BgMask slots[BG_SLOTS] = {};
    for (const char* p = s; *p; ) {
        char* e = nullptr;
        const long slot = strtol(p, &e, 10);
        if (e == p || *e != ':') break;
        p = e + 1;
        while (*p && *p != '|') {
            const long t = strtol(p, &e, 10);
            if (e == p) break;
            if (slot >= 0 && slot < BG_SLOTS) bgm_add(slots[slot], (int)t);
            p = (*e == ',') ? e + 1 : e;
        }
        if (*p == '|') p++;
        else if (*p) break;
    }
    unsigned changed = 0;
    AcquireSRWLockShared(&g_bgLock);
    for (int i = 0; i < BG_SLOTS; i++) if (memcmp(&g_bgSlots[i], &slots[i], sizeof slots[i]) != 0) changed |= 1u << i;
    ReleaseSRWLockShared(&g_bgLock);
    for (int i = 0; i < BG_SLOTS; i++) bg_set_slot(i, slots[i]);
    g_bgSlotsDirty = false;                        // a client publishes nothing
    return changed;
}
static void bg_restat_slots(unsigned slots);   // (below, with the GameEngine pointer)
static void bgx_client_read(void* m, uint64_t lobby) {
    if (!m || !lobby) return;
    const char* ver = g_sl.getData(m, lobby, "vultra_ver");
    const char* bgp = g_sl.getData(m, lobby, "vultra_bgp");   // a released 1.5.8 host has the same version but not this
    g_bgHostOk = vultra_compat(ver) && bgp && strcmp(bgp, "1") == 0;
    if (!g_bgHostOk) return;
    const char* s = g_sl.getData(m, lobby, "vultra_bgx");
    if (!s) s = "";
    static char last[2048] = {1, 0};
    if (strcmp(s, last) == 0) return;
    strncpy_s(last, s, _TRUNCATE);
    const unsigned changed = bgx_apply_table(s);
    logmsg("[bgplus] read the host's slot backgrounds \"%s\"", s);
    if (changed) bg_restat_slots(changed);
}
static void bgplus_tick() { if (g_bgSlotsDirty) bgx_host_publish(); }   // a bool test per frame

// -- The picker's hooks --
typedef void (__fastcall *pmVoid_t)(void* self, void* edx);
static pmVoid_t g_bgAttackTramp = nullptr, g_bgJumpTramp = nullptr, g_bgUpTramp = nullptr, g_bgDownTramp = nullptr;
static bool bgp_on_grid(const uint8_t* m) {
    const int y = *reinterpret_cast<const int*>(m + BGP_OFF_PM_CURY);
    return m[BGP_OFF_PM_AREA] && m[BGP_OFF_PM_EDIT] && y >= BGP_TOP_ROW && y <= BGP_BOTTOM_ROW;
}
// PlayerMenu::attack and PlayerMenu::jump (the confirm button) each toggle the cell the same way.
static void bg_pick_press(void* self, void* edx, pmVoid_t stock) {
    uint8_t* m = static_cast<uint8_t*>(self);
    if (!m || !bgp_on_grid(m)) { stock(self, edx); return; }
    BgPick* st = bgpick_for(m);
    if (st->scroll == 0 && bg_max_picks() == 1) { stock(self, edx); return; }   // the stock picker
    uint8_t** v = reinterpret_cast<uint8_t**>(m + BGP_OFF_PM_LIST);
    int& sel = *reinterpret_cast<int*>(m + BGP_OFF_PM_SEL);
    uint8_t* const b0 = v[0];
    const int sh = st->scroll * BGP_COLS;
    const int old = st->cnt > 0 ? st->sel[0] : -1;
    const int oldWin = (old >= sh) ? old - sh : -2;   // -2: never a cell, and not the game's "none"
    sel = oldWin;
    v[0] = b0 + sh * 2;                               // the stock code sees the rows shown
    stock(self, edx);
    v[0] = b0;
    const int got = sel;
    if (got != oldWin) bgpick_toggle(st, got == -1 ? old : got + sh);   // the stock toggle tells which cell
    sel = st->cnt > 0 ? st->sel[0] : -1;
}
static bool ascetic_press(void* menu, int key);   // (Ascetic: confirm before breaking the vow, below)
static uint8_t* g_asceticAttackMenu = nullptr;
static void __fastcall det_bgAttack(void* self, void* edx) {
    if (ascetic_press(self, 1)) return;              // ASK_CONFIRM: a vow question took it
    g_asceticAttackMenu = static_cast<uint8_t*>(self);
    bg_pick_press(self, edx, g_bgAttackTramp);
    g_asceticAttackMenu = nullptr;
}
static void __fastcall det_bgJump(void* self, void* edx) {
    if (ascetic_press(self, 2)) return;              // ASK_BACK (in the inventory jump grabs the item)
    bg_pick_press(self, edx, g_bgJumpTramp);
}
static void __fastcall det_bgDown(void* self, void* edx) {
    if (ascetic_press(self, 0)) return;              // ASK_SWITCH
    uint8_t* m = static_cast<uint8_t*>(self);
    if (m && bgp_on_grid(m) && *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY) == BGP_BOTTOM_ROW) {
        BgPick* st = bgpick_for(m);
        if (st->scroll < bgp_max_scroll(st->n)) {
            st->scroll++;
            *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY) = BGP_BOTTOM_ROW - 1;   // the stock move puts it back, with its sound
        }
    }
    g_bgDownTramp(self, edx);
}
static void __fastcall det_bgUp(void* self, void* edx) {
    if (ascetic_press(self, 0)) return;              // ASK_SWITCH
    uint8_t* m = static_cast<uint8_t*>(self);
    if (m && bgp_on_grid(m) && *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY) == BGP_TOP_ROW) {
        BgPick* st = bgpick_for(m);
        if (st->scroll > 0) {
            st->scroll--;
            *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY) = BGP_TOP_ROW + 1;
        }
    }
    g_bgUpTramp(self, edx);
}
// drawCustomizeMenu runs on the main thread only, so one saved state is enough.
static struct { uint8_t* menu; uint8_t* b0; uint8_t* e0; int sel0; int shift; } g_bgDraw;
static void __cdecl bg_draw_pre(uint8_t* m) {
    g_bgDraw.menu = nullptr;
    if (!m) return;
    BgPick* st = bgpick_for(m);
    uint8_t** v = reinterpret_cast<uint8_t**>(m + BGP_OFF_PM_LIST);
    int& sel = *reinterpret_cast<int*>(m + BGP_OFF_PM_SEL);
    g_bgDraw.menu = m; g_bgDraw.b0 = v[0]; g_bgDraw.e0 = v[1]; g_bgDraw.sel0 = sel; g_bgDraw.shift = -1;
    if (st->n <= BGP_SHOWN) return;
    const int sh = st->scroll * BGP_COLS;
    v[0] = g_bgDraw.b0 + sh * 2;
    if (v[1] > v[0] + BGP_SHOWN * 2) v[1] = v[0] + BGP_SHOWN * 2;
    sel = (sel >= sh && sel < sh + BGP_SHOWN) ? sel - sh : -1;
    g_bgDraw.shift = sh;
}
static void bg_rect(void* target, float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    struct Vtx { float x, y; uint8_t c[4]; float u, v; };   // sf::Vertex
    const Vtx q[4] = { { x, y, { r, g, b, a }, 0, 0 }, { x, y + h, { r, g, b, a }, 0, 0 },
                       { x + w, y, { r, g, b, a }, 0, 0 }, { x + w, y + h, { r, g, b, a }, 0, 0 } };
    reinterpret_cast<void (__thiscall*)(void*, const void*, size_t, int, const void*)>(g_base + BGP_RVA_RT_DRAW_VERTS)(
        target, q, 4, 4, reinterpret_cast<const void*>(g_base + BGP_RVA_RENDERSTATES));   // TriangleStrip, untextured
}
static void __cdecl bg_draw_post(uint8_t* m, float x, float y, void* target) {
    if (!m || g_bgDraw.menu != m) return;
    if (g_bgDraw.shift >= 0) {
        uint8_t** v = reinterpret_cast<uint8_t**>(m + BGP_OFF_PM_LIST);
        v[0] = g_bgDraw.b0; v[1] = g_bgDraw.e0;
        *reinterpret_cast<int*>(m + BGP_OFF_PM_SEL) = g_bgDraw.sel0;
    }
    g_bgDraw.menu = nullptr;
    const BgPick* st = bgpick_find(m);
    if (!st || st->n <= BGP_SHOWN || !target || m[BGP_OFF_PM_HIDE]) return;
    const int rows = bgp_rows(st->n), ms = bgp_max_scroll(st->n);
    const float gx = static_cast<float>(static_cast<int>(x + 9.f)), gy = static_cast<float>(static_cast<int>(y + 122.f));
    const float bx = gx + BGP_COLS * BGP_CELL + 1.f, by = gy + 1.f, bh = BGP_ROWS * BGP_CELL - 2.f;
    float th = bh * BGP_ROWS / rows;
    if (th < 6.f) th = 6.f;
    const float ty = by + (ms ? (bh - th) * st->scroll / ms : 0.f);
    bg_rect(target, bx, by, 2.f, bh, 40, 40, 40, 200);
    bg_rect(target, bx, ty, 2.f, th, 220, 220, 220, 255);
}
// The draw's "is cell edi the selected one" compares (`cmp [esi+0x33a8], edi`).
static int __cdecl bg_cell_selected(const uint8_t* m, int cell) {
    if (m && g_bgDraw.menu == m) {
        if (const BgPick* st = bgpick_find(m)) {
            const int idx = cell + (g_bgDraw.shift > 0 ? g_bgDraw.shift : 0);
            for (int i = 0; i < st->cnt; i++) if (st->sel[i] == idx) return 1;
            return 0;
        }
    }
    return m && *reinterpret_cast<const int*>(m + BGP_OFF_PM_SEL) == cell ? 1 : 0;
}
// The draw's icon frame for list entry edi (`movzx eax, byte [ecx+edi*2]; inc eax`): a background with
// its own icon gets that icon's frame code (see "Background picker icons"), other new types show the
// icon of the background they borrow it from.
static int bg_icon_own_frame(int type);
static void __fastcall bg_icon_set_frame(uint8_t* spr, void*, int frame);
static int __cdecl bg_icon_frame(const uint8_t* list, int i) {
    const int t = list[i * 2];
    const int own = bg_icon_own_frame(t);
    if (own >= 0) return own;
    const ModBg* b = mod_bg(t);
    return (b ? b->iconOf : t) + 1;
}
// drawCustomizeMenu(RenderTarget&) thiscall, the draw position in xmm2 (x) and xmm3 (y), ret 4.
static void* g_bgDrawTramp = nullptr;
__declspec(naked) static void det_bgDrawCustomize() {
    __asm {
        sub  esp, 0x24
        movdqu [esp], xmm2
        movdqu [esp+0x10], xmm3
        mov  [esp+0x20], ecx
        push ecx
        call bg_draw_pre
        add  esp, 4
        mov  ecx, [esp+0x20]
        movdqu xmm2, [esp]
        movdqu xmm3, [esp+0x10]
        push dword ptr [esp+0x28]      // the RenderTarget
        call dword ptr [g_bgDrawTramp]
        push dword ptr [esp+0x28]      // target
        push dword ptr [esp+0x14]      // y (xmm3's low float)
        push dword ptr [esp+0x08]      // x (xmm2's low float)
        push dword ptr [esp+0x2c]      // the menu
        call bg_draw_post
        add  esp, 0x10
        add  esp, 0x24
        ret  4
    }
}

// -- Extra picks to the host --
static bool bg_call_over(uintptr_t rva, int len, void* stub);   // (Stubs, below)
// Every player's lobby choices reach the game's server as Client::sendInputToServer's message: class (32
// bits), background type (32), tree count (8), the trees (8 each, from PlayerMenu+0x33bc, a vector<int>).
// The host's own players go the same way, to its local server. Extra picks ride in the tree list: while
// the message is written, the menu's tree vector points at a copy holding the trees, then BGX_MARK, then
// the extra background types. Server::onReceiveInput hands the list to PlayerMenu::setOptions, and the hook
// on that call cuts it at the marker (so the game sees only the trees) and keeps the extras for that menu.
// GameEngine::newGame then gives them to the player it builds from that menu (bg_newgame_player).
//   No tree is ever 0xFE (they're below 32). Extras are only sent to a host running this same build
// (g_bgHostOk), so an unmodded host never sees the marker. The count is 8 bits, so trees + 1 + extras stay
// at 255 or fewer.
static const uint8_t BGX_MARK = 0xFE;
static const size_t  BGP_OFF_PM_TREES = 0x33bc;   // vector<AffinityType> (begin, end, cap)
static int      g_bgSendBuf[256];
static uint8_t* g_bgSendMenu = nullptr;
static int*     g_bgSendSaved[2] = {};
static void drop_woodsman_trees(void* menu);      // (Random characters, below)
static void __cdecl bg_send_swap(uint8_t* m) {    // (main thread, inside sendInputToServer)
    g_bgSendMenu = nullptr;
    if (m && !bg_server_ours()) drop_woodsman_trees(m);   // an unmodded host can't build them
    if (!m || !bg_server_ours() || bg_max_picks() == 1) return;
    uint8_t ex[256];
    const int k = bg_menu_extras(m, ex);
    if (k < 1) return;
    int** v = reinterpret_cast<int**>(m + BGP_OFF_PM_TREES);
    int n = 0;
    for (int* it = v[0]; it && it < v[1] && n < 200; ++it) g_bgSendBuf[n++] = *it;
    g_bgSendBuf[n++] = BGX_MARK;
    for (int i = 0; i < k && n < 255; i++) g_bgSendBuf[n++] = ex[i];
    g_bgSendSaved[0] = v[0]; g_bgSendSaved[1] = v[1];
    v[0] = g_bgSendBuf; v[1] = g_bgSendBuf + n;
    g_bgSendMenu = m;
}
static void __cdecl bg_send_restore(uint8_t* m) {
    if (!g_bgSendMenu || g_bgSendMenu != m) return;
    int** v = reinterpret_cast<int**>(m + BGP_OFF_PM_TREES);
    v[0] = g_bgSendSaved[0]; v[1] = g_bgSendSaved[1];
    g_bgSendMenu = nullptr;
}
// Over `mov eax, [ebx+0x33c0]` (6 bytes), the tree count's read: ebx = the menu.
__declspec(naked) static void stub_bgSendSwap() {
    __asm {
        push eax
        push ecx
        push edx
        push ebx
        call bg_send_swap
        add  esp, 4
        pop  edx
        pop  ecx
        pop  eax
        mov  eax, dword ptr [ebx+0x33c0]
        ret
    }
}
// Over `mov byte ptr [ebp-4], 0; mov ebx, [ebp-0x14]` (7 bytes), right after the trees: ebx = the menu.
__declspec(naked) static void stub_bgSendRestore() {
    __asm {
        push eax
        push ecx
        push edx
        push ebx
        call bg_send_restore
        add  esp, 4
        pop  edx
        pop  ecx
        pop  eax
        mov  byte ptr [ebp-4], 0
        mov  ebx, dword ptr [ebp-0x14]
        ret
    }
}
struct BgRecv { const uint8_t* menu; BgMask extra; };
static BgRecv g_bgRecv[8];
static int    g_bgRecvNext = 0;
static void __cdecl bg_recv_strip(const uint8_t* menu, int** v) {   // (server thread)
    if (!menu || !v || !v[0]) return;
    BgMask extra = {};
    for (int* it = v[0]; it < v[1]; ++it) {
        if ((*it & 0xff) != BGX_MARK) continue;
        const int mx = g_maxBackgrounds;           // the host's limit rules (0 = none)
        int k = 0;
        for (int* x = it + 1; x < v[1] && (mx <= 0 || k < mx - 1); ++x, ++k) bgm_add(extra, *x & 0xff);
        v[1] = it;                                 // the game gets the trees only
        break;
    }
    AcquireSRWLockExclusive(&g_bgLock);
    BgRecv* e = nullptr;
    for (BgRecv& r : g_bgRecv) if (r.menu == menu) { e = &r; break; }
    if (!e) { e = &g_bgRecv[g_bgRecvNext]; g_bgRecvNext = (g_bgRecvNext + 1) % 8; }
    if (e->menu != menu || memcmp(&e->extra, &extra, sizeof extra) != 0) {
        int k = 0;
        for (int t = 0; t < 256; t++) if (bgm_has(extra, t)) k++;
        logmsg("[bgplus] server menu %p: %d extra backgrounds from its input", menu, k);
    }
    e->menu = menu; e->extra = extra;
    ReleaseSRWLockExclusive(&g_bgLock);
}
static bool bg_recv_mask(const uint8_t* menu, BgMask* out) {
    bool found = false;
    AcquireSRWLockShared(&g_bgLock);
    for (const BgRecv& r : g_bgRecv) if (r.menu == menu) { *out = r.extra; found = true; break; }
    ReleaseSRWLockShared(&g_bgLock);
    return found;
}
static uintptr_t g_bgSetOptionsVA = 0;
// Server::onReceiveInput's `call PlayerMenu::setOptions` (thiscall: class, background, trees&; ret 0xc).
__declspec(naked) static void thunk_bgRecvOptions() {
    __asm {
        push ecx
        push dword ptr [esp+0x10]      // the trees vector
        push ecx                       // the server's menu for that player
        call bg_recv_strip
        add  esp, 8
        pop  ecx
        jmp  dword ptr [g_bgSetOptionsVA]
    }
}
static void install_bg_send() {
    const uint8_t swapOld[6] = {0x8B, 0x83, 0xC0, 0x33, 0x00, 0x00};
    const uint8_t restOld[7] = {0xC6, 0x45, 0xFC, 0x00, 0x8B, 0x5D, 0xEC};
    const bool sw = memcmp(reinterpret_cast<const void*>(g_base + 0x0015c861), swapOld, 6) == 0
                 && memcmp(reinterpret_cast<const void*>(g_base + 0x0015c8c2), restOld, 7) == 0;
    bool sent = false;
    if (sw) sent = bg_call_over(0x0015c861, 6, (void*)&stub_bgSendSwap) && bg_call_over(0x0015c8c2, 7, (void*)&stub_bgSendRestore);
    g_bgSetOptionsVA = g_base + 0x0031e500;
    const bool rc = redirect_call(0x0036ce0d, g_bgSetOptionsVA, (void*)&thunk_bgRecvOptions);
    logmsg("[bgplus] extra picks to the host: send %s, receive %s", sent ? "ok" : "FAILED", rc ? "ok" : "FAILED");
}

// -- Every background's name, for the stats screen and the roll chat --
static const char* background_name(int t);   // (the roll chat, below)
// Appends sep and the name for each extra background the player has (not their own), in type order. Returns
// the new length.
static size_t bg_append_extras(const uint8_t* p, char* out, size_t cap, size_t n, const char* sep = ", ") {
    if (!p || !g_bgAny) return n;
    const int own = p[BGP_OFF_PLR_BG];
    for (int t = 1; t < 256 && n + 1 < cap; t++) {
        if (t == own || !player_has_bg(p, t)) continue;
        const int w = _snprintf_s(out + n, cap - n, _TRUNCATE, "%s%s", sep, background_name(t));
        if (w < 0) { n = strlen(out); break; }
        n += (size_t)w;
    }
    return n;
}
// PlayerMenu::drawStatsMenu's background line turns the player's name string (Player+0x828) into text.
// With extra picks it gets a string holding "Own\nExtra\nExtra" instead (the player's own name as the game
// wrote it, then the extras, one a line: the panel has room below for them). A read-only std::string the game never frees, cached per player.
struct BgFakeStr { char* ptr; char pad[12]; uint32_t size, cap; };   // MSVC std::string, heap form
static struct { const uint8_t* player; long gen; uint8_t own; BgFakeStr s; char buf[1024]; } g_bgStatsName[4];
static int g_bgStatsNext = 0;
static const void* __cdecl bg_stats_name(const uint8_t* nameStr) {
    if (!g_bgAny || !nameStr) return nameStr;
    const uint8_t* p = nameStr - (BGP_OFF_PLR_BG + 4);
    const long gen = g_bgGen;
    for (auto& c : g_bgStatsName)
        if (c.player == p && c.gen == gen && c.own == p[BGP_OFF_PLR_BG]) return c.s.size ? (const void*)&c.s : nameStr;
    auto& c = g_bgStatsName[g_bgStatsNext];
    g_bgStatsNext = (g_bgStatsNext + 1) % 4;
    c.player = p; c.gen = gen; c.own = p[BGP_OFF_PLR_BG]; c.s = {};
    const uint32_t size = *reinterpret_cast<const uint32_t*>(nameStr + 0x10);
    const uint32_t scap = *reinterpret_cast<const uint32_t*>(nameStr + 0x14);
    const char* data = scap >= 16 ? *reinterpret_cast<const char* const*>(nameStr) : reinterpret_cast<const char*>(nameStr);
    size_t n = size < sizeof c.buf - 1 ? size : sizeof c.buf - 1;
    memcpy(c.buf, data, n);
    c.buf[n] = 0;
    const size_t n2 = bg_append_extras(p, c.buf, sizeof c.buf, n, "\n");
    if (n2 == n) return nameStr;                   // no extras: the game's own string (size stays 0)
    c.s.ptr = c.buf; c.s.size = (uint32_t)n2; c.s.cap = (uint32_t)(sizeof c.buf - 1);
    return &c.s;
}
__declspec(naked) static void stub_bgStatsName() {   // over drawStatsMenu's `add edx, 0x828`
    __asm {
        add  edx, 0x828
        push eax
        push ecx
        push edx
        call bg_stats_name
        add  esp, 4
        mov  edx, eax
        pop  ecx
        pop  eax
        ret
    }
}

// -- Stubs --
// A stub saves eax, ecx, edx (and the flags for the loads) and xmm0-7, calls fn(arg1, arg2) (cdecl), and
// then: BGS_ZF sets ZF when fn returned 1, BGS_LOAD8 puts (fn ? imm : 0) in an 8-bit register with the
// flags kept, BGS_EAX puts fn's result in eax. It is reached by a `call` written over the site.
enum { BGS_ZF = 0, BGS_LOAD8 = 1, BGS_EAX = 2 };
static uint8_t* g_bgStubMem = nullptr;
static size_t   g_bgStubUsed = 0;
static uint8_t* bg_emit_stub(int mode, int arg1Reg, bool arg2Reg, uint32_t arg2, void* fn, int dest8, uint32_t imm) {
    if (!g_bgStubMem) g_bgStubMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_bgStubMem || g_bgStubUsed + 192 > 0x4000) return nullptr;
    uint8_t* const start = g_bgStubMem + g_bgStubUsed;
    uint8_t* p = start;
    auto b = [&](uint8_t x) { *p++ = x; };
    auto d = [&](uint32_t x) { memcpy(p, &x, 4); p += 4; };
    if (mode == BGS_LOAD8) b(0x9C);                               // pushfd
    b(0x50); b(0x51); b(0x52);                                    // push eax, ecx, edx
    b(0x81); b(0xEC); d(0x80);                                    // sub esp, 0x80
    for (int i = 0; i < 8; i++) { b(0xF3); b(0x0F); b(0x7F); b((uint8_t)(0x44 | (i << 3))); b(0x24); b((uint8_t)(i * 16)); }   // movdqu [esp+i*16], xmmi
    if (arg2Reg) b((uint8_t)(0x50 + arg2)); else { b(0x68); d(arg2); }   // push arg2
    b((uint8_t)(0x50 + arg1Reg));                                 // push arg1
    b(0xE8); d((uint32_t)(reinterpret_cast<uint8_t*>(fn) - (p + 4)));   // call fn
    b(0x83); b(0xC4); b(0x08);                                    // add esp, 8
    if (mode == BGS_ZF) { b(0x3C); b(0x01); }                     // cmp al, 1 (nothing below touches the flags)
    else if (mode == BGS_LOAD8) {
        b(0x0F); b(0xB6); b(0xC0);                                // movzx eax, al
        b(0xF7); b(0xD8);                                         // neg eax
        b(0x25); d(imm);                                          // and eax, imm
        if (dest8 == 3) { b(0x88); b(0xC3); }                     // mov bl, al
        else { b(0x88); b(0x84); b(0x24); d(dest8 == 0 ? 0x88u : dest8 == 1 ? 0x84u : 0x80u); }   // into the saved al/cl/dl
    } else { b(0x89); b(0x84); b(0x24); d(0x88); }                // mov [saved eax], eax
    for (int i = 0; i < 8; i++) { b(0xF3); b(0x0F); b(0x6F); b((uint8_t)(0x44 | (i << 3))); b(0x24); b((uint8_t)(i * 16)); }   // movdqu xmmi, [esp+i*16]
    b(0x8D); b(0xA4); b(0x24); d(0x80);                           // lea esp, [esp+0x80]
    b(0x5A); b(0x59); b(0x58);                                    // pop edx, ecx, eax
    if (mode == BGS_LOAD8) b(0x9D);                               // popfd
    b(0xC3);                                                      // ret
    g_bgStubUsed += (size_t)(p - start + 15) & ~(size_t)15;
    return start;
}
static bool bg_call_over(uintptr_t rva, int len, void* stub) {
    uint8_t* s = reinterpret_cast<uint8_t*>(g_base + rva);
    DWORD oldp;
    if (!stub || !VirtualProtect(s, len, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    s[0] = 0xE8;
    *reinterpret_cast<int32_t*>(s + 1) = static_cast<int32_t>(static_cast<uint8_t*>(stub) - (s + 5));
    for (int i = 5; i < len; i++) s[i] = 0x90;
    VirtualProtect(s, len, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), s, len);
    return true;
}
// Every `cmp byte ptr [reg+0x824], imm8` that tests a player's background, each followed (after
// instructions that leave the flags alone) by a jump, sete or cmovne on ZF.
static const uint32_t kBgCmpSites[] = {
    0x001000fd, 0x0010036b, 0x00100650,                          // Bonfire::step: Smith, Ascetic, Survivor
    0x001c2a57, 0x001c2cd0, 0x001c3aef,                          // loadNextLevel: Wanted, Merchant, Wisp Curse
    0x0020caf5,                                                  // Inventory::useItemAt: Ascetic
    0x002238f6, 0x002239b2,                                      // Item::getPotionStatusEffect: Snake Eater
    0x00224cda, 0x00224dcf, 0x002253d3,                          // Item::use: Potion Addict, Illiterate x2
    0x002c7e60,                                                  // Player::setLevel: Chaos
    0x002cf578,                                                  // Player::moveUp: Shackled
    0x002f8020, 0x002f8329,                                      // Player::doCollision: Mimic Whisperer
    0x002fb42b,                                                  // Player::hurt: Stoic
    0x0030370e,                                                  // Player::onWeaponDealtDamage: Blood
    0x00309dc8,                                                  // initializePlayer: Light
    0x0030ad2c, 0x0030b02b, 0x0030b4e3, 0x0030b6e3, 0x0030ba34,  // setStartingItems
    0x0030bb7a, 0x0030bc6c, 0x0030bd4d, 0x0030c327,
    0x0030ca3c, 0x0030ca5b, 0x0030ca78, 0x0030ca8e, 0x0030caaa,  // setStartingAttributes
    0x0030cac0, 0x0030cad2, 0x0030cae8, 0x0030cb04, 0x0030cb19,
    0x00380be7,                                                  // Shrine::useItem: Spell
    0x003c2624,                                                  // StatusEffect::startOrEndEffect: Stoic
};
// `mov r8, byte ptr [reg+0x824]`, the byte compared once later with this type.
static const struct { uint32_t rva; int type; } kBgLoadSites[] = {
    { 0x000c87e3, 10 },    // PetDog::quaff: Snake Eater
    { 0x002254a7, 3 },     // Item::use: Bookworm
    { 0x002d27cc, 1 },     // Player::attack: Strong
    { 0x0038193c, 0x1f },  // Shrine::hurt: Faithless Heathen
};
static void install_backgrounds_plus() {
    int cmpOk = 0, loadOk = 0;
    for (uint32_t rva : kBgCmpSites) {
        const uint8_t* s = reinterpret_cast<const uint8_t*>(g_base + rva);
        const int rm = s[1] & 7;
        if (s[0] != 0x80 || (s[1] & 0xF8) != 0xB8 || rm == 4 || s[2] != 0x24 || s[3] != 0x08 || s[4] || s[5]) {
            logmsg("[bgplus] background check %06x: unexpected bytes, skipped", rva);
            continue;
        }
        if (bg_call_over(rva, 7, bg_emit_stub(BGS_ZF, rm, false, s[6], (void*)&bg_check, 0, 0))) cmpOk++;
    }
    for (const auto& ls : kBgLoadSites) {
        const uint8_t* s = reinterpret_cast<const uint8_t*>(g_base + ls.rva);
        const int dest = (s[1] >> 3) & 7, base = s[1] & 7;
        if (s[0] != 0x8A || (s[1] & 0xC0) != 0x80 || base == 4 || dest > 3 || s[2] != 0x24 || s[3] != 0x08 || s[4] || s[5]) {
            logmsg("[bgplus] background load %06x: unexpected bytes, skipped", ls.rva);
            continue;
        }
        if (bg_call_over(ls.rva, 6, bg_emit_stub(BGS_LOAD8, base, false, (uint32_t)ls.type, (void*)&bg_check, dest, (uint32_t)ls.type))) loadOk++;
    }
    const uint8_t hb_pro[9] = {0x55, 0x8B, 0xEC, 0x8A, 0x81, 0x24, 0x08, 0x00, 0x00};
    const bool hb = install_detour(0x002fd0b0, (void*)&det_bgHaveBackground, 9, hb_pro, 9) != nullptr;
    logmsg("[bgplus] background checks %d/%d, loads %d/%d, haveBackground %s", cmpOk, (int)(sizeof kBgCmpSites / 4),
           loadOk, (int)(sizeof kBgLoadSites / sizeof kBgLoadSites[0]), hb ? "ok" : "FAILED");

    const uint8_t ip_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_bgInitTramp = install_detour(0x00309ac0, (void*)&det_bgInitPlayer, 5, ip_pro, 5);
    g_bgGetNewPlayerVA = g_base + BGP_RVA_GET_NEW_PLAYER;
    const bool ng = redirect_call(0x001c1d7a, g_bgGetNewPlayerVA, (void*)&thunk_bgNewGamePlayer);
    const bool lp = redirect_call(0x003085b4, g_bgGetNewPlayerVA, (void*)&thunk_bgLobbyPlayer);
    logmsg("[bgplus] initializePlayer %s, newGame picks %s, lobby picks %s", g_bgInitTramp ? "ok" : "FAILED",
           ng ? "ok" : "FAILED", lp ? "ok" : "FAILED");

    g_bgAttackTramp = reinterpret_cast<pmVoid_t>(install_detour(0x0031c110, (void*)&det_bgAttack, 5, ip_pro, 5));
    g_bgJumpTramp   = reinterpret_cast<pmVoid_t>(install_detour(0x0031c7b0, (void*)&det_bgJump, 5, ip_pro, 5));
    g_bgUpTramp     = reinterpret_cast<pmVoid_t>(install_detour(0x0031bac0, (void*)&det_bgUp, 5, ip_pro, 5));
    g_bgDownTramp   = reinterpret_cast<pmVoid_t>(install_detour(0x0031bde0, (void*)&det_bgDown, 5, ip_pro, 5));
    const uint8_t dc_pro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};
    g_bgDrawTramp = install_detour(0x00312fb0, (void*)&det_bgDrawCustomize, 6, dc_pro, 6);
    const uint8_t selCmp[6] = {0x39, 0xBE, 0xA8, 0x33, 0x00, 0x00};   // cmp [esi+0x33a8], edi
    int selOk = 0;
    static const uintptr_t kSelCmps[] = { 0x00313d65, 0x00313ee6 };
    for (uintptr_t rva : kSelCmps) {
        if (memcmp(reinterpret_cast<const void*>(g_base + rva), selCmp, 6) != 0) { logmsg("[bgplus] picker compare %06x: unexpected bytes", (unsigned)rva); continue; }
        if (bg_call_over(rva, 6, bg_emit_stub(BGS_ZF, 6, true, 7, (void*)&bg_cell_selected, 0, 0))) selOk++;   // (esi, edi)
    }
    const uint8_t iconLoad[5] = {0x0F, 0xB6, 0x04, 0x79, 0x40};       // movzx eax, byte [ecx+edi*2]; inc eax
    bool icon = false;
    if (memcmp(reinterpret_cast<const void*>(g_base + 0x00313d37), iconLoad, 5) == 0)
        icon = bg_call_over(0x00313d37, 5, bg_emit_stub(BGS_EAX, 1, true, 7, (void*)&bg_icon_frame, 0, 0));   // (ecx, edi)
    // The cell's setFrame (on the icon sprite, PlayerMenu+0x1cc4) swaps in the mod's own icon textures.
    const bool iconTex = redirect_call(0x00313d46, g_base + 0x003b9c20, (void*)&bg_icon_set_frame);
    logmsg("[bgplus] own background icons %s", iconTex ? "ok" : "FAILED");
    const uint8_t statsName[6] = {0x81, 0xC2, 0x28, 0x08, 0x00, 0x00};   // drawStatsMenu: add edx, 0x828
    const bool stats = memcmp(reinterpret_cast<const void*>(g_base + 0x0031718c), statsName, 6) == 0
                       && bg_call_over(0x0031718c, 6, (void*)&stub_bgStatsName);
    logmsg("[bgplus] stats screen names %s", stats ? "ok" : "FAILED");
    install_bg_send();
    install_bg_new();
    logmsg("[bgplus] picker attack %s jump %s up %s down %s draw %s, compares %d/2, icon %s",
           g_bgAttackTramp ? "ok" : "FAILED", g_bgJumpTramp ? "ok" : "FAILED", g_bgUpTramp ? "ok" : "FAILED", g_bgDownTramp ? "ok" : "FAILED",
           g_bgDrawTramp ? "ok" : "FAILED", selOk, icon ? "ok" : "FAILED");
}

// ---- Wisp Curse: force the floor effect without anyone having the background ----
// GameEngine::loadNextLevel computes, every floor, a local "wisp curse active" flag by scanning
// all players for background 12 (Player+0x824) and storing the result to GameEngine+0x2f0. The
// init store `mov byte[ebp-0x8d],0` (RVA 0x1c3adb, 7 bytes) seeds that flag to 0 before the scan.
// We replace it: write g_forceWispCurse instead of 0. Off -> 0 (vanilla: a real cursed player can
// still trigger it). On -> 1, which makes +0x2f0=1 AND takes the curse-setup branch for everyone.
// Because the HOST's authoritative Server GameEngine runs this same function, forcing it there makes
// the cursed floor generate + net-sync to all clients -- host-only, no client mod (like the loop).
static const uintptr_t RVA_WISP_INIT_FLAG = 0x001c3adb;  // mov byte[ebp-0x8d],0  (C6 85 73 FF FF FF 00)
static uintptr_t g_wispResume = 0;                       // = g_base + 0x1c3ae2 (next instr, `test edx,edx`)
// Reload the ini FIRST so a lobby toggle takes effect on the very next floor generated. (The
// existing reload happens later in loadNextLevel, after this flag is seeded -> would lag one floor.)
static char __cdecl wisp_force_value() {
    reload_if_ini_changed();
    return g_forceWispCurse ? 1 : 0;
}
__declspec(naked) static void det_wispForce() {
    __asm {
        pushad                                 // preserve the live frame regs (edx = player count, etc.)
        call wisp_force_value                  // al = current force flag (reloads ini)
        mov  byte ptr [ebp-0x8d], al           // seed the flag (ebp = loadNextLevel's live frame)
        popad
        jmp  dword ptr [g_wispResume]           // skip the original init store, resume after it
    }
}

// ---- Wisp Curse: damage per hit -------------------------------------------
// Wisp::initializeStats gives a curse wisp (type 1) a damage range of 1000..9999 (+0x514 / +0x518), and
// Wisp::doCollision rolls min + rand % (max - min) + Unit::damage (+0x218) for each hit. We hook the two
// loads of that range (RVA 0x40bf3c, 12 bytes). For a curse wisp we load min = target - damage and
// max = min + 1, so the roll comes out at exactly target = g_wispDamage + g_wispDamagePerLoop * loops
// completed this run. Other wisp types keep their own range.
// eax holds the random number at this point and the next instructions are cdq / idiv, so only esi and
// ecx may change.
static const uintptr_t RVA_WISP_DMG_ROLL = 0x0040bf3c;  // mov esi,[edi+0x514]; mov ecx,[edi+0x518]
static uintptr_t g_wispDmgResume = 0;                   // = g_base + 0x40bf48 (cdq)
__declspec(naked) static void det_wispDamage() {
    __asm {
        mov  esi, dword ptr [edi+0x514]
        mov  ecx, dword ptr [edi+0x518]
        cmp  dword ptr [edi+0x528], 1          // WISP_TYPE_CURSE
        jne  done
        cmp  byte ptr [g_cfgVanilla], 0        // an unmodded host: the game's own roll
        jne  done
        mov  esi, g_wispDamagePerLoop
        imul esi, g_loopCount                  // + per-loop bonus for each loop completed this run
        add  esi, g_wispDamage
        sub  esi, dword ptr [edi+0x218]        // the roll adds Unit::damage back
        lea  ecx, [esi+1]                      // rand % 1 = 0
    done:
        jmp  dword ptr [g_wispDmgResume]
    }
}

// ---- Wisp Curse: light net sync ------------------------------------------
// The curse puts one wisp (Wisp type 1, +0x528) in every room of the floor, 50+ on a big one. Their path
// is fixed: Wisp::step sets vx = -0.6, vy = sin(frame * 0.0125) * 0.5 (frame = +0x51c, bumped first),
// wraps x to the right edge once the wisp is fully off the left one, then moves. But the host still sends
// each one every snapshot: x, y, vx, vy (EntityState +0x08..+0x14, Wisp+0x5c..+0x68 in its cached state at
// Wisp+0x54) change every frame, about 20 bytes per wisp per snapshot per client, against 12 bits for an
// unchanged entity (Snapshot::writeDeltaEntity).
//   Host (Wisp::getEntityState): the position only goes out as a keyframe, once a second or the moment
// something the path doesn't cover happens (hp or flags change, death, stun +0x19a, slow +0x214). Between
// keyframes the cached state keeps the keyframe's values, so the delta is empty. The keyframe's frame
// number rides in EntityState +0x20 (frame + 1, 0 = vanilla), a 32-bit field type 1 never uses.
//   Client (Wisp::setEntityState / Wisp::interpolate): a new keyframe sets the position and the frame
// counter. Any other state leaves the position alone, and interpolate runs the host's own path (the same
// math and the game's own sinf) instead of coasting on the last velocity. Hits and damage are untouched.
//   Every lobby member needs this same version: a client without it would see the wisps jump once a
// second. The host checks the members' vultra_ver and falls back to vanilla (+0x20 = 0) otherwise.
static const uintptr_t RVA_WISP_GET_STATE   = 0x0040c810;  // Wisp::getEntityState (thiscall, returns EntityState*)
static const uintptr_t RVA_WISP_SET_STATE   = 0x0040c9c0;  // Wisp::setEntityState (thiscall, const EntityState*)
static const uintptr_t RVA_WISP_INTERPOLATE = 0x0040cc20;  // Wisp::interpolate (thiscall), the client's per-frame step
static const uintptr_t RVA_GAME_SINF        = 0x0001cab0;  // the game's sinf (xmm0 in, xmm0 out)
static const int WISP_TYPE_CURSE      = 1;
static const int WISP_KEYFRAME_FRAMES = 60;
typedef uint8_t* (__fastcall *wispGetState_t)(void* self, void* edx);
typedef void     (__fastcall *wispSetState_t)(void* self, void* edx, const uint8_t* st);
typedef void     (__fastcall *wispInterp_t)(void* self, void* edx);
static wispGetState_t g_wispGetStateTramp = nullptr;
static wispSetState_t g_wispSetStateTramp = nullptr;
static wispInterp_t   g_wispInterpTramp   = nullptr;
static uintptr_t      g_gameSinf = 0;
static volatile bool  g_wispLiteOff = false;    // test harness `wisp_lite off`: host syncs every frame (vanilla)
static volatile LONG  g_wispDriftLog = 0;       // test harness `wisp_drift <n>`: log the next n keyframes' drift
template <typename T> static inline T& wf(uint8_t* p, size_t off) { return *reinterpret_cast<T*>(p + off); }

// cdecl float return goes back in st0, so the caller treats every xmm register as clobbered.
__declspec(naked) static float __cdecl game_sinf(float) {
    __asm {
        movss xmm0, dword ptr [esp + 4]
        call  dword ptr [g_gameSinf]
        movss dword ptr [esp + 4], xmm0
        fld   dword ptr [esp + 4]
        ret
    }
}

// Host: does every other lobby member run this VUltra version? No lobby (single player, direct IP) counts
// as yes. Rechecked at most twice a second, so a player joining or leaving flips it within half a second.
static bool wisp_peers_modded() {
    static ULONGLONG last = 0;
    static bool cached = true;
    const ULONGLONG now = GetTickCount64();
    if (last && now - last < 500) return cached;
    last = now;
    const uint64_t lobby = g_hostLobby;
    void* m = lobby_mm(lobby);
    bool ok = true;
    if (m) {
        const uint64_t owner = g_sl.owner(m, lobby);
        const int n = g_sl.numMembers(m, lobby);
        for (int i = 0; i < n && ok; i++) {
            const uint64_t id = g_sl.memberAt(m, lobby, i);
            if (id == owner) continue;
            const char* v = g_sl.getMember(m, lobby, id, "vultra_ver");
            ok = vultra_compat(v);
        }
    }
    if (ok != cached) logmsg("[wisp] light net sync %s", ok ? "on (every player has this version)" : "off (a player lacks this version)");
    cached = ok;
    return ok;
}

static uint8_t* __fastcall det_wispGetState(void* self, void* edx) {
    uint8_t* w = static_cast<uint8_t*>(self);
    uint8_t prevPos[16];
    memcpy(prevPos, w + 0x5c, sizeof(prevPos));            // last state's x, y, vx, vy
    const int32_t  prevKey   = wf<int32_t>(w, 0x74);       // last state's +0x20
    const uint32_t prevFlags = wf<uint32_t>(w, 0x6c);
    const int32_t  prevHp    = wf<int32_t>(w, 0x90);
    uint8_t* st = g_wispGetStateTramp(self, edx);
    if (wf<int32_t>(w, 0x528) != WISP_TYPE_CURSE) return st;
    if (g_wispLiteOff || !g_wispSetStateTramp || !g_wispInterpTramp || !wisp_peers_modded()) { wf<int32_t>(w, 0x74) = 0; return st; }
    const int32_t key = wf<int32_t>(w, 0x51c) + 1;
    const bool fresh = prevKey == 0 || key < prevKey || key - prevKey >= WISP_KEYFRAME_FRAMES
                    || wf<uint32_t>(w, 0x6c) != prevFlags || wf<int32_t>(w, 0x90) != prevHp
                    || w[0x148] || w[0x19a] || w[0x214] || w[0x364];
    if (fresh) {
        wf<int32_t>(w, 0x74) = key;
    } else {
        memcpy(w + 0x5c, prevPos, sizeof(prevPos));
        wf<int32_t>(w, 0x74) = prevKey;
    }
    return st;
}

// Client. Wisp+0x360 (zeroed by the constructor, read by nothing) holds the last keyframe applied.
static void __fastcall det_wispSetState(void* self, void* edx, const uint8_t* st) {
    uint8_t* w = static_cast<uint8_t*>(self);
    uint8_t keep[16];
    memcpy(keep, w + 0xac, sizeof(keep));                  // x, y, vx, vy
    g_wispSetStateTramp(self, edx, st);
    if (!st || !g_wispInterpTramp || wf<int32_t>(w, 0x528) != WISP_TYPE_CURSE) return;
    const int32_t key = *reinterpret_cast<const int32_t*>(st + 0x20);
    int32_t& applied = wf<int32_t>(w, 0x360);
    if (key == 0) { applied = 0; return; }                 // the host syncs every frame (vanilla)
    if (key == applied) { memcpy(w + 0xac, keep, sizeof(keep)); return; }
    if (applied && g_wispDriftLog > 0 && InterlockedDecrement(&g_wispDriftLog) >= 0) {
        // Where our own path had the wisp vs the keyframe, and how many frames apart the two counters were.
        const float* k = reinterpret_cast<const float*>(keep);
        logmsg("[wisp] keyframe %d: client frame %d, ours (%.3f,%.3f) host (%.3f,%.3f)", key - 1,
               wf<int32_t>(w, 0x51c), k[0], k[1], wf<float>(w, 0xac), wf<float>(w, 0xb0));
    }
    applied = key;
    wf<int32_t>(w, 0x51c) = key - 1;
}

static void __fastcall det_wispInterp(void* self, void* edx) {
    uint8_t* w = static_cast<uint8_t*>(self);
    if (wf<int32_t>(w, 0x528) == WISP_TYPE_CURSE && wf<int32_t>(w, 0x360) != 0
        && !w[0x148] && !w[0x364] && !w[0x19a] && !w[0x214]) {
        // Wisp::step's type-1 branch. interpolate then bumps the frame and adds vx, vy.
        float& x = wf<float>(w, 0xac);
        if (0.0f > wf<float>(w, 0xc0) + x) {
            uint8_t* level = wf<uint8_t*>(w, 0x1a0);
            if (level) x = static_cast<float>(wf<int32_t>(level, 0x9c) << 4);
        }
        wf<float>(w, 0xb4) = -0.6f;
        wf<float>(w, 0xb8) = game_sinf(static_cast<float>(wf<int32_t>(w, 0x51c) + 1) * 0.0125f) * 0.5f;
    }
    g_wispInterpTramp(self, edx);
}

// ---- Caged-fairy mode: Default / None / All levels / One in first biome --
// LevelGenerator::generateTreasure gates the FairyCage spawn on the floor index:
// `mov eax,[ebx+0xa4]; cmp eax,1/4/7/0xa` (0-based floors 1,4,7,10 = the 2nd floor of each
// biome) -> sets a biome index (ecx 0..3 = Caves/Forest/Catacombs/Rift, which picks the fairy
// TYPE) -> per-biome dedup `test [eax],edx; jne skip` @0x29423f -> `call FairyCage @0x5b9fb0`.
// Two hooks implement the modes:
//   (A) det_fairyMode replaces the floor load and rewrites eax (the value fed to the cmp chain):
//       1 None -> eax=-1 (matches nothing -> skip);
//       2 All  -> map the REAL floor to its biome's representative value 1/4/7/10 (floor/3) so
//                 every floor spawns ITS OWN biome's fairy (Caves in caves, Forest in forest...);
//                 floor 12 (boss) -> none. (Forcing eax=1 would put the Caves fairy everywhere.)
//       3 First -> spawn only on Caves' 2nd floor (real floor 1); every other floor -> skip;
//       0 Default -> real floor (vanilla: 1/4/7/10, each biome's own fairy, one each).
//   (B) det_fairyDedup replaces the dedup `jne skip`: in All mode always fall through to spawn (so
//       the once-per-biome bit can't block later floors of the SAME biome); otherwise behave exactly
//       like the original jne (preserving the test's flags). Default/None/First are vanilla-dedup.
static const uintptr_t RVA_FAIRY_FLOOR_LOAD = 0x002941ec;  // mov eax,[ebx+0xa4]  (8B 83 A4 00 00 00)
static const uintptr_t RVA_FAIRY_DEDUP_JNE  = 0x0029423f;  // jne 0x69457d        (0F 85 38 03 00 00)
static uintptr_t g_fairyResume    = 0;                     // = g_base + 0x2941f2 (cmp eax,1)
static uintptr_t g_fairyDedupFall = 0;                     // = g_base + 0x294245 (continue -> spawn)
static uintptr_t g_fairyDedupSkip = 0;                     // = g_base + 0x29457d (skip / no spawn)
__declspec(naked) static void det_fairyMode() {
    __asm {
        mov  eax, dword ptr [ebx+0xa4]         // vanilla: eax = real floor index
        cmp  dword ptr [g_fairyMode], 1
        je   fm_none
        cmp  dword ptr [g_fairyMode], 2
        je   fm_all
        cmp  dword ptr [g_fairyMode], 3
        je   fm_first
        jmp  fm_done                           // Default(0) -> real floor
    fm_none:
        mov  eax, -1                           // None -> matches none of 1/4/7/10 -> no fairy
        jmp  fm_done
    fm_first:
        cmp  eax, 1                            // First -> only Caves' 2nd floor (real floor 1)
        je   fm_done                           //   eax already 1 -> Caves fairy
        mov  eax, -1                           //   any other floor -> skip
        jmp  fm_done
    fm_all:                                    // map real floor -> its biome's value (1/4/7/10)
        cmp  eax, 3
        jl   fm_a0                             // 0,1,2  -> Caves
        cmp  eax, 6
        jl   fm_a1                             // 3,4,5  -> Forest
        cmp  eax, 9
        jl   fm_a2                             // 6,7,8  -> Catacombs
        cmp  eax, 12
        jl   fm_a3                             // 9,10,11-> Rift
        mov  eax, -1                           // 12+ (final boss) -> no fairy
        jmp  fm_done
    fm_a0:
        mov  eax, 1
        jmp  fm_done
    fm_a1:
        mov  eax, 4
        jmp  fm_done
    fm_a2:
        mov  eax, 7
        jmp  fm_done
    fm_a3:
        mov  eax, 10
    fm_done:
        jmp  dword ptr [g_fairyResume]
    }
}
__declspec(naked) static void det_fairyDedup() {
    __asm {
        // ZF here = result of the preceding `test [eax],edx` (bit set => ZF=0 => original skips).
        pushfd                                 // preserve the test's flags
        cmp  dword ptr [g_fairyMode], 2        // All? (clobbers flags)
        jne  fd_orig
        add  esp, 4                            // All: drop saved flags, always spawn
        jmp  dword ptr [g_fairyDedupFall]
    fd_orig:
        popfd                                  // restore the test's flags
        jne  fd_skip                           // original: bit already set -> skip
        jmp  dword ptr [g_fairyDedupFall]      // bit clear -> spawn
    fd_skip:
        jmp  dword ptr [g_fairyDedupSkip]
    }
}

// ---- Fairy blessing stacking: +5 max HP per FAIRY, not per biome ----------
// Vanilla records a rescued fairy as a single BIT keyed by FairyType (0..3) in the level's
// collected-types set (Level+0xc8). When you rest at the campfire, Bonfire::step popcounts that
// set into Bonfire+0x53c, and the rest bonus = (count + 4) * 5 (so 4 biomes = +20). Because it's a
// 4-bit set, a 2nd same-biome fairy re-sets an already-set bit and adds nothing.
//   Fix (host-authoritative: both sites run in the game sim, so unmodded clients get it too):
//   (A) det_fairyBlessMark counts EVERY fairy that finishes its campfire blessing (one-shot on the
//       finishedAnimating 0->1 edge) into g_fairyBlessCount.
//   (B) det_bonfireBless overrides the popcount the rest-bonus reads with that true per-fairy count
//       (max of the accumulator and the vanilla popcount).
//   Reset: g_fairyBlessCount is cleared per RUN in the GameEngine::newGame hook (wlog_newGame) and per
//   LOOP in loop_prep_core. It is NOT reset on an empty bonfire read -- an earlier version did that
//   ("popcount 0 == fresh run") but it broke multiplayer: in MP the bonfire is read with popcount 0
//   constantly (an empty/mirror read every frame), which kept nuking the accumulator so same-biome
//   fairies never stacked. An empty read now just yields no bonus for that read and leaves the count
//   intact.
static const uintptr_t RVA_FAIRY_BLESS_MARK   = 0x001b782f;  // mov byte[edi+0x33c],1 (Fairy finishedAnimating) 7 bytes
static const uintptr_t RVA_BONFIRE_BLESS_LOAD = 0x0010062f;  // mov eax,[edi+0x53c]  (Bonfire bless popcount) 6 bytes
static uintptr_t g_fairyBlessResume   = 0;   // = g_base + 0x001b7836 (after the stolen mov)
static uintptr_t g_bonfireBlessResume = 0;   // = g_base + 0x00100635 (after the stolen mov)

static void __cdecl fairy_bless_oneshot(void* fairy) {
    if (!g_fairyStack || !fairy) return;
    if (*((uint8_t*)fairy + 0x33c) == 0)            // finishedAnimating still 0 => first completion
        InterlockedIncrement(&g_fairyBlessCount);
}
__declspec(naked) static void det_fairyBlessMark() {
    __asm {
        pushad
        push edi                                    // Fairy* (this)
        call fairy_bless_oneshot
        add  esp, 4
        popad
        mov  byte ptr [edi+0x33c], 1                // stolen write (finishedAnimating = 1)
        jmp  dword ptr [g_fairyBlessResume]
    }
}
static int __cdecl bonfire_bless_count(void* bonfire) {
    int vanilla = *(int*)((uint8_t*)bonfire + 0x53c);
    if (!g_fairyStack) return vanilla;              // feature off: vanilla popcount (no change)
    // An empty bonfire read (popcount 0) means no bonus FOR THIS read -- but do NOT reset the
    // accumulator here. In multiplayer the bonfire is read with popcount 0 constantly (an empty/mirror
    // read every frame), which previously kept nuking g_fairyBlessCount so stacks never grew. The
    // run-start reset now lives in the GameEngine::newGame hook (and loop_prep_core for loops).
    if (vanilla == 0) return 0;
    int total = (int)g_fairyBlessCount;
    return total > vanilla ? total : vanilla;       // +5 per fairy (>= the distinct-biome popcount)
}
__declspec(naked) static void det_bonfireBless() {
    __asm {
        push edi                                    // Bonfire* (this); cdecl preserves edi
        call bonfire_bless_count                    // eax = count to use
        add  esp, 4
        jmp  dword ptr [g_bonfireBlessResume]
    }
}

// Configurable per-fairy heal amount. Vanilla computes the rest bonus as (count + 4) * 5: across all
// branches (campfire/character variants) the per-fairy term is exactly count*5, with +4 giving the
// base 20. We hook right AFTER the *5 multiply (where ecx = final bonus, eax = count) and add
// count*(g_fairyHeal - 5), turning the per-fairy amount into g_fairyHeal while leaving the base 20
// (and the branch variants) untouched. At the default of 5 the delta is 0 -> bit-for-bit vanilla.
// The stolen 7-byte cmp is re-run last so its flags drive the downstream je correctly.
static const uintptr_t RVA_BONFIRE_HEAL = 0x0010065d;  // cmp byte[esi+0x808],0  (after the bless *5) 7 bytes
static uintptr_t g_bonfireHealResume = 0;              // = g_base + 0x00100664 (the mov [ebp-0x20],ecx)
__declspec(naked) static void det_bonfireHeal() {
    __asm {
        push edx
        mov  edx, g_fairyHealDelta                  // edx = g_fairyHeal - 5 (may be negative)
        imul edx, eax                               // edx = count * delta
        add  ecx, edx                               // ecx = base + count*5 + count*delta = base + count*heal
        pop  edx
        cmp  byte ptr [esi+0x808], 0                // stolen cmp (sets flags for the downstream je)
        jmp  dword ptr [g_bonfireHealResume]
    }
}

// ---- Co-op portal fix: let any player use a placed portal -----------------
// The Portal spellbook places two networked SpellEntities: SPELL_PORTAL_ENTRANCE(2) and
// SPELL_PORTAL(1). SpellEntity::enterPortal teleports the entering entity to the EXIT, reading the
// destination from the CASTING player's fields Player.portal(+0x7878) and Player.portalEntrance
// (+0x7880). Those two Player fields are NOT network-synced (absent from Snapshot::writeDeltaEntity),
// so on every machine except the caster's they are null. enterPortal then takes its "no destination"
// branch: it still swaps the portal art (a replicated entity-state toggle) but skips the move. Net
// result the player reported: only the caster teleports; for everyone else the art flips but nobody
// moves.
//   Both portal endpoints ARE replicated (the SpellEntity ctor sets Entity.networked=1) and each one
// resolves its owner pointer (+0x218) on every machine. So on whatever machine runs the teleport we
// can rebuild the missing link from the live entity list: scan Level.entities for the two portal
// SpellEntities owned by this portal's owner and borrow them into owner.portal / owner.portalEntrance
// just for the duration of the original call, then restore. The borrow uses raw pointers and touches
// no refcounts: the entities are kept alive by the level's own strong references, and stock
// enterPortal makes its own ref-counted copies of the link while it runs. With the link present the
// unmodified enterPortal teleports whoever entered, on host and client alike. Both players need the
// mod (the teleport runs authoritatively on the host AND is predicted on the entering client).
// g_lastServerStep is defined earlier (host settings sync reads it too).
static const uintptr_t RVA_ENTER_PORTAL    = 0x003a48a0;  // SpellEntity::enterPortal(shared_ptr<Entity>)
static const uintptr_t RVA_SPELLENTITY_VFT = 0x0071ef58;  // ??_7SpellEntity@@6B@ (identifies a SpellEntity)
static const size_t OFF_ENT_OWNER        = 0x218;   // SpellEntity owner shared_ptr (raw ptr; ctrl at +0x21c)
static const size_t OFF_ENT_SPELLTYPE    = 0x224;   // SpellEntity::SpellType (1=PORTAL exit, 2=PORTAL_ENTRANCE)
static const size_t OFF_ENT_LEVEL        = 0x1a0;   // Entity::level (Level*)
static const size_t OFF_PLAYER_PORTAL    = 0x7878;  // Player.portal          shared_ptr<SpellEntity> (the exit)
static const size_t OFF_PLAYER_PORTALENT = 0x7880;  // Player.portalEntrance  shared_ptr<SpellEntity> (the entrance)
static const size_t OFF_LEVEL_ENTITIES   = 0xfd0;   // Level.entities  vector<shared_ptr<Entity>> (8-byte elems)
static const int SPELLTYPE_PORTAL          = 1;     // the EXIT endpoint
static const int SPELLTYPE_PORTAL_ENTRANCE = 2;     // the ENTRANCE endpoint
// g_portalCoop is declared up with the other [multiplayer] flags (load_config reads it before here).

typedef void (__fastcall *enterPortal_t)(void* self, void* edx, void* spPtr, void* spCtrl);
static enterPortal_t g_enterPortalTramp = nullptr;

// The Player link slots we temporarily filled, so we can put them back after the stock call.
struct PortalBorrow { void** slot[2]; void* saved[2][2]; int n; };

static bool portal_link_borrow(void* self, PortalBorrow* b) {
    b->n = 0;
    if (!g_portalCoop || !self) return false;
    uint8_t* ent = reinterpret_cast<uint8_t*>(self);
    void* spellVft = reinterpret_cast<void*>(g_base + RVA_SPELLENTITY_VFT);
    if (*reinterpret_cast<void**>(ent) != spellVft) return false;            // not a SpellEntity
    uint8_t* owner = *reinterpret_cast<uint8_t**>(ent + OFF_ENT_OWNER);
    if (!owner) return false;
    void** pPortal   = reinterpret_cast<void**>(owner + OFF_PLAYER_PORTAL);     // {ptr, ctrl}
    void** pEntrance = reinterpret_cast<void**>(owner + OFF_PLAYER_PORTALENT);  // {ptr, ctrl}
    if (pPortal[0] && pEntrance[0]) return false;   // already linked (caster's machine): nothing to do
    uint8_t* level = *reinterpret_cast<uint8_t**>(ent + OFF_ENT_LEVEL);
    if (!level) return false;
    // Level::entities (+0xfd0) is a POINTER to a std::vector<shared_ptr<Entity>> (12 bytes: begin/end/cap),
    // NOT an inline vector. Dereference once to reach the vector, then read begin/end.
    uint8_t* entvec = *reinterpret_cast<uint8_t**>(level + OFF_LEVEL_ENTITIES);
    if (!entvec) return false;
    void** vbegin = *reinterpret_cast<void***>(entvec + 0);
    void** vend   = *reinterpret_cast<void***>(entvec + 4);
    if (!vbegin || vend < vbegin) return false;
    void* exitPtr = nullptr, *exitCtrl = nullptr, *entrPtr = nullptr, *entrCtrl = nullptr;
    for (void** it = vbegin; it < vend; it += 2) {       // 8-byte shared_ptr elements: {raw, ctrl}
        uint8_t* e = reinterpret_cast<uint8_t*>(it[0]);
        if (!e) continue;
        if (*reinterpret_cast<void**>(e) != spellVft) continue;                 // SpellEntity only
        if (*reinterpret_cast<void**>(e + OFF_ENT_OWNER) != owner) continue;    // same caster
        int type = *reinterpret_cast<int*>(e + OFF_ENT_SPELLTYPE);
        if      (type == SPELLTYPE_PORTAL)          { exitPtr = it[0]; exitCtrl = it[1]; }
        else if (type == SPELLTYPE_PORTAL_ENTRANCE) { entrPtr = it[0]; entrCtrl = it[1]; }
    }
    if (!pPortal[0] && exitPtr) {
        b->slot[b->n] = pPortal;   b->saved[b->n][0] = pPortal[0];   b->saved[b->n][1] = pPortal[1];
        pPortal[0] = exitPtr;      pPortal[1] = exitCtrl;            b->n++;
    }
    if (!pEntrance[0] && entrPtr) {
        b->slot[b->n] = pEntrance; b->saved[b->n][0] = pEntrance[0]; b->saved[b->n][1] = pEntrance[1];
        pEntrance[0] = entrPtr;    pEntrance[1] = entrCtrl;          b->n++;
    }
    return b->n > 0;
}
static void portal_link_restore(PortalBorrow* b) {
    for (int i = 0; i < b->n; i++) { b->slot[i][0] = b->saved[i][0]; b->slot[i][1] = b->saved[i][1]; }
    b->n = 0;
}
// Swap the {x,y} positions of the two portal endpoints (mirrors the caster-only owner-branch swap in
// stock enterPortal). Entity position is at +0xac (x) / +0xb0 (y).
static void portal_swap_positions(void* a, void* c) {
    if (!a || !c || a == c) return;
    float* ax = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(a) + 0xac);  // x
    float* ay = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(a) + 0xb0);  // y
    float* cx = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(c) + 0xac);
    float* cy = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(c) + 0xb0);
    float t;
    t = *ax; *ax = *cx; *cx = t;
    t = *ay; *ay = *cy; *cy = t;
}
// Pre-hook: supply the missing entrance<->exit link (when this isn't the caster's machine), run the
// stock teleport, then put the borrowed Player fields back. A rare same-owner concurrent use (server
// thread + main thread) can null the borrow mid-call: the worst case is one missed teleport, retried
// on the next press. No refcounts are touched, so the borrowed entities can never be freed underneath.
//
// Stock enterPortal only swaps the entrance<->exit positions when the CASTER uses the portal (owner
// branch); a teammate just teleports. To keep co-op behaviour identical to solo, when a teammate uses
// the portal we perform that swap ourselves -- but only on the MP HOST (the portals are host-owned, so
// the swap must be authoritative to sync to everyone) and only once per use (a short per-portal cooldown
// absorbs the collision-driven repeat calls while the player still overlaps).
static void* g_lastSwapPortal = nullptr;
static DWORD g_lastSwapTime   = 0;
static void __fastcall det_enterPortal(void* self, void* edx, void* spPtr, void* spCtrl) {
    if (!g_enterPortalTramp) return;
    PortalBorrow b;
    bool borrowed = portal_link_borrow(self, &b);
    // Capture the two endpoints + the teammate/host decision while the link is valid (borrow filled it).
    uint8_t* owner = self ? *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(self) + OFF_ENT_OWNER) : nullptr;
    bool teammate  = owner && spPtr && spPtr != owner;
    bool isHost    = (GetTickCount() - g_lastServerStep) < 500;   // Server::step ran recently => MP host
    void** pPortalSlot = owner ? reinterpret_cast<void**>(owner + OFF_PLAYER_PORTAL) : nullptr;      // {ptr, ctrl}
    void** pEntrSlot   = owner ? reinterpret_cast<void**>(owner + OFF_PLAYER_PORTALENT) : nullptr;   // {ptr, ctrl}
    void* pExit = pPortalSlot ? pPortalSlot[0] : nullptr;   // stock teleport destination is always owner.portal
    void* pEntr = pEntrSlot   ? pEntrSlot[0]   : nullptr;
    // Two-way: stock always sends you to owner.portal (the exit). If two-way is on and you entered the
    // EXIT end, point owner.portal at the ENTRANCE for this call so you teleport to the opposite end.
    // Restored right after the stock call (independent of the borrow, which may not own this slot).
    bool redir = false; void* savedPortal[2] = { nullptr, nullptr };
    if (g_portalTwoWay && pPortalSlot && pEntrSlot && pExit && pEntr && self == pExit) {
        savedPortal[0] = pPortalSlot[0]; savedPortal[1] = pPortalSlot[1];
        pPortalSlot[0] = pEntrSlot[0];   pPortalSlot[1] = pEntrSlot[1];
        redir = true;
    }
    g_enterPortalTramp(self, edx, spPtr, spCtrl);   // stock teleport (now it sees the link)
    if (redir) { pPortalSlot[0] = savedPortal[0]; pPortalSlot[1] = savedPortal[1]; }
    if (g_portalCoop && isHost && teammate && pExit && pEntr && pExit != pEntr) {
        DWORD now = GetTickCount();
        if (self != g_lastSwapPortal || now - g_lastSwapTime > 500) {   // once per fresh use
            portal_swap_positions(pExit, pEntr);
            g_lastSwapPortal = self;
            g_lastSwapTime   = now;
        }
    }
    if (borrowed) portal_link_restore(&b);
}

// ---- Two-way portal: make the EXIT end interactable too ------------------
// Player::doCollision registers the touched portal as the interactable one (Player+0x7798) ONLY for
// SpellType 2 (PORTAL_ENTRANCE); the exit (type 1) is skipped, so you can only press interact on the
// entrance. The site is `cmp [ebp-0x20], 2 ; jne 0x6f839d` at 0x2f7d14/0x2f7d18. We overwrite the jne
// with a jump to this naked handler: with two_way on it registers type 1 OR 2; off, it reproduces the
// stock "type 2 only" behaviour (so the patch is safe to install unconditionally + live-toggle).
static const uintptr_t RVA_PORTAL_INTERACT_JNE = 0x002f7d18;  // jne 0x6f839d (0F 85 7F 06 00 00)
static uintptr_t g_portalRegVA  = 0;   // 0x2f7d1e: fall-through that stores Player+0x7798 = this portal
static uintptr_t g_portalSkipVA = 0;   // 0x2f839d: not a portal to register
__declspec(naked) static void det_portalInteract() {
    __asm {
        cmp  byte ptr g_portalTwoWay, 0
        jne  two_way
        cmp  dword ptr [ebp-0x20], 2        // stock: entrance only
        je   go_reg
        jmp  go_skip
    two_way:
        cmp  dword ptr [ebp-0x20], 1        // exit
        je   go_reg
        cmp  dword ptr [ebp-0x20], 2        // entrance
        je   go_reg
    go_skip:
        jmp  dword ptr [g_portalSkipVA]
    go_reg:
        jmp  dword ptr [g_portalRegVA]
    }
}
static bool install_portal_twoway() {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + RVA_PORTAL_INTERACT_JNE);
    static const uint8_t expect[6] = {0x0F, 0x85, 0x7F, 0x06, 0x00, 0x00};   // jne 0x6f839d
    if (memcmp(p, expect, 6) != 0) { logmsg("[vultra] portal two-way: byte mismatch, skipped"); return false; }
    g_portalRegVA  = g_base + 0x002f7d1e;
    g_portalSkipVA = g_base + 0x002f839d;
    DWORD oldp;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    p[0] = 0xE9;
    *reinterpret_cast<int32_t*>(p + 1) = static_cast<int32_t>(reinterpret_cast<uint8_t*>(&det_portalInteract) - (p + 5));
    p[5] = 0x90;
    VirtualProtect(p, 6, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}

// ---- Random character skill-tree count ----------------------------------
// PlayerMenu::randomizeAffinities shuffles a 16-entry pool of affinity types and copies the first N
// into the rolled loadout via `mov esi, 4` (BE 04 00 00 00). We rewrite that imm8 to g_randomTreeCount.
// Idempotent (only the immediate changes; the 0xBE opcode is the guard), so it is safe to re-apply on
// live ini reload. The pool is 16 distinct, so 1..16 never reads past the array.
static const uintptr_t RVA_RANDOMIZE_AFFINITIES = 0x0031dfe0;  // PlayerMenu::randomizeAffinities (thiscall, no args)
static const uintptr_t RVA_RANDOM_TREE_COUNT    = 0x0031e3e4;  // `mov esi, 4` (BE 04 00 00 00) in PlayerMenu::randomizeAffinities
static const uintptr_t RVA_POPULATE_AFFINITIES  = 0x0030a8c0;  // PlayerCustomizer::populateAffinities (cdecl)
static const size_t    OFF_MENU_ROLLED_AFFS     = 0x33bc;      // PlayerMenu: vector<AffinityType> rolled list (begin/end/cap)
// The take-N copy loop right after this is a do-while, so a raw `mov esi, 0` would underflow (esi--
// from 0) and run ~4 billion times -> crash. And an EMPTY rolled list is no good either: the
// character-build path (initializePlayer) treats an empty custom affinity list as "fixed class" and
// falls back to the class-default trees (setStartingAffinities). So for 0 trees we still roll ONE
// entry here (`mov esi, 1`) to keep the list non-empty -> the build takes the populate branch (no
// class defaults). det_randomizeAffinities then overwrites that entry with the AFFINITY_NO_TREES
// marker, and det_populateAffinities drops every marker, so zero real trees land.
//   The marker lives IN the list, so the decision travels with the character (the list is what the
// client sends to the host). Every machine that builds the character strips it the same way, whatever
// its own random_tree_count says. Before, each machine decided from its own ini, so a host set to 0
// wiped every Random client's trees, and a client set to 0 showed up on the host with 1 tree.
//   Type 17 is never in the roll pool, and it's a real type (the hidden baseline affinity that
// populateAffinities appends five of), so an unmodded machine that receives the marker builds one
// extra hidden baseline instead of crashing (Affinity::getNewAffinity has a case for 0..25).
static const int AFFINITY_NO_TREES = 17;
static void apply_random_tree_count() {
    uint8_t* p = reinterpret_cast<uint8_t*>(g_base + RVA_RANDOM_TREE_COUNT);
    // Accept the stock site (mov esi, imm32) or our own prior rewrite (mov esi, n / legacy jmp-skip).
    bool known = (p[0] == 0xBE && p[3] == 0x00 && p[4] == 0x00) || (p[0] == 0xEB && p[1] == 0x2D);
    if (!known) { logmsg("[vultra] random-tree-count site mismatch (op=0x%02x)", p[0]); return; }
    int n = g_randomTreeCount;
    if (n < 0) n = 0; if (n > 16) n = 16;           // pool is 16 distinct affinity types (0..15)
    uint8_t cnt = (n == 0) ? 1 : (uint8_t)n;         // 0 rolls 1 placeholder; det_randomizeAffinities marks it
    uint8_t want[5] = { 0xBE, cnt, 0x00, 0x00, 0x00 };   // mov esi, cnt
    if (memcmp(p, want, 5) == 0) return;            // already set
    DWORD oldp;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &oldp)) return;
    memcpy(p, want, 5);
    VirtualProtect(p, 5, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    logmsg("[vultra] random skill-tree count = %d", n);
}

// Post-hook on the roll: with random_tree_count == 0 the list holds the single placeholder entry
// (see above). Overwrite it with the AFFINITY_NO_TREES marker. If the count was changed between the
// patch and this roll, the list length won't be 1, so we leave it alone.
typedef void (__fastcall *randomizeAff_t)(void* self, void* edx);
static void reroll_with_woodsman_trees(void* menu);   // Woodsman trees in the Random pool (below)
static randomizeAff_t g_randomizeAffTramp = nullptr;
static void roll_rolled(uint8_t* menu);   // debug: say the roll in chat (below)
static void __fastcall det_randomizeAffinities(void* self, void* edx) {
    g_randomizeAffTramp(self, edx);
    reroll_with_woodsman_trees(self);
    if (!self) return;
    if (g_randomTreeCount == 0) {
        int** vec = reinterpret_cast<int**>(reinterpret_cast<uint8_t*>(self) + OFF_MENU_ROLLED_AFFS);
        if (vec[0] && vec[1] == vec[0] + 1) vec[0][0] = AFFINITY_NO_TREES;
    }
    roll_rolled(static_cast<uint8_t*>(self));
}

// ---- New Game Plus / "The Cycle" looping --------------------------------
// GameSave::initGameState(GameEngine*) const: thiscall, ecx=this(GameSave). It reads
// this->m_newGamePlus and, when set, applies the harder NG+ scaling. We force the flag
// on entry when the loop toggle is enabled so the run plays as New Game Plus.
typedef void (__fastcall *initGameState_t)(void* self, void* edx, void* ge);
static initGameState_t g_igsTramp = nullptr;
static void __fastcall det_initGameState(void* self, void* edx, void* ge) {
    reload_if_ini_changed();
    // By default we do NOT force m_newGamePlus here — for the Looping toggle, NG+ must not begin
    // until the player actually loops (loop_prep sets the persisted flag at the win, so later
    // initGameState calls pick it up naturally; a fresh run starts normal).
    // NG+ turns on once the current loop number reaches "start_difficulty" (the loop # where NG+
    // begins). On a fresh run the loop number is 1, so only start_difficulty == 1 forces NG+ from
    // floor 1; the default (2) leaves the first playthrough normal until the player loops.
    if (ngplus_active()) {
        if (self) *(reinterpret_cast<uint8_t*>(self) + OFF_NEWGAMEPLUS)    = 1;   // GameSave::m_newGamePlus
        if (ge)   *(reinterpret_cast<uint8_t*>(ge)   + OFF_GE_NEWGAMEPLUS) = 1;   // GameEngine::newGamePlus
    }
#if DIAG_WIN
    {
        void* ret = _ReturnAddress();
        uint8_t m = self ? *(reinterpret_cast<uint8_t*>(self) + OFF_NEWGAMEPLUS) : 0xFF;
        uint8_t g = ge   ? *(reinterpret_cast<uint8_t*>(ge)   + OFF_GE_NEWGAMEPLUS) : 0xFF;
        logmsg("[win] initGameState gs=%p ge=%p m_newGamePlus=%d ge.newGamePlus=%d caller_rva=0x%x loop=%d",
               self, ge, m, g, (unsigned)((uintptr_t)ret - g_base), g_loop);
    }
#endif
    g_igsTramp(self, edx, ge);
}

// ---- LOOP: same-character warp restart (the dev debug-warp primitive) ---
// A live GameEngine pointer, captured every frame from Client::step. GameEngine is a subobject
// of the singleton Client, so its address is stable for the whole process once captured.
static void*     g_ge = nullptr;
// A client: the host's slot table can arrive after the client already built a slot's player and gave it
// its starting stats from the old table (a quick reroll, say: the last roll's Faithless Heathen set LUK
// to -13). Redo the starting stats of each player in a changed slot, as updateAllPlayerStats does. Only
// players that go by their slot: ones with picks of their own (filed here) don't use the table. Runs
// only when the lobby data changes.
static void bg_restat_slots(unsigned slots) {
    if (!g_ge || !g_setStartAttrTramp) return;
    uint8_t* g = static_cast<uint8_t*>(g_ge);
    uint8_t** pb = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_BEGIN), **pe = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_END);
    for (uint8_t** it = pb; pb && it < pe; it += 2) {
        uint8_t* p = it[0];
        if (!p || !player_stats(p)) continue;
        const int slot = p[BGP_OFF_PLR_SLOT];
        if (slot >= BG_SLOTS || !(slots >> slot & 1)) continue;
        bool own = false;
        AcquireSRWLockShared(&g_bgLock);
        for (const BgOwner& e : g_bgOwners) if (e.player == p) { own = !e.bySlot; break; }
        ReleaseSRWLockShared(&g_bgLock);
        if (own) continue;
        const int luk = player_stats(p)[STAT_LUK];
        det_setStartAttr(p, nullptr);   // no shared_ptr to hand over: the game's release skips a null one
        logmsg("[bgplus] slot %d's backgrounds changed: redid player=%p starting stats, LUK %d -> %d",
               slot, p, luk, player_stats(p)[STAT_LUK]);
    }
}
static uintptr_t g_clientLoadNextLevelVA = 0;   // Client::loadNextLevel
static uintptr_t g_setNewGamePlusVA      = 0;   // LevelGenerator::setNewGamePlus

// Invoke Client::loadNextLevel(this=client, level) — __thiscall, callee cleans the one arg.
static void __declspec(noinline) call_client_loadNextLevel(void* client, void* level) {
    __asm {
        mov  ecx, client
        mov  eax, level
        push eax
        mov  eax, g_clientLoadNextLevelVA
        call eax                 // ret 4: the pushed arg is cleaned by the callee
    }
}
// Invoke LevelGenerator::setNewGamePlus(this=levelgen) — __thiscall, no args.
static void __declspec(noinline) call_setNewGamePlus(void* levelgen) {
    __asm {
        mov  ecx, levelgen
        mov  eax, g_setNewGamePlusVA
        call eax
    }
}
static uintptr_t g_serverLoadNextLevelVA = 0;   // Server::loadNextLevel
// Invoke Server::loadNextLevel(this=server) — __thiscall, no args. Regenerates the floor on the
// server's GameEngine and net-syncs all clients. MUST be called on the server thread.
static void __declspec(noinline) call_server_loadNextLevel(void* server) {
    __asm {
        mov  ecx, server
        mov  eax, g_serverLoadNextLevelVA
        call eax
    }
}
// MP F11 warp handshake: F11 on the client thread sets g_mpWarpRequest; the server thread consumes
// it in its Server::step hook and warps the authoritative GameEngine (synced to every client).
// g_lastServerStep lets the client tell host (server active) from single-player (no server) so SP
// still falls back to the client-side warp. (The boss-win LOOP path does not use this flag; it calls
// server_loop_now directly from the win detection.)
static volatile LONG g_mpWarpRequest = 0;
// g_lastServerStep defined earlier (near the portal hook) so det_enterPortal can read it.
// Boss-defeat loop handshake: instead of letting the final boss trigger its ending cutscene (which
// sets Level::endOfCampaign and syncs the win to every client -> credits), the Cutscene::trigger hook
// SKIPS the FINAL_BOSS_DEFEATED[_FINAL_FORM] cutscene and sets this flag. The boss never "wins" the
// game, so no client (modded or not) ever rolls credits. The server thread (MP host) or step_frame
// (single-player) then consumes the flag and loops to the start floor. Set on the host's sim thread.
static volatile LONG g_bossLoopRequest = 0;

// Prepare a same-character loop restart: reset to the start floor, mark New Game Plus on the
// GameEngine + GameSave (persists), and arm the LevelGenerator's NG+ scaling so floors spawn
// harder. Sets the transition "mode" byte so the next loadNextLevel regenerates the floor on
// the existing party (players persist across floor transitions). Does NOT itself load.
// Core prep that operates purely on a GameEngine (client's OR server's): reset floor, NG+ live flag,
// arm scaling, set the regenerate-next byte. No GameSave write (that offset is only valid relative to
// a Client; the server GameEngine is not a Client subobject).
// Shared transition prep: set the destination floor + the transition byte; optionally arm NG+.
// NG+ is for the real loop restart (harder); the F11 debug warp passes ngplus=false so it's a clean
// warp that does NOT bump difficulty.
// GameEngine::intermission (+0x3ca) is flipped by every loadNextLevel that has no custom room, and the
// new value picks the level: 1 = a campfire intermission, 0 = a dungeon floor at floorIndex. So 1
// here gives a floor next (the dev warp), 0 gives an intermission, after which the game's own exit
// from the campfire flips it back and generates the floor at floorIndex (the loop's start floor).
static void prep_transition_core(void* ge, int floor, bool ngplus, bool intermission) {
    if (!ge) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    *reinterpret_cast<int*>(g + OFF_FLOORINDEX) = floor;                     // destination floor
    if (ngplus) {
        *(g + OFF_GE_NEWGAMEPLUS) = 1;                                       // live flag: The Cycle
        call_setNewGamePlus(g + OFF_GE_LEVELGEN);                            // arm NG+ scaling
    }
    *(g + OFF_GE_WARPMODE) = intermission ? 0 : 1;
}
// GameEngine fields the loop options reset (all on the authoritative engine: the client's in single
// player, the server's on an MP host).
static const size_t OFF_GE_PIETIES          = 0x3a8;   // vector<int> per god; breaking a shrine takes 200
static const size_t OFF_GE_SHOP_CHASE_COUNT = 0x3f8;   // int: angry shopkeepers carried to the next floor
static const size_t OFF_GE_SHOP_CHASE_TIMER = 0x3fc;   // short
static const size_t OFF_GE_SHOP_ANGERED     = 0x3fe;   // bool: shopkeepers attack on sight
static const size_t OFF_GE_FAIRIES_SAVED    = 0x3e4;   // vector<bool>
static const size_t OFF_LG_HAVE_SPAWNED_FAIRY = 0x8;   // LevelGenerator vector<bool>: a biome's caged fairy was placed
static const size_t OFF_LG_FAIRIES_SAVED      = 0x18;  // LevelGenerator vector<bool>: rescued fairies (the campfire's)
static const size_t OFF_GE_GOLD             = 0x44c;
// A shop's size is 2 + LevelGenerator::shopLevel (+0x58), which loadNextLevel sets from
// totalGoldSpentAtShops against {0, 5, 105, 305}: spend over 5, 105, 305 gold and shops get 3, 4, 5 items.
static const size_t OFF_GE_GOLD_SPENT_AT_SHOPS = 0x470;
static const size_t OFF_LG_SHOP_LEVEL       = 0x58;
static const size_t OFF_GE_GOLD_RESERVE     = 0x450;
static const size_t OFF_PLAYER_GOLDCOUNT    = 0x8d4;
// MSVC vector<bool>: a vector<unsigned> of words (first, last, end) then the bit count. Clear every bit.
static uint32_t clear_bool_vector(uint8_t* v) {   // returns the first word it cleared (for the log)
    uint32_t* first = *reinterpret_cast<uint32_t**>(v);
    uint32_t* last  = *reinterpret_cast<uint32_t**>(v + 4);
    if (!first || last <= first) return 0;
    const uint32_t was = *first;
    memset(first, 0, (last - first) * sizeof(uint32_t));
    return was;
}
// Once-per-run records. Only newGame rebuilds the ItemGenerator / LevelGenerator, so without these
// resets a loop would keep every "already happened this run" record from the loops before it.
// The game's own NG+ setup (LevelGenerator::setNewGamePlus) clears spawnedBosses and thievesSpawned,
// but only when NG+ is armed, and nothing else on this list.
//   ItemGenerator (embedded at GameEngine+0x1fc):
//     spawnedUniqueItemTypes (+0x44): unique items already generated (uniqueItemTypes +0x3c is the fixed
//       list of which item types are unique). getRandomItemTypeFromPool skips any type in it.
//     spawnedUniqueItemAttributeTypes (+0x4c): rare "unique" item effects already rolled (Flappy Jump,
//       Homing Arrows, Magic Shield, Chest Spirits, Chest Heal, ...). addPrimaryAttribute skips them.
//   LevelGenerator (GameEngine+0x2a4):
//     spawnedBosses (+0x34): act bosses already met. addBoss picks a boss not in it.
//     spawnedChampions (+0x3c): map<EntityType,int> of champion monsters spawned per type.
//     usedLevelFeels (+0x44): floor themes already used. randomizeLevelFeel won't repeat some of them.
//     thievesSpawned (+0x28): int count.
// Kept on purpose: identified (+0x2c, potions/scrolls you know), usedArtifactNames (+0x90, so artifact
// names you still carry aren't reused), and the sacrifice records (GE+0x3b4, IG+0x98).
static const size_t    OFF_GE_ITEMGEN              = 0x1fc;
static const size_t    OFF_IG_UNIQUE_ITEM_TYPES    = 0x3c;
static const size_t    OFF_IG_SPAWNED_UNIQUE_ITEMS = 0x44;
static const size_t    OFF_IG_SPAWNED_UNIQUE_ATTRS = 0x4c;
static const size_t    OFF_LG_THIEVES_SPAWNED      = 0x28;
static const size_t    OFF_LG_SPAWNED_BOSSES       = 0x34;
static const size_t    OFF_LG_SPAWNED_CHAMPIONS    = 0x3c;
static const size_t    OFF_LG_USED_LEVEL_FEELS     = 0x44;
// _Tree_val<...>::_Erase_tree(alloc&, root), thiscall, ret 8. One per node size, since each frees its own.
static const uintptr_t RVA_ERASE_TREE_INT    = 0x000466b0;  // 4-byte keys, node 0x14 (ItemType, AttributeType, LevelFeel)
static const uintptr_t RVA_ERASE_TREE_ENTITY = 0x0016f1d0;  // 1-byte EntityType keys, node 0x10
static const uintptr_t RVA_ERASE_TREE_CHAMP  = 0x000d56c0;  // map<EntityType,int>, node 0x18
typedef void (__fastcall *eraseTree_t)(void* tree, void* edx, void* alloc, void* root);
// Tree nodes: _Left +0, _Parent +4, _Right +8, _Color +0xc, _Isnil +0xd, then the value
// (a 1-byte set key at +0xe, a 4-byte key or a 1-byte map key at +0x10).
// keyKind: 4 = int at +0x10, 1 = byte at +0xe (set<EntityType>), 2 = byte at +0x10 (map<EntityType,int>).
static void tree_keys(uint8_t* node, int keyKind, char* out, size_t cap, size_t& len) {
    if (!node || node[0xd]) return;
    tree_keys(*reinterpret_cast<uint8_t**>(node), keyKind, out, cap, len);
    const int key = keyKind == 1 ? node[0xe] : keyKind == 2 ? node[0x10] : *reinterpret_cast<int*>(node + 0x10);
    if (len + 12 < cap) len += sprintf_s(out + len, cap - len, len ? " %d" : "%d", key);
    tree_keys(*reinterpret_cast<uint8_t**>(node + 8), keyKind, out, cap, len);
}
static void log_tree(const char* what, uint8_t* set, int keyKind) {
    uint8_t* head = *reinterpret_cast<uint8_t**>(set);
    char keys[512] = ""; size_t len = 0;
    if (head) tree_keys(*reinterpret_cast<uint8_t**>(head + 4), keyKind, keys, sizeof(keys), len);
    logmsg("[loop] %s: %u [%s]", what, *reinterpret_cast<unsigned*>(set + 4), keys);
}
// Empties a std::set / std::map with the game's own _Erase_tree (frees nodes with its allocator).
static void clear_tree(const char* what, uint8_t* set, uintptr_t eraseRva, int keyKind) {
    log_tree(what, set, keyKind);
    uint8_t* head = *reinterpret_cast<uint8_t**>(set);
    if (!head || *reinterpret_cast<size_t*>(set + 4) == 0) return;
    void* root = *reinterpret_cast<void**>(head + 4);
    reinterpret_cast<eraseTree_t>(g_base + eraseRva)(set, nullptr, set, root);
    *reinterpret_cast<uint8_t**>(head + 0) = head;                      // empty tree: every link points back at the head
    *reinterpret_cast<uint8_t**>(head + 4) = head;
    *reinterpret_cast<uint8_t**>(head + 8) = head;
    *reinterpret_cast<size_t*>(set + 4) = 0;
}
static void loop_reset_run_records(uint8_t* g) {
    uint8_t* ig = g + OFF_GE_ITEMGEN;
    uint8_t* lg = g + OFF_GE_LEVELGEN;
    log_tree("unique item types (fixed list)", ig + OFF_IG_UNIQUE_ITEM_TYPES, 4);
    clear_tree("unique items reset", ig + OFF_IG_SPAWNED_UNIQUE_ITEMS, RVA_ERASE_TREE_INT, 4);
    clear_tree("unique item effects reset", ig + OFF_IG_SPAWNED_UNIQUE_ATTRS, RVA_ERASE_TREE_INT, 4);
    clear_tree("bosses met reset", lg + OFF_LG_SPAWNED_BOSSES, RVA_ERASE_TREE_ENTITY, 1);
    clear_tree("champions reset", lg + OFF_LG_SPAWNED_CHAMPIONS, RVA_ERASE_TREE_CHAMP, 2);
    clear_tree("floor themes reset", lg + OFF_LG_USED_LEVEL_FEELS, RVA_ERASE_TREE_INT, 4);
    logmsg("[loop] thieves reset: %d", *reinterpret_cast<int*>(lg + OFF_LG_THIEVES_SPAWNED));
    *reinterpret_cast<int*>(lg + OFF_LG_THIEVES_SPAWNED) = 0;
}
static void loop_apply_resets(void* ge) {
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    uint8_t* lg = g + OFF_GE_LEVELGEN;
    loop_reset_run_records(g);                                                // a loop starts with fresh once-per-run records
    const uint32_t spawned = clear_bool_vector(lg + OFF_LG_HAVE_SPAWNED_FAIRY);   // every loop finds its caged fairies again
    uint32_t saved = 0;
    if (g_loopResetShop) {
        *(g + OFF_GE_SHOP_ANGERED) = 0;
        *reinterpret_cast<int*>(g + OFF_GE_SHOP_CHASE_COUNT) = 0;
        *reinterpret_cast<int16_t*>(g + OFF_GE_SHOP_CHASE_TIMER) = 0;
    }
    int spentWas = *reinterpret_cast<int*>(g + OFF_GE_GOLD_SPENT_AT_SHOPS);
    if (g_loopResetShopSize) {
        *reinterpret_cast<int*>(g + OFF_GE_GOLD_SPENT_AT_SHOPS) = 0;
        *reinterpret_cast<int*>(lg + OFF_LG_SHOP_LEVEL) = 0;
    }
    int forgiven = 0;
    if (g_loopResetShrines) {
        int* pb = *reinterpret_cast<int**>(g + OFF_GE_PIETIES);
        int* pe = *reinterpret_cast<int**>(g + OFF_GE_PIETIES + 4);
        for (int* p = pb; pb && p < pe; ++p) if (*p < 0) { *p = 0; ++forgiven; }
    }
    if (!g_loopKeepFairies) {
        saved = clear_bool_vector(lg + OFF_LG_FAIRIES_SAVED);
        clear_bool_vector(g + OFF_GE_FAIRIES_SAVED);
        g_fairyBlessCount = 0;
    }
    if (g_loopLoseGold) {
        *reinterpret_cast<int*>(g + OFF_GE_GOLD) = 0;
        *reinterpret_cast<int*>(g + OFF_GE_GOLD_RESERVE) = 0;
        uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
        uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_END);
        for (uint8_t* e = pb; pb && pe && e < pe; e += PLAYER_VEC_STRIDE)
            if (uint8_t* pl = *reinterpret_cast<uint8_t**>(e)) *reinterpret_cast<int*>(pl + OFF_PLAYER_GOLDCOUNT) = 0;
    }
    logmsg("[loop] carry-over: shop size %s (%d gold spent), shop %s, shrines %s (%d forgiven), fairies %s (spawned bits %x, saved bits %x), gold %s",
           g_loopResetShopSize ? "reset" : "kept", spentWas, g_loopResetShop ? "reset" : "kept", g_loopResetShrines ? "reset" : "kept", forgiven,
           g_loopKeepFairies ? "kept" : "cleared", spawned, saved, g_loopLoseGold ? "lost" : "kept");
}
// Loop restart prep: NG+ ON, a campfire intermission, then the loop start floor. Each call = one
// completed cycle, so bump the loop counter that drives the escalating monster scaling. Called once
// per real boss-win loop (SP via loop_prep, MP via server_loop_now); the win detection clears the
// victory flag so it can't double-fire. NOT called by the F11 debug warp (that uses
// prep_transition_core directly).
static void loop_prep_core(void* ge) {
    InterlockedIncrement(&g_loopCount);            // we are now entering the next loop number
    bool ng = ngplus_active();                      // NG+ only once the loop number reaches start_difficulty
    logmsg("[loop] entering loop #%ld (NG+=%d, scaling starts loop #%d, harderBy=%.1f%%)",
           current_loop_number(), ng ? 1 : 0, g_scalingStartsAt, g_harderByPct);
    loop_apply_resets(ge);
    prep_transition_core(ge, g_loopStartFloor, ng, true);
}
static void loop_prep(void* ge) {
    if (!ge) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    loop_prep_core(ge);
    *(g - OFF_CLIENT_GE + OFF_CLIENT_GAMESAVE + OFF_NEWGAMEPLUS) = 1;        // persisted flag (client only)
}

// ---- Start a FRESH run already at New Game Plus difficulty ----------------
// Why this can't ride on det_initGameState: GameSave::initGameState (the only place that reads
// m_newGamePlus and calls setNewGamePlus) is invoked from EXACTLY ONE site (0x560b84), which only
// runs on the post-win / save-load transition (Client+0x4c5 != 0). A brand-new "New Game" takes
// the ordinary path (Client+0x4c5 == 0 -> loadNextLevel), so initGameState never fires and forcing
// the flag there is a no-op for a fresh run.
// Hooking GameEngine::newGame to arm it was tried and CRASHED (the detour didn't survive newGame's
// server-thread call site). The working approach is fully self-driven from step_frame: see the
// levelgen+0x50 check there. No newGame hook, no extra trampoline.

// Clear the boss-win victory state so looped players aren't stuck invincible / auto-walking.
// Must be called AFTER the floor regenerates (so it targets the new level + still-live players);
// GE::step otherwise re-stamps gameOver every frame while the level's victory-trigger is set.
static void clear_victory_state(void* ge) {
    if (!ge) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    *(g + OFF_GE_GAMEOVER) = 0;
    *(g + OFF_GE_GAMECOMPLETE) = 0;
    *reinterpret_cast<int*>(g + OFF_GE_GAMEOVERTIMER) = 0;
    uint8_t* lvl = *reinterpret_cast<uint8_t**>(g + OFF_GE_LEVEL);
    int v1126 = lvl ? *(lvl + OFF_LEVEL_VICTORY) : -1;
    if (lvl) *(lvl + OFF_LEVEL_VICTORY) = 0;                                 // stop the victory block re-firing
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_END);
    int n = 0, p0go = -1, p0iv = -1, p0imm = -1;
    for (uint8_t* e = pb; pb && pe && e < pe; e += PLAYER_VEC_STRIDE) {
        uint8_t* p = *reinterpret_cast<uint8_t**>(e);
        if (!p) continue;
        if (n == 0) { p0go = *(p + OFF_PLAYER_GAMEOVER); p0iv = *reinterpret_cast<int*>(p + OFF_PLAYER_INVULFRAMES);
                      p0imm = *(p + OFF_PLAYER_IMMORTAL); }
        *(p + OFF_PLAYER_GAMEOVER)   = 0;
        *reinterpret_cast<int*>(p + OFF_PLAYER_INVULFRAMES)  = 0;
        *reinterpret_cast<int*>(p + OFF_PLAYER_INCORPOREAL)  = 0;
        *(p + OFF_PLAYER_IMMORTAL)   = 0;   // Entity::immortal: set by the boss-death victory walk; this is the fix
        n++;
    }
    logmsg("[loop] clear_victory: lvl=%p lvl+0x1126=%d players=%d p0.gameOver=%d p0.invul=%d p0.immortal=%d",
           lvl, v1126, n, p0go, p0iv, p0imm);
}
// Diagnostic: write the full player-0 struct to a file so the F11 (hittable) and boss-win
// (invincible) post-loop states can be diffed byte-for-byte. After the loop both paths place
// the player at the same dark-caves-1 spawn, so the only meaningful difference is the bug flag.
static void dump_player_full(void* ge, const char* fname) {
    if (!g_loopTestWarp || !ge) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    if (!pb) return;
    uint8_t* p = *reinterpret_cast<uint8_t**>(pb);
    if (!p) return;
    char path[MAX_PATH]; sprintf_s(path, "%s\\%s", "J:\\SteamLibrary\\steamapps\\common\\Vagante", fname);
    FILE* f = nullptr; fopen_s(&f, path, "wb");
    if (!f) { logmsg("[dump] could not open %s", path); return; }
    fwrite(p, 1, 0x7a00, f); fclose(f);
    logmsg("[dump] wrote %s (player=%p, 0x7a00 bytes)", fname, p);
}
// F11 test path: prep + actually trigger the regeneration via the dev debug-warp primitive.
static void do_loop_warp(void* ge) {
    if (!ge) return;
    prep_transition_core(ge, g_warpFloor, false, false); // F11: warp to the chosen floor, NO NG+ (clean debug warp)
    logmsg("[loop] F11 WARP: floorIndex<-%d, NG+ off, ge=%p", g_warpFloor, ge);
    call_client_loadNextLevel(reinterpret_cast<uint8_t*>(ge) - OFF_CLIENT_GE, nullptr);
    clear_victory_state(ge);                      // after regen: drop any victory immunity
    dump_player_full(ge, "player_f11.bin");       // hittable baseline
}

// Same-character LOOP on the CLIENT GameEngine (single-player path): restart at the loop start floor
// with NG+, regenerate, then clear any victory state. Used by the boss-defeat loop (g_bossLoopRequest)
// and shared with win_maybe_loop's body.
static void client_loop_now(void* client) {
    if (!client) return;
    void* ge = reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE;
    loop_prep(ge);
    call_client_loadNextLevel(client, nullptr);
    clear_victory_state(ge);
}

// Win -> loop: the boss-win and the pre-boss intermission share floorIndex 12, so floor number
// can't tell them apart. The reliable signal is the ending/credits flag (Credits+0xf3b), set only
// on a real win. When we see it (and looping is on), clear it and warp-restart instead of credits.
static bool win_maybe_loop(void* client) {
    if (!g_loop || !client) return false;
    if (*(reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE + OFF_GE_NETWORKED)) return false;   // MP: the host loops
    void* credits = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_CREDITS);
    if (!credits) return false;
    uint8_t* active = reinterpret_cast<uint8_t*>(credits) + OFF_CREDITS_ACTIVE;
    if (!*active) return false;
    *active = 0;                                                        // suppress credits
    *(reinterpret_cast<uint8_t*>(credits) + OFF_CREDITS_ACTIVE2) = 0;
    void* ge = reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE;
    loop_prep(ge);
    logmsg("[loop] WIN (ending flag) -> looping to %d (+NG+)", g_loopStartFloor);
    call_client_loadNextLevel(client, nullptr);
    clear_victory_state(ge);                      // after regen: drop the victory invincibility
    dump_player_full(ge, "player_boss.bin");      // invincible case
    return true;
}

// Diagnostic: dump player 0's remaining Player::hurt damage-skip guards so we can see which one
// is stuck while the player is walking around invincible. (Logged ~once/sec when test_warp is on.)
static void dump_player_guards(void* ge) {
    if (!ge) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(ge);
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_END);
    if (!pb || pb >= pe) return;
    uint8_t* p = *reinterpret_cast<uint8_t**>(pb);
    if (!p) return;
    uint8_t* m = *reinterpret_cast<uint8_t**>(p + 0x1a0);
    logmsg("[diag] p0 enter=%d exit=%d teleport=%d invul=%d incorp=%d noclip=%d gameOver=%d a3=%d p990=%d pc80=%d p1a0=%p p1a0+4=%d",
           *(p + 0x7f1), *(p + 0x7f4), *(p + 0x78c0), *reinterpret_cast<int*>(p + 0x78d8),
           *reinterpret_cast<int*>(p + 0x78dc), *(p + 0x8a4), *(p + 0x800), *(p + 0xa3),
           *(p + 0x990), *reinterpret_cast<int*>(p + 0xc80),
           m, m ? *(m + 4) : -1);
}

// Diagnostic hook on Player::hurt: log the damage-skip guards at the instant a hit is processed.
// If the invincible player IS hit (hurt called) we see which guard fires; if hurt is never called
// on a hit, the immunity is enemy/collision-side, not a player flag.
static const uintptr_t RVA_PLAYER_HURT = 0x002f9020;
static void* g_hurtTramp = nullptr;
// Dump labeled dword windows of the Player struct so the invincible (boss-win) and hittable (F11)
// states can be diffed offline. The single field that differs is the victory-invincibility flag.
static void dump_player_window(uint8_t* u) {
    struct { unsigned off, n; } win[] = {
        {0x00a0, 8}, {0x0460, 8}, {0x07c0, 18}, {0x0800, 16},
        {0x08a0, 18}, {0x0980, 16}, {0x0af0, 18}, {0x0b30, 16},
        {0x0c70, 8}, {0x77d0, 18},
    };
    for (auto& w : win) {
        char line[512]; int o = 0;
        o += sprintf_s(line + o, sizeof(line) - o, "[pdump] +0x%04x:", w.off);
        for (unsigned i = 0; i < w.n; i++)
            o += sprintf_s(line + o, sizeof(line) - o, " %08x", *reinterpret_cast<uint32_t*>(u + w.off + i * 4));
        logmsg("%s", line);
    }
}
static void __cdecl hurt_log(void* p) {
    if (!g_loopTestWarp || !p) return;
    static DWORD last = 0; DWORD now = GetTickCount();
    if (now - last < 250) return; last = now;     // throttle: a few lines/sec is plenty
    static DWORD lastDump = 0;
    if (now - lastDump >= 1500) { lastDump = now; dump_player_window(reinterpret_cast<uint8_t*>(p)); }
    uint8_t* u = reinterpret_cast<uint8_t*>(p);
    uint8_t* m = *reinterpret_cast<uint8_t**>(u + 0x1a0);
    int geGC = -1, geGO = -1, geGOT = -1;
    if (g_ge) { uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
        geGO = *(g + OFF_GE_GAMEOVER); geGC = *(g + OFF_GE_GAMECOMPLETE); geGOT = *reinterpret_cast<int*>(g + OFF_GE_GAMEOVERTIMER); }
    logmsg("[hurt] p=%p enter=%d exit=%d teleport=%d invul=%d incorp=%d noclip=%d pGameOver=%d a3=%d 1a0+4=%d | p990=%d pc80=%d | ge.gameOver=%d ge.gameComplete=%d ge.goTimer=%d",
           p, *(u + 0x7f1), *(u + 0x7f4), *(u + 0x78c0), *reinterpret_cast<int*>(u + 0x78d8),
           *reinterpret_cast<int*>(u + 0x78dc), *(u + 0x8a4), *(u + 0x800), *(u + 0xa3), m ? *(m + 4) : -1,
           *(u + 0x990), *reinterpret_cast<int*>(u + 0xc80),
           geGO, geGC, geGOT);
}
static bool bomber_spares_player(const uint8_t* player, const uint8_t* meta);   // Bomber tree (below)
// Player::hurt(meta) (thiscall, ret 4). Returns nonzero when the hit is dropped before Player::hurt runs.
static int __cdecl player_hurt_pre(void* p, const uint8_t* meta) {
    hurt_log(p);
    return bomber_spares_player(static_cast<const uint8_t*>(p), meta) ? 1 : 0;
}
__declspec(naked) static void det_hurt() {
    __asm {
        pushad
        push dword ptr [esp+0x24] // meta (past the 8 saved registers and our return address)
        push ecx                 // this (Player)
        call player_hurt_pre
        add  esp, 8
        test eax, eax
        jnz  skip
        popad
        jmp  dword ptr [g_hurtTramp]
    skip:
        popad
        xor  eax, eax            // not hurt
        ret  4
    }
}

// ---- Debug: say your Random roll in chat ([player] say_random_roll / say_random_roll_start) -------
// PlayerMenu::randomizeAffinities rolls a Random character's trees when the menu toggles with class 6
// (Random). det_randomizeAffinities calls roll_rolled, which remembers the menu. The menu has no background
// for Random (Stats::getAvailableBackgrounds returns an empty list for class 6), so the background is read
// from the character instead: PlayerCustomizeMenu::addRandomizedPlayer builds a new Player a moment later
// with a random class and background (Player+0x824) and hands it to the menu (PlayerMenu::setPlayer,
// +0x20). So the lobby message (say_random_roll) waits in roll_tick until the menu holds a new player, then
// says the trees and that player's background. When the run starts (floorIndex 0 -> 1 on the client
// GameEngine) every remembered menu still on Random says it again (say_random_roll_start). Menus come and
// go (shared_ptr), so ~PlayerMenu drops them from the lists. Chat goes out only online: like
// Client::handleInput, it needs Client+0x875 set and Client+0x1f3c == 6. Offline it is only logged.
static const uintptr_t RVA_PLAYERMENU_DTOR      = 0x0030e1b0;   // PlayerMenu::~PlayerMenu (thiscall)
static const uintptr_t RVA_PLAYERMENU_GET_CLASS = 0x0031e430;   // PlayerMenu::getPlayerClass (thiscall, 6 = Random)
static const uintptr_t RVA_CLIENT_SEND_CHAT     = 0x0015c440;   // Client::sendChatMessage(std::string) (thiscall, ret 0x18)
static const size_t    OFF_MENU_BG_LIST         = 0x338c;       // PlayerMenu: vector<pair<BackgroundType,bool>>
static const size_t    OFF_MENU_BG_INDEX        = 0x33a8;       // PlayerMenu: selected index in that list
static const size_t    OFF_MENU_PLAYER          = 0x20;         // PlayerMenu: Player* (shared_ptr, set by setPlayer)
static const size_t    OFF_PLAYER_BACKGROUND    = 0x824;        // Player: Background, its first byte is the type
static const int       ROLL_WAIT_FRAMES         = 300;          // give up waiting for the new player after ~5 s
static const char* affinity_name(int t) {
    static const char* const k[30] = { "Acrobatics", "Alchemy", "Archery", "Spellcaster", "Demonic", "Enchant",
        "Fire", "Fortune", "Ice", "Psychic", "Wisdom", "Shadow", "Dagger", "Sword", "Wand", "Holy", "Defense",
        nullptr, "Fist Weapon", "Berserk", "Animal", "Rod", "Pet Bond", "Pet Offense", "Pet Utility", "Club",
        "Axe", "Bomber", "Brutalist", "Scavenger" };
    return (t >= 0 && t < 30) ? k[t] : nullptr;
}
static const char* background_name(int t) {
    static const char* const k[32] = { "No Background", "Strong", "Experienced", "Bookworm", "Survivor",
        "Illiterate", "Raised by Merchant", "Wanted", "Farsighted", "Ascetic", "Snake Eater", "Nimble",
        "Wisp Curse", "Demolitionist", "Death's Acolyte", "Heirloom", "Crossbow", "Armored",
        "Will of the Elements", "Flail Wielder", "Potion Addict", "Stoic", "Tinkerer", "Boomerang",
        "Mimic Whisperer", "Bloody Adherent", "Disciple of the Smith", "Disciple of the Scholar",
        "Cursed Adherent", "Acolyte of Light", "Acolyte of Chaos", "Faithless Heathen" };
    if (const ModBg* b = mod_bg(t)) return b->name;
    return (t >= 0 && t < 32) ? k[t] : "?";
}
static int menu_background(const uint8_t* m) {   // as PlayerMenu::setOptions picks it (0 when locked)
    const int idx = *reinterpret_cast<const int*>(m + OFF_MENU_BG_INDEX);
    const uint8_t* b = *reinterpret_cast<const uint8_t* const*>(m + OFF_MENU_BG_LIST);
    const uint8_t* e = *reinterpret_cast<const uint8_t* const*>(m + OFF_MENU_BG_LIST + 4);
    if (idx < 0 || !b || e <= b || idx >= (int)((e - b) / 2) || !b[idx * 2 + 1]) return 0;
    return b[idx * 2];
}
static uint8_t* menu_player(const uint8_t* m) { return *reinterpret_cast<uint8_t* const*>(m + OFF_MENU_PLAYER); }
static void say_in_chat(const char* text) {
    logmsg("[roll] %s", text);
    if (!g_ge) return;
    uint8_t* client = static_cast<uint8_t*>(g_ge) - OFF_CLIENT_GE;
    if (!client[0x875] || *reinterpret_cast<int*>(client + 0x1f3c) != 6) { logmsg("[roll] offline: not sent to chat"); return; }
    // sendChatMessage takes the std::string by value and frees it, so build it with the game's own assign.
    struct { char buf[16]; uint32_t size, cap; } chatStr = {};
    chatStr.cap = 15;
    reinterpret_cast<void* (__fastcall*)(void*, void*, const char*, size_t)>(g_base + 0x0000b2b0)(&chatStr, nullptr, text, strlen(text));
    uintptr_t fn = g_base + RVA_CLIENT_SEND_CHAT;
    __asm {
        sub  esp, 24
        mov  edi, esp
        lea  esi, chatStr
        mov  ecx, 6
        rep  movsd
        mov  ecx, client
        call fn                  // ret 0x18 pops the string
    }
}
// "Background: Strong", or "Backgrounds: Strong, Stoic" with extra picks. The first is the character's own
// (else the menu's pick). The extras are the character's (fromPlayer, in a run) or the menu's picks (in the
// lobby, where the character is only a preview).
static void roll_background_text(const uint8_t* menu, bool fromPlayer, char* out, size_t cap) {
    const uint8_t* p = menu_player(menu);
    char names[400];
    size_t n = (size_t)_snprintf_s(names, sizeof names, _TRUNCATE, "%s", background_name(p ? p[OFF_PLAYER_BACKGROUND] : menu_background(menu)));
    int count = 1;
    if (p && fromPlayer) {
        const size_t n2 = bg_append_extras(p, names, sizeof names, n);
        for (size_t i = n; i < n2; i++) if (names[i] == ',') count++;
        n = n2;
    } else {
        uint8_t ex[256];
        const int k = bg_menu_extras(menu, ex);
        for (int i = 0; i < k && n + 1 < sizeof names; i++) {
            const int w = _snprintf_s(names + n, sizeof names - n, _TRUNCATE, ", %s", background_name(ex[i]));
            if (w < 0) break;
            n += (size_t)w;
            count++;
        }
    }
    _snprintf_s(out, cap, _TRUNCATE, ". Background%s: %s", count > 1 ? "s" : "", names);
}
// The trees: in a run the character's own (Player+0x870, vector<Affinity*>, the type at +4), in the lobby
// the menu's rolled list.
static void say_roll(const uint8_t* menu, const char* lead, bool fromPlayer) {
    char buf[512];
    int w = _snprintf_s(buf, sizeof buf, _TRUNCATE, "%s", lead);
    size_t n = w > 0 ? (size_t)w : 0;
    int count = 0;
    auto add_tree = [&](int t) {
        if (t == AFFINITY_NO_TREES || n >= sizeof buf - 1) return;
        const char* nm = affinity_name(t);
        w = _snprintf_s(buf + n, sizeof buf - n, _TRUNCATE, "%s%s", count++ ? ", " : "", nm ? nm : "?");
        if (w > 0) n += (size_t)w;
    };
    const uint8_t* p = menu_player(menu);
    if (fromPlayer && p) {
        uint8_t* const* aff = reinterpret_cast<uint8_t* const*>(p + 0x870);
        for (uint8_t* const* it = reinterpret_cast<uint8_t* const*>(aff[0]); it && it < reinterpret_cast<uint8_t* const*>(aff[1]); ++it)
            if (*it) add_tree(*reinterpret_cast<const int*>(*it + 4));
    } else {
        int* const* vec = reinterpret_cast<int* const*>(menu + OFF_MENU_ROLLED_AFFS);
        for (const int* it = vec[0]; it && it < vec[1]; ++it) add_tree(*it);
    }
    if (!count && n < sizeof buf - 1) { w = _snprintf_s(buf + n, sizeof buf - n, _TRUNCATE, "no trees"); if (w > 0) n += (size_t)w; }
    if (n < sizeof buf - 1) roll_background_text(menu, fromPlayer, buf + n, sizeof buf - n);
    say_in_chat(buf);
}
struct RollWait { uint8_t* menu; uint8_t* oldPlayer; int frames; };
static RollWait g_rollWaits[4] = {};   // lobby messages waiting for addRandomizedPlayer's new character
static void roll_rolled(uint8_t* menu) {
    if (!g_sayRollLobby) return;
    RollWait* slot = &g_rollWaits[0];
    for (auto& w : g_rollWaits) if (w.menu == menu) { slot = &w; break; }
    if (slot->menu != menu) for (auto& w : g_rollWaits) if (!w.menu) { slot = &w; break; }
    *slot = { menu, menu_player(menu), 0 };
}
typedef void (__fastcall *menuDtor_t)(void* self, void* edx);
static menuDtor_t g_menuDtorTramp = nullptr;
static void ascetic_menu_gone(const void* menu);   // (Ascetic: confirm before breaking the vow, below)
static void __fastcall det_menuDtor(void* self, void* edx) {
    for (auto& w : g_rollWaits) if (w.menu == self) w = {};
    ascetic_menu_gone(self);
    g_menuDtorTramp(self, edx);
}
static void roll_start_tick() {   // per frame: lobby messages, and the run start (client GameEngine floor 0 -> 1)
    for (auto& w : g_rollWaits) {   // at most 4 menus, and only while a roll is waiting for its character
        if (!w.menu) continue;
        const uint8_t* p = menu_player(w.menu);
        if ((p && p != w.oldPlayer) || ++w.frames > ROLL_WAIT_FRAMES) {
            if (!p || !p[0xa2]) say_roll(w.menu, "Rolled: ", false);   // not a remote player's menu
            w = {};
        }
    }
    static int lastFloor = -1;
    if (!g_ge || !*reinterpret_cast<void**>(static_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL)) { lastFloor = -1; return; }
    const int f = *reinterpret_cast<int*>(static_cast<uint8_t*>(g_ge) + OFF_FLOORINDEX);
    if (lastFloor == 0 && f == 1 && g_sayRollStart) {
        // Every local character, whatever its class (GameEngine+0x310, vector<shared_ptr<PlayerMenu>>). The list
        // has a menu for every player in a co-op game, so a remote one's (+0xa2 set) is left to its own game,
        // and a character is said once even if two menus point at it.
        uint8_t* const* menus = reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(g_ge) + BGP_OFF_GE_MENUS);
        const uint8_t* said[8] = {};
        int nSaid = 0;
        for (uint8_t* e = menus[0]; e && e + 8 <= menus[1]; e += 8) {
            const uint8_t* m = *reinterpret_cast<uint8_t* const*>(e);
            const uint8_t* p = m ? menu_player(m) : nullptr;
            if (!p || p[0xa2]) continue;
            bool dup = false;
            for (int i = 0; i < nSaid; i++) if (said[i] == p) dup = true;
            if (dup || nSaid >= 8) continue;
            said[nSaid++] = p;
            say_roll(m, "Starting with: ", true);
        }
    }
    lastFloor = f;
}
static void install_roll_chat() {
    const uint8_t pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
    g_menuDtorTramp = reinterpret_cast<menuDtor_t>(install_detour(RVA_PLAYERMENU_DTOR, (void*)&det_menuDtor, 6, pro, 6));
    logmsg("[roll] PlayerMenu dtor hook %s", g_menuDtorTramp ? "installed" : "FAILED");
}

// ---- Challenges: characters the normal game doesn't have -------------------------------------------------
// Characters are made in the lobby, so one made before the settings were put right can still be a Woodsman, have a
// new or an extra background, or be a Random character or Mage the settings changed. What the character itself
// doesn't show is noted as it is made (chal_note_build).
static const unsigned ODD_VANILLA = 1, ODD_ANY = 3;   // made in a way the vanilla challenges don't allow / none do
struct ChalOdd { const void* p; unsigned bits; };
static ChalOdd g_chalOdd[32] = {};
static int g_chalOddNext = 0;
static SRWLOCK g_chalOddLock = SRWLOCK_INIT;   // the client's and the server's threads both make characters
static void chal_blood_reset(const void* player);   // (Challenge tracking, below)
static void chal_note_build(const void* p, unsigned odd) {
    chal_blood_reset(p);
    AcquireSRWLockExclusive(&g_chalOddLock);
    for (ChalOdd& e : g_chalOdd) if (e.p == p) e = {};
    if (odd) { g_chalOdd[g_chalOddNext] = { p, odd }; g_chalOddNext = (g_chalOddNext + 1) % 32; }
    ReleaseSRWLockExclusive(&g_chalOddLock);
}
static bool chal_char_ok(const uint8_t* p, bool modded) {   // modded: the Woodsman, his trees and the mod's backgrounds are fine
    const int bg = p[BGP_OFF_PLR_BG];
    if (bg == BG_WISPCURSE) return false;
    if (!modded && (*reinterpret_cast<const int*>(p + 0x34c) == CLASS_WOODSMAN || bg >= 32 || bg == BG_WOODSMAN)) return false;
    if (g_bgAny) for (int t = 1; t < 256; t++) if (t != bg && player_has_bg(p, t)) return false;
    unsigned odd = 0;
    AcquireSRWLockShared(&g_chalOddLock);
    for (const ChalOdd& e : g_chalOdd) if (e.p == p) odd |= e.bits;
    ReleaseSRWLockShared(&g_chalOddLock);
    return modded ? !(odd & ~ODD_VANILLA) : !odd;
}
static bool chal_rule_char_ok(const uint8_t* p, int set);   // (Challenge rules, below)
static bool chal_party_ok_in(const uint8_t* ge, int set, bool fresh) {
    uint8_t* const* b = *reinterpret_cast<uint8_t* const* const*>(ge + OFF_GE_PLAYERS_BEGIN);
    uint8_t* const* e = *reinterpret_cast<uint8_t* const* const*>(ge + OFF_GE_PLAYERS_END);
    for (; b && b < e; b += 2) if (*b && (!chal_char_ok(*b, set != CS_VANILLA) || (fresh && !chal_rule_char_ok(*b, set)))) return false;
    return true;
}
// This game's characters, and as a host the server's (where everyone's are made). fresh: the run hasn't started or is
// starting, so a restriction rule's challenge also needs them made with its rule on.
static bool chal_party_ok(int set, bool fresh = false) {
    if (g_ge && !chal_party_ok_in(static_cast<const uint8_t*>(g_ge), set, fresh)) return false;
    const uint8_t* srv = static_cast<const uint8_t*>(g_lastServer);
    return !srv || GetTickCount() - g_lastServerStep > 500 || chal_party_ok_in(srv + OFF_SERVER_GE, set, fresh);
}
// Each player's own game applies the restriction rules, so their challenges need the mod in every game and the host's
// settings shared. A host's Steam lobby only (a client goes by the host's vultra_cheat).
static bool chal_peers_ok(int set) {
    if (set < CS_RULES_FIRST) return true;
    void* m = lobby_mm(g_hostLobby);
    return !m || g_sl.numMembers(m, g_hostLobby) < 2 || (g_hostSync && wisp_peers_modded());
}

// ---- Challenges page in the pause menu ------------------------------------------------------------------
// The pause menu is ConfigGui. Its main page keeps its buttons in vector<GuiButton*> +0x5f4 (Settings,
// Controls, Unlocks, View Credits, Exit, Return) and ConfigGui::stepMain runs a press through a 6-entry
// jump table on the button's index. Pages are ConfigGui+0xdc (0 main, 1 controls, 2 options, 3 unlocks).
// ConfigGui::initialize gets a 7th button, "Challenges", put right after Unlocks (index 3, the buttons
// below it move down a row). stepMain's jump table is swapped for a copy with a slot for it (which opens
// page CHAL_PAGE) and the later buttons' slots moved up one, and ConfigGui::toggle, which selects Return
// (index 5) on opening, selects index 6. ConfigGui::step and ::draw leave a page they don't know blank (just
// the backdrop and the cursor), so the detours below fill it in: the list of challenges, and a Back button
// that is the page's only element (selected, and the target of keyboard/gamepad confirm via +0x674).
// Completed challenges are read from vultra_challenges.ini ([completed] <key> = 1) next to vagante.exe,
// a separate file because the manager rewrites vultramod.ini from its template.
static const uintptr_t RVA_CFG_INITIALIZE   = 0x00183ed0;   // ConfigGui::initialize (thiscall)
static const uintptr_t RVA_CFG_STEP         = 0x001871c0;   // ConfigGui::step (thiscall)
static const uintptr_t RVA_CFG_DRAW         = 0x001877b0;   // ConfigGui::draw(RenderTarget&, bool) (thiscall)
static const uintptr_t RVA_CFG_MAIN_CMP     = 0x0018895c;   // stepMain: `cmp edi,5` (83 FF 05)
static const uintptr_t RVA_CFG_MAIN_JMP     = 0x00188961;   // stepMain: `jmp [edi*4+table]` (FF 24 BD imm32)
static const uintptr_t RVA_CFG_MAIN_TABLE   = 0x001889e0;   // the 6-entry jump table
static const uintptr_t RVA_CFG_MAIN_NEXT    = 0x001889ae;   // stepMain: next button in the loop
static const uintptr_t RVA_GUIBUTTON_CTOR   = 0x001e4b70;   // GuiButton(x, y, w, h, bool, string label, string tip)
static const uintptr_t RVA_GUIBUTTON_POLL   = 0x001e57f0;   // GuiButton::pollAction (clears +0x6e)
static const uintptr_t RVA_GUICURSOR_STEP   = 0x001e6150;   // GuiCursor::step (ConfigGui+0x288)
static const uintptr_t RVA_GUICURSOR_DRAW   = 0x001e6220;   // GuiCursor::draw(RenderTarget&)
static const uintptr_t RVA_CFG_TOGGLE_RET   = 0x00187117;   // toggle: `mov dword [esi+0xf0],5` (select Return)
static const uintptr_t RVA_DEFAULT_FONT     = 0x0034d8f0;   // ResourceManager::getDefaultFont (may be null)
static const uintptr_t RVA_STR_FROM_UTF8    = 0x000eab80;   // stringFromUtf8 (ecx = out u32string, edx = in)
static const uintptr_t RVA_STR_DTOR         = 0x0000b070;   // std::string::~basic_string
static const uintptr_t RVA_U32STR_DTOR      = 0x0002bcf0;   // std::u32string::~basic_string
static const uintptr_t RVA_TEXT_CTOR        = 0x00414560;   // sf::Text(const String&, const Font&, unsigned)
static const uintptr_t RVA_TEXT_BOUNDS      = 0x00415780;   // sf::Text::getLocalBounds
static const uintptr_t RVA_TEXT_FILL        = 0x004157d0;   // sf::Text::setFillColor
static const uintptr_t RVA_TEXT_OUTLINE     = 0x00415860;   // sf::Text::setOutlineColor
static const uintptr_t RVA_TEXT_THICK       = 0x004158d0;   // sf::Text::setOutlineThickness
static const uintptr_t RVA_RT_DRAW          = 0x00413d30;   // sf::RenderTarget::draw(const Drawable&, const RenderStates&)
static const uintptr_t RVA_MOUSE_PRESSED    = 0x0042bc20;   // sf::Mouse::isButtonPressed(button)
static const uintptr_t RVA_TRANSFORM_SETPOS = 0x00412b70;   // sf::Transformable::setPosition(x, y)
static const uintptr_t RVA_RENDERSTATES_DEF = 0x0078d648;   // sf::RenderStates::Default
static const size_t    OFF_CFG_OPEN         = 0xc8;          // ConfigGui: menu open (byte)
static const size_t    OFF_CFG_FADE_OUT     = 0xd0;          // ConfigGui: closing fade counter
static const size_t    OFF_CFG_FADE_IN      = 0xd4;          // ConfigGui: opening fade counter
static const size_t    OFF_CFG_PAGE_FADE    = 0xd8;          // ConfigGui: page-change fade counter
static const size_t    OFF_CFG_PAGE         = 0xdc;          // ConfigGui: page
static const size_t    OFF_CFG_MOUSE        = 0xe0;          // ConfigGui: mouse x, y (floats, menu coordinates)
static const size_t    OFF_CFG_SELINDEX     = 0xf0;          // ConfigGui: selected index on the page
static const size_t    OFF_CFG_CURSOR       = 0x288;         // ConfigGui: GuiCursor (its target at +0xc)
static const size_t    OFF_CFG_MAIN_BTNS    = 0x5f4;         // ConfigGui: main page vector<GuiButton*>
static const size_t    OFF_CFG_SELECTED     = 0x674;         // ConfigGui: selected element (confirm goes to it)
static const int       CHAL_PAGE            = 7;
static const int       CHAL_STOCK_BUTTONS   = 6;             // Settings, Controls, Unlocks, View Credits, Exit, Return
static const int       CHAL_BTN_INDEX       = 3;             // right after Unlocks
static const int       CHAL_BTN_STEP        = 0x14;          // the main page's row spacing
// The list: rows between the title and the Back button, scrolled a row at a time by up/down (which on a
// page the game doesn't know just add to or take from ConfigGui+0xf0, used here as the first row shown).
static const float     CHAL_LIST_TOP        = 52.f;
static const float     CHAL_ROW_H           = 32.f;
static const int       CHAL_ROWS_SHOWN      = 8;             // to y 308, above Back (332)

// From the community challenge board, each with the poster who made it (nullptr: ours, no credit shown) and who can do it (the board's
// Players: Both, Multi Only, Single Only). "Orange" is the plain eyebat (the board's red), "yellow" the
// champion one.
enum ChalPlayers { CP_BOTH, CP_MULTI, CP_SOLO };
struct ChallengeDef {
    const char* key; const char* name; const char* poster; ChalPlayers players; const char* desc;
    int set;       // the ChalSet it needs. Left out: vanilla, and "Requires Vanilla." ends the description
};
static const ChallengeDef g_challenges[] = {
    { "order_eyebat", "Order of the Eyebat", "It3mUs3r", CP_BOTH,
      "Bring an uncooked orange eyebat to the Rust Fiend's arena." },
    { "order_eyebat_ex", "Order of the Eyebat EX", "Blue", CP_BOTH,
      "Bring an uncooked black eyebat to the Rust Fiend's arena." },
    { "order_eyebat_sp", "Order of the Eyebat SP", "Max9999", CP_BOTH,
      "Let a summoned eyebat die in the Rust Fiend's arena." },
    { "order_yellowbat", "Order of the Yellowbat", "ddaviddddddd", CP_BOTH,
      "Bring a yellow eyebat to the Rust Fiend's arena." },
    { "drone_delivery", "Special Drone Delivery", "arifalien23", CP_BOTH,
      "Make a suicide mech explode on the Rust Fiend." },
    { "eyebat_high_priest", "Eyebat High Priest", "Blue", CP_BOTH,
      "Complete Order of the Eyebat, EX and SP (any runs)." },
    { "third_eye", "Open Your Third Eye", "arquiusGuy", CP_MULTI,
      "Complete Order of the Eyebat, EX and SP in the same run. Requires 3+ people." },
    { "new_order_eyebat", "New Order of the Eyebat", "Blue", CP_BOTH,
      "Bring an uncooked eyebat to Lost Adventurer Phase 2 (The final area, all orbs)." },
    { "new_world_order", "@NEW - W@RLD - ORDER@"   /* the eye emoji have no glyph in the game font */, "Blue", CP_MULTI,
      "Bring an uncooked orange, black and summoned eyebat to Lost Adventurer Phase 2 (The final area, all orbs). Requires 3+ people." },
    { "order_everything", "Order of Everything", "Blue", CP_MULTI,
      "Bring an uncooked orange eyebat, rat and fish and a live chicken to the Lost Adventurer Phase 1 (The final area, no orbs needed). Requires 4 people." },
    { "keymaster", "Keymaster", "Blue", CP_BOTH,
      "Have 12 keys in the team's combined inventory (Or 8 keys and 4 orbs)." },
    { "eyebat_master_quest", "Order of the Eyebat Master Quest", "Blue", CP_MULTI,
      "Bring 4 uncooked orange or black eyebats to Lost Adventurer Phase 2, all there at once (The final area, all orbs). Requires 4 people." },
    { "order_fish", "Order of the Fish", "Blue", CP_BOTH,
      "Bring an uncooked piranha to the Chimera in the Forest Temple." },
    { "new_order_fish", "New Order of the Fish", "chongo", CP_BOTH,
      "Bring an uncooked red piranha to the Chimera in the Forest Temple." },
    { "funeral_service", "Funeral Service", "diammentrodon", CP_BOTH,
      "Carry a dead chicken to the Lost Adventurer Phase 1 (The final area, no orbs needed)." },
    { "chicken_sandwich", "Chicken sandwich", "in", CP_MULTI,
      "Bring 2 live chickens to the Lost Adventurer Phase 1 (The final area, no orbs needed). Requires 4 people." },
    { "fish_master_quest", "Order of the Fish Master Quest", "Marshall", CP_MULTI,
      "In hard mode, bring 4 uncooked piranhas, at least 1 of them red, to Lost Adventurer Phase 2, all there at once (The final area, all orbs). Requires 4 people." },
    { "chicken_master_quest", "Order of the Chicken Master Quest", "ddaviddddddd", CP_MULTI,
      "In hard mode, bring 4 chickens to Lost Adventurer Phase 2, all there at once (The final area, all orbs). Requires 4 people." },
    // V Ultra's own (g_chalRules' CW_META, completed by chal_won and the blood count)
    { "woodsman_win", "Lumberjack", nullptr, CP_BOTH,
      "Win the game on normal mode as a Woodsman. In co-op, only Woodsman players get this, not the whole team.", CS_WOODSMAN },
    { "woodsman_hard", "Master Lumberjack", nullptr, CP_BOTH,
      "In hard mode, beat Lost Adventurer Phase 2 as a Woodsman (The final area, all orbs). In co-op, only Woodsman players get this, not the whole team.", CS_WOODSMAN },
    { "wisp_hard", "Will-o'-the-Wisp", nullptr, CP_BOTH,
      "In hard mode with the Wisp Curse on at 5000 or more damage, beat Lost Adventurer Phase 2 (The final area, all orbs).", CS_WISP },
    { "loop_hard", "Full Circle", nullptr, CP_BOTH,
      "In hard mode with looping on, beat Lost Adventurer Phase 2 twice in one run (The final area, all orbs).", CS_LOOP },
    { "bloody_20", "Blood Donor", nullptr, CP_BOTH,
      "Get 20 rewards from The Bloody in one run, all with one character. In co-op, only the player who does it gets this, not the whole team.", CS_MODDED },
    // Winning with a restriction rule on, in the order of their ChalSets (chal_won)
    { "rule_no_armor", "Birthday Suit", nullptr, CP_BOTH,
      "Win the game with the No Armor rule on. Nobody can wear armor, helmets, rings or other gear.", CS_NO_ARMOR },
    { "rule_no_weapons", "Unarmed and Dangerous", nullptr, CP_BOTH,
      "Win the game with the No Weapons rule on. Nobody can equip a melee weapon, wand or rod.", CS_NO_WEAPONS },
    { "rule_no_ranged", "Up Close and Personal", nullptr, CP_BOTH,
      "Win the game with the No Bows and No Bombs rules on.", CS_NO_RANGED },
    { "rule_no_consumables", "Cold Turkey", nullptr, CP_BOTH,
      "Win the game with the No Potions and No Scrolls rules on.", CS_NO_CONSUMABLES },
    { "rule_no_spells", "Disenchanted", nullptr, CP_BOTH,
      "Win the game with the No Spell Books and No Starting Spells rules on.", CS_NO_SPELLS },
    { "rule_no_trees", "Deforestation", nullptr, CP_BOTH,
      "Win the game with the No Skill Trees rule on. Nobody can spend skill points.", CS_NO_TREES },
    { "rule_no_backgrounds", "Nobody Special", nullptr, CP_BOTH,
      "Win the game with the No Backgrounds rule on.", CS_NO_BACKGROUNDS },
    { "rule_no_keys", "Locked Out", nullptr, CP_BOTH,
      "Win the game with the No Keys rule on.", CS_NO_KEYS },
    { "rule_no_carrying", "Look, Don't Touch", nullptr, CP_BOTH,
      "Win the game without picking up chickens, rats, eyebats, boxes or fairies (both No Picking Up rules on).", CS_NO_CARRYING },
    { "rule_bombs_only", "Have a Blast", nullptr, CP_BOTH,
      "Win the game with only bombs doing damage to enemies. Everyone starts with unlimited bombs.", CS_BOMBS_ONLY },
};
static const int N_CHALLENGES = sizeof(g_challenges) / sizeof(g_challenges[0]);
// Rows are as tall as their description's lines (CHAL_ROW_H for one line), set when the texts are built.
static const float CHAL_LIST_H = CHAL_ROWS_SHOWN * CHAL_ROW_H;   // the list's area, top to above Back
// A card, from the page's middle: the settings column on its left, then the text up to the right edge.
static const float CHAL_CARD_L = -230.f, CHAL_CARD_R = 222.f;
static const float CHAL_REQ_W = 120.f, CHAL_REQ_BTN_Y = 9.f, CHAL_REQ_BTN_H = 16.f, CHAL_REQ_GAP = 14.f;   // the button: whole 8 pixel tiles
static const float CHAL_REQ_RET_W = 104.f, CHAL_REQ_X_L = 106.f, CHAL_REQ_X_W = 24.f;   // Return Your Settings, narrower, and the X beside it (into the gap: the frame needs 3 tiles)
static const float CHAL_TEXT_L = CHAL_CARD_L + CHAL_REQ_W + CHAL_REQ_GAP;
static const float CHAL_DESC_W = CHAL_CARD_R - CHAL_TEXT_L;     // descriptions wrap at the text's width
static const float CHAL_TEXT_SCALE = 0.69f;                      // the list's text, against the font's size 8
static const float CHAL_NAME_H = 8.f;                           // the name line, scaled
static const float CHAL_ROW_PAD = 6.f;                          // below a card, the divider in its middle
static float g_chalRowH[N_CHALLENGES] = {};
static bool g_chalDone[N_CHALLENGES] = {};
// The filters (CHAL_FILTER_LABELS, kept in vultra_challenges.ini) leave the
// challenges shown in g_chalVis. Rows, scrolling and the bar all count in places in that list.
static const int N_CHAL_FILTERS = 5;
static const char* const CHAL_FILTER_KEYS[N_CHAL_FILTERS] = { "hide_completed", "hide_multiplayer", "hide_solo", "hide_vanilla", "hide_modded" };
static const char* const CHAL_FILTER_LABELS[N_CHAL_FILTERS] = { "Hide Completed", "Hide Multiplayer", "Hide Solo", "Hide Vanilla", "Hide Modded" };
static bool g_chalHide[N_CHAL_FILTERS] = {};
static int g_chalVis[N_CHALLENGES], g_chalVisN = 0;
static void chal_filter_apply() {
    g_chalVisN = 0;
    for (int i = 0; i < N_CHALLENGES; i++) {
        if (g_chalHide[0] && g_chalDone[i]) continue;
        if (g_chalHide[1] && g_challenges[i].players == CP_MULTI) continue;
        if (g_chalHide[2] && g_challenges[i].players == CP_SOLO) continue;
        if (g_chalHide[g_challenges[i].set != CS_VANILLA ? 4 : 3]) continue;
        g_chalVis[g_chalVisN++] = i;
    }
}
static float chal_row_h(int pos) { const float h = g_chalRowH[g_chalVis[pos]]; return h > 0.f ? h : CHAL_ROW_H; }
static float chal_rows_h(int from, int to) { float h = 0.f; for (int i = from; i < to; i++) h += chal_row_h(i); return h; }
static int chal_max_scroll() {   // the first place of the last screenful
    float h = 0.f;
    for (int i = g_chalVisN - 1; i >= 0; i--) { h += chal_row_h(i); if (h > CHAL_LIST_H + 0.01f) return i + 1; }
    return 0;
}
static float chal_view_h() { return chal_rows_h(chal_max_scroll(), g_chalVisN); }   // the last screenful's rows
static float chal_bar_h() { return chal_view_h() - CHAL_ROW_PAD; }                  // the scroll bar ends level with its last card

static void chal_read_completed() {   // on opening the page, not per frame
    char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
    WritePrivateProfileStringA(nullptr, nullptr, nullptr, path);   // flush the Win ini cache
    for (int i = 0; i < N_CHALLENGES; i++)
        g_chalDone[i] = GetPrivateProfileIntA("completed", g_challenges[i].key, 0, path) != 0;
    for (int f = 0; f < N_CHAL_FILTERS; f++) g_chalHide[f] = GetPrivateProfileIntA("filters", CHAL_FILTER_KEYS[f], 0, path) != 0;
    chal_filter_apply();
}

// Icons: what each card involves, in a row between its text and its status. Textures come from the game's own
// ResourceManager (loaded once, it keeps them). An icon is one frame of a sheet, cropped to the pixels that show,
// at 1:1 unless it is taller than CHAL_ICON_MAX_H (then scaled down to fit).
// A new challenge gets its icons in CHAL_CARD_ICONS too, adding a ChalIcon here for anything not yet listed.
enum ChalIcon { CI_NONE, CI_BAT, CI_BAT_DARK, CI_BAT_BLUE, CI_BAT_CHAMP, CI_RAT, CI_FISH, CI_CHICKEN, CI_MECH,
                CI_RUST_FIEND, CI_KEY, CI_ORB1, CI_ORB2, CI_ORB3, CI_ORB4, CI_LOST_ADV1, CI_LOST_ADV2,
                CI_FISH_RED, CI_CHICKEN_DEAD, CI_CHIMERA, CI_WOODSMAN, CI_WISP, CI_BLOODY,
                CI_HELMET, CI_CHESTPLATE, CI_SWORD, CI_CLUB, CI_BOW, CI_BOMB, CI_POTION, CI_SCROLL, CI_BOOK1, CI_BOOK2,
                CI_TREE1, CI_TREE2, CI_BACKGROUND1, CI_BACKGROUND2, CI_BOX, CI_FAIRY, CI_COUNT };
// pal: a palette swap from palette group grp ("bat" when grp is left out), or none
struct ChalIconSrc { const char* tex; const char* pal; int fw, fh, frame; const char* grp; };
static const ChalIconSrc CHAL_ICON_SRC[CI_COUNT] = {
    { nullptr, nullptr, 0, 0, 0 },
    { "monster/bat/bat.png",              nullptr,    16, 16, 0 },    // orange
    { "monster/bat/bat.png",              "dark",     16, 16, 0 },    // black
    { "monster/bat/bat.png",              "blue",     16, 16, 0 },    // summoned
    { "monster/bat/bat.png",              "champion", 16, 16, 0 },    // yellow
    { "monster/rat/idle_1.png",           nullptr,    24, 24, 0 },
    { "monster/piranha/piranha_swim.png", nullptr,    16, 16, 0 },    // the fish
    { "chicken/chicken_idle.png",         nullptr,    24, 24, 0 },
    { "monster/flying_mech/flying.png",   nullptr,    32, 32, 0 },    // the suicide mech
    { "monster/boss_mech/idle_l.png",     nullptr,    96, 48, 0 },    // the Rust Fiend
    { "items/items.png",                  nullptr,    20, 20, 62 },   // the boss key (frames as Item::setNameAndDescription sets them)
    { "items/items.png",                  nullptr,    20, 20, 24 },   // rune orbs, item types 218..221
    { "items/items.png",                  nullptr,    20, 20, 26 },
    { "items/items.png",                  nullptr,    20, 20, 28 },
    { "items/items.png",                  nullptr,    20, 20, 30 },
    { "monster/last_boss/first/idle.png",            nullptr, 40, 40, 0 },   // Lost Adventurer phase 1
    { "monster/last_boss/second/final_form_idle.png", nullptr, 64, 64, 0 },  // phase 2
    { "monster/piranha/piranha_swim.png", "champion", 16, 16, 0, "piranha" },   // the red (champion) piranha
    { "chicken/chicken_dead.png",         nullptr,    24, 24, 0 },
    { "monster/boss_chimera/idle.png",    nullptr,    96, 96, 0 },    // the Chimera (frame size as BossChimera sets it)
    { nullptr,                            nullptr,    14, 14, 0 },    // the Woodsman: his Axe tree's icon (chal_axe_icon)
    { "monster/wisp.png",                 nullptr,    16, 16, 0 },
    { "shrines/god_blood.png",            nullptr,    64, 64, 0 },    // The Bloody
    { "items/items-armor.png",            nullptr,    20, 20, 0 },
    { "items/items-armor.png",            nullptr,    20, 20, 96 },
    { "items/items-weapons.png",          nullptr,    20, 20, 16 },
    { "items/items-weapons.png",          nullptr,    20, 20, 36 },
    { "items/items-weapons.png",          nullptr,    20, 20, 26 },
    { "items/items-explosives.png",       nullptr,    20, 20, 0 },
    { "items/potions.png",                nullptr,    20, 20, 0 },
    { "items/scrolls.png",                nullptr,    20, 20, 10 },
    { "items/spell_books.png",            nullptr,    20, 20, 4 },
    { "items/spell_books.png",            nullptr,    20, 20, 8 },
    { "affinities/affinity_icons.png",    nullptr,    14, 14, 1 },    // skill trees
    { "affinities/affinity_icons.png",    nullptr,    14, 14, 2 },
    { "gui/character_menu/background_icons.png", nullptr, 24, 24, 5 },   // backgrounds
    { "gui/character_menu/background_icons.png", nullptr, 24, 24, 16 },
    { "doodads/crate_barrel.png",         nullptr,    16, 16, 0 },
    { "damsel/fairy/idle.png",            nullptr,    24, 24, 0 },
};
static const int CHAL_ICONS_MAX = 5;
static const float CHAL_ICON_MAX_H = 20.f, CHAL_ICON_GAP = 2.f, CHAL_COL_GAP = 8.f;
static const uint8_t CHAL_CARD_ICONS[][CHAL_ICONS_MAX] = {   // g_challenges order
    { CI_BAT, CI_RUST_FIEND }, { CI_BAT_DARK, CI_RUST_FIEND }, { CI_BAT_BLUE, CI_RUST_FIEND }, { CI_BAT_CHAMP, CI_RUST_FIEND },
    { CI_MECH, CI_RUST_FIEND },                               // Drone Delivery
    { CI_BAT, CI_BAT_DARK, CI_BAT_BLUE },                     // High Priest
    { CI_BAT, CI_BAT_DARK, CI_BAT_BLUE },                     // Third Eye
    { CI_BAT, CI_LOST_ADV2 },                                 // New Order
    { CI_BAT, CI_BAT_DARK, CI_BAT_BLUE, CI_LOST_ADV2 },       // New World Order
    { CI_BAT, CI_RAT, CI_FISH, CI_CHICKEN, CI_LOST_ADV1 },    // Everything
    { CI_KEY, CI_ORB1, CI_ORB2, CI_ORB3, CI_ORB4 },           // Keymaster
    { CI_BAT, CI_BAT_DARK, CI_LOST_ADV2 },                    // Eyebat Master Quest
    { CI_FISH, CI_CHIMERA },                                  // Order of the Fish
    { CI_FISH_RED, CI_CHIMERA },                              // New Order of the Fish
    { CI_CHICKEN_DEAD, CI_LOST_ADV1 },                        // Funeral Service
    { CI_CHICKEN, CI_CHICKEN, CI_LOST_ADV1 },                 // Chicken sandwich
    { CI_FISH, CI_FISH_RED, CI_LOST_ADV2 },                   // Fish Master Quest
    { CI_CHICKEN, CI_LOST_ADV2 },                             // Chicken Master Quest
    { CI_WOODSMAN, CI_LOST_ADV1 }, { CI_WOODSMAN, CI_LOST_ADV2 },   // Lumberjack, Master Lumberjack
    { CI_WISP, CI_LOST_ADV2 },                                // Will-o'-the-Wisp
    { CI_LOST_ADV2, CI_LOST_ADV2 },                           // Full Circle
    { CI_BLOODY },                                            // Blood Donor
    { CI_HELMET, CI_CHESTPLATE, CI_LOST_ADV1 }, { CI_SWORD, CI_CLUB, CI_LOST_ADV1 },   // Birthday Suit, Unarmed and Dangerous
    { CI_BOW, CI_BOMB, CI_LOST_ADV1 }, { CI_POTION, CI_SCROLL, CI_LOST_ADV1 },         // Up Close and Personal, Cold Turkey
    { CI_BOOK1, CI_BOOK2, CI_LOST_ADV1 }, { CI_TREE1, CI_TREE2, CI_LOST_ADV1 },        // Disenchanted, Deforestation
    { CI_BACKGROUND1, CI_BACKGROUND2, CI_LOST_ADV1 }, { CI_KEY, CI_LOST_ADV1 },        // Nobody Special, Locked Out
    { CI_CHICKEN, CI_RAT, CI_BAT, CI_BOX, CI_FAIRY },         // Look, Don't Touch
    { CI_BOMB, CI_LOST_ADV1 },                                // Have a Blast
};
static_assert(sizeof(CHAL_CARD_ICONS) / sizeof(CHAL_CARD_ICONS[0]) == sizeof(g_challenges) / sizeof(g_challenges[0]), "one icon list per challenge");
// What a restriction rule's card bans gets a red X over its icon: all but the boss, and Have a Blast bans none of its own.
static bool chal_icon_banned(int i, int icon) { const int set = g_challenges[i].set; return set >= CS_RULES_FIRST && set != CS_BOMBS_ONLY && icon != CI_LOST_ADV1; }
struct ChalIconImg { void* tex; float u, v, w, h, scale; };   // the crop in the texture, and its draw scale
static ChalIconImg g_chalIcon[CI_COUNT] = {};
static bool g_chalIconsLoaded = false;
static int chal_icon_count(int i) { int n = 0; while (n < CHAL_ICONS_MAX && CHAL_CARD_ICONS[i][n]) n++; return n; }
static float chal_icon_dw(int icon) { const ChalIconImg& m = g_chalIcon[icon]; return m.tex ? std::floor(m.w * m.scale) : 0.f; }
static float chal_icon_dh(int icon) { const ChalIconImg& m = g_chalIcon[icon]; return m.tex ? std::floor(m.h * m.scale) : 0.f; }
static float chal_icons_w(int i) {
    float w = 0.f;
    for (int k = 0, n = chal_icon_count(i); k < n; k++) { const float d = chal_icon_dw(CHAL_CARD_ICONS[i][k]); if (d > 0.f) w += (w > 0.f ? CHAL_ICON_GAP : 0.f) + d; }
    return w;
}
static float chal_icons_h(int i) {
    float h = 0.f;
    for (int k = 0, n = chal_icon_count(i); k < n; k++) { const float d = chal_icon_dh(CHAL_CARD_ICONS[i][k]); if (d > h) h = d; }
    return h;
}
// An MSVC std::string as the game's code lays it out.
struct ChalStr { union { char buf[16]; char* ptr; }; size_t size, cap; };
static const uintptr_t RVA_GAME_NEW = 0x004ccfa2, RVA_GET_TEXTURE = 0x0034cb20, RVA_GET_TEXTURE_PAL = 0x0034d370;
static const uintptr_t RVA_TEX_TO_IMAGE = 0x004169e0, RVA_IMAGE_PIXELS = 0x004184b0, RVA_IMAGE_DTOR = 0x00417ec0;
static void chal_str(ChalStr& s, const char* text, bool gameHeap, char* own) {
    const size_t n = strlen(text);
    if (n < 16) { memcpy(s.buf, text, n + 1); s.size = n; s.cap = 15; return; }
    s.ptr = gameHeap ? static_cast<char*>(reinterpret_cast<void* (__cdecl*)(size_t)>(g_base + RVA_GAME_NEW)(n + 1)) : own;
    memcpy(s.ptr, text, n + 1); s.size = n; s.cap = n;
}
static void* chal_axe_icon();   // the mod's own texture (after mod_texture)
static void* chal_texture(const ChalIconSrc& src) {
    if (!src.tex) return chal_axe_icon();
    void* tex = nullptr;
    if (src.pal) {   // ResourceManager::getTextureAltPalette: ecx = &name, edx = &group, push &palette, caller pops
        char own[64]; ChalStr name, grp, pal;
        chal_str(name, src.tex, false, own); chal_str(grp, src.grp ? src.grp : "bat", false, nullptr); chal_str(pal, src.pal, false, nullptr);
        void* fn = reinterpret_cast<void*>(g_base + RVA_GET_TEXTURE_PAL);
        __asm {
            lea eax, pal
            push eax
            lea ecx, name
            lea edx, grp
            call fn
            add esp, 4
            mov tex, eax
        }
    }
    if (!tex) {   // ResourceManager::getTexture: the name by value on the stack (it frees it), cl = 0, caller pops
        ChalStr name; chal_str(name, src.tex, true, nullptr);
        void* fn = reinterpret_cast<void*>(g_base + RVA_GET_TEXTURE);
        __asm {
            sub esp, 24
            mov edi, esp
            lea esi, name
            mov ecx, 6
            rep movsd
            xor ecx, ecx
            call fn
            add esp, 24
            mov tex, eax
        }
    }
    return tex;
}
// The frame's visible pixels: the texture is read back once (sf::Texture::copyToImage), on page open.
static bool chal_icon_crop(void* tex, const ChalIconSrc& src, ChalIconImg& out) {
    alignas(8) uint8_t img[64] = {};   // sf::Image: size (2 x unsigned), then the pixel vector
    reinterpret_cast<void* (__thiscall*)(void*, void*)>(g_base + RVA_TEX_TO_IMAGE)(tex, img);
    const unsigned W = reinterpret_cast<unsigned*>(img)[0], H = reinterpret_cast<unsigned*>(img)[1];
    const uint8_t* px = reinterpret_cast<const uint8_t* (__thiscall*)(void*)>(g_base + RVA_IMAGE_PIXELS)(img);
    bool found = false;
    const unsigned cols = src.fw > 0 ? W / src.fw : 0;
    if (px && cols) {
        const unsigned fx = (src.frame % cols) * src.fw, fy = (src.frame / cols) * src.fh;
        unsigned x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
        for (unsigned y = fy; y < fy + src.fh && y < H; y++)
            for (unsigned x = fx; x < fx + src.fw && x < W; x++)
                if (px[(y * W + x) * 4 + 3]) { if (x < x0) x0 = x; if (y < y0) y0 = y; if (x > x1) x1 = x; if (y > y1) y1 = y; found = true; }
        if (found) {
            out.u = static_cast<float>(x0); out.v = static_cast<float>(y0);
            out.w = static_cast<float>(x1 - x0 + 1); out.h = static_cast<float>(y1 - y0 + 1);
            out.scale = out.h > CHAL_ICON_MAX_H ? CHAL_ICON_MAX_H / out.h : 1.f;
        }
    }
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_IMAGE_DTOR)(img);
    return found;
}
static float chal_status_col_w();
static void chal_icons_load() {   // once, on the main thread
    if (g_chalIconsLoaded) return;
    g_chalIconsLoaded = true;
    for (int k = 1; k < CI_COUNT; k++) {
        const ChalIconSrc& src = CHAL_ICON_SRC[k];
        void* tex = chal_texture(src);
        if (tex && chal_icon_crop(tex, src, g_chalIcon[k])) g_chalIcon[k].tex = tex;
        else logmsg("[chal] icon %s (%s) frame %d not loaded", src.tex ? src.tex : "axe", src.pal ? src.pal : "-", src.frame);
    }
}

// sf::Text objects, built once (the font is needed, and it only exists once the game has loaded it) and
// kept for good. Only the ones made to measure a line while wrapping are destroyed, with sf::Text's
// destructor (inlined in the game: its one copy is the identical code the linker kept for TextWipe's).
static const uintptr_t RVA_TEXT_DTOR = 0x00026400;
struct ChalText { alignas(16) uint8_t mem[0x200]; float w, h; uint8_t rgb[3]; int alpha; };
static ChalText g_chalTitle, g_chalName[N_CHALLENGES], g_chalBy[N_CHALLENGES], g_chalDesc[N_CHALLENGES], g_chalStatus[2], g_chalToastHead;
static const unsigned CHEAT_TOAST = CHEAT_DEBUG | CHEAT_SETTINGS;   // what a toast can name (chal_run_cheats(set))
static ChalText g_chalToastCheated[CHEAT_TOAST + 1];   // the red toasts' top line, for each mask of cheats (built when needed)
static bool     g_chalToastCheatedBuilt[CHEAT_TOAST + 1];
static ChalText g_chalToastName[N_CHALLENGES];   // the names again at full size, for the toast
static ChalText g_chalFilterText[N_CHAL_FILTERS];
static ChalText g_chalReqText[4], g_chalReqMetText, g_chalReqHostText;   // the settings column (ChalReq's label)
static void* g_chalFont = nullptr;
static uint8_t* g_chalReqBtn[3] = {};   // the settings column's buttons: one for each ChalReq btn, then the X. Drawn on every card
static uint8_t* g_chalBack = nullptr;   // the page's Back button (one, shared: only one menu is open at a time)

static float chal_status_col_w() { return g_chalStatus[0].w > g_chalStatus[1].w ? g_chalStatus[0].w : g_chalStatus[1].w; }
static void chal_text_build(ChalText& t, const char* utf8, unsigned size, uint8_t r, uint8_t g, uint8_t b) {
    typedef void* (__fastcall *assign_t)(void* s, void* edx, const char* p, size_t n);
    typedef void* (__fastcall *fromUtf8_t)(void* out, const void* in);
    typedef void  (__thiscall *dtor_t)(void* self);
    typedef void  (__thiscall *textCtor_t)(void* self, const void* str, const void* font, unsigned size);
    typedef float* (__thiscall *bounds_t)(const void* self, float* out);
    typedef void  (__thiscall *color_t)(void* self, const uint8_t* rgba);
    MsvcString s = {}; s.cap = 15;
    reinterpret_cast<assign_t>(g_base + 0x0000b2b0)(&s, nullptr, utf8, strlen(utf8));   // std::string::assign
    alignas(8) uint8_t u32[0x18];
    reinterpret_cast<fromUtf8_t>(g_base + RVA_STR_FROM_UTF8)(u32, &s);
    reinterpret_cast<textCtor_t>(g_base + RVA_TEXT_CTOR)(t.mem, u32, g_chalFont, size);
    reinterpret_cast<dtor_t>(g_base + RVA_U32STR_DTOR)(u32);
    reinterpret_cast<dtor_t>(g_base + RVA_STR_DTOR)(&s);
    t.rgb[0] = r; t.rgb[1] = g; t.rgb[2] = b;
    t.alpha = -1;   // colours are set on the first draw
    reinterpret_cast<void (__thiscall*)(void*, float)>(g_base + RVA_TEXT_THICK)(t.mem, size >= 16 ? 2.f : 1.f);
    float rect[4] = {};
    reinterpret_cast<bounds_t>(g_base + RVA_TEXT_BOUNDS)(t.mem, rect);
    t.w = rect[2];
    t.h = rect[1] + rect[3];
}
static const uintptr_t RVA_TRANSFORM_SETSCALE = 0x00412c30;   // sf::Transformable::setScale(x, y)
static void chal_text_scale(ChalText& t, float k) {
    reinterpret_cast<void (__thiscall*)(void*, float, float)>(g_base + RVA_TRANSFORM_SETSCALE)(t.mem + 4, k, k);
    t.w *= k; t.h *= k;
}
static float chal_text_width(const char* utf8, unsigned size) {   // a line's width, for wrapping
    ChalText tmp;
    chal_text_build(tmp, utf8, size, 0, 0, 0);
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_TEXT_DTOR)(tmp.mem);
    return tmp.w;
}
// The text into out with each space that would let a line run past maxW turned into a newline. Returns
// the lines. Measures the line so far plus the next word, so each line is built once per word.
static const int CHAL_DESC_MAX = 1024;
static int chal_wrap(const char* in, unsigned size, float maxW, char (&out)[CHAL_DESC_MAX]) {
    strncpy_s(out, in, _TRUNCATE);
    int lines = 1;
    char* lineStart = out;
    for (char* p = out; *p; ) {
        char* e = p;
        while (*e && *e != ' ') e++;      // e: the end of the word starting at p
        const char keep = *e;
        *e = 0;
        const bool tooWide = p > lineStart && chal_text_width(lineStart, size) > maxW;
        *e = keep;
        if (tooWide) { p[-1] = '\n'; lineStart = p; lines++; }   // the space before the word starts a new line
        if (!*e) break;
        p = e + 1;
    }
    return lines;
}
static bool chal_texts_ready() {
    void* font = reinterpret_cast<void* (__cdecl*)()>(g_base + RVA_DEFAULT_FONT)();
    if (!font) return g_chalFont != nullptr;
    if (font == g_chalFont) return true;
    g_chalFont = font;   // first time, or the font changed (language): build again
    chal_text_build(g_chalTitle, "CHALLENGES", 16, 230, 230, 230);
    for (int i = 0; i < N_CHALLENGES; i++) {
        chal_text_build(g_chalToastName[i], g_challenges[i].name, 8, 240, 200, 90);
        chal_text_build(g_chalName[i], g_challenges[i].name, 8, 240, 200, 90);
        chal_text_scale(g_chalName[i], CHAL_TEXT_SCALE);
        if (!g_challenges[i].poster) continue;
        char by[64]; snprintf(by, sizeof(by), "by %s", g_challenges[i].poster);
        chal_text_build(g_chalBy[i], by, 8, 150, 150, 150);
        chal_text_scale(g_chalBy[i], CHAL_TEXT_SCALE);
    }
    ChalText one, two;   // the line step: one line's bottom to two lines'
    chal_text_build(one, "Ag", 8, 0, 0, 0);
    chal_text_build(two, "Ag\nAg", 8, 0, 0, 0);
    const float lineH = two.h - one.h > 0.f ? two.h - one.h : 10.f;
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_TEXT_DTOR)(one.mem);
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_TEXT_DTOR)(two.mem);
    chal_text_build(g_chalStatus[0], "Not completed", 8, 150, 150, 150);
    chal_text_build(g_chalStatus[1], "Completed", 8, 110, 220, 120);
    chal_text_scale(g_chalStatus[0], CHAL_TEXT_SCALE);
    chal_text_scale(g_chalStatus[1], CHAL_TEXT_SCALE);
    chal_icons_load();
    // Three columns: name and description, then the icons, then the status. More icons leave the text less room.
    for (int i = 0; i < N_CHALLENGES; i++) {
        char wrapped[CHAL_DESC_MAX];
        const float iw = chal_icons_w(i);
        const float descW = CHAL_DESC_W - chal_status_col_w() - CHAL_COL_GAP - (iw > 0.f ? iw + CHAL_COL_GAP : 0.f);
        char desc[CHAL_DESC_MAX];
        snprintf(desc, sizeof(desc), "%s%s", g_challenges[i].desc, g_challenges[i].set != CS_VANILLA ? "" : " Requires Vanilla.");
        const int lines = chal_wrap(desc, 8, descW / CHAL_TEXT_SCALE, wrapped);
        chal_text_build(g_chalDesc[i], wrapped, 8, 200, 200, 200);
        chal_text_scale(g_chalDesc[i], CHAL_TEXT_SCALE);
        float h = CHAL_NAME_H + lines * lineH * CHAL_TEXT_SCALE;
        const float ih = chal_icons_h(i);
        if (h < ih) h = ih;
        if (h < CHAL_REQ_BTN_Y + CHAL_REQ_BTN_H) h = CHAL_REQ_BTN_Y + CHAL_REQ_BTN_H;
        g_chalRowH[i] = std::ceil(h + CHAL_ROW_PAD);
    }
    for (int f = 0; f < N_CHAL_FILTERS; f++) {
        chal_text_build(g_chalFilterText[f], CHAL_FILTER_LABELS[f], 8, 200, 200, 200);
        chal_text_scale(g_chalFilterText[f], CHAL_TEXT_SCALE);
    }
    static const char* const reqs[4] = { "Required Settings Not Met", "Pick Your Character Again", "Start A New Run", "Everyone Needs The Mod" };
    for (int k = 0; k < 4; k++) { chal_text_build(g_chalReqText[k], reqs[k], 8, 235, 90, 80); chal_text_scale(g_chalReqText[k], CHAL_TEXT_SCALE); }
    chal_text_build(g_chalReqMetText, "Required Settings Met", 8, 110, 220, 120);
    chal_text_scale(g_chalReqMetText, CHAL_TEXT_SCALE);
    chal_text_build(g_chalReqHostText, "Set By The Host", 8, 150, 150, 150);
    chal_text_scale(g_chalReqHostText, CHAL_TEXT_SCALE);
    chal_text_build(g_chalToastHead, "Challenge Complete!", 8, 110, 220, 120);
    memset(g_chalToastCheatedBuilt, 0, sizeof(g_chalToastCheatedBuilt));
    return true;
}
// A red toast's top line: "Not recorded, Debug cheats used: " and the cheats in the mask, or that the settings
// weren't the required ones. Built the first time a
// mask shows (texts ready).
static ChalText& chal_toast_cheated_head(unsigned mask) {
    mask &= CHEAT_TOAST;
    if (!g_chalToastCheatedBuilt[mask]) {
        static const struct { unsigned bit; const char* name; } names[] = {
            {CHEAT_WARP, "F11 warp"}, {CHEAT_SKILL, "skill points"}, {CHEAT_REGENS, "regens"},
            {CHEAT_BOOKS, "spellbooks"}, {CHEAT_WEAPONS, "weapons"}, {CHEAT_BOMBS, "unlimited bombs"},
        };
        char line[160] = "Not recorded, Debug cheats used: ";
        if (!(mask & ~CHEAT_SETTINGS)) strcpy_s(line, "Not recorded, Cheated: Required Settings Not Met");
        bool first = true;
        for (const auto& n : names)
            if (mask & n.bit) { if (!first) strcat_s(line, ", "); strcat_s(line, n.name); first = false; }
        chal_text_build(g_chalToastCheated[mask], line, 8, 235, 90, 80);
        g_chalToastCheatedBuilt[mask] = true;
    }
    return g_chalToastCheated[mask];
}
static void chal_text_draw(ChalText& t, void* target, float x, float y, float alpha) {
    typedef void (__thiscall *color_t)(void* self, const uint8_t* rgba);
    typedef void (__thiscall *draw_t)(void* target, const void* drawable, const void* states);
    const int A = static_cast<int>(alpha * 255.f);
    if (A != t.alpha) {   // fade with the menu: recolour only when the alpha changes (during a fade)
        t.alpha = A;
        const uint8_t fill[4] = { t.rgb[0], t.rgb[1], t.rgb[2], static_cast<uint8_t>(A) }, black[4] = { 0, 0, 0, static_cast<uint8_t>(A) };
        reinterpret_cast<color_t>(g_base + RVA_TEXT_FILL)(t.mem, fill);
        reinterpret_cast<color_t>(g_base + RVA_TEXT_OUTLINE)(t.mem, black);
    }
    reinterpret_cast<void (__thiscall*)(void*, float, float)>(g_base + RVA_TRANSFORM_SETPOS)(t.mem + 4, std::floor(x), std::floor(y));
    reinterpret_cast<draw_t>(g_base + RVA_RT_DRAW)(target, t.mem, reinterpret_cast<const void*>(g_base + RVA_RENDERSTATES_DEF));
}

static uint8_t* chal_make_button(int x, int y, int w, int h, const char* label) {
    typedef void (__thiscall *btnCtor_t)(void* self, int x, int y, int w, int h, bool b, MsvcString label, MsvcString tip);
    if (!g_opnew) return nullptr;
    uint8_t* b = static_cast<uint8_t*>(g_opnew(0x39c));
    if (!b) return nullptr;
    MsvcString lbl = {}, tip = {};
    lbl.cap = tip.cap = 15;
    static_assert(sizeof(ChalStr) == sizeof(MsvcString), "the same std::string");
    chal_str(reinterpret_cast<ChalStr&>(lbl), label, true, nullptr);   // a long one on the game's heap, which the constructor frees
    reinterpret_cast<btnCtor_t>(g_base + RVA_GUIBUTTON_CTOR)(b, x, y, w, h, true, lbl, tip);
    return b;
}

typedef void (__fastcall *cfgVoid_t)(void* self, void* edx);
static cfgVoid_t g_cfgInitTramp = nullptr, g_cfgStepTramp = nullptr;
static void __fastcall det_cfgInitialize(void* self, void* edx) {
    g_cfgInitTramp(self, edx);   // cleanUp (at its start) deletes the old buttons, ours included
    uint8_t** v = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(self) + OFF_CFG_MAIN_BTNS);   // begin/end/cap
    if (!v[0] || (v[1] - v[0]) / 4 != CHAL_STOCK_BUTTONS) { logmsg("[chal] main page has %d buttons, not 6: no Challenges button",
                                                                   v[0] ? (int)((v[1] - v[0]) / 4) : -1); return; }
    uint8_t** btn = reinterpret_cast<uint8_t**>(v[0]);
    const int x = *reinterpret_cast<int*>(btn[CHAL_BTN_INDEX] + 0x30), y = *reinterpret_cast<int*>(btn[CHAL_BTN_INDEX] + 0x34);
    uint8_t* b = chal_make_button(x, y, 0x78, 0x10, "Challenges");   // where View Credits was
    if (!b) return;
    for (int i = CHAL_BTN_INDEX; i < CHAL_STOCK_BUTTONS; i++) *reinterpret_cast<int*>(btn[i] + 0x34) += CHAL_BTN_STEP;
    if (v[1] == v[2]) {   // full: grow with the game's allocator (the game frees it)
        const size_t n = (size_t)(v[1] - v[0]);
        uint8_t* nb = static_cast<uint8_t*>(g_opnew(n * 2));
        if (!nb) return;
        memcpy(nb, v[0], n);
        g_opdel(v[0]);
        v[0] = nb; v[1] = nb + n; v[2] = nb + n * 2;
    }
    uint8_t* at = v[0] + CHAL_BTN_INDEX * 4;
    memmove(at + 4, at, (size_t)(v[1] - at));
    *reinterpret_cast<uint8_t**>(at) = b;
    v[1] += 4;
}

static bool g_chalOpened = false;
static void __cdecl chal_open(uint8_t* gui) {   // the Challenges button was pressed
    chal_read_completed();
    *reinterpret_cast<int*>(gui + OFF_CFG_PAGE) = CHAL_PAGE;
    *reinterpret_cast<int*>(gui + OFF_CFG_PAGE_FADE) = 10;   // as the stock pages do
    g_chalOpened = true;   // det_cfgStep starts the list at the top (step sets +0xf0 to the hovered button after this)
}
static uintptr_t g_cfgMainNext = 0;
static uint32_t g_cfgMainTable[CHAL_STOCK_BUTTONS + 1];
__declspec(naked) static void det_cfgChallenges() {   // jump-table slot CHAL_BTN_INDEX, inside stepMain's loop (esi = ConfigGui)
    __asm {
        pushad
        push esi
        call chal_open
        add  esp, 4
        popad
        jmp  dword ptr [g_cfgMainNext]
    }
}

// The scroll bar, right of the list, shown only when the list is longer than the rows shown.
static const float CHAL_BAR_W = 4.f;
static float chal_bar_x(float cx) { return cx + CHAL_CARD_R + 5.f; }
// The filters: a row of checkboxes under the title, each a box and its label.
static const float CHAL_FILTER_Y = 41.f, CHAL_FILTER_BOX = 6.f, CHAL_FILTER_GAP = 16.f;
static void chal_filter_layout(float cx, float* x, float* w) {   // each filter's left and width (box + label)
    float at = cx + CHAL_CARD_L;
    for (int f = 0; f < N_CHAL_FILTERS; f++) {
        x[f] = at;
        w[f] = CHAL_FILTER_BOX + 3.f + g_chalFilterText[f].w;
        at += w[f] + CHAL_FILTER_GAP;
    }
}
static uint8_t* g_chalCfg = nullptr;   // the pause menu last stepped (the test harness opens the page on it)
// Keyboard and gamepad: ConfigGui::left/right/up/down are hooked for this page. Up past the list's top goes
// to the filters, left and right move along them, down goes back to the list. Left from the list goes to the first
// card's settings button, right goes back. A filter in focus is a
// hidden GuiButton laid over it (g_chalFilterBtn): it is the selected element, so confirm presses it and the
// game's pointer points at it.
static int g_chalFocus = -1;               // the filter in focus, or -1 (the list and Back)
static uint8_t* g_chalFilterBtn = nullptr;
static void chal_filter_toggle(int f, int& scroll) {
    g_chalHide[f] = !g_chalHide[f];
    char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
    WritePrivateProfileStringA("filters", CHAL_FILTER_KEYS[f], g_chalHide[f] ? "1" : "0", path);
    chal_filter_apply();
    scroll = 0;
}
// The settings column, by the ChalSet the card's challenge needs.
struct ChalReq { int label; int btn; };   // label: why a run now wouldn't count (g_chalReqText), -1 when it would
                                          // btn: 0 use the required settings, 1 return the player's own, -1 none
static bool g_chalPartyBad[CS_COUNT] = {}, g_chalPeersBad = false;   // for each set / the rules' sets, looked at twice a second while the page is open
static bool chal_in_run();                // (Challenge tracking, below)
static ChalReq chal_req(int set) {
    ChalReq r = { -1, -1 };
    const unsigned un = g_chalUnmet[set];
    const bool partyOk = !g_chalPartyBad[set];
    if (un) r.label = 0;
    else if (g_chalPeersBad && set >= CS_RULES_FIRST) r.label = 3;
    else if (chal_in_run()) { if (chal_run_cheats(set) || !partyOk) r.label = 2; }
    else if (g_chalKitCheats & chal_debug_bits(set)) r.label = 2;
    else if (!partyOk) r.label = 1;
    const bool hosts = g_cfgOvrActive || g_cfgVanilla;   // playing with a host's settings: only the local ones are ours
    if ((un & UNMET_LOCAL) || (un && !hosts)) r.btn = 0;
    else if (g_chalSaved) r.btn = 1;
    return r;
}
static int chal_set_at(int pos) { return pos >= 0 && pos < g_chalVisN ? g_challenges[g_chalVis[pos]].set : CS_VANILLA; }   // the card in that place
static void chal_req_press(int btn, int set) {
    if (btn == 0) chal_settings_apply(set);
    else if (btn == 1) chal_settings_return();
    else if (btn == 2) chal_settings_keep();
}
static float chal_req_l(int btn) { return btn == 2 ? CHAL_REQ_X_L : 0.f; }   // from the column's left edge
static float chal_req_w(int btn) { return btn == 2 ? CHAL_REQ_X_W : btn == 1 ? CHAL_REQ_RET_W : CHAL_REQ_W; }
static int chal_req_at(int btn, float x) {   // the button at x (from the column's left edge), -1 none
    if (btn >= 0 && x >= 0.f && x < chal_req_w(btn)) return btn;
    return btn == 1 && x >= CHAL_REQ_X_L && x < CHAL_REQ_X_L + CHAL_REQ_X_W ? 2 : -1;
}
static const int CHAL_FOCUS_REQ = N_CHAL_FILTERS;      // g_chalFocus: the settings button of the first card shown
static const int CHAL_FOCUS_X = CHAL_FOCUS_REQ + 1;    // and the X beside it
typedef void (__fastcall *cfgDir_t)(void* self, void* edx);
static cfgDir_t g_cfgDirTramp[4] = {};   // left, right, up, down
static bool chal_dir(void* self, int dir) {   // true when the page took it
    uint8_t* g = static_cast<uint8_t*>(self);
    if (*reinterpret_cast<int*>(g + OFF_CFG_PAGE) != CHAL_PAGE) return false;
    uint32_t* done = *reinterpret_cast<uint32_t**>(g + 0xb8);   // the game's once-a-frame flags, one per direction
    if (done) { if (*done & (1u << dir)) return true; *done |= 1u << dir; }
    int& scroll = *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX);
    switch (dir) {
    case 0: if (g_chalFocus < 0) { if (g_chalVisN > 0 && chal_req(chal_set_at(scroll)).btn >= 0) g_chalFocus = CHAL_FOCUS_REQ; }
            else if (g_chalFocus == CHAL_FOCUS_X) g_chalFocus = CHAL_FOCUS_REQ;
            else if (g_chalFocus > 0 && g_chalFocus < CHAL_FOCUS_REQ) g_chalFocus--;
            break;
    case 1: if (g_chalFocus >= CHAL_FOCUS_REQ) g_chalFocus = g_chalFocus == CHAL_FOCUS_REQ && chal_req(chal_set_at(scroll)).btn == 1 ? CHAL_FOCUS_X : -1; else if (g_chalFocus >= 0 && g_chalFocus < N_CHAL_FILTERS - 1) g_chalFocus++; break;
    case 2: if (g_chalFocus < 0 || g_chalFocus >= CHAL_FOCUS_REQ) { if (scroll > 0) scroll--; else g_chalFocus = 0; } break;
    case 3: if (g_chalFocus >= 0 && g_chalFocus < CHAL_FOCUS_REQ) g_chalFocus = -1; else scroll++; break;   // det_cfgStep keeps scroll in range
    }
    return true;
}
static void __fastcall det_cfgLeft(void* self, void* edx)  { if (!chal_dir(self, 0)) g_cfgDirTramp[0](self, edx); }
static void __fastcall det_cfgRight(void* self, void* edx) { if (!chal_dir(self, 1)) g_cfgDirTramp[1](self, edx); }
static void __fastcall det_cfgUp(void* self, void* edx)    { if (!chal_dir(self, 2)) g_cfgDirTramp[2](self, edx); }
static void __fastcall det_cfgDown(void* self, void* edx)  { if (!chal_dir(self, 3)) g_cfgDirTramp[3](self, edx); }
static void __fastcall det_cfgStep(void* self, void* edx) {
    static bool prevDown = false, armed = false, dragging = false;
    g_cfgStepTramp(self, edx);
    uint8_t* g = static_cast<uint8_t*>(self);
    g_chalCfg = g;
    const bool down = reinterpret_cast<bool (__cdecl*)(int)>(g_base + RVA_MOUSE_PRESSED)(0);   // left button
    const bool was = prevDown;
    prevDown = down;
    if (*reinterpret_cast<int*>(g + OFF_CFG_PAGE) != CHAL_PAGE) { armed = dragging = false; g_chalFocus = -1; return; }
    if (!g_chalBack) g_chalBack = chal_make_button(0xd8, 0x14c, 0x50, 0x10, "Back");   // where Options has its Back
    if (!g_chalFilterBtn) g_chalFilterBtn = chal_make_button(0, 0, 8, 8, "");
    static const char* const reqLabels[3] = { "Use Required Settings", "Return Your Settings", "X" };
    for (int k = 0; k < 3; k++)
        if (!g_chalReqBtn[k]) g_chalReqBtn[k] = chal_make_button(0, 0, (int)chal_req_w(k), (int)CHAL_REQ_BTN_H, reqLabels[k]);
    uint8_t* b = g_chalBack;
    if (!b) return;
    const float mx = *reinterpret_cast<float*>(g + OFF_CFG_MOUSE), my = *reinterpret_cast<float*>(g + OFF_CFG_MOUSE + 4);
    const int bx = *reinterpret_cast<int*>(b + 0x30), by = *reinterpret_cast<int*>(b + 0x34);
    const int bw = *reinterpret_cast<int*>(b + 0x38), bh = *reinterpret_cast<int*>(b + 0x3c);
    const bool over = mx >= bx && my >= by && mx < bx + bw && my < by + bh;
    // Scrolling: up/down moved +0xf0 a row; a press on the scroll bar (or a drag started there) puts the
    // list where the pointer is along the bar.
    int& scroll = *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX);
    if (g_chalOpened) { g_chalOpened = false; scroll = 0; g_chalFocus = -1; }
    const float barX = chal_bar_x(bx + bw * 0.5f), barH = chal_bar_h();
    if (chal_max_scroll() > 0) {
        if (down && !was) dragging = mx >= barX - 4.f && mx < barX + CHAL_BAR_W + 4.f && my >= CHAL_LIST_TOP && my < CHAL_LIST_TOP + barH;
        if (!down) dragging = false;
        if (dragging)
        {   // the row whose middle is nearest the pointer's place along the whole list, less half a screen
            const float want = (my - CHAL_LIST_TOP) / barH * chal_rows_h(0, g_chalVisN) - chal_view_h() * 0.5f;
            float acc = 0.f; int r = 0;
            while (r < g_chalVisN && acc + chal_row_h(r) * 0.5f < want) acc += chal_row_h(r++);
            scroll = r;
        }
    }
    // A press on a filter (its box or its label) flips it, saves it, and starts the list at the top.
    float fx[N_CHAL_FILTERS] = {}, fw[N_CHAL_FILTERS] = {};
    if (g_chalFont) chal_filter_layout(bx + bw * 0.5f, fx, fw);
    if (down && !was && g_chalFont)
        for (int f = 0; f < N_CHAL_FILTERS; f++)
            if (mx >= fx[f] - 2.f && mx < fx[f] + fw[f] + 2.f && my >= CHAL_FILTER_Y - 3.f && my < CHAL_FILTER_Y + CHAL_FILTER_BOX + 3.f)
                chal_filter_toggle(f, scroll);
    if (scroll < 0) scroll = 0;
    if (scroll > chal_max_scroll()) scroll = chal_max_scroll();
    // The settings button, on every card shown.
    static int partyWait = 0;
    if (--partyWait <= 0 || *reinterpret_cast<int*>(g + OFF_CFG_PAGE_FADE) > 0) {
        partyWait = 30;
        for (int s = 0; s < CS_COUNT; s++) g_chalPartyBad[s] = !chal_party_ok(s, !chal_in_run());
        g_chalPeersBad = !chal_peers_ok(CS_RULES_FIRST);
    }
    const float reqX = bx + bw * 0.5f + CHAL_CARD_L;
    if (down && !was && g_chalFont && mx >= reqX && mx < reqX + CHAL_REQ_X_L + CHAL_REQ_X_W) {
        float y = CHAL_LIST_TOP;
        for (int pos = scroll; pos < g_chalVisN && y + chal_row_h(pos) <= CHAL_LIST_TOP + CHAL_LIST_H + 0.01f; y += chal_row_h(pos++)) {
            const float top = y + CHAL_REQ_BTN_Y;
            if (my < top || my >= top + CHAL_REQ_BTN_H) continue;
            const int set = chal_set_at(pos), reqAt = chal_req_at(chal_req(set).btn, mx - reqX);
            if (reqAt >= 0) chal_req_press(reqAt, set);
            break;
        }
    }
    const int firstSet = chal_set_at(scroll);   // the first card shown, whose button the keyboard goes to
    const ChalReq rq = chal_req(firstSet);
    if (g_chalFocus == CHAL_FOCUS_X && rq.btn != 1) g_chalFocus = CHAL_FOCUS_REQ;
    if (g_chalFocus == CHAL_FOCUS_REQ && (rq.btn < 0 || g_chalVisN == 0)) g_chalFocus = -1;
    // A click: pressed and let go over the button. Kept apart from +0x2d, which keyboard/gamepad confirm uses.
    if (down && !was) armed = over;
    if (!down && was && armed && over) b[0x6e] = 1;
    if (!down) armed = false;
    typedef void (__thiscall *elemStep_t)(void* self, int x, int y);
    uint8_t* fb = g_chalFilterBtn;
    if (g_chalFocus >= 0 && fb && g_chalFont) {   // a filter or a settings button in focus: the hidden button over it is the selected one
        const bool req = g_chalFocus >= CHAL_FOCUS_REQ;
        const int reqBtn = g_chalFocus == CHAL_FOCUS_X ? 2 : rq.btn;
        *reinterpret_cast<int*>(fb + 0x30) = static_cast<int>(req ? reqX + chal_req_l(reqBtn) : fx[g_chalFocus]);
        *reinterpret_cast<int*>(fb + 0x34) = static_cast<int>(req ? CHAL_LIST_TOP + CHAL_REQ_BTN_Y : CHAL_FILTER_Y - 1.f);
        *reinterpret_cast<int*>(fb + 0x38) = static_cast<int>(req ? chal_req_w(reqBtn) : fw[g_chalFocus]);
        *reinterpret_cast<int*>(fb + 0x3c) = static_cast<int>(req ? CHAL_REQ_BTN_H : CHAL_FILTER_BOX + 2.f);
        b[4] = 0;
        fb[4] = 1;
        (*reinterpret_cast<elemStep_t**>(fb))[3](fb, static_cast<int>(mx), static_cast<int>(my));
        *reinterpret_cast<uint8_t**>(g + OFF_CFG_SELECTED) = fb;       // confirm (Client::handleInput) presses it
        *reinterpret_cast<uint8_t**>(g + OFF_CFG_CURSOR + 0xc) = fb;
        reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_GUICURSOR_STEP)(g + OFF_CFG_CURSOR);
        if (reinterpret_cast<bool (__thiscall*)(void*)>(g_base + RVA_GUIBUTTON_POLL)(fb)) { if (req) chal_req_press(reqBtn, firstSet); else chal_filter_toggle(g_chalFocus, scroll); }
        (*reinterpret_cast<elemStep_t**>(b))[3](b, static_cast<int>(mx), static_cast<int>(my));
        if (reinterpret_cast<bool (__thiscall*)(void*)>(g_base + RVA_GUIBUTTON_POLL)(b)) {   // Back clicked with the mouse
            g_chalFocus = -1;
            *reinterpret_cast<int*>(g + OFF_CFG_PAGE) = 0;
            *reinterpret_cast<int*>(g + OFF_CFG_PAGE_FADE) = 10;
            *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX) = CHAL_BTN_INDEX;
        }
        return;
    }
    b[4] = 1;   // the list and Back: Back is the selected one
    (*reinterpret_cast<elemStep_t**>(b))[3](b, static_cast<int>(mx), static_cast<int>(my));
    *reinterpret_cast<uint8_t**>(g + OFF_CFG_SELECTED) = b;            // confirm (Client::handleInput) presses it
    *reinterpret_cast<uint8_t**>(g + OFF_CFG_CURSOR + 0xc) = b;
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_GUICURSOR_STEP)(g + OFF_CFG_CURSOR);
    if (reinterpret_cast<bool (__thiscall*)(void*)>(g_base + RVA_GUIBUTTON_POLL)(b)) {   // Back
        *reinterpret_cast<int*>(g + OFF_CFG_PAGE) = 0;
        *reinterpret_cast<int*>(g + OFF_CFG_PAGE_FADE) = 10;
        *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX) = CHAL_BTN_INDEX;
        uint8_t** v = reinterpret_cast<uint8_t**>(g + OFF_CFG_MAIN_BTNS);
        if (v[0] && (v[1] - v[0]) / 4 > CHAL_STOCK_BUTTONS)
            *reinterpret_cast<uint8_t**>(g + OFF_CFG_SELECTED) = reinterpret_cast<uint8_t**>(v[0])[CHAL_BTN_INDEX];
    }
}

// ConfigGui::draw draws the cursor last, which on this page would put it under the Back button drawn
// after it. So the stock draw skips that cursor (det_cursorDraw) and it is drawn at the end instead.
typedef void (__fastcall *cursorDraw_t)(void* self, void* edx, void* target);
static cursorDraw_t g_cursorDrawTramp = nullptr;
static void* g_chalHideCursor = nullptr;
static void __fastcall det_cursorDraw(void* self, void* edx, void* target) {
    if (self == g_chalHideCursor) return;
    g_cursorDrawTramp(self, edx, target);
}
static void chal_rect(void* target, float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    struct Vtx { float x, y; uint8_t c[4]; float u, v; };   // sf::Vertex
    Vtx q[4] = { { x, y, { r, g, b, a }, 0, 0 }, { x, y + h, { r, g, b, a }, 0, 0 },
                 { x + w, y, { r, g, b, a }, 0, 0 }, { x + w, y + h, { r, g, b, a }, 0, 0 } };
    reinterpret_cast<void (__thiscall*)(void*, const void*, size_t, int, const void*)>(g_base + 0x00413d80)(target, q, 4, 4,             // TriangleStrip, untextured
        reinterpret_cast<const void*>(g_base + RVA_RENDERSTATES_DEF));
}
static void chal_icon_draw(void* target, int icon, float x, float y, uint8_t a) {
    const ChalIconImg& m = g_chalIcon[icon];
    if (!m.tex) return;
    void* tex = m.tex;
    struct Vtx { float x, y; uint8_t c[4]; float u, v; };
    const float u = m.u, v = m.v, w = chal_icon_dw(icon), h = chal_icon_dh(icon);
    Vtx q[4] = { { x, y, { 255, 255, 255, a }, u, v }, { x, y + h, { 255, 255, 255, a }, u, v + m.h },
                 { x + w, y, { 255, 255, 255, a }, u + m.w, v }, { x + w, y + h, { 255, 255, 255, a }, u + m.w, v + m.h } };
    uint8_t states[96];   // sf::RenderStates: blend (24), transform (64), texture, shader
    memcpy(states, reinterpret_cast<const void*>(g_base + RVA_RENDERSTATES_DEF), sizeof(states));
    *reinterpret_cast<void**>(states + 88) = tex;
    reinterpret_cast<void (__thiscall*)(void*, const void*, size_t, int, const void*)>(g_base + 0x00413d80)(target, q, 4, 4, states);
}
// The red X, in the middle of an icon at x, y (w by h): two 1 pixel wide arms, all in one draw. The game has no such sprite.
static void chal_x_draw(void* target, float x, float y, float w, float h, uint8_t a) {
    struct Vtx { float x, y; uint8_t c[4]; float u, v; };   // sf::Vertex
    static const int MAXN = 15;
    int n = static_cast<int>(w < h ? w : h);
    n = n < 9 ? 9 : n > MAXN ? MAXN : n;
    const float ox = std::floor(x + (w - n) * 0.5f), oy = std::floor(y + (h - n) * 0.5f);
    Vtx q[MAXN * 2 * 6]; int c = 0;
    for (int row = 0; row < n; row++)
        for (int arm = 0; arm < 2; arm++) {
            const float l = ox + (arm ? n - 1 - row : row), t = oy + row, r = l + 1.f, b = t + 1.f;
            const float vx[6] = { l, l, r, r, l, r }, vy[6] = { t, b, t, t, b, b };
            for (int k = 0; k < 6; k++) q[c++] = { vx[k], vy[k], { 230, 40, 40, a }, 0, 0 };
        }
    reinterpret_cast<void (__thiscall*)(void*, const void*, size_t, int, const void*)>(g_base + 0x00413d80)(target, q, c, 3,             // Triangles, untextured
        reinterpret_cast<const void*>(g_base + RVA_RENDERSTATES_DEF));
}
typedef void (__fastcall *cfgDraw_t)(void* self, void* edx, void* target, int inGame);
static cfgDraw_t g_cfgDrawTramp = nullptr;
static void __fastcall det_cfgDraw(void* self, void* edx, void* target, int inGame) {
    uint8_t* g = static_cast<uint8_t*>(self);
    const bool ours = target && *reinterpret_cast<int*>(g + OFF_CFG_PAGE) == CHAL_PAGE;
    if (ours && g_cursorDrawTramp) g_chalHideCursor = g + OFF_CFG_CURSOR;
    g_cfgDrawTramp(self, edx, target, inGame);   // backdrop, the view (left set), the cursor
    g_chalHideCursor = nullptr;
    if (!ours) return;
    if (!chal_texts_ready()) { if (g_cursorDrawTramp) g_cursorDrawTramp(g + OFF_CFG_CURSOR, nullptr, target); return; }
    // The menu's fade, as ConfigGui::draw works it out: closing, opening, then a page change.
    float a = 1.f;
    const int out = *reinterpret_cast<int*>(g + OFF_CFG_FADE_OUT), in = *reinterpret_cast<int*>(g + OFF_CFG_FADE_IN);
    if (out > 0) a = 1.f - out * 0.1f;
    else if (in > 0) a = in * 0.1f;
    if (in == 0) { const float pf = 1.f - *reinterpret_cast<int*>(g + OFF_CFG_PAGE_FADE) * 0.1f; if (pf < a) a = pf; }
    if (a < 0.f) a = 0.f;
    if (a > 1.f) a = 1.f;
    const float cx = *reinterpret_cast<float*>(static_cast<uint8_t*>(target) + 0xb0);   // the view's centre x
    chal_text_draw(g_chalTitle, target, cx - g_chalTitle.w * 0.5f, std::sqrt(a) * 36.f - 16.f, a);
    const float left = cx + CHAL_TEXT_L, right = cx + CHAL_CARD_R, cardL = cx + CHAL_CARD_L;
    int first = *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX);   // det_cfgStep keeps it in range
    if (first < 0 || first > chal_max_scroll()) first = 0;
    {   // the filters: an outlined box, filled when on, and the label
        float fx[N_CHAL_FILTERS], fw[N_CHAL_FILTERS];
        chal_filter_layout(cx, fx, fw);
        const uint8_t A = static_cast<uint8_t>(a * 255.f);
        for (int f = 0; f < N_CHAL_FILTERS; f++) {
            chal_rect(target, fx[f], CHAL_FILTER_Y, CHAL_FILTER_BOX, CHAL_FILTER_BOX, 200, 200, 200, A);
            chal_rect(target, fx[f] + 1.f, CHAL_FILTER_Y + 1.f, CHAL_FILTER_BOX - 2.f, CHAL_FILTER_BOX - 2.f, 20, 20, 30, A);
            if (g_chalHide[f]) chal_rect(target, fx[f] + 2.f, CHAL_FILTER_Y + 2.f, CHAL_FILTER_BOX - 4.f, CHAL_FILTER_BOX - 4.f, 240, 200, 90, A);
            chal_text_draw(g_chalFilterText[f], target, fx[f] + CHAL_FILTER_BOX + 3.f, CHAL_FILTER_Y - 1.f, a);
        }
    }
    typedef void (__thiscall *elemDraw_t)(void* self, void* target);
    ChalReq reqs[CS_COUNT];
    for (int k = 0; k < CS_COUNT; k++) reqs[k] = chal_req(k);
    const float mx = *reinterpret_cast<float*>(g + OFF_CFG_MOUSE), my = *reinterpret_cast<float*>(g + OFF_CFG_MOUSE + 4);
    float y = CHAL_LIST_TOP;
    for (int pos = first; pos < g_chalVisN && y + chal_row_h(pos) <= CHAL_LIST_TOP + CHAL_LIST_H + 0.01f; pos++) {
        const int i = g_chalVis[pos];
        const ChalReq rq = reqs[g_challenges[i].set];
        {   // the settings column: whether a run would count, and the button, which looks like Back
            const float by = y + CHAL_REQ_BTN_Y, mid = cardL + CHAL_REQ_W * 0.5f;
            ChalText& lt = rq.label >= 0 ? g_chalReqText[rq.label] : g_chalReqMetText;
            chal_text_draw(lt, target, mid - lt.w * 0.5f, y, a);
            const int over = my >= by && my < by + CHAL_REQ_BTN_H ? chal_req_at(rq.btn, mx - cardL) : -1;
            for (int k = rq.btn; k >= 0 && k < 3; k = k == 1 ? 2 : 3) {   // Return Your Settings comes with the X
                uint8_t* rb = g_chalReqBtn[k];
                if (!rb) continue;
                *reinterpret_cast<int*>(rb + 0x30) = static_cast<int>(cardL + chal_req_l(k));
                *reinterpret_cast<int*>(rb + 0x34) = static_cast<int>(by);
                rb[4] = over == k || (pos == first && g_chalFocus == (k == 2 ? CHAL_FOCUS_X : CHAL_FOCUS_REQ));   // lit, as the selected button is
                *reinterpret_cast<float*>(rb + 0x48) = a;
                (*reinterpret_cast<elemDraw_t**>(rb))[5](rb, target);
            }
            if (rq.btn < 0 && rq.label == 0) chal_text_draw(g_chalReqHostText, target, mid - g_chalReqHostText.w * 0.5f, by + 4.f, a);
        }
        ChalText& st = g_chalStatus[g_chalDone[i] ? 1 : 0];
        chal_text_draw(g_chalName[i], target, left, y, a);
        if (g_challenges[i].poster) chal_text_draw(g_chalBy[i], target, std::floor(left + g_chalName[i].w + 4.f), y, a);
        chal_text_draw(st, target, right - st.w, y, a);
        chal_text_draw(g_chalDesc[i], target, left, y + CHAL_NAME_H, a);
        {   // the icons, bottoms lined up, ending a gap before the status column
            const float ih = chal_icons_h(i);
            float ix = std::floor(right - chal_status_col_w() - CHAL_COL_GAP - chal_icons_w(i));
            for (int k = 0, n = chal_icon_count(i); k < n; k++) {
                const int icon = CHAL_CARD_ICONS[i][k];
                const float dw = chal_icon_dw(icon);
                if (dw <= 0.f) continue;
                const float dh = chal_icon_dh(icon), iy = std::floor(y + ih - dh);
                chal_icon_draw(target, icon, ix, iy, static_cast<uint8_t>(a * 255.f));
                if (chal_icon_banned(i, icon)) chal_x_draw(target, ix, iy, dw, dh, static_cast<uint8_t>(a * 255.f));
                ix += dw + CHAL_ICON_GAP;
            }
        }
        y += chal_row_h(pos);
        if (pos + 1 < g_chalVisN && y + chal_row_h(pos + 1) <= CHAL_LIST_TOP + CHAL_LIST_H + 0.01f)   // a divider between cards
            chal_rect(target, cardL, std::floor(y - CHAL_ROW_PAD * 0.5f), right - cardL, 1.f, 70, 70, 90, static_cast<uint8_t>(a * 255.f));
    }
    if (chal_max_scroll() > 0) {   // the bar: the shown cards' height, the thumb is the part of the list shown
        const float barX = chal_bar_x(cx), barH = chal_bar_h(), total = chal_rows_h(0, g_chalVisN), above = chal_rows_h(0, first);
        const float thumbY = std::floor(CHAL_LIST_TOP + barH * above / total + 0.5f);
        const float thumbEnd = std::floor(CHAL_LIST_TOP + barH * (above + chal_view_h()) / total + 0.5f);
        chal_rect(target, barX, CHAL_LIST_TOP, CHAL_BAR_W, barH, 20, 20, 30, static_cast<uint8_t>(a * 200.f));
        chal_rect(target, barX, thumbY, CHAL_BAR_W, thumbEnd - thumbY, 200, 200, 200, static_cast<uint8_t>(a * 255.f));
    }
    if (g_chalBack) {
        *reinterpret_cast<float*>(g_chalBack + 0x48) = a;
        (*reinterpret_cast<elemDraw_t**>(g_chalBack))[5](g_chalBack, target);
    }
    if (g_cursorDrawTramp) g_cursorDrawTramp(g + OFF_CFG_CURSOR, nullptr, target);   // over the Back button
}

// ---- Challenge complete toast ---------------------------------------------------------------------------
// Boxes in the top right corner of the GUI view ("Challenge Complete!" and the challenge's name) that slide
// in, hold, and fade out when challenge_tick marks a challenge done. Ones done together show together, stacked
// down from the corner, and one done while others show goes under them. Up to TOAST_MAX show at once, more
// wait in a queue. When the top one goes, the rest slide up into its place.
// Client::draw calls Client::drawGui(target) once a frame (with a float in xmm2, so no prologue detour): that
// call is repointed at a stub that runs it and then draws the toasts, over the HUD and under the pause menu.
// With nothing queued or showing, the per-frame cost is one compare.
static const uintptr_t RVA_CLIENT_DRAWGUI      = 0x00163e60;   // Client::drawGui(RenderTarget&) (thiscall, ret 4)
static const uintptr_t RVA_CLIENT_DRAWGUI_CALL = 0x00163184;   // Client::draw: `call Client::drawGui`
static const uintptr_t RVA_RT_SETVIEW          = 0x00414530;   // sf::RenderTarget::setView(const View&) (thiscall, ret 4)
static const size_t    OFF_CLIENT_GUI_VIEW     = 0x1d3c;       // Client: the GUI's sf::View (drawGui draws the HUD in it)
static const size_t    OFF_CLIENT_WORLD_VIEW   = 0x1c94;       // Client: the camera's sf::View (drawGui leaves this one set)
static const DWORD     TOAST_IN_MS = 250, TOAST_HOLD_MS = 9250, TOAST_OUT_MS = 500;
static const float     TOAST_MARGIN = 6.f, TOAST_PAD = 4.f, TOAST_H = 28.f, TOAST_GAP = 4.f;
static const int       TOAST_MAX = 5;
static const int       TOAST_CHEATS_SHIFT = 8;   // in a queued challenge index: the cheats (done, but not recorded)
static int   g_toastQueue[16];
static int   g_toastHead = 0, g_toastCount = 0;   // queued, not yet shown
struct Toast { int chal; unsigned cheats; DWORD start; float slot; };   // slot: where it is drawn, in rows from the top (eases to its index)
static Toast g_toasts[TOAST_MAX];
static int   g_toastShown = 0;

static void toast_push(int chal) {
    const int cap = (int)(sizeof(g_toastQueue) / sizeof(g_toastQueue[0]));
    if (g_toastCount >= cap) return;
    g_toastQueue[(g_toastHead + g_toastCount) % cap] = chal;
    g_toastCount++;
}
typedef void (__thiscall *rtSetView_t)(void* target, const void* view);
static void __cdecl toast_draw(void* target, uint8_t* client) {
    if (g_toastShown == 0 && g_toastCount == 0) return;
    if (!target || !client || !chal_texts_ready()) return;
    const DWORD now = GetTickCount();
    int n = 0;   // drop the ones that are over
    for (int i = 0; i < g_toastShown; i++)
        if (now - g_toasts[i].start < TOAST_IN_MS + TOAST_HOLD_MS + TOAST_OUT_MS) g_toasts[n++] = g_toasts[i];
    g_toastShown = n;
    const int cap = (int)(sizeof(g_toastQueue) / sizeof(g_toastQueue[0]));
    while (g_toastCount > 0 && g_toastShown < TOAST_MAX) {   // timed from their first frame on screen
        Toast& t = g_toasts[g_toastShown];
        t.chal = g_toastQueue[g_toastHead] & ((1 << TOAST_CHEATS_SHIFT) - 1);
        t.cheats = (unsigned)g_toastQueue[g_toastHead] >> TOAST_CHEATS_SHIFT;
        t.start = now;
        t.slot = (float)g_toastShown;
        g_toastShown++;
        g_toastHead = (g_toastHead + 1) % cap;
        g_toastCount--;
    }
    if (g_toastShown == 0) return;
    // drawGui ends by putting the camera's view back, so draw in the GUI's (as the HUD does), then restore it.
    // The target's current view: centre at target+0xb0, size at +0xb8.
    const rtSetView_t setView = reinterpret_cast<rtSetView_t>(g_base + RVA_RT_SETVIEW);
    setView(target, client + OFF_CLIENT_GUI_VIEW);
    const uint8_t* rt = static_cast<const uint8_t*>(target);
    const float cx = *reinterpret_cast<const float*>(rt + 0xb0), cy = *reinterpret_cast<const float*>(rt + 0xb4);
    const float vw = *reinterpret_cast<const float*>(rt + 0xb8), vh = *reinterpret_cast<const float*>(rt + 0xbc);
    const float right = cx + vw * 0.5f - TOAST_MARGIN, top = cy - vh * 0.5f + TOAST_MARGIN;
    for (int i = 0; i < g_toastShown; i++) {
        Toast& to = g_toasts[i];
        to.slot += ((float)i - to.slot) * 0.25f;   // slide up after one above has gone
        if (to.slot - (float)i < 0.01f) to.slot = (float)i;
        const DWORD t = now - to.start;
        float slide = 1.f, a = 1.f;
        if (t < TOAST_IN_MS) { const float k = (float)t / TOAST_IN_MS; slide = 1.f - (1.f - k) * (1.f - k); a = k; }
        else if (t > TOAST_IN_MS + TOAST_HOLD_MS) a = 1.f - (float)(t - TOAST_IN_MS - TOAST_HOLD_MS) / TOAST_OUT_MS;
        if (a < 0.f) a = 0.f;
        ChalText& name = g_chalToastName[to.chal];
        ChalText& head = to.cheats ? chal_toast_cheated_head(to.cheats) : g_chalToastHead;
        const float w = std::floor((head.w > name.w ? head.w : name.w) + TOAST_PAD * 2.f);
        const float x = std::floor(right - w + (1.f - slide) * (w + TOAST_MARGIN));
        const float y = std::floor(top + to.slot * (TOAST_H + 2.f + TOAST_GAP));
        if (to.cheats)  chal_rect(target, x - 1.f, y - 1.f, w + 2.f, TOAST_H + 2.f, 220, 60, 50, static_cast<uint8_t>(a * 255.f));   // red border
        else            chal_rect(target, x - 1.f, y - 1.f, w + 2.f, TOAST_H + 2.f, 240, 200, 90, static_cast<uint8_t>(a * 255.f));   // gold border
        chal_rect(target, x, y, w, TOAST_H, 20, 20, 30, static_cast<uint8_t>(a * 230.f));
        chal_text_draw(head, target, x + TOAST_PAD, y + 2.f, a);
        chal_text_draw(name, target, x + TOAST_PAD, y + 14.f, a);
    }
    setView(target, client + OFF_CLIENT_WORLD_VIEW);
}
static uintptr_t g_drawGuiFn = 0;
static uint8_t*  g_toastClient = nullptr;   // the Client drawGui ran on (game thread only)
__declspec(naked) static void det_drawGuiCall() {   // ecx = Client, [esp+4] = target, xmm2 live
    __asm {
        mov  dword ptr [g_toastClient], ecx
        push dword ptr [esp + 4]
        call dword ptr [g_drawGuiFn]   // the real drawGui: pops its argument
        pushad
        push dword ptr [g_toastClient]
        push dword ptr [esp + 0x28]    // target (past the client, pushad and the return address)
        call toast_draw
        add  esp, 8
        popad
        ret  4
    }
}

// The mouse wheel scrolls the list (a row a notch) while the page is open, and does nothing else then.
static const uintptr_t RVA_CLIENT_WHEEL = 0x00168980;   // Client::mouseWheelEvent(int delta) (thiscall, ret 4)
typedef void (__fastcall *clientWheel_t)(void* self, void* edx, int delta);
static clientWheel_t g_wheelTramp = nullptr;
static void __fastcall det_clientWheel(void* self, void* edx, int delta) {
    uint8_t* g = g_chalCfg;
    if (g && g[OFF_CFG_OPEN] && *reinterpret_cast<int*>(g + OFF_CFG_PAGE) == CHAL_PAGE) {
        int& scroll = *reinterpret_cast<int*>(g + OFF_CFG_SELINDEX);
        scroll -= delta;   // up is positive
        if (scroll > chal_max_scroll()) scroll = chal_max_scroll();
        if (scroll < 0) scroll = 0;
        return;
    }
    g_wheelTramp(self, edx, delta);
}

static void install_challenge_dirs() {
    const uint8_t pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
    const uintptr_t rva[4] = { 0x00186a60, 0x00186be0, 0x00186d60, 0x00186ef0 };   // ConfigGui::left, right, up, down
    void* det[4] = { (void*)&det_cfgLeft, (void*)&det_cfgRight, (void*)&det_cfgUp, (void*)&det_cfgDown };
    for (int i = 0; i < 4; i++) g_cfgDirTramp[i] = reinterpret_cast<cfgDir_t>(install_detour(rva[i], det[i], 6, pro, 6));
    logmsg("[chal] menu direction hooks %s", g_cfgDirTramp[0] && g_cfgDirTramp[1] && g_cfgDirTramp[2] && g_cfgDirTramp[3] ? "installed" : "FAILED");
}
static void install_challenges() {
    install_challenge_dirs();
    const uint8_t wheel_pro[6] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0xD9};       // push ebp; mov ebp,esp; push ebx; mov ebx,ecx
    g_wheelTramp = reinterpret_cast<clientWheel_t>(install_detour(RVA_CLIENT_WHEEL, (void*)&det_clientWheel, 6, wheel_pro, 6));
    logmsg("[chal] wheel scroll %s", g_wheelTramp ? "installed" : "FAILED");
    g_drawGuiFn = g_base + RVA_CLIENT_DRAWGUI;
    logmsg("[chal] completion toast %s", redirect_call(RVA_CLIENT_DRAWGUI_CALL, g_drawGuiFn, (void*)&det_drawGuiCall) ? "installed" : "FAILED");
    const uint8_t init_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};               // push ebp; mov ebp,esp; push -1
    const uint8_t step_pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};         // push ebp; mov ebp,esp; and esp,-8
    const uint8_t draw_pro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};         // push ebx; mov ebx,esp; sub esp,8
    uint8_t* cmp = reinterpret_cast<uint8_t*>(g_base + RVA_CFG_MAIN_CMP);
    uint8_t* jmp = reinterpret_cast<uint8_t*>(g_base + RVA_CFG_MAIN_JMP);
    const uint8_t cmp_ok[3] = {0x83, 0xFF, 0x05}, jmp_ok[3] = {0xFF, 0x24, 0xBD};
    if (memcmp(cmp, cmp_ok, 3) != 0 || memcmp(jmp, jmp_ok, 3) != 0 ||
        *reinterpret_cast<uint32_t*>(jmp + 3) != static_cast<uint32_t>(g_base + RVA_CFG_MAIN_TABLE)) {
        logmsg("[chal] stepMain bytes differ: no Challenges page");
        return;
    }
    const uint8_t ret_ok[10] = {0xC7, 0x86, 0xF0, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00};   // mov [esi+0xf0],5
    if (memcmp(reinterpret_cast<const void*>(g_base + RVA_CFG_TOGGLE_RET), ret_ok, 10) != 0) {
        logmsg("[chal] toggle bytes differ: no Challenges page");
        return;
    }
    const uint32_t* stock = reinterpret_cast<const uint32_t*>(g_base + RVA_CFG_MAIN_TABLE);
    for (int i = 0; i <= CHAL_STOCK_BUTTONS; i++)
        g_cfgMainTable[i] = i < CHAL_BTN_INDEX ? stock[i] : i > CHAL_BTN_INDEX ? stock[i - 1]
                          : static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&det_cfgChallenges));
    g_cfgMainNext = g_base + RVA_CFG_MAIN_NEXT;
    g_cfgStepTramp = reinterpret_cast<cfgVoid_t>(install_detour(RVA_CFG_STEP, (void*)&det_cfgStep, 6, step_pro, 6));
    g_cfgDrawTramp = reinterpret_cast<cfgDraw_t>(install_detour(RVA_CFG_DRAW, (void*)&det_cfgDraw, 6, draw_pro, 6));
    if (!g_cfgStepTramp || !g_cfgDrawTramp) { logmsg("[chal] step/draw hook FAILED"); return; }
    const uint8_t cursor_pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};     // push ebp; mov ebp,esp; and esp,-16
    g_cursorDrawTramp = reinterpret_cast<cursorDraw_t>(install_detour(RVA_GUICURSOR_DRAW, (void*)&det_cursorDraw, 6, cursor_pro, 6));
    if (!g_cursorDrawTramp) logmsg("[chal] cursor draw hook FAILED (the cursor stays under Back)");
    // The jump table goes in last, once everything it leads to is in place.
    g_cfgInitTramp = reinterpret_cast<cfgVoid_t>(install_detour(RVA_CFG_INITIALIZE, (void*)&det_cfgInitialize, 5, init_pro, 5));
    if (!g_cfgInitTramp) { logmsg("[chal] initialize hook FAILED"); return; }
    DWORD oldp;
    if (VirtualProtect(cmp, 12, PAGE_EXECUTE_READWRITE, &oldp)) {
        cmp[2] = CHAL_STOCK_BUTTONS;                                               // cmp edi,6
        *reinterpret_cast<uint32_t*>(jmp + 3) = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_cfgMainTable));
        VirtualProtect(cmp, 12, oldp, &oldp);
        FlushInstructionCache(GetCurrentProcess(), cmp, 12);
    }
    patch_site("challenges select Return", RVA_CFG_TOGGLE_RET, ret_ok, 10, 6, CHAL_STOCK_BUTTONS);   // Return is index 6 now
    logmsg("[chal] Challenges page installed");
}

// ---- Challenge tracking: what reaches the Rust Fiend's arena and the Lost Adventurer ------------------------
// The arena is the room the Rust Fiend (BossMech, entity type 66) stands in on his level, found once when he
// is first seen there. Level+0x124 is the room grid (Room* [x][y], Level+0x94 rooms wide, +0x98 high), and a
// room knows its first cell (+0xbc, +0xc0), the size of a cell in tiles (+0xd4, +0xd8) and its whole size in
// tiles (+0xdc, +0xe0), so its rectangle in pixels is those times 16 (Room::createEntities places its
// entities the same way). While on that level, twice a second, everything in the room counts: eyebats (type
// 10) by colour, rats (18), fish (16, Piranha, which Lightfish is too) and live chickens (106), on the floor
// or held. A carried body is still that entity, uncooked (Bonfire::cookFood turns it into a food item).
// A corpse keeps its type and stays in the level with +0x148 set.
// An eyebat's colour is what Bat::initializeStats and Bat::setChampion paint: blue when summoned (Summon
// Monster, Monster+0x34c), the gold champion palette when +0x33c, the "dark" palette when +0x358, else the
// plain orange one.
// The final level is the one the Lost Adventurer (BossFinal, type 67) is on. There only what is up on his
// platform once his fight has started counts: the game marks the start with BossFinal+0x2a92 (set with
// BossFinal::resizeLevel, which also stops players falling below his platform's floor line, (+0x2a64 + 1)
// tiles down), and what has its middle at or above that line is up there. So what was left at the bottom or
// thrown down the shaft doesn't count. Loose bodies fall through the elevator, so things get up there carried.
// Once his phase 2 has begun (BossFinal::initializePhase2 sets +0x2a8f), what is up there counts for phase 2
// as well. A suicide mech (FlyingMech, type 46) counts when FlyingMech::explode runs with it on the Rust Fiend.
// What has been seen stays seen while the level lasts, so a body the fight destroys still counts, and the
// Rust Fiend's level comes once a run, so what is seen there was all in one run. Other levels are looked at
// every 5 seconds (one pass over the entity list for the three bosses).
// Near the Chimera (BossChimera, type 64, in the Forest Temple) is within CHAL_CHIMERA_NEAR of his middle,
// wherever he is at each look (he roams the level, so his first room is no arena), alive or dead. g_chalRect
// is that box then, so it is looked at the same way as the Rust Fiend's arena. A red piranha is the champion one (Monster+0x33c,
// Piranha::setChampion paints the "champion" palette). A dead chicken stays a Chicken with +0x148 set.
// The challenges that need several of a kind at once count the different bodies up on the Lost Adventurer's
// platform at each look, and set a CHS_ bit when there are enough. Hard mode is Level::isHardMode (+0x1148).
static const int    ENT_TYPE_BAT = 10, ENT_TYPE_FISH = 16, ENT_TYPE_RAT = 18, ENT_TYPE_CHICKEN = 106;
static const int    ENT_TYPE_RUST_FIEND = 66, ENT_TYPE_LOST_ADV = 67, ENT_TYPE_CHIMERA = 64;
static const size_t OFF_LEVEL_HARD     = 0x1148;  // Level: hard mode (byte, Level::isHardMode)
static const float  CHAL_CHIMERA_NEAR  = 160.f;   // 10 tiles
static const size_t OFF_ENT_TYPE_B     = 0x50;    // Entity type (byte)
static const size_t OFF_ENT_DEAD       = 0x148;   // Entity: dead (a corpse stays in the level with it set)
static const size_t OFF_MON_CHAMP_LVL  = 0x33c;   // Monster champion level (yellow eyebat)
static const size_t OFF_MON_SUMMONER   = 0x34c;   // Monster summoner (blue eyebat)
static const size_t OFF_BAT_DARK       = 0x358;   // Bat: dark variant (black eyebat)
static const size_t OFF_FINAL_PHASE2   = 0x2a8f;  // BossFinal: phase 2 has begun (byte)
static const size_t OFF_FINAL_FIGHT    = 0x2a92;  // BossFinal: his fight has started (byte, set with resizeLevel)
static const size_t OFF_FINAL_FLOOR    = 0x2a64;  // BossFinal: his platform's floor is (this + 1) tiles down (int)
static const size_t OFF_PLAYER_HELD_A  = 0x46c;   // Player held unit shared_ptr (one hand)
static const size_t OFF_PLAYER_HELD_B  = 0x474;   // Player held unit shared_ptr (two hands)
static const uintptr_t RVA_FLYINGMECH_EXPLODE = 0x00073a50;   // FlyingMech::explode() (thiscall, no args)
// Each kind's bit is set for it alive or dead, and CHS_DEAD(bit) for its corpse.
// CHS_CHICKEN is a live chicken only, and a dead one is CHS_DEAD(CHS_CHICKEN) alone.
enum : unsigned { CHS_ORANGE = 1, CHS_YELLOW = 2, CHS_BLUE = 4, CHS_BLACK = 8, CHS_RAT = 16, CHS_FISH = 32, CHS_CHICKEN = 64,
                  CHS_FISH_RED = 128,
                  CHS_ANY_BAT_DEAD = 1u << 16, CHS_DRONE = 1u << 17,
                  // several at once, up on the Lost Adventurer's platform
                  CHS_4_BATS = 1u << 18,            // 4 uncooked orange or black eyebats
                  CHS_2_LIVE_CHICKENS = 1u << 19,   // 2 live chickens
                  CHS_4_CHICKENS = 1u << 20,        // 4 chickens, live or dead
                  CHS_4_FISH = 1u << 21 };          // 4 uncooked piranhas, at least 1 red
#define CHS_DEAD(b) ((b) << 8)
enum ChalWhere { CW_ARENA, CW_CHIMERA, CW_FINAL, CW_FINAL_P2, CW_META };
struct ChalRule { ChalWhere where; unsigned needs; int minPlayers; bool hard; };   // hard: hard mode only
static const ChalRule g_chalRules[N_CHALLENGES] = {
    { CW_ARENA,    CHS_DEAD(CHS_ORANGE), 1 },                                           // Order of the Eyebat
    { CW_ARENA,    CHS_DEAD(CHS_BLACK), 1 },                                            // Order of the Eyebat EX
    { CW_ARENA,    CHS_DEAD(CHS_BLUE), 1 },                                             // Order of the Eyebat SP
    { CW_ARENA,    CHS_YELLOW, 1 },                                                     // Order of the Yellowbat
    { CW_ARENA,    CHS_DRONE, 1 },                                                      // Special Drone Delivery
    { CW_META,     0, 1 },                                                              // Eyebat High Priest
    { CW_ARENA,    CHS_DEAD(CHS_ORANGE | CHS_BLACK | CHS_BLUE), 3 },                    // Open Your Third Eye
    { CW_FINAL_P2, CHS_ANY_BAT_DEAD, 1 },                                               // New Order of the Eyebat
    { CW_FINAL_P2, CHS_DEAD(CHS_ORANGE | CHS_BLACK | CHS_BLUE), 3 },                    // NEW WORLD ORDER
    { CW_FINAL,    CHS_DEAD(CHS_ORANGE | CHS_RAT | CHS_FISH) | CHS_CHICKEN, 4 },        // Order of Everything
    { CW_META,     0, 1 },                                                              // Keymaster (chal_check_keys)
    { CW_FINAL_P2, CHS_4_BATS, 4 },                                                     // Eyebat Master Quest
    { CW_CHIMERA,  CHS_DEAD(CHS_FISH), 1 },                                             // Order of the Fish
    { CW_CHIMERA,  CHS_DEAD(CHS_FISH_RED), 1 },                                         // New Order of the Fish
    { CW_FINAL,    CHS_DEAD(CHS_CHICKEN), 1 },                                          // Funeral Service
    { CW_FINAL,    CHS_2_LIVE_CHICKENS, 4 },                                            // Chicken sandwich
    { CW_FINAL_P2, CHS_4_FISH, 4, true },                                               // Fish Master Quest
    { CW_FINAL_P2, CHS_4_CHICKENS, 4, true },                                           // Chicken Master Quest
    { CW_META,     0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 },     // the ones about beating the Lost Adventurer (chal_won)
    { CW_META,     0, 1 },                                                              // Blood Donor (chal_blood_used)
    { CW_META,     0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 },   // the restriction rules' (chal_won)
    { CW_META,     0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 }, { CW_META, 0, 1 },
};
static const int CHAL_HIGH_PRIEST = 5, CHAL_HIGH_PRIEST_OF[3] = { 0, 1, 2 }, CHAL_KEYMASTER = 10;
static const int CHAL_WOODS_WIN = 18, CHAL_WOODS_HARD = 19, CHAL_WISP_HARD = 20, CHAL_LOOP_HARD = 21, CHAL_BLOODY = 22, CHAL_RULES_FIRST = 23;
static_assert(N_CHALLENGES == CHAL_RULES_FIRST + N_CS_RULES, "the CHAL_ indexes follow g_challenges");
static void* g_chalLevel = nullptr;
static bool g_chalArena = false;     // g_chalLevel is the Rust Fiend's
static bool g_chalChimera = false;   // g_chalLevel is the Chimera's (g_chalRect is the box around him then)
static bool g_chalFinal = false;     // g_chalLevel is the Lost Adventurer's
static float g_chalRect[4] = {};     // the arena room: left, top, right, bottom (pixels)
static unsigned g_chalSeen = 0;      // on this level (the arena on the Rust Fiend's)
static unsigned g_chalSeenP2 = 0;    // up on the Lost Adventurer's platform since his phase 2 began
static int g_chalWait = 0;
static bool g_chalFight = false;     // the Lost Adventurer's fight has started (at the last look)
static float g_chalFloor = 0.f;      // his platform's floor line (pixels)

static unsigned chal_kind(const uint8_t* e) {
    const bool dead = e[OFF_ENT_DEAD] != 0;
    unsigned k;
    switch (e[OFF_ENT_TYPE_B]) {
    case ENT_TYPE_BAT:
        if (*reinterpret_cast<const void* const*>(e + OFF_MON_SUMMONER)) k = CHS_BLUE;
        else if (*reinterpret_cast<const int*>(e + OFF_MON_CHAMP_LVL))  k = CHS_YELLOW;
        else if (e[OFF_BAT_DARK])                                        k = CHS_BLACK;
        else                                                             k = CHS_ORANGE;
        return dead ? k | CHS_DEAD(k) | CHS_ANY_BAT_DEAD : k;
    case ENT_TYPE_RAT:     k = CHS_RAT; break;
    case ENT_TYPE_FISH:    k = *reinterpret_cast<const int*>(e + OFF_MON_CHAMP_LVL) ? CHS_FISH | CHS_FISH_RED : CHS_FISH; break;
    case ENT_TYPE_CHICKEN:                                                                               // alive, or its body
        return !dead && *reinterpret_cast<const float*>(e + 0x10c) > 0.f ? CHS_CHICKEN : CHS_DEAD(CHS_CHICKEN);
    default:               return 0;
    }
    return dead ? k | CHS_DEAD(k) : k;
}
static bool chal_in_arena(const uint8_t* e) {
    const float x = *reinterpret_cast<const float*>(e + 0xac) + *reinterpret_cast<const float*>(e + 0xc0) * 0.5f;
    const float y = *reinterpret_cast<const float*>(e + 0xb0) + *reinterpret_cast<const float*>(e + 0xc4) * 0.5f;
    return x >= g_chalRect[0] && x < g_chalRect[2] && y >= g_chalRect[1] && y < g_chalRect[3];
}
// The room the Rust Fiend is in, as a rectangle in pixels. False if the level has no room there.
static bool chal_find_arena(const uint8_t* lvl, const uint8_t* boss) {
    const int roomsW = *reinterpret_cast<const int*>(lvl + 0x94), roomsH = *reinterpret_cast<const int*>(lvl + 0x98);
    uint8_t*** grid = *reinterpret_cast<uint8_t****>(const_cast<uint8_t*>(lvl) + 0x124);
    if (!grid || roomsW <= 0 || roomsH <= 0 || !grid[0] || !grid[0][0]) return false;
    const float cellW = *reinterpret_cast<int*>(grid[0][0] + 0xd4) * 16.f, cellH = *reinterpret_cast<int*>(grid[0][0] + 0xd8) * 16.f;
    if (cellW <= 0.f || cellH <= 0.f) return false;
    const float bx = *reinterpret_cast<const float*>(boss + 0xac) + *reinterpret_cast<const float*>(boss + 0xc0) * 0.5f;
    const float by = *reinterpret_cast<const float*>(boss + 0xb0) + *reinterpret_cast<const float*>(boss + 0xc4) * 0.5f;
    const int cx = static_cast<int>(bx / cellW), cy = static_cast<int>(by / cellH);
    if (bx < 0.f || by < 0.f || cx >= roomsW || cy >= roomsH || !grid[cx]) return false;
    const uint8_t* room = grid[cx][cy];
    if (!room) return false;
    const float tw = *reinterpret_cast<const int*>(room + 0xd4) * 16.f, th = *reinterpret_cast<const int*>(room + 0xd8) * 16.f;
    g_chalRect[0] = *reinterpret_cast<const int*>(room + 0xbc) * tw;
    g_chalRect[1] = *reinterpret_cast<const int*>(room + 0xc0) * th + 112.f;  // the arena starts 7 tiles down: above is the exit ledge
    g_chalRect[2] = g_chalRect[0] + *reinterpret_cast<const int*>(room + 0xdc) * 16.f;
    g_chalRect[3] = g_chalRect[1] - 112.f + *reinterpret_cast<const int*>(room + 0xe0) * 16.f;
    return true;
}
static int g_chalVisit = 1;                        // counts levels entered
static int g_chalShownIn[N_CHALLENGES] = {};       // the visit (or run) its toast last showed in
// The toast shows every time a challenge is done, also when it already was. once: the visit or run it can only be done
// once in (0: each call is a new time). True when it counts (not a cheated run).
static bool chal_complete(int i, const char* path, int once) {
    if (once && g_chalShownIn[i] == once) return false;
    g_chalShownIn[i] = once;
    const int set = g_challenges[i].set;
    if (!chal_party_ok(set)) chal_cheat(CHEAT_SETTINGS << set, "a character its challenges don't allow");   // a continued save too
    if (const unsigned cheats = chal_run_cheats(set)) {   // done, but not recorded: the toast says so
        toast_push(i | (int)(cheats << TOAST_CHEATS_SHIFT));
        logmsg("[chal] completed, not recorded (0x%x): %s", cheats, g_challenges[i].key);
        return false;
    }
    const bool again = GetPrivateProfileIntA("completed", g_challenges[i].key, 0, path) != 0;
    if (!again) WritePrivateProfileStringA("completed", g_challenges[i].key, "1", path);
    g_chalDone[i] = true;
    toast_push(i);
    logmsg("[chal] completed%s: %s", again ? " again" : "", g_challenges[i].key);
    return true;
}
// Marks done what what has been seen now meets. Runs only when something new was seen.
static void chal_award() {
    int players = 0;
    if (g_ge) {
        uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
        uint8_t** pb = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_BEGIN), **pe = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_END);
        for (uint8_t** it = pb; pb && it < pe; it += 2) if (it[0]) players++;
    }
    char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
    const bool hard = g_chalLevel && static_cast<const uint8_t*>(g_chalLevel)[OFF_LEVEL_HARD];
    static unsigned priest = 0;   // the Eyebat High Priest's three done since his last toast
    for (int i = 0; i < N_CHALLENGES; i++) {
        const ChalRule& r = g_chalRules[i];
        const unsigned have = r.where == CW_ARENA    ? (g_chalArena ? g_chalSeen : 0)
                            : r.where == CW_CHIMERA  ? (g_chalChimera ? g_chalSeen : 0)
                            : r.where == CW_FINAL    ? (g_chalFinal ? g_chalSeen : 0)
                            : r.where == CW_FINAL_P2 ? (g_chalFinal ? g_chalSeenP2 : 0) : 0;
        if (r.where == CW_META || (have & r.needs) != r.needs || players < r.minPlayers || (r.hard && !hard)) continue;
        if (chal_complete(i, path, g_chalVisit)) for (int k = 0; k < 3; k++) if (i == CHAL_HIGH_PRIEST_OF[k]) priest |= 1u << k;
    }
    bool all = true;   // Eyebat High Priest: the three regular eyebat challenges, in any runs. Again once all three are done again
    for (int j : CHAL_HIGH_PRIEST_OF) if (!GetPrivateProfileIntA("completed", g_challenges[j].key, 0, path)) all = false;
    if (all && (priest == 7 || !GetPrivateProfileIntA("completed", g_challenges[CHAL_HIGH_PRIEST].key, 0, path))
        && chal_complete(CHAL_HIGH_PRIEST, path, g_chalVisit)) priest = 0;
}
// Keymaster: every player's bag together holds 12 keys, or 8 keys and 4 rune orbs. A key is an item of
// type 1 to a bag slot (Player::moveUp opens a chest by destroying one such slot), the orbs are types
// 218..221. The bag is Player+0x7a0 (Inventory+0x300): 7 columns of 5 shared_ptr<Item>. Every 5 seconds,
// until done this run.
static const int ITEM_TYPE_KEY = 1, ITEM_TYPE_RUNE_ORB_FIRST = 218, ITEM_TYPE_RUNE_ORB_LAST = 221;
static const size_t OFF_PLAYER_BAG = 0x7a0;
static void chal_check_keys() {
    static int doneRun = 0;   // once a run
    if (doneRun == g_chalRun) return;
    uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
    uint8_t** pb = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_BEGIN), **pe = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_END);
    int keys = 0, orbs = 0;
    for (uint8_t** it = pb; pb && it < pe; it += 2) {
        uint8_t* const* cols = it[0] ? *reinterpret_cast<uint8_t* const* const*>(it[0] + OFF_PLAYER_BAG) : nullptr;
        for (int c = 0; cols && c < 7; c++)
            for (int r = 0; cols[c] && r < 5; r++) {
                const uint8_t* item = *reinterpret_cast<uint8_t* const*>(cols[c] + r * 8);
                if (!item) continue;
                const int type = *reinterpret_cast<const int*>(item + 0x20c);
                if (type == ITEM_TYPE_KEY) keys++;
                else if (type >= ITEM_TYPE_RUNE_ORB_FIRST && type <= ITEM_TYPE_RUNE_ORB_LAST) orbs++;
            }
    }
    if (keys >= 12 || (keys >= 8 && orbs >= 4)) {
        logmsg("[chal] the team holds %d keys and %d rune orbs", keys, orbs);
        char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
        chal_complete(CHAL_KEYMASTER, path, g_chalRun);
        doneRun = g_chalRun;
    }
}
// Beating the Lost Adventurer (V Ultra's own challenges). When he is beaten for good BossFinal::hurt plays the ending
// scene (Cutscene::trigger 2 in phase 1, 3 in phase 2) in the game that runs the level (single player's, the host's
// server), and a client plays it too when the host's state says so. det_cutscene_trigger notes the scene here. With
// looping on that scene is skipped, so a client sees only that the level after his fight is a campfire.
static volatile LONG g_bossBeaten = 0;   // the ending scene triggered, not yet looked at
static int  g_finalPhase = 0;            // his fight at the last look: 0 not started, 1, 2 (phase 2)
static bool g_finalHard = false;         // on that level: hard mode
static int  g_chalHardWins = 0;          // times his phase 2 was beaten on hard this run
static bool chal_rule_on(int set);       // (Challenge rules, below)
// The player this game last sent to the server: its own (body_send_skill notes it, det_stopBearStomp uses it too).
static const uint8_t* volatile g_bodyOwnSent = nullptr;
// One of this game's own characters (of g_ge's): every one offline (+0xa2 clear), and in co-op the one it sends to the
// server, as all the copies in g_ge only show things there (+0xa2), its own too.
static bool chal_own_player(const uint8_t* p) { return !p[0xa2] || p == g_bodyOwnSent; }
static void chal_won(bool phase2) {
    bool woods = false; int own = 0;   // a teammate's Woodsman doesn't count
    uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
    uint8_t** pb = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_BEGIN), **pe = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_END);
    for (uint8_t** it = pb; pb && it < pe; it += 2) {
        if (!it[0] || !chal_own_player(it[0])) continue;
        own++;
        if (*reinterpret_cast<int*>(it[0] + 0x34c) == CLASS_WOODSMAN) woods = true;
    }
    const bool hard = g_finalHard;
    if (phase2 && hard) g_chalHardWins++;
    logmsg("[chal] the Lost Adventurer beaten: phase %d, %s, own characters %d, own Woodsman %d, phase 2 wins on hard this run %d", phase2 ? 2 : 1, hard ? "hard" : "normal", own, woods ? 1 : 0, g_chalHardWins);
    char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
    if (woods && !hard) chal_complete(CHAL_WOODS_WIN, path, 0);
    for (int k = 0; k < N_CS_RULES; k++) {   // any win with a restriction rule on. A rule that isn't on: nothing to show
        const int set = CS_RULES_FIRST + k;
        if (!chal_rule_on(set)) continue;
        if (!chal_peers_ok(set)) chal_cheat(CHEAT_SETTINGS << set, "a player without the mod's rules");
        chal_complete(CHAL_RULES_FIRST + k, path, 0);
    }
    if (!phase2 || !hard) return;
    if (woods) chal_complete(CHAL_WOODS_HARD, path, 0);
    if (g_forceWispCurse && g_wispDamage >= 5000) chal_complete(CHAL_WISP_HARD, path, 0);
    if (g_chalHardWins % 2 == 0) chal_complete(CHAL_LOOP_HARD, path, 0);
}
// The Bloody's rewards (blood_paid, from the Blood shrine's payout). Every game runs the shrine for its own characters,
// so only the player who gave the blood counts one (the host's server has copies of the player and the shrine, on its own
// level). A new character starts over (chal_note_build).
static const int CHAL_BLOOD_USES = 20;
static struct { const void* player; int uses; } g_blood[4] = {};
static volatile LONG g_bloodDone = 0;
static void chal_blood_reset(const void* player) {   // null: everyone's (a new run)
    for (auto& b : g_blood) if (!player || b.player == player) b = {};
}
static void chal_blood_used(const uint8_t* player, const uint8_t* shrine) {
    if (!g_ge || !chal_own_player(player)) return;   // another player's character
    if (*reinterpret_cast<void* const*>(shrine + OFF_ENT_LEVEL) != *reinterpret_cast<void**>(static_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL)) return;
    int k = 0;
    while (k < 4 && g_blood[k].player != player) k++;
    if (k == 4) { k = 0; while (k < 3 && g_blood[k].player) k++; g_blood[k] = { player, 0 }; }
    const int n = ++g_blood[k].uses;
    logmsg("[chal] The Bloody: reward %d this run", n);
    if (n % CHAL_BLOOD_USES == 0) InterlockedExchange(&g_bloodDone, 1);
}
// Per frame, from chal_run_tick: a few compares. camp: the campfire between levels.
static void chal_win_tick(void* lvl, int f, bool camp) {
    static void* lastLvl = nullptr; static int lastF = -1; static bool counted = false;   // his defeat on this level
    static DWORD wonAt = 0;   // one win can show as the scene and the campfire, a new one is never this close
    auto won = [&](bool phase2) { if (!wonAt || GetTickCount() - wonAt > 20000) { wonAt = GetTickCount() | 1; chal_won(phase2); } };
    if (g_bossBeaten) {
        const LONG scene = InterlockedExchange(&g_bossBeaten, 0);
        if (g_ge && !counted) { counted = true; won(scene == CUTSCENE_FINAL_BOSS_DEFEATED_FINAL_FORM); }
    }
    if (lvl && (lvl != lastLvl || f != lastF)) {
        if (g_finalPhase && !counted && camp) won(g_finalPhase == 2);
        lastLvl = lvl; lastF = f; counted = false; g_finalPhase = 0;
        g_chalVisit++;
    }
    if (g_bloodDone && InterlockedExchange(&g_bloodDone, 0)) {
        char path[MAX_PATH]; host_dir_file("vultra_challenges.ini", path);
        chal_complete(CHAL_BLOODY, path, 0);
    }
}
static void challenge_tick() {
    if (!g_ge) return;
    static int keyWait = 0;
    if (++keyWait >= 300) { keyWait = 0; chal_check_keys(); }
    if (--g_chalWait > 0) return;
    g_chalWait = 300;                                                    // not a boss's level: 5 s
    uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
    void* lvl = *reinterpret_cast<void**>(g + OFF_GE_LEVEL);
    static int visit = 0;
    if (lvl != g_chalLevel || visit != g_chalVisit) { visit = g_chalVisit; g_chalLevel = lvl; g_chalArena = g_chalChimera = g_chalFinal = false; g_chalSeen = g_chalSeenP2 = 0; g_chalFight = false; }
    if (!lvl) return;
    uint8_t* vec = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(lvl) + OFF_LEVEL_ENTITIES);
    if (!vec) return;
    uint8_t** b = *reinterpret_cast<uint8_t***>(vec), **end = *reinterpret_cast<uint8_t***>(vec + 4);
    if (!b || end < b) return;
    if (!g_chalArena && !g_chalChimera && !g_chalFinal) {
        for (uint8_t** it = b; it < end && !g_chalArena && !g_chalChimera && !g_chalFinal; it += 2) {
            if (!it[0]) continue;
            const int type = it[0][OFF_ENT_TYPE_B];
            if (type == ENT_TYPE_RUST_FIEND) g_chalArena = chal_find_arena(static_cast<uint8_t*>(lvl), it[0]);
            else if (type == ENT_TYPE_CHIMERA) g_chalChimera = true;
            else if (type == ENT_TYPE_LOST_ADV) g_chalFinal = true;
        }
        if (g_chalArena) logmsg("[chal] Rust Fiend's arena on level %p: %.0f,%.0f to %.0f,%.0f", lvl, g_chalRect[0], g_chalRect[1], g_chalRect[2], g_chalRect[3]);
        else if (g_chalChimera) logmsg("[chal] the Chimera's level %p", lvl);
        else if (g_chalFinal) logmsg("[chal] the Lost Adventurer's level %p", lvl);
        else return;
    }
    const bool arena = g_chalArena || g_chalChimera;
    if (g_chalChimera)   // the box around him now (kept from the last look if he is gone)
        for (uint8_t** it = b; it < end; it += 2)
            if (it[0] && it[0][OFF_ENT_TYPE_B] == ENT_TYPE_CHIMERA) {
                const float cx = *reinterpret_cast<const float*>(it[0] + 0xac) + *reinterpret_cast<const float*>(it[0] + 0xc0) * 0.5f;
                const float cy = *reinterpret_cast<const float*>(it[0] + 0xb0) + *reinterpret_cast<const float*>(it[0] + 0xc4) * 0.5f;
                g_chalRect[0] = cx - CHAL_CHIMERA_NEAR; g_chalRect[1] = cy - CHAL_CHIMERA_NEAR;
                g_chalRect[2] = cx + CHAL_CHIMERA_NEAR; g_chalRect[3] = cy + CHAL_CHIMERA_NEAR;
                break;
            }
    g_chalWait = 30;                                                     // a boss's level: twice a second
    unsigned now = 0, nowUp = 0;   // nowUp: on the final level, what is up on the Lost Adventurer's platform
    bool phase2 = false;
    if (g_chalFinal)
        for (uint8_t** it = b; it < end; it += 2)
            if (it[0] && it[0][OFF_ENT_TYPE_B] == ENT_TYPE_LOST_ADV) {
                const bool fight = it[0][OFF_FINAL_FIGHT] != 0;
                if (fight && !g_chalFight) {
                    g_chalFloor = (*reinterpret_cast<const int*>(it[0] + OFF_FINAL_FLOOR) + 1) * 16.f;
                    logmsg("[chal] the Lost Adventurer's fight has started (platform floor %.0f)", g_chalFloor);
                }
                g_chalFight = fight;
                break;
            }
    auto up = [](const uint8_t* e) {   // his fight is on, and its middle is at or above his platform's floor line
        return g_chalFight && *reinterpret_cast<const float*>(e + 0xb0) + *reinterpret_cast<const float*>(e + 0xc4) * 0.5f <= g_chalFloor;
    };
    // The bodies up on the platform at this look, each once (a held one can be in the level's list too).
    static const int UP_MAX = 64;
    const uint8_t* upEnt[UP_MAX]; unsigned upKind[UP_MAX]; int nUp = 0;
    auto addUp = [&](const uint8_t* e, unsigned k) {
        nowUp |= k;
        for (int j = 0; j < nUp; j++) if (upEnt[j] == e) return;
        if (nUp < UP_MAX) { upEnt[nUp] = e; upKind[nUp++] = k; }
    };
    for (uint8_t** it = b; it < end; it += 2) {
        if (!it[0]) continue;
        if (g_chalFinal) {
            if (it[0][OFF_ENT_TYPE_B] == ENT_TYPE_LOST_ADV && it[0][OFF_FINAL_PHASE2]) phase2 = true;
            const unsigned k = chal_kind(it[0]);
            if (k && up(it[0])) addUp(it[0], k);
        } else if (chal_in_arena(it[0])) now |= chal_kind(it[0]);
    }
    uint8_t** pb = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_BEGIN), **pe = *reinterpret_cast<uint8_t***>(g + OFF_GE_PLAYERS_END);
    static const size_t held[2] = { OFF_PLAYER_HELD_A, OFF_PLAYER_HELD_B };
    for (uint8_t** it = pb; pb && it < pe; it += 2) {                    // held units, in case the level list misses them
        if (!it[0] || (arena && !chal_in_arena(it[0]))) continue;
        const bool holderUp = g_chalFinal && up(it[0]);
        for (size_t off : held)
            if (uint8_t* h = *reinterpret_cast<uint8_t**>(it[0] + off)) {
                const unsigned k = chal_kind(h);
                if (!g_chalFinal) now |= k; else if (holderUp && k) addUp(h, k);
            }
    }
    if (g_chalFinal) {
        int bats = 0, liveChickens = 0, chickens = 0, fish = 0;
        bool redFish = false;
        for (int j = 0; j < nUp; j++) {
            const unsigned k = upKind[j];
            if (k & CHS_DEAD(CHS_ORANGE | CHS_BLACK)) bats++;
            if (k & CHS_CHICKEN) liveChickens++;
            if (k & (CHS_CHICKEN | CHS_DEAD(CHS_CHICKEN))) chickens++;
            if (k & CHS_DEAD(CHS_FISH)) { fish++; if (k & CHS_FISH_RED) redFish = true; }
        }
        if (bats >= 4) nowUp |= CHS_4_BATS;
        if (liveChickens >= 2) nowUp |= CHS_2_LIVE_CHICKENS;
        if (chickens >= 4) nowUp |= CHS_4_CHICKENS;
        if (fish >= 4 && redFish) nowUp |= CHS_4_FISH;
        now = nowUp;   // on the final level only what is up on the platform counts
    }
    if (g_chalFinal) {   // for a win this game only sees as the next level (chal_win_tick)
        g_finalPhase = !g_chalFight ? 0 : phase2 ? 2 : 1;
        g_finalHard = static_cast<const uint8_t*>(lvl)[OFF_LEVEL_HARD] != 0;
    }
    const unsigned seen = g_chalSeen | now, seenP2 = phase2 ? g_chalSeenP2 | nowUp : g_chalSeenP2;
    if (seen == g_chalSeen && seenP2 == g_chalSeenP2) return;
    logmsg("[chal] %s: seen 0x%x (was 0x%x), phase 2 0x%x", g_chalArena ? "arena" : g_chalChimera ? "near the Chimera" : "final level", seen, g_chalSeen, seenP2);
    g_chalSeen = seen;
    g_chalSeenP2 = seenP2;
    chal_award();
}
// A suicide mech exploding: counts for Special Drone Delivery when it is on the Rust Fiend (its centre within
// his box, with a little room). Rare, so the level's list is searched for him here.
typedef void (__fastcall *mechExplode_t)(void* self, void* edx);
static mechExplode_t g_mechExplodeTramp = nullptr;
static void __fastcall det_mechExplode(void* self, void* edx) {
    const uint8_t* m = static_cast<const uint8_t*>(self);
    void* lvl = *reinterpret_cast<void* const*>(m + OFF_ENT_LEVEL);
    if (g_chalArena && lvl && lvl == g_chalLevel && !m[OFF_ENT_DEAD] && !(g_chalSeen & CHS_DRONE)) {
        const float mx = *reinterpret_cast<const float*>(m + 0xac) + *reinterpret_cast<const float*>(m + 0xc0) * 0.5f;
        const float my = *reinterpret_cast<const float*>(m + 0xb0) + *reinterpret_cast<const float*>(m + 0xc4) * 0.5f;
        uint8_t* vec = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(lvl) + OFF_LEVEL_ENTITIES);
        uint8_t** b = vec ? *reinterpret_cast<uint8_t***>(vec) : nullptr, **end = vec ? *reinterpret_cast<uint8_t***>(vec + 4) : nullptr;
        for (uint8_t** it = b; b && it < end; it += 2) {
            const uint8_t* f = it[0];
            if (!f || f[OFF_ENT_TYPE_B] != ENT_TYPE_RUST_FIEND) continue;
            const float fx = *reinterpret_cast<const float*>(f + 0xac), fy = *reinterpret_cast<const float*>(f + 0xb0);
            const float fw = *reinterpret_cast<const float*>(f + 0xc0), fh = *reinterpret_cast<const float*>(f + 0xc4);
            if (mx >= fx - 16.f && mx < fx + fw + 16.f && my >= fy - 16.f && my < fy + fh + 16.f) {
                logmsg("[chal] a suicide mech exploded on the Rust Fiend");
                g_chalSeen |= CHS_DRONE;
                chal_award();
            }
            break;
        }
    }
    g_mechExplodeTramp(self, edx);
}
// The start kit is given as characters are made, in the lobby, so it counts for the run that starts next
// (chal_run_tick). Given in a run (a player made mid-run), it counts at once.
static bool chal_in_run() {
    void* lvl = g_ge ? *reinterpret_cast<void**>(static_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL) : nullptr;
    return lvl && *reinterpret_cast<int*>(static_cast<uint8_t*>(g_ge) + OFF_FLOORINDEX) > 0;
}
static void chal_kit_given(unsigned bits) {
    if (chal_in_run()) chal_cheat(bits, "the debug start kit");
    else g_chalKitCheats |= bits;
}
// Challenges: whether this run used debug cheats (see chal_cheat). Per frame: two loads and a few compares.
// Nothing done in the main menu or the lobby counts: the flag is cleared in the lobby and set again as the
// run starts (the lobby, floor 0, to Caves 1, or the first floor seen since the game began, as quickstart
// does). It starts with the start kit the characters were given (chal_kit_given) and the F11 warp if it is
// on, and the warp turned on later in the run counts too. Floors between levels (no level, -1) are skipped,
// so a level change is not a new run. As a cheated run starts the host says so in chat. A host puts the flag
// in its lobby when it changes (until that works, while it has a lobby).
static void chal_run_tick() {
    static int lastFloor = -2;   // the last floor with a level (-2: none since the game began)
    void* lvl = g_ge ? *reinterpret_cast<void**>(static_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL) : nullptr;
    const int f = lvl ? *reinterpret_cast<int*>(static_cast<uint8_t*>(g_ge) + OFF_FLOORINDEX) : -1;
    // Offline returns can skip disconnect. MainMenu::reset sets the active byte that Client::step
    // tests. Only check while a kit is pending, since a null level alone can mean a floor transition.
    if (g_chalKitCheats && f <= 0 && g_ge) {
        const uint8_t* client = static_cast<const uint8_t*>(g_ge) - OFF_CLIENT_GE;
        const uint8_t* menu = *reinterpret_cast<const uint8_t* const*>(client + 0x1490);
        if (menu && menu[0xe4]) g_chalKitCheats = 0;
    }
    const bool camp = lvl && static_cast<const uint8_t*>(g_ge)[OFF_GE_WARPMODE] && !static_cast<const uint8_t*>(g_ge)[OFF_GE_LOBBY];   // a campfire between levels
    chal_win_tick(lvl, f, camp);
    if (f >= 0 && f != lastFloor && !(f == 0 && camp)) {   // (looping rests at a campfire on floor 0)
        if (f == 0) {   // the lobby: the run that was is over
            g_chalHardWins = 0;
            chal_blood_reset(nullptr);
            if (g_chalCheats) { g_chalCheats = 0; g_chalCheatDirty = true; }
            g_chalRun++;
            logmsg("[chal] in the lobby: cheats cleared");
        } else if (lastFloor == 0 || lastFloor == -2) {   // a run starts
            const unsigned was = g_chalCheats;
            g_chalCheats |= g_chalKitCheats | (g_loopTestWarp ? CHEAT_WARP : 0);
            for (int s = 0; s < CS_COUNT; s++) if (g_chalUnmet[s] || !chal_party_ok(s, true) || !chal_peers_ok(s)) g_chalCheats |= CHEAT_SETTINGS << s;
            g_chalKitCheats = 0;
            if (g_chalCheats != was) g_chalCheatDirty = true;
            if (lastFloor == -2) g_chalRun++;
            logmsg("[chal] a run starts: cheats 0x%x", (unsigned)g_chalCheats);
            const unsigned debug = g_chalCheats & (g_ruleBombsOnly ? chal_debug_bits(CS_BOMBS_ONLY) : CHEAT_DEBUG);
            if (debug && (GetTickCount() - g_lastServerStep) < 500) say_in_chat("Debug cheats enabled, challenges disabled");
        }
        lastFloor = f;
    }
    if (f > 0 && g_loopTestWarp && !(g_chalCheats & CHEAT_WARP)) chal_cheat(CHEAT_WARP, "the debug warp is on");
    for (int s = 0; f > 0 && s < CS_COUNT; s++)
        if (g_chalUnmet[s] && !(g_chalCheats & CHEAT_SETTINGS << s)) chal_cheat(CHEAT_SETTINGS << s, "the settings aren't its challenges'");
    if (g_chalCheatDirty && g_hostLobby)
        if (void* m = lobby_mm(g_hostLobby)) {
            char v[16]; snprintf(v, sizeof(v), "%u", (unsigned)g_chalCheats);
            if (g_sl.setData(m, g_hostLobby, "vultra_cheat", v)) {
                g_chalCheatDirty = false;
                logmsg("[chal] host published vultra_cheat = %s", v);
            }
        }
}
static void install_challenge_tracking() {
    const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};   // push ebp; mov ebp,esp; push -1
    g_mechExplodeTramp = reinterpret_cast<mechExplode_t>(install_detour(RVA_FLYINGMECH_EXPLODE, (void*)&det_mechExplode, 5, pro, 5));
    logmsg("[chal] suicide mech hook %s", g_mechExplodeTramp ? "installed" : "FAILED");
}

// Per-frame hook on Client::step: capture the live GameEngine and poll the test hotkey.
typedef void (__fastcall *clientStep_t)(void* self, void* edx);
static clientStep_t g_stepTramp = nullptr;
static void flush_enemy_dups(void* ge);   // defined below (enemy-duplication section)
static void sunder_tick();                // Brutalist tree (below)
static void woodsman_tick();
static void woodsman_server_tick(void* server);
static void menus_refresh_tick();          // Woodsman class (below)
static void test_frame(void* client);     // testharness.h: runs one step of a test script (inert without one)
static void test_server_frame(void* server);   // testharness.h: the script's requests for the server's game (host only)
static void __cdecl step_frame(void* client) {
    reload_if_ini_changed();   // pick up manager "Save" live (e.g. in the lobby) -> re-syncs mage options
    if (client) g_ge = reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE;
    test_frame(client);
#ifdef VULTRA_VANILLA_PROBE
    return;                    // dev probe build: the base game plus the test harness only
#endif
    flush_enemy_dups(g_ge);    // spawn any queued enemy copies into the live level (deferred, safe here)
    sunder_tick();             // Brutalist: put back enemy defense as Sunder stacks run out
    woodsman_tick();           // Brutalist: Momentum streaks and the Party afterimage
    menus_refresh_tick();      // the lobby's lists after the Woodsman or a new background is turned on or off
    chal_run_tick();           // Challenges: the run's start, and whether it used debug cheats
    challenge_tick();          // Challenges: what reaches the Rust Fiend's arena
#ifndef VULTRA_NO_TEST_HARNESS
    {                          // dev builds only: F9 shows three challenge toasts at once (each press the next three)
        static bool prevToast = false; static int nextToast = 0;
        bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (down && !prevToast) for (int k = 0; k < 3; k++) { toast_push(nextToast); nextToast = (nextToast + 1) % N_CHALLENGES; }
        prevToast = down;
    }
#endif
    roll_start_tick();         // debug: say the Random roll in chat when the run starts
    bgplus_tick();             // host: publish the players' extra backgrounds when they change (a bool test)
    // Difficulty model (self-driven; NO newGame hook — that crashed). Loop number = g_loopCount + 1:
    // NG+ turns on at loop # start_difficulty, the extra monster scaling at loop # scaling_starts_at
    // (defaults 2 / 3: loop 1 normal, loop 2 NG+, loop 3+ scaling). Two steps, ORDER MATTERS:
    //  (1) RESET the cycle count on a genuine new game. newGame clears newGamePlus (it resets the
    //      levelgen), a looped run keeps it set, so zeroing while the flag is clear lands exactly on a
    //      fresh run. Must run BEFORE the arming below — otherwise arming would set NG+=1 this same
    //      frame and the reset would never see the clear window. SP only (no recent server step); an MP
    //      host resets on the server side in server_step_frame so the two never fight.
    if (g_ge && (GetTickCount() - g_lastServerStep > 500)
        && *(reinterpret_cast<uint8_t*>(g_ge) + OFF_GE_NEWGAMEPLUS) == 0)
        g_loopCount = 0;
    //  (2) ARM NG+ for the starting tier. The game never arms NG+ on a fresh run (initGameState, which
    //      would, doesn't run on the ordinary new-game path), so we arm it here on the live client GE —
    //      the exact engine/state F11's setNewGamePlus arms safely. levelgen+0x50 is 0 on a fresh run
    //      and stays 1 once set, so this fires ONCE: as soon as a level exists (the lobby), well before
    //      Caves 1 generates. Only arm when the loop number has reached start_difficulty: with the
    //      default (2) a fresh run (loop 1) stays normal; the loop machinery turns NG+ on at loop 2.
    if (ngplus_active() && g_ge) {
        uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
        uint8_t* lvl = *reinterpret_cast<uint8_t**>(g + OFF_GE_LEVEL);   // null at the main menu
        uint8_t* lg  = g + OFF_GE_LEVELGEN;
        if (lvl && *(lg + 0x50) == 0) {
            *(g + OFF_GE_NEWGAMEPLUS) = 1;                  // live engine flag
            call_setNewGamePlus(lg);                        // arm levelgen NG+ scaling (+0x50)
            logmsg("[ngplus] armed on live client GE=%p (loop#=%ld, start_difficulty=%d)",
                   g_ge, current_loop_number(), g_startDifficulty);
        }
    }
    // Boss defeated with looping on -> the Cutscene::trigger hook skipped the ending and set this flag.
    // Single-player loops here on the client GE; an MP host instead consumes it on the server thread
    // (gated SP-only via g_lastServerStep so the two never both fire).
    // A game in a multiplayer session (host or client) never loops here: only the host's server does.
    if (g_loop && g_bossLoopRequest && (GetTickCount() - g_lastServerStep > 500) && client
        && !*(reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE + OFF_GE_NETWORKED)) {
        InterlockedExchange(&g_bossLoopRequest, 0);
        logmsg("[loop] boss defeated (cutscene skipped) -> SP client loop");
        client_loop_now(client);
        return;
    }
    // In a multiplayer game the boss can die on this game too (a client): the hook swallowed the ending
    // here as well, but the host loops everyone, so drop the request rather than keep it for later.
    if (g_bossLoopRequest && client && *(reinterpret_cast<uint8_t*>(client) + OFF_CLIENT_GE + OFF_GE_NETWORKED)
        && GetTickCount() - g_lastServerStep > 500)
        InterlockedExchange(&g_bossLoopRequest, 0);
    if (win_maybe_loop(client)) return;          // boss-win this frame -> looped instead of credits
    if (!g_loopTestWarp) return;
    if (g_ge) {                                  // diagnostic: surface the stuck damage-skip guard
        static int fc = 0;
        if (++fc >= 120) { fc = 0; dump_player_guards(g_ge); }
    }
    static bool prev = false;
    bool down = (GetAsyncKeyState(LOOP_TEST_HOTKEY) & 0x8000) != 0;
    if (down && !prev) { InterlockedExchange(&g_mpWarpRequest, 1); logmsg("[loop] F11 -> warp requested"); }
    prev = down;
    // Single-player fallback: no server has stepped recently => not an MP host => warp the client
    // GameEngine directly. On an MP host the server thread consumes the request first (sync path).
    if (g_mpWarpRequest && (GetTickCount() - g_lastServerStep > 500) && g_ge) {
        InterlockedExchange(&g_mpWarpRequest, 0);
        do_loop_warp(g_ge);
    }
#ifndef VULTRA_NO_TEST_HARNESS   // dev builds only: F10 and F8
    // F10: simulate the boss victory (F11 can't reproduce the invincibility; only a real win does).
    // Setting the current level's victory-trigger makes GameEngine::step run its victory block, so
    // we can observe the stuck damage guard via [diag] without fighting the boss. (F12 = Steam
    // screenshot, so this lives on F10 — the overlay that used it is disabled.)
    static bool prevSim = false;
    bool sim = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (sim && !prevSim && g_ge) {
        uint8_t* lvl = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL);
        if (lvl) { *(lvl + OFF_LEVEL_VICTORY) = 1; logmsg("[loop] F10 sim victory: set level+0x1126=1 lvl=%p", lvl); }
    }
    prevSim = sim;
    // F8: snapshot player-0 to snapN.bin. Dump just BEFORE the killing blow (hittable) and just
    // AFTER the boss dies (invincible) without moving -- same arena/position, so the diff is only
    // the won-state. (Far cleaner than the post-loop dump, where random floor regen moves the spawn.)
    static bool prevSnap = false; static int snapN = 0;
    bool snap = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (snap && !prevSnap && g_ge) {
        char fn[64]; sprintf_s(fn, "snap%d.bin", snapN++);
        dump_player_full(g_ge, fn);
    }
    prevSnap = snap;
#endif
}
__declspec(naked) static void det_step() {
    __asm {
        pushad
        push ecx                 // this (Client)
        call step_frame
        add  esp, 4
        popad
        jmp  dword ptr [g_stepTramp]
    }
}

// MP host: the F11 DEBUG WARP on the SERVER. Mirrors server_loop_now, but a CLEAN warp to the chosen
// floor (g_warpFloor) with NO NG+ and NO loop-count bump -- the level-transition sync then carries
// every client to that floor together. This is the multiplayer counterpart of do_loop_warp.
static void server_warp_now(void* server) {
    if (!server) return;
    void* sge = reinterpret_cast<uint8_t*>(server) + OFF_SERVER_GE;
    prep_transition_core(sge, g_warpFloor, false, false);   // warp to the chosen floor, NO NG+ (clean debug warp)
    logmsg("[loop] MP server warp: server=%p sge=%p floor<-%d (NG+ off)", server, sge, g_warpFloor);
    call_server_loadNextLevel(server);               // regenerate + net-sync all clients
    clear_victory_state(sge);                        // drop any victory immortal/walk on server players
}
// MP host: perform the loop on the SERVER (its own thread / authoritative GameEngine), so the
// built-in level-transition sync carries every client to the start floor together. Mirrors the
// client warp but targets Server+0xd20 and uses Server::loadNextLevel (which syncs).
static void server_loop_now(void* server) {
    if (!server) return;
    void* sge = reinterpret_cast<uint8_t*>(server) + OFF_SERVER_GE;
    loop_prep_core(sge);                          // floor=0, NG+, warpmode on the server GameEngine
    clear_victory_state(sge);                     // clear gameComplete/victory BEFORE the sync so the
                                                  // loadNextLevel broadcast can't carry the win flag down
    logmsg("[loop] MP server loop: server=%p sge=%p floor<-%d", server, sge, g_loopStartFloor);
    call_server_loadNextLevel(server);            // regenerate + net-sync all clients (clean state)
    clear_victory_state(sge);                     // and again on the NEW level (re-fire guard + players)
}
// Detect the authoritative boss-win on the server's own GameEngine. The server's GameEngine::step
// (first thing Server::step does, before any sendGameState broadcast) runs the victory block that
// sets gameComplete the frame the boss dies. Catching it here -- on the host, before the ending is
// ever computed/synced -- means we loop instead of the ending and NO client (modded or not) gets
// pushed into the credits / invincible victory-walk. We clear immortal on the server players and the
// regen + cleared state syncs down via the normal level-transition broadcast.
static bool server_won(void* sge) {
    uint8_t* ge = reinterpret_cast<uint8_t*>(sge);
    if (*(ge + OFF_GE_GAMECOMPLETE) != 0) return true;          // victory block fired (boss dead)
    void* lvl = *reinterpret_cast<void**>(ge + OFF_GE_LEVEL);    // current Level*
    if (lvl && *(reinterpret_cast<uint8_t*>(lvl) + OFF_LEVEL_VICTORY) != 0) return true; // victory trigger set
    return false;
}
// Server::step ENTRY hook (server thread). Records liveness and consumes a pending F11 loop request.
// The boss-win detection is NOT here anymore: at entry we'd only see LAST frame's gameComplete, which
// the previous frame's sendGameState already broadcast to clients -> they roll the credits before our
// loop lands (exactly the reported bug). Win detection now runs mid-step, pre-broadcast (see below).
typedef void (__fastcall *serverStep_t)(void* self, void* edx);
static serverStep_t g_serverStepTramp = nullptr;
static void __cdecl server_step_frame(void* server) {
    g_lastServerStep = GetTickCount();            // tell the client thread a server is active (= MP host)
    g_lastServer = server;
#ifdef VULTRA_VANILLA_PROBE
    if (InterlockedExchange(&g_mpWarpRequest, 0) == 1) server_warp_now(server);   // the harness's warp
    return;
#endif
    woodsman_server_tick(server);                 // the server's Party shadows, Momentum, Sunder (this thread)
    test_server_frame(server);
    // MP escalating-loop reset on the authoritative server GE: a fresh host run clears newGamePlus,
    // a looped run keeps it set (server_loop_now arms it). Keeps the cycle count correct on the host.
    if (server && *(reinterpret_cast<uint8_t*>(server) + OFF_SERVER_GE + OFF_GE_NEWGAMEPLUS) == 0)
        g_loopCount = 0;
    if (InterlockedExchange(&g_mpWarpRequest, 0) == 1) server_warp_now(server);   // F11 debug warp (MP)
    // Boss defeated (the Cutscene::trigger hook skipped the ending and set this): loop authoritatively
    // on the server so the regen + clean state syncs to every client. No endOfCampaign was ever set.
    if (g_loop && InterlockedExchange(&g_bossLoopRequest, 0) == 1) {
        logmsg("[loop] boss defeated (cutscene skipped) -> MP server loop");
        server_loop_now(server);
    }
}
__declspec(naked) static void det_server_step() {
    __asm {
        pushad
        push ecx                 // this (Server)
        call server_step_frame
        add  esp, 4
        popad
        jmp  dword ptr [g_serverStepTramp]
    }
}

// THE FIX: catch the boss-win on the server WITHIN the same frame it happens -- after the server's
// GameEngine::step has set gameComplete, but BEFORE Server::step reaches sendGameState. Looping here
// regenerates the start floor and clears the victory state, so the broadcast that frame carries the
// looped state, not the win -> no client (modded or not) ever enters the credits / victory-walk.
// Hook point = 0x76449b (right after the GE::step call @0x764496); ebx=Server. The game itself calls
// Server::loadNextLevel from inside Server::step, so doing the loop mid-step is its own pattern.
static void* g_serverPostTramp = nullptr;
static void __cdecl server_postwin(void* server) {
    if (!g_loop || !server) return;
    void* sge = reinterpret_cast<uint8_t*>(server) + OFF_SERVER_GE;
    if (server_won(sge)) {
        logmsg("[loop] MP win caught pre-broadcast -> looping host before sendGameState");
        server_loop_now(server);
    }
}
__declspec(naked) static void det_server_postgestep() {
    __asm {
        pushad
        push ebx                 // Server (ebx live at 0x76449b)
        call server_postwin
        add  esp, 4
        popad
        jmp  dword ptr [g_serverPostTramp]   // tramp runs the stolen cmp, then returns to 0x7644a2
    }
}

// ---- BOSS NEVER WINS: skip the final-boss-defeat cutscene, loop instead --------------------------
// BossFinal::hurt plays Cutscene::trigger(FINAL_BOSS_DEFEATED / _FINAL_FORM) when the boss is beaten;
// that cutscene is the ONLY writer of Level::endOfCampaign (-> credits, and it net-syncs to clients).
// When looping is on we intercept that trigger: don't start the ending cutscene, just request a loop.
// The boss is beaten on the host's sim thread (server in MP, client GE in SP), so no endOfCampaign is
// ever set anywhere -> NO client (modded or unmodded) can roll credits. The non-defeat scenes
// (ELEVATOR) pass through untouched. __thiscall(ecx=this, [esp+4]=Scene); cdecl-clean caller, ret 4.
static void* g_cutsceneTrigTramp = nullptr;
__declspec(naked) static void det_cutscene_trigger() {
    __asm {
        mov  eax, [esp+4]                      // Scene argument
        cmp  eax, CUTSCENE_FINAL_BOSS_DEFEATED
        je   maybe_skip
        cmp  eax, CUTSCENE_FINAL_BOSS_DEFEATED_FINAL_FORM
        jne  run_original                      // any other scene -> play it normally
    maybe_skip:
        mov  dword ptr [g_bossBeaten], eax     // for the challenges (chal_win_tick)
        cmp  byte ptr [g_loop], 0
        je   run_original                      // looping off -> let the ending play (vanilla win)
        mov  dword ptr [g_bossLoopRequest], 1  // looping on -> request the loop, skip the cutscene
        ret  4                                 // swallow the trigger (Scene arg is caller-pushed)
    run_original:
        jmp  dword ptr [g_cutsceneTrigTramp]
    }
}

// ---- ESCALATING DIFFICULTY: per-tier monster scaling ---------------------
// Monster::setLevel (0x2b37c0) finalizes the monster's healthScaleFactor (+0x334) and
// damageScaleFactor (+0x338) from the level-indexed MODIFIERS_SCALE arrays, then a vtable call
// (right after, @0x2b3930) applies them to the monster's stats. We hook the 9 bytes right AFTER both
// stores (@0x2b3925) and multiply both factors BEFORE that apply-call, so the boosted values feed the
// stat computation. esi = the Monster* throughout setLevel. The extra scaling (on TOP of NG+) only
// kicks in once the loop number (g_loopCount + 1) reaches g_scalingStartsAt, then adds g_harderByPct%
// per loop beyond, linearly, forever. This runs on the
// HOST's authoritative monster spawns (server GE in MP, client GE in SP), so the harder stats sync
// down to unmodded clients exactly like the rest of the loop. Installed unconditionally and gated at
// runtime, so manager changes take effect without a reinstall.
static const uintptr_t RVA_MONSTER_SETLEVEL_TAIL = 0x002b3925;
static const size_t    OFF_MON_HEALTHSCALE       = 0x334;
static const size_t    OFF_MON_DAMAGESCALE       = 0x338;
static void* g_setLevelTramp = nullptr;
static void __cdecl scale_monster_loop(void* mon) {
    if (!mon || g_harderByPct <= 0.0f) return;
    long L = current_loop_number();                             // 1 = first playthrough, 2 = first loop, ...
    if (L < (long)g_scalingStartsAt) return;                    // NG+ only (or normal), no extra scaling yet
    int tiers = (int)L - g_scalingStartsAt + 1;                 // 1 at the start loop, +1 each loop beyond
    float f = 1.0f + (g_harderByPct / 100.0f) * (float)tiers;
    if (f > 100.0f) f = 100.0f;                                 // sanity cap
    uint8_t* m = reinterpret_cast<uint8_t*>(mon);
    *reinterpret_cast<float*>(m + OFF_MON_HEALTHSCALE) *= f;
    *reinterpret_cast<float*>(m + OFF_MON_DAMAGESCALE) *= f;
}
__declspec(naked) static void det_setLevel() {
    __asm {
        pushad
        push esi                 // Monster* (this; esi holds it across setLevel)
        call scale_monster_loop
        add  esp, 4
        popad
        jmp  dword ptr [g_setLevelTramp]   // tramp runs the stolen 9 bytes, continues at 0x2b392e
    }
}

// ---- MORE ENEMIES: literally duplicate each spawned enemy N times -----------
// Every entity that enters a level passes through Level::addEntity (rva 0x24afc0,
// __thiscall(Level* ecx, shared_ptr<Entity>& [ebp+8]); ret 4). It copies the shared_ptr into the
// level (lock inc on the control block @0x24b061). Both enemy spawners (LevelGenerator::addRandomEnemies
// AND Level::respawnMonsters) funnel their monsters through it. We hook it: for a regular enemy
// (Entity+0x50 type in [TYPE_GOBLIN=9 .. TYPE_FLOATER=48], i.e. excluding bosses 49+), we let the
// original add happen, then construct N-1 more of the SAME type at the SAME position
// (Entity+0xac/0xb0 = x,y) via Entity::spawnEntity (0x1a5220) and add each. The game's physics push
// the stack apart. N = 1 + escalated% / 100 (capped). Host-side; the spawns are networked to clients.
// spawnEntity ABI (from its call site): ecx = &result(shared_ptr RVO), edx = type, [esp+4] = &pos,
// ret 0 (caller cleans the one stack arg). addEntity increfs, so we release our temp shared_ptr after.
typedef void (__thiscall *addEntity_t)(void* level, void* spRef);
typedef void (__thiscall *setpos_t)(void* entity, void* posPtr);
static addEntity_t g_addEntityTramp = nullptr;
static setpos_t    g_setTetheredPos = nullptr;     // = g_base + 0x1b01d0 (entity, &Vector2{x,y})
static uintptr_t   g_spawnEntityAddr = 0;          // = g_base + 0x1a5220
static volatile bool g_inEnemyDup = false;         // reentrancy guard
struct DupVec2 { float x, y; };
// spawnEntity's 3rd arg is a std::vector<spawn-data> (begin,end,cap), NOT a position. We pass an EMPTY
// one so it takes the default-construct path, then place the copy with setTetheredPosition.
static int g_emptySpawnVec[3] = { 0, 0, 0 };
static int dup_count_for_type(int type) {
    if (g_spawnIncreasePct <= 0) return 1;
    if (type < 9 || type > 48) return 1;                        // regular enemies only (bosses 49+ excluded)
    long L = current_loop_number();
    if (L < (long)g_spawnIncreaseStartsAt) return 1;
    int tiers = (int)L - g_spawnIncreaseStartsAt + 1;
    long effPct = (long)g_spawnIncreasePct * tiers;
    if (g_spawnIncreaseMaxPct > 0 && effPct > (long)g_spawnIncreaseMaxPct) effPct = g_spawnIncreaseMaxPct;
    // Whole 100s = guaranteed extra copies; the leftover % is a per-enemy CHANCE of one more, so
    // sub-100% values (10%, 50%, 250%...) average out correctly over a level full of enemies.
    long n   = 1 + effPct / 100;
    int  frac = (int)(effPct % 100);
    if (frac > 0) {
        static bool seeded = false;
        if (!seeded) { srand(GetTickCount()); seeded = true; }
        if ((rand() % 100) < frac) n += 1;
    }
    if (n < 1)  n = 1;
    if (n > 64) n = 64;                                         // hard safety ceiling on copies per enemy
    return (int)n;
}
// Standard MSVC shared_ptr control-block release on our temp copy (ctrl = sp[1]).
static void release_shared_block(void* ctrl) {
    if (!ctrl) return;
    void** vt = *reinterpret_cast<void***>(ctrl);
    typedef void (__thiscall *ctrlfn)(void*);
    if (InterlockedDecrement(reinterpret_cast<long*>((uint8_t*)ctrl + 4)) == 0) {
        ((ctrlfn)vt[0])(ctrl);                                  // destroy the managed object
        if (InterlockedDecrement(reinterpret_cast<long*>((uint8_t*)ctrl + 8)) == 0)
            ((ctrlfn)vt[1])(ctrl);                              // free the control block
    }
}
// caller-clean thunk around spawnEntity: spawn_copy(retptr, type, posptr)
__declspec(naked) static void spawn_copy_thunk() {
    __asm {
        push ebp
        mov  ebp, esp
        mov  ecx, [ebp+8]                   // retptr (RVO out)
        mov  edx, [ebp+12]                  // type
        push dword ptr [ebp+16]             // &pos (stack arg)
        call dword ptr [g_spawnEntityAddr]
        add  esp, 4                         // caller-clean (spawnEntity is ret 0)
        mov  esp, ebp
        pop  ebp
        ret
    }
}
typedef void (__cdecl *spawn_copy_t)(void* retptr, int type, void* posptr);
// Deferred copy queue: spawning copies REENTRANTLY (inside addEntity, while the level-gen spawn loop
// is mid-iteration) corrupts the spawner and crashes. So we only RECORD copies during add, then spawn
// them from the frame step (flush_enemy_dups), when the level is live and no spawn loop is running.
struct DupReq { void* level; int type; float x, y; };
static const int DUP_CAP = 8192;
static DupReq g_dupQueue[DUP_CAP];
static int g_dupHead = 0, g_dupTail = 0;                     // single-threaded sim: plain indices
// ---- Party: what the shadow makes ----
// Everything added to the level while the shadow acts (its swing step, its let-go, its replayed stomp or holy
// light; g_shadowActing) is the shadow's: arrows, rod and wand shots, spells. They're real (they hit and
// heal) at half strength, like the shadow's own weapon hits. Held by a weak reference, so a freed entity
// whose address comes back is never mistaken for one (an entry whose object is gone is dropped).
struct ShadowEnt { void* ptr; void* ctrl; };
// Per thread: on an MP host the server's game runs on its own thread, and its shadows are run there (from
// server_step_frame), so each game's shadow state is its own. Stepping the server's shadow weapons from
// the client thread added entities and projectiles to the server's level while the server walked it.
static thread_local ShadowEnt g_shadowEnts[64];
static thread_local int g_shadowEntNext = 0;
static thread_local int g_shadowActing = 0;
static void weak_release(void* ctrl) {
    if (!ctrl) return;
    if (InterlockedDecrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 8)) == 0) {
        typedef void (__thiscall *ctrlfn)(void*);
        reinterpret_cast<ctrlfn>((*reinterpret_cast<void***>(ctrl))[1])(ctrl);   // free the control block
    }
}
static void shadow_ent_add(void* ptr, void* ctrl) {
    if (!ptr || !ctrl) return;
    for (auto& e : g_shadowEnts) if (e.ptr == ptr && e.ctrl == ctrl) return;
    ShadowEnt& e = g_shadowEnts[g_shadowEntNext];
    g_shadowEntNext = (g_shadowEntNext + 1) % 64;
    weak_release(e.ctrl);
    InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 8));
    e = ShadowEnt{ ptr, ctrl };
}
static bool shadow_ent_is(const void* ptr) {
    if (!ptr) return false;
    for (auto& e : g_shadowEnts) {
        if (e.ptr != ptr) continue;
        if (*reinterpret_cast<long*>(static_cast<uint8_t*>(e.ctrl) + 4) > 0) return true;   // still alive
        weak_release(e.ctrl);
        e = ShadowEnt{};
    }
    return false;
}
// All elite enemies ([difficulty] all_elite_enemies). In stock a champion comes from a hand-made room (Monster::load
// calls the virtual setChampion(1) before the monster is added) or, in hard mode only, from the random enemies:
// LevelGenerator::addRandomEnemies tries it on each one it adds until one works, so at most one a level, and each
// type once a run (LevelGenerator+0x3c). setChampion stores the level at Monster+0x33c and swaps in the champion
// look and stats.
// So a regular enemy (types 9-48, bosses are 49+) entering a level without it gets setChampion(1) here,
// before the add, the same order the rooms use. Only on the game that owns it (+0xa2 clear): co-op copies
// get the champion level from the host's entity state. The vtable slot (+0x98) must be one of the game's
// setChampion functions, so nothing that isn't a Monster is called. Monster::setChampion (the base, for
// enemies with no champion version) does nothing.
static const uintptr_t kSetChampionRvas[] = {
    0x0001e540, 0x00062960, 0x0006c350, 0x0006fb30, 0x000ab630, 0x000b08d0, 0x000e5ef0, 0x000e96e0,
    0x000ff3c0, 0x00190830, 0x00199bd0, 0x001dab80, 0x001df600, 0x001e14a0, 0x001ef580, 0x001f2a00,
    0x0029ee80, 0x002ac280, 0x002c3200, 0x00392e30, 0x003b1740, 0x003b6c90, 0x0040cdb0, 0x0040f720 };
// Elites made here drop loot like a normal enemy: Monster::spawnLoot (0x2b3a80, thiscall, ret 4) gives a
// champion (+0x33c != 0) a loot bag (item 230) and 3 more gold, which on every enemy was far too much. So the
// monsters made elite here are remembered (an open-addressed set of pointers), and spawnLoot runs for them
// with +0x33c at 0. Every entity entering a level is first taken out of the set, so an address reused by a
// new monster (a hand-made room's real elite included) never inherits the mark.
static const int MOD_ELITE_CAP = 4096;   // power of two
static const void* g_modElites[MOD_ELITE_CAP];
static int mod_elite_slot(const void* e) { return (int)((reinterpret_cast<uintptr_t>(e) >> 4) * 2654435761u) & (MOD_ELITE_CAP - 1); }
static bool mod_elite_has(const void* e) {
    for (int i = mod_elite_slot(e), n = 0; n < 64; i = (i + 1) & (MOD_ELITE_CAP - 1), ++n) {
        if (g_modElites[i] == e) return true;
        if (!g_modElites[i]) return false;
    }
    return false;
}
static void mod_elite_set(const void* e, bool on) {
    int freeAt = -1;
    for (int i = mod_elite_slot(e), n = 0; n < 64; i = (i + 1) & (MOD_ELITE_CAP - 1), ++n) {
        if (g_modElites[i] == e) { if (!on) g_modElites[i] = reinterpret_cast<const void*>(1); return; }   // tombstone
        if (g_modElites[i] == reinterpret_cast<const void*>(1) && freeAt < 0) freeAt = i;
        if (!g_modElites[i]) { if (freeAt < 0) freeAt = i; break; }
    }
    if (on && freeAt >= 0) g_modElites[freeAt] = e;
}
static bool __fastcall new_elite_setChampion(uint8_t* self, void* edx, int level);   // (New elites, below)
static void make_elite(uint8_t* e) {
    if (!e) return;
    mod_elite_set(e, false);
    if (!g_allElite || e[0xa2]) return;
    const int type = e[0x50];
    if (type < 9 || type > 48 || *reinterpret_cast<int*>(e + 0x33c) != 0) return;
    const uintptr_t fn = (*reinterpret_cast<uintptr_t* const*>(e))[0x98 / 4];
    bool known = fn == reinterpret_cast<uintptr_t>(&new_elite_setChampion);
    for (uintptr_t r : kSetChampionRvas) if (fn == g_base + r) { known = true; break; }
    if (!known) return;
    reinterpret_cast<bool (__fastcall*)(void*, void*, int)>(fn)(e, nullptr, 1);
    if (*reinterpret_cast<int*>(e + 0x33c) != 0) mod_elite_set(e, true);
}
typedef void (__fastcall *spawnLoot_t)(void* self, void* edx, int arg);
static spawnLoot_t g_spawnLootTramp = nullptr;
static void __fastcall det_spawnLoot(uint8_t* self, void* edx, int arg) {
    if (!self || !mod_elite_has(self)) { g_spawnLootTramp(self, edx, arg); return; }
    int& champ = *reinterpret_cast<int*>(self + 0x33c);
    const int was = champ;
    champ = 0;
    g_spawnLootTramp(self, edx, arg);
    champ = was;
    mod_elite_set(self, false);
}
// hook body: __fastcall(level=ecx, edx ignored, spRef=stack) -> ret 4, matching addEntity's thiscall.
static void __fastcall do_addEntity(void* level, void* /*edx*/, void* spRef) {
    void* entity = spRef ? *reinterpret_cast<void**>(spRef) : nullptr;
    if (entity && g_shadowActing) {
        void* ctrl = reinterpret_cast<void**>(spRef)[1];
        shadow_ent_add(entity, ctrl);
        // In co-op the shadow also runs in the server's game, whose arrows, bombs and spells are real and reach
        // every game; a copy made in a game that only shows things (entity +0xa2, client side) would be a
        // harmless second one on screen, so it goes.
        const uint8_t etype = *reinterpret_cast<uint8_t*>((uint8_t*)entity + 0x50);
        if (static_cast<uint8_t*>(entity)[0xa2] && etype != 109 && etype != 90) {      // not dust, not a weapon
            static_cast<uint8_t*>(entity)[0x148] = 1;                                   // Entity::die
            logmsg("[brutalist] party: shadow's type %d in a display-only game removed (the server's is real)", etype);
        }
        const float* ef = reinterpret_cast<const float*>(static_cast<uint8_t*>(entity) + 0xac);
        if (*reinterpret_cast<uint8_t*>((uint8_t*)entity + 0x50) != 109)          // not every dust particle
        logmsg("[brutalist] party: shadow made entity type %d (%p) at %.0f,%.0f size %.0fx%.0f", *reinterpret_cast<uint8_t*>((uint8_t*)entity + 0x50),
               entity, ef[0], ef[1], ef[5], ef[6]);
    }
    if (entity && !g_inEnemyDup) {
        int type = *reinterpret_cast<uint8_t*>((uint8_t*)entity + 0x50);
        int n = dup_count_for_type(type);
        if (n > 1) {
            float x = *reinterpret_cast<float*>((uint8_t*)entity + 0xac);
            float y = *reinterpret_cast<float*>((uint8_t*)entity + 0xb0);
            for (int i = 1; i < n; i++) {
                int nt = (g_dupTail + 1) % DUP_CAP;
                if (nt == g_dupHead) break;                   // queue full: drop the rest
                g_dupQueue[g_dupTail].level = level;
                g_dupQueue[g_dupTail].type  = type;
                g_dupQueue[g_dupTail].x     = x;
                g_dupQueue[g_dupTail].y     = y;
                g_dupTail = nt;
            }
        }
    }
    if (entity) make_elite(static_cast<uint8_t*>(entity));    // all_elite_enemies
    g_addEntityTramp(level, spRef);                            // original add (unchanged)
}
__declspec(naked) static void det_addEntity() {
    __asm { jmp do_addEntity }   // ecx=level, [esp+4]=spRef -> __fastcall(level, edx, spRef)
}
// Flush from the frame step: spawn queued copies into the CURRENT live level only (drop stale ones).
static void flush_enemy_dups(void* ge) {
    if (g_dupHead == g_dupTail || !ge) return;
    void* curLevel = *reinterpret_cast<void**>((uint8_t*)ge + OFF_GE_LEVEL);
    if (!curLevel) return;
    int budget = 512;                                         // spread big batches over frames
    g_inEnemyDup = true;
    while (g_dupHead != g_dupTail && budget-- > 0) {
        DupReq r = g_dupQueue[g_dupHead];
        g_dupHead = (g_dupHead + 1) % DUP_CAP;
        if (r.level != curLevel) continue;                    // level changed since queued: drop
        DupVec2 pos = { r.x, r.y };
        void* sp2[2] = { nullptr, nullptr };
        g_emptySpawnVec[0] = g_emptySpawnVec[1] = g_emptySpawnVec[2] = 0;  // empty vector arg
        ((spawn_copy_t)spawn_copy_thunk)(&sp2, r.type, &g_emptySpawnVec);  // default-construct the copy
        if (sp2[0]) {
            g_setTetheredPos(sp2[0], &pos);                   // move it to the original's spot
            make_elite(static_cast<uint8_t*>(sp2[0]));         // all_elite_enemies (this add skips the hook)
            g_addEntityTramp(curLevel, &sp2);                 // add the copy (level increfs)
        }
        release_shared_block(sp2[1]);                         // drop our temp ref
    }
    g_inEnemyDup = false;
}

// ---- SPREAD: cheaper spawn weight -> more DISTINCT spawns across the level ----
// Companion to duplication: Monster::getSpawnWeight (rva 0x2b3470) returns a type's weight @0x2b34cd
// (movss xmm0,[eax+0x14]). In Level::respawnMonsters that weight is the per-tile budget COST, so
// scaling it down lets more monsters fit at DIFFERENT spawn points (spread out, not stacked). Can't
// zero spawns (selection is relative). Saturates once weights are tiny (bounded by spawn points), so
// it complements duplication. Escalates per loop from g_spawnSpreadStartsAt, gated at runtime.
static const uintptr_t RVA_SPAWNWEIGHT_RET = 0x002b34cd;   // movss xmm0,[eax+0x14] (5 bytes)
static uintptr_t g_spawnWeightResume = 0;                  // = g_base + 0x002b34d2
static volatile float g_spawnWeightFactor = 1.0f;
static void __cdecl update_spawn_weight_factor() {
    float f = 1.0f;
    if (g_spawnSpreadPct > 0) {
        long L = current_loop_number();
        if (L >= (long)g_spawnSpreadStartsAt) {
            int tiers = (int)L - g_spawnSpreadStartsAt + 1;
            long effPct = (long)g_spawnSpreadPct * tiers;
            if (g_spawnSpreadMaxPct > 0 && effPct > (long)g_spawnSpreadMaxPct) effPct = g_spawnSpreadMaxPct;
            float mult = 1.0f + (float)effPct / 100.0f;
            if (mult < 1.0f) mult = 1.0f;
            f = 1.0f / mult;                               // cheaper weight -> more monsters fit the budget
        }
    }
    g_spawnWeightFactor = f;
}
__declspec(naked) static void det_spawnWeight() {
    __asm {
        pushad
        call update_spawn_weight_factor     // refresh factor (clobbers xmm; do it before loading xmm0)
        popad
        movss xmm0, dword ptr [eax+0x14]    // stolen load (eax preserved across pushad/popad)
        mulss xmm0, dword ptr [g_spawnWeightFactor]
        jmp   dword ptr [g_spawnWeightResume]
    }
}

// ---- STARTING LOADOUT: give each player a permanently-cursed bomb --------------------------------
// PlayerCustomizer::setStartingItems(shared_ptr<Player>) (rva 0x30ac30, __cdecl static; per-player
// loadout builder, host-authoritative in MP) runs once when a character is built. We hook it, let the
// normal loadout run, then create a Bomb (ITEMTYPE_BOMB=100), flag it cursed + permanentCursed, and
// give it to the player exactly the way that function gives its own starting items: make_shared<Item>
// -> Level::addEntity -> Inventory::pickUp(shared_ptr<Item>,1,0,-1,-1) on Player+0x4a0 (the Inventory).
// The Level* comes from Player+0x1a0 (setStartingItems sources it the same way @0x70ac8e).
// (g_cursedBomb is declared up with the other config globals.)
static uintptr_t g_makeItemVA  = 0;               // make_shared<Item,Level*&,float&,float&,ItemType,int>
static uintptr_t g_invPickUpVA = 0;               // Inventory::pickUp(shared_ptr<Item>,int,int,int,int)
static uintptr_t g_invEquipVA  = 0;               // Inventory::equipItem(shared_ptr<Item>)
static uintptr_t g_setStartWeaponVA = 0;          // Inventory::setStartingWeapon(shared_ptr<Item>,int,int)
static const int    ITEMTYPE_BOMB        = 100;
static const size_t OFF_ITEM_CURSED      = 0x528; // Item::cursed (byte)
static const size_t OFF_ITEM_PERMCURSE   = 0x529; // Item::permanentCursed (byte)
static const size_t OFF_PLAYER_INVENTORY = 0x4a0; // Player::inventory (embedded Inventory)
static const size_t OFF_ENT_LEVEL2       = 0x1a0; // Entity::level (Player+0x1a0)
static const size_t OFF_ENT_X2 = 0xac, OFF_ENT_Y2 = 0xb0;   // Entity x/y (floats)

// make_shared<Item>(level,x,y,type,count) -> *result = {Item*, ctrl}. ABI from the call site @0x70b2e2:
// ecx=&result, edx=&Level*, pushed right->left &count,&type,&y,&x; cdecl-clean (add esp,0x10).
// NAKED + explicit ebp frame so params are read at fixed offsets regardless of my own pushes.
__declspec(naked) static void make_item_shared(void* result, void** plevel, float* px, float* py, int* ptype, int* pcount) {
    __asm {
        push ebp
        mov  ebp, esp
        push dword ptr [ebp+0x1c]      // pcount   (&count)
        push dword ptr [ebp+0x18]      // ptype    (&type)
        push dword ptr [ebp+0x14]      // py       (&y)
        push dword ptr [ebp+0x10]      // px       (&x)
        mov  edx, [ebp+0x0c]           // plevel   (&Level*)
        mov  ecx, [ebp+0x08]           // result   (&shared_ptr<Item>)
        mov  eax, g_makeItemVA
        call eax
        add  esp, 0x10                 // cdecl: clean the 4 pushed args
        mov  esp, ebp
        pop  ebp
        ret
    }
}
// Inventory::pickUp(this=&inv, shared_ptr<Item>{ptr,ctrl}, 1,0,-1,-1). __thiscall (self-cleans args).
__declspec(naked) static void inv_pickup_item(void* inv, void* itemPtr, void* itemCtrl) {
    __asm {
        push ebp
        mov  ebp, esp
        push -1
        push -1
        push 0
        push 1
        push dword ptr [ebp+0x10]      // itemCtrl
        push dword ptr [ebp+0x0c]      // itemPtr
        mov  ecx, [ebp+0x08]           // inv (this)
        mov  eax, g_invPickUpVA
        call eax                       // thiscall: callee cleans the 6 dword args
        mov  esp, ebp
        pop  ebp
        ret
    }
}
// Inventory::equipItem(this=&inv, shared_ptr<Item>{ptr,ctrl}). __thiscall (self-cleans the 8-byte arg).
__declspec(naked) static void inv_equip_item(void* inv, void* itemPtr, void* itemCtrl) {
    __asm {
        push ebp
        mov  ebp, esp
        push dword ptr [ebp+0x10]      // itemCtrl
        push dword ptr [ebp+0x0c]      // itemPtr
        mov  ecx, [ebp+0x08]           // inv (this)
        mov  eax, g_invEquipVA
        call eax                       // thiscall: callee cleans the 8-byte shared_ptr arg
        mov  esp, ebp
        pop  ebp
        ret
    }
}
// Inventory::setStartingWeapon(this=&inv, shared_ptr<Item>{ptr,ctrl}, 0, 1) -- routes the weapon into the
// melee or ranged slot by item type (so a bow lands in the ranged slot). __thiscall (callee cleans).
__declspec(naked) static void inv_set_starting_weapon(void* inv, void* itemPtr, void* itemCtrl) {
    __asm {
        push ebp
        mov  ebp, esp
        push 1
        push 0
        push dword ptr [ebp+0x10]      // itemCtrl
        push dword ptr [ebp+0x0c]      // itemPtr
        mov  ecx, [ebp+0x08]           // inv (this)
        mov  eax, g_setStartWeaponVA
        call eax                       // thiscall: callee cleans the 16-byte args
        mov  esp, ebp
        pop  ebp
        ret
    }
}
static void give_cursed_bomb(void* player) {
    if (!player || !g_makeItemVA || !g_invPickUpVA || !g_addEntityTramp) return;
    void* level = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_LEVEL2);
    if (!level) { logmsg("[bomb] player %p has no level", player); return; }
    float x = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_X2);
    float y = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_Y2);
    int type = ITEMTYPE_BOMB, count = 1;
    int pclass = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(player) + 0x34c);
    void* gelvl = g_ge ? *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL) : nullptr;
    logmsg("[bomb] give: player=%p class=%d level(0x1a0)=%p ge.level=%p x=%.1f y=%.1f", player, pclass, level, gelvl, x, y);
    void* item_sp[2] = {nullptr, nullptr};         // shared_ptr<Item> {ptr, ctrl}
    make_item_shared(&item_sp, &level, &x, &y, &type, &count);
    void* item = item_sp[0];
    if (!item) { logmsg("[bomb] make_shared<Item> null (ptr=%p ctrl=%p level=%p)", item_sp[0], item_sp[1], level); return; }
    logmsg("[bomb] created item=%p ctrl=%p type=%d", item_sp[0], item_sp[1], *(int*)((uint8_t*)item + 0x20c));
    *(reinterpret_cast<uint8_t*>(item) + OFF_ITEM_CURSED)    = 1;   // cursed
    *(reinterpret_cast<uint8_t*>(item) + OFF_ITEM_PERMCURSE) = 1;   // permanentCursed (can't be uncursed)
    void* inv = reinterpret_cast<uint8_t*>(player) + OFF_PLAYER_INVENTORY;
    g_addEntityTramp(level, &item_sp);             // add to the world (mirrors setStartingItems); increfs
    if (item_sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)item_sp[1] + 4)); // +1 for by-value pickUp arg
    inv_pickup_item(inv, item_sp[0], item_sp[1]);  // add to the inventory
    if (item_sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)item_sp[1] + 4)); // +1 for by-value equip arg
    inv_equip_item(inv, item_sp[0], item_sp[1]);   // equip it (active slot)
    release_shared_block(item_sp[1]);              // release our original ref (inventory holds it now)
    logmsg("[bomb] gave + equipped permanently-cursed bomb to player=%p (level=%p)", player, level);
}
// Does the player have a skill tree of this AffinityType?
static bool has_affinity(void* player, int type) {
    void** begin = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(player) + 0x870);
    void** end   = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(player) + 0x874);
    if (!begin || !end || end <= begin) return false;
    for (void** p = begin; p < end; ++p) {
        void* a = *p;
        if (a && *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(a) + 4) == type) return true;
    }
    return false;
}
static bool has_archery_affinity(void* player) { return has_affinity(player, 2); }   // ARCHERY
// Does the player already have a ranged weapon? rangedWeapons = vector<shared_ptr<Item>> at Inventory+0x324.
// (The rogue, for instance, already starts with a bow + arrows -- don't hand it a second set.)
static bool has_ranged_weapon(void* player) {
    uint8_t* inv = reinterpret_cast<uint8_t*>(player) + OFF_PLAYER_INVENTORY;
    void** begin = *reinterpret_cast<void***>(inv + 0x324);   // rangedWeapons.begin
    void** end   = *reinterpret_cast<void***>(inv + 0x328);   // rangedWeapons.end
    return begin && end && end > begin;
}
// Archery skill tree -> additionally start with a bow (slotted as the ranged weapon) and 30 arrows.
// This is independent of the primary weapon match, so the player keeps their melee weapon too.
static void give_bow_and_arrows(void* player) {
    if (!player || !g_makeItemVA || !g_invPickUpVA || !g_setStartWeaponVA || !g_addEntityTramp) return;
    if (has_ranged_weapon(player)) {   // already has a bow (e.g. rogue) -- don't double up
        logmsg("[randwpn] archery: player=%p already has a ranged weapon, skipping bow grant", player);
        return;
    }
    void* level = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_LEVEL2);
    if (!level) return;
    float x = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_X2);
    float y = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_Y2);
    void* inv = reinterpret_cast<uint8_t*>(player) + OFF_PLAYER_INVENTORY;
    // Bow (ITEMTYPE_BOW=93) -> setStartingWeapon routes it to the ranged slot.
    {
        int type = 93, count = 1;
        void* sp[2] = {nullptr, nullptr};
        make_item_shared(&sp, &level, &x, &y, &type, &count);
        if (sp[0]) {
            g_addEntityTramp(level, &sp);
            if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)sp[1] + 4));
            inv_set_starting_weapon(inv, sp[0], sp[1]);
            release_shared_block(sp[1]);
        }
    }
    // 30 arrows (ITEMTYPE_ARROW=3) -> into the inventory as ammo.
    {
        int type = 3, count = 30;
        void* sp[2] = {nullptr, nullptr};
        make_item_shared(&sp, &level, &x, &y, &type, &count);
        if (sp[0]) {
            g_addEntityTramp(level, &sp);
            if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)sp[1] + 4));
            inv_pickup_item(inv, sp[0], sp[1]);
            release_shared_block(sp[1]);
        }
    }
    logmsg("[randwpn] archery: gave bow + 30 arrows to player=%p", player);
}
// Woodsman: setStartingItems has no case for class 7; it falls to the default case, which makes a Wooden
// Club (item 0x37) the starting weapon. Classes 0-6 all have cases, so only the Woodsman reaches it:
// change the item there to the brown axe (`mov dword [ebp-0x6c], 0x37` at 0x30c571).
static void install_woodsman_axe_kit() {
    const uint8_t was[] = {0xC7,0x45,0x94,0x37,0x00,0x00,0x00};
    uint8_t now[sizeof(was)];
    memcpy(now, was, sizeof(was));
    *reinterpret_cast<int32_t*>(now + 3) = ITEMTYPE_AXE_BROWN;
    bool ok = patch_replace("woodsman kit: axe not club", 0x0030c571, was, now, sizeof(was));
    logmsg("[woodsman] starting weapon: brown axe instead of the club %s", ok ? "patched" : "FAILED");
}
// ---- Small bomb (the Woodsman's bomb) -------------------------------------------------------------
// A weaker, yellow bomb: 20 damage (40 with the explosion gloves), doesn't break walls, can't be made into
// bomb arrows, worth little to The Deranged, and stacks apart from regular bombs. It's a regular bomb
// (ITEMTYPE_BOMB) flagged by Item+0x20b, a padding byte between Item::droppable and Item::itemType that
// nothing in the game reads or writes. The game's item-type numbers come in fixed ranges with tables
// behind them, so a flag is far safer than a new type. Everything that has to carry the flag:
//   constructors  Item(level,x,y,type,count) clears it, Item(const Item&) copies it (stack splits)
//   look          setNameAndDescription renames it; its sprites draw from a yellow recolour of their
//                 sheet (see yellow_texture_for), on the ground, in the inventory and when thrown (a
//                 thrown bomb is a Projectile whose storedItem, +0x284, is the item).
//   explosion     Projectile::kill's bomb case: damage 15 and no terrain break (the bomb arrow's settings)
//   save          Item::save is JSON with fixed keys, so the flag rides on "count" as bit 30
//   network       Item::getEntityState packs flags at Item+0x70; bit 21 is unused, the flag goes there
// Everyone in a game needs the mod (as for the whole Woodsman class).
static const size_t OFF_ITEM_SMALL = 0x20b;
static const size_t OFF_PLAYER_CURRWEAPON_SB = 0x76b8;   // Player::currWeapon (raw ptr)
static const int    SMALL_BOMB_DAMAGE = 20;
static const int    SMALL_SAVE_BIT  = 0x40000000;   // on Item::count while saving
static const uint32_t SMALL_NET_BIT = 0x00200000;   // in the item's net state flags (Item+0x70)
static bool is_small_bomb(const void* item) {
    const uint8_t* it = static_cast<const uint8_t*>(item);
    return it && *reinterpret_cast<const int*>(it + 0x20c) == ITEMTYPE_BOMB && it[OFF_ITEM_SMALL] == 1;
}
// A thrown bomb in the other games is a network Projectile whose storedItem doesn't come across (the item
// isn't an entity there), so a small one is marked in its net state too: bit 8 of EntityState::flags3,
// which Projectile::getEntityState leaves unused (bits 0-7 are flags, 18+ damage type and damage).
// setEntityState puts it in Projectile+0x2a2 (padding; the ctor hook clears it).
//   Bit 9 marks a bomb thrown by a Bomber 3+ player (it flies through players). Other games don't learn a
// remote player's tree level-ups, so the victim's game read the thrower's level as below 3 and a direct
// hit by the host's bomb still hit and pushed the client. It lands in bit 1 of the same +0x2a2 byte.
static const size_t   OFF_PROJ_SMALL_NET = 0x2a2;
static const uint32_t SMALL_PROJ_NET_BIT = 0x100;
static const uint32_t SPARES_PROJ_NET_BIT = 0x200;
static const uint8_t  PROJ_NET_SMALL = 0x1, PROJ_NET_SPARES = 0x2;
static bool is_small_bomb_proj(const uint8_t* p) {
    return p && p[0x1f8] == 14 && (is_small_bomb(*reinterpret_cast<void* const*>(p + 0x284)) || (p[OFF_PROJ_SMALL_NET] & PROJ_NET_SMALL));
}
typedef void* (__fastcall *sbStrAssign_t)(void* self, void* edx, const char* p, size_t n);
typedef void  (__fastcall *thisOnly_t)(void* self, void* edx);
// Name, description, yellow tint and a low value for a small bomb (no-op on anything else).
static void small_bomb_dress(uint8_t* item) {
    if (!is_small_bomb(item)) return;
    sbStrAssign_t assign = reinterpret_cast<sbStrAssign_t>(g_base + 0x0000b2b0);   // std::string::assign
    static const char kName[] = "Small Bomb", kDesc[] = "Packs a little punch.";
    assign(item + 0x480, nullptr, kName, sizeof(kName) - 1);
    assign(item + 0x498, nullptr, kDesc, sizeof(kDesc) - 1);
    // The hover text box was already built from the bomb's name (setNameAndDescription builds it last),
    // so rebuild it: Item::updateTextBox (thiscall, no args) reads the name and description again and
    // writes the stat line (see det_textBoxBomb).
    reinterpret_cast<thisOnly_t>(g_base + 0x0022db00)(item, nullptr);
}
// Yellow recolour. A tint can't turn the blue-grey bomb yellow (it only multiplies), so the small bomb's
// sprites draw from a recoloured copy of their own sheet: the first time one draws, its sf::Texture is
// read back (copyToImage), blue pixels become yellow (red, white, grey and dark pixels stay as they
// are, so the red warning blink still reads), and the copy is uploaded as a new texture, cached per
// sheet. Each item and projectile owns its Sprite objects, so swapping their texture (Sprite+0xfc)
// changes only that small bomb.
typedef void* (__fastcall *texCopyToImage_t)(const void* tex, void* edx, void* outImage);
typedef void  (__fastcall *imageDtor_t)(void* img, void* edx);
typedef void  (__fastcall *sbTexCtor_t)(void* self, void* edx);
typedef bool  (__fastcall *sbTexCreate_t)(void* self, void* edx, unsigned w, unsigned h);
typedef void  (__fastcall *sbTexUpdate_t)(void* self, void* edx, const uint8_t* pixels);
static const int YELLOW_TEX_MAX = 8;
static const void* g_yellowSrc[YELLOW_TEX_MAX] = {};
static __declspec(align(8)) uint8_t g_yellowTex[YELLOW_TEX_MAX][0x40];   // sf::Texture is 0x28 bytes
static int g_yellowCount = 0;
static void recolor_blue_to_yellow(uint8_t* px, size_t n) {
    for (size_t i = 0; i < n; ++i, px += 4) {
        int r = px[0], g = px[1], b = px[2];
        if (!px[3] || b <= r + 6 || b < g) continue;               // only the blue-grey body
        int l = (r + g + 2 * b) / 4;                                // keep the shading
        int nr = l * 3 / 2 + 40, ng = l * 4 / 3 + 26, nb = l / 3;
        px[0] = (uint8_t)(nr > 255 ? 255 : nr);
        px[1] = (uint8_t)(ng > 255 ? 255 : ng);
        px[2] = (uint8_t)nb;
    }
}
static void* yellow_texture_for(const void* src) {
    for (int i = 0; i < g_yellowCount; ++i) {
        if (g_yellowSrc[i] == src) return g_yellowTex[i];
        if (g_yellowTex[i] == src) return nullptr;                // already ours
    }
    if (g_yellowCount >= YELLOW_TEX_MAX) return nullptr;
    __declspec(align(8)) uint8_t img[0x20] = {};                    // sf::Image: Vector2u size, vector<Uint8>
    reinterpret_cast<texCopyToImage_t>(g_base + 0x004169e0)(src, nullptr, img);
    const unsigned w = *reinterpret_cast<unsigned*>(img), h = *reinterpret_cast<unsigned*>(img + 4);
    uint8_t* pb = *reinterpret_cast<uint8_t**>(img + 8);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(img + 12);
    void* out = nullptr;
    if (w && h && pb && (size_t)(pe - pb) >= (size_t)w * h * 4) {
        recolor_blue_to_yellow(pb, (size_t)w * h);
        void* t = g_yellowTex[g_yellowCount];
        reinterpret_cast<sbTexCtor_t>(g_base + 0x00416730)(t, nullptr);
        if (reinterpret_cast<sbTexCreate_t>(g_base + 0x00416cd0)(t, nullptr, w, h)) {
            reinterpret_cast<sbTexUpdate_t>(g_base + 0x004179a0)(t, nullptr, pb);
            g_yellowSrc[g_yellowCount++] = src;
            out = t;
        }
    }
    reinterpret_cast<imageDtor_t>(g_base + 0x00417ec0)(img, nullptr);
    logmsg("[smallbomb] yellow copy of texture %p (%ux%u) %s", src, w, h, out ? "ready" : "FAILED");
    return out;
}
static void sprite_to_yellow(uint8_t* spr) {
    if (!spr) return;
    void*& tex = *reinterpret_cast<void**>(spr + 0xfc);         // Sprite::pTexture (null until lazy-loaded)
    if (!tex) return;
    if (void* y = yellow_texture_for(tex)) tex = y;
}
static void __cdecl small_bomb_item_sprites(uint8_t* item) {
    if (!is_small_bomb(item)) return;
    sprite_to_yellow(*reinterpret_cast<uint8_t**>(item + 0x290));   // Item::sprite
    sprite_to_yellow(*reinterpret_cast<uint8_t**>(item + 0x294));   // Item::droppedSprite
}
typedef void* (__fastcall *itemCtor_t)(void* self, void* edx, void* level, float x, float y, int type, int count);
typedef void* (__fastcall *itemCopyCtor_t)(void* self, void* edx, const void* src);
typedef bool  (__fastcall *setNameDesc_t)(void* self, void* edx, int b);
typedef void  (__fastcall *thisPtr_t)(void* self, void* edx, void* p);
typedef void* (__fastcall *getState_t)(void* self, void* edx);
static itemCtor_t     g_itemCtorTramp = nullptr;
static itemCopyCtor_t g_itemCopyTramp = nullptr;
static setNameDesc_t  g_setNameDescTramp = nullptr;
static thisOnly_t     g_setCostTramp = nullptr;
static thisPtr_t      g_itemSaveTramp = nullptr, g_itemLoadTramp = nullptr, g_itemSetStateTramp = nullptr;
static thisPtr_t      g_projDrawTramp = nullptr;
static getState_t     g_itemGetStateTramp = nullptr;
// The two constructors only touch the flag and fall straight into the original (no wrapper frame, so the
// original's own exception frame and argument cleanup are untouched).
__declspec(naked) static void det_itemCtor() {      // ecx = this: fresh memory, clear the flag first
    __asm {
        mov  byte ptr [ecx+0x20b], 0
        jmp  dword ptr [g_itemCtorTramp]
    }
}
__declspec(naked) static void det_itemCopy() {      // ecx = this, [esp+4] = const Item& src
    __asm {
        push eax
        mov  eax, dword ptr [esp+8]
        test eax, eax
        jz   nosrc
        mov  al, byte ptr [eax+0x20b]
        jmp  set
    nosrc:
        xor  eax, eax
    set:
        mov  byte ptr [ecx+0x20b], al
        pop  eax
        jmp  dword ptr [g_itemCopyTramp]
    }
}
static bool __fastcall det_setNameDesc(void* self, void* edx, int b) {
    bool r = g_setNameDescTramp(self, edx, b);
    small_bomb_dress(static_cast<uint8_t*>(self));
    return r;
}
static void __fastcall det_setCost(void* self, void* edx) {
    g_setCostTramp(self, edx);
    if (is_small_bomb(self)) *reinterpret_cast<float*>(static_cast<uint8_t*>(self) + 0x24c) *= 0.2f;   // Item::cost
}
static void __fastcall det_itemSave(void* self, void* edx, void* loc) {
    int& count = *reinterpret_cast<int*>(static_cast<uint8_t*>(self) + 0x268);
    const bool isSmall = is_small_bomb(self);
    if (isSmall) count |= SMALL_SAVE_BIT;
    g_itemSaveTramp(self, edx, loc);
    if (isSmall) count &= ~SMALL_SAVE_BIT;
}
static void __fastcall det_itemLoad(void* self, void* edx, void* loc) {
    g_itemLoadTramp(self, edx, loc);
    uint8_t* it = static_cast<uint8_t*>(self);
    int& count = *reinterpret_cast<int*>(it + 0x268);
    if (count & SMALL_SAVE_BIT) {
        count &= ~SMALL_SAVE_BIT;
        it[OFF_ITEM_SMALL] = 1;
        det_setCost(self, nullptr);
        small_bomb_dress(it);
    }
}
static void* __fastcall det_itemGetState(void* self, void* edx) {
    void* st = g_itemGetStateTramp(self, edx);
    if (is_small_bomb(self)) *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(self) + 0x70) |= SMALL_NET_BIT;
    return st;
}
static void __fastcall det_itemSetState(void* self, void* edx, void* st) {
    uint8_t* it = static_cast<uint8_t*>(self);
    const uint8_t was = it[OFF_ITEM_SMALL];
    if (st) it[OFF_ITEM_SMALL] = (*reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(st) + 0x1c) & SMALL_NET_BIT) ? 1 : 0;
    g_itemSetStateTramp(self, edx, st);
    if (it[OFF_ITEM_SMALL] != was && is_small_bomb(it)) { det_setCost(it, nullptr); small_bomb_dress(it); }
}
static bool clone_small_bomb_weapon(const uint8_t* w);   // (Party, below)
static bool shadow_small_proj(const uint8_t* proj);
struct ShadowBomb;
static ShadowBomb* shadow_bomb_entry(const uint8_t* proj);
static void shadow_bomb_explosion(const uint8_t* proj, uint8_t* spell);   // (Party, below)
// Projectile::draw: a thrown small bomb (PROJECTILE_BOMB = 14) draws yellow too (its item, or in the other
// games the net flag, see is_small_bomb_proj).
static getState_t g_projGetStateTramp = nullptr;
static thisPtr_t  g_projSetStateTramp = nullptr;
static bool bomb_proj_spares(const uint8_t* proj);   // (Bomber, below)
static void* __fastcall det_projGetState(void* self, void* edx) {
    void* st = g_projGetStateTramp(self, edx);
    uint8_t* p = static_cast<uint8_t*>(self);
    if (is_small_bomb_proj(p) || shadow_small_proj(p))
        *reinterpret_cast<uint32_t*>(p + 0x74) |= SMALL_PROJ_NET_BIT;     // state (+0x54) flags3 (+0x20)
    if (bomb_proj_spares(p))
        *reinterpret_cast<uint32_t*>(p + 0x74) |= SPARES_PROJ_NET_BIT;
    return st;
}
static void __fastcall det_projSetState(void* self, void* edx, void* st) {
    g_projSetStateTramp(self, edx, st);
    uint8_t* p = static_cast<uint8_t*>(self);
    if (!st || p[0x1f8] != 14) return;
    const uint32_t f3 = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(st) + 0x20);
    const uint8_t was = p[OFF_PROJ_SMALL_NET];
    const uint8_t now = (uint8_t)(((f3 & SMALL_PROJ_NET_BIT) ? PROJ_NET_SMALL : 0) | ((f3 & SPARES_PROJ_NET_BIT) ? PROJ_NET_SPARES : 0));
    if ((now & PROJ_NET_SMALL) && !(was & PROJ_NET_SMALL)) logmsg("[smallbomb] net bomb %p is small (item %p)", p, *reinterpret_cast<void**>(p + 0x284));
    if ((now & PROJ_NET_SPARES) && !(was & PROJ_NET_SPARES)) logmsg("[bomber] net bomb %p flies through players", p);
    p[OFF_PROJ_SMALL_NET] = now;
}
static void __fastcall det_projDraw(void* self, void* edx, void* rt) {
    uint8_t* p = static_cast<uint8_t*>(self);
    if (p[0x1f8] == 14 && (is_small_bomb_proj(p) || shadow_small_proj(p)))
        sprite_to_yellow(*reinterpret_cast<uint8_t**>(p + 0x2c8));
    // The shadow's projectiles are real ones (Projectile::shadow would make them die on first touch and skip
    // their effects), so the shadow look (drawn grey, see-through) is put on only while drawing.
    const bool shade = !p[0x22c] && (shadow_ent_is(p) || shadow_bomb_entry(p));
    if (shade) p[0x22c] = 1;
    g_projDrawTramp(self, edx, rt);
    if (shade) p[0x22c] = 0;
}
// ---- Cosmetic: unique spell book art ([cosmetic] unique_spell_books) ----
// The game has 5 book designs for 19 spells: Item::updateSpellBookBasedOnSkill gives the big sprite frame
// 2*Skill+0x70c of items/spell_books.png, and setNameAndDescription gives the dropped sprite that frame + 1.
// With this on, a book's two sprites draw from a sheet the mod builds once from the game's own
// spell_books.png: each g_spells[] row gets its own pair of frames (2*i big, 2*i+1 small), recolored from a
// stock design by spell_books_art.h. The item's own fields (+0x2a0, the skill) are never touched, so saves
// and other players see nothing of it. Each player's own choice.
// It runs from the item draw hooks because a Sprite's texture only loads on its first draw. A book already
// showing the right frame of the mod sheet returns after two compares, other items after one.
#include "spell_books_art.h"
static const size_t OFF_SPR_TEX = 0xfc, OFF_SPR_FW = 0x110, OFF_SPR_FH = 0x114, OFF_SPR_CUR = 0x118;
static const size_t OFF_SPR_COUNT = 0x11c, OFF_SPR_COLS = 0x13c, OFF_SPR_PAD = 0x140;   // Sprite::setFrame clamps to COUNT
static __declspec(align(8)) uint8_t g_bookTexMem[0x40];   // sf::Texture is 0x28 bytes
static void*    g_bookTex = nullptr;     // the mod's sheet
static void*    g_bookStock = nullptr;   // items/spell_books.png
static unsigned g_bookStockH = 0, g_bookTexH = 0, g_bookCols = 0;
static bool     g_bookTried = false;
static int8_t   g_bookIdx[32];           // skill id -> SPELL_BOOK_ART row, -1 = keep the stock book
static bool book_sheet_build() {
    if (g_bookTried) return g_bookTex != nullptr;
    g_bookTried = true;
    for (int s = 0; s < 32; ++s) g_bookIdx[s] = -1;
    for (int i = 0; i < SPELL_BOOK_ART_N; ++i) g_bookIdx[SPELL_BOOK_ART[i].skill & 31] = (int8_t)i;
    const ChalIconSrc src = { "items/spell_books.png", nullptr, 20, 20, 0, nullptr };
    g_bookStock = chal_texture(src);
    if (!g_bookStock) { logmsg("[books] items/spell_books.png not found; stock books stay"); return false; }
    __declspec(align(8)) uint8_t img[0x20] = {};                    // sf::Image: Vector2u size, vector<Uint8>
    reinterpret_cast<texCopyToImage_t>(g_base + 0x004169e0)(g_bookStock, nullptr, img);
    const unsigned w = *reinterpret_cast<unsigned*>(img), h = *reinterpret_cast<unsigned*>(img + 4);
    const uint8_t* pb = *reinterpret_cast<uint8_t**>(img + 8);
    const uint8_t* pe = *reinterpret_cast<uint8_t**>(img + 12);
    const unsigned cols = w / 20;
    if (!pb || w % 20 || h % 20 || cols == 0 || cols * (h / 20) < 10 || (size_t)(pe - pb) < (size_t)w * h * 4) {
        logmsg("[books] spell_books.png is %ux%u, not the expected layout; stock books stay", w, h);
        reinterpret_cast<imageDtor_t>(g_base + 0x00417ec0)(img, nullptr);
        return false;
    }
    const unsigned frames = 2 * SPELL_BOOK_ART_N, H = (frames + cols - 1) / cols * 20;
    uint8_t* out = new uint8_t[(size_t)w * H * 4]();
    for (int i = 0; i < SPELL_BOOK_ART_N; ++i) {
        const SpellBookArt& a = SPELL_BOOK_ART[i];
        for (unsigned k = 0; k < 2; ++k) {
            const unsigned sf = 2 * a.design + k, df = 2 * i + k;
            const unsigned sx = sf % cols * 20, sy = sf / cols * 20, dx = df % cols * 20, dy = df / cols * 20;
            for (unsigned y = 0; y < 20; ++y) for (unsigned x = 0; x < 20; ++x) {
                const uint8_t* s = pb + ((size_t)(sy + y) * w + sx + x) * 4;
                uint8_t* d = out + ((size_t)(dy + y) * w + dx + x) * 4;
                memcpy(d, s, 4);
                if (!s[3]) continue;
                const uint32_t rgb = (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
                for (int m = 0; m < a.n; ++m) if (a.map[m][0] == rgb) {
                    d[0] = (uint8_t)(a.map[m][1] >> 16); d[1] = (uint8_t)(a.map[m][1] >> 8); d[2] = (uint8_t)a.map[m][1];
                    break;
                }
            }
        }
    }
    reinterpret_cast<imageDtor_t>(g_base + 0x00417ec0)(img, nullptr);
    void* t = g_bookTexMem;
    reinterpret_cast<sbTexCtor_t>(g_base + 0x00416730)(t, nullptr);
    if (reinterpret_cast<sbTexCreate_t>(g_base + 0x00416cd0)(t, nullptr, w, H)) {
        reinterpret_cast<sbTexUpdate_t>(g_base + 0x004179a0)(t, nullptr, out);
        g_bookTex = t; g_bookStockH = h; g_bookTexH = H; g_bookCols = cols;
    }
    delete[] out;
    logmsg("[books] unique spell book sheet (%ux%u, %d books) %s", w, H, SPELL_BOOK_ART_N, g_bookTex ? "ready" : "FAILED");
    return g_bookTex != nullptr;
}
// Show `frame` of the mod sheet (on) or `stockFrame` of the stock sheet (off) on one book sprite. A sprite
// still waiting for its first texture load is left for the next draw.
static void book_sprite(uint8_t* spr, bool on, int frame, int stockFrame) {
    if (!spr) return;
    void*& tex = *reinterpret_cast<void**>(spr + OFF_SPR_TEX);
    int& cur = *reinterpret_cast<int*>(spr + OFF_SPR_CUR);
    if (on ? (tex == g_bookTex && cur == frame) : tex != g_bookTex) return;
    if (on && tex != g_bookStock) return;                       // not loaded yet (or not the book sheet)
    if (*reinterpret_cast<int*>(spr + OFF_SPR_FW) != 20 || *reinterpret_cast<int*>(spr + OFF_SPR_FH) != 20 ||
        *reinterpret_cast<unsigned*>(spr + OFF_SPR_COLS) != g_bookCols || spr[OFF_SPR_PAD]) return;
    *reinterpret_cast<int*>(spr + OFF_SPR_COUNT) = (int)((on ? g_bookTexH : g_bookStockH) / 20 * g_bookCols);
    tex = on ? g_bookTex : g_bookStock;
    cur = -1;                                                   // setFrame skips an unchanged frame
    reinterpret_cast<void (__fastcall*)(void*, void*, int)>(g_base + 0x003b9c20)(spr, nullptr, on ? frame : stockFrame);
}
static void spell_book_item_sprites(uint8_t* item) {
    if (*reinterpret_cast<const uint32_t*>(item + 0x20c) != ITEM_TYPE_SPELLBOOK) return;
    int idx = -1;
    if (g_uniqueBooks && book_sheet_build()) idx = g_bookIdx[sanitize_skill(*reinterpret_cast<const int*>(item + 0x280)) & 31];
    if (idx < 0 && !g_bookTex) return;                          // nothing of ours can be on it
    const int stock = *reinterpret_cast<const int*>(item + 0x2a0);
    book_sprite(*reinterpret_cast<uint8_t**>(item + 0x290), idx >= 0, 2 * idx, stock);        // Item::sprite
    book_sprite(*reinterpret_cast<uint8_t**>(item + 0x294), idx >= 0, 2 * idx + 1, stock + 1); // Item::droppedSprite
}
static void __cdecl item_draw_prep(uint8_t* item) {
    small_bomb_item_sprites(item);
    spell_book_item_sprites(item);
}
// Item::draw (ground) and Item::drawAtPosition (inventory): swap a small bomb's sprites to the yellow
// sheet and a spell book's to its own art first. Naked so the originals' own stack alignment code runs untouched.
static void* g_itemDrawTramp = nullptr;
static void* g_itemDrawAtTramp = nullptr;
__declspec(naked) static void det_itemDraw() {
    __asm {
        pushad
        push ecx
        call item_draw_prep
        add  esp, 4
        popad
        jmp  dword ptr [g_itemDrawTramp]
    }
}
__declspec(naked) static void det_itemDrawAt() {
    __asm {
        pushad
        push ecx
        call item_draw_prep
        add  esp, 4
        popad
        jmp  dword ptr [g_itemDrawAtTramp]
    }
}
// Weapon::draw: the bomb in a player's hand while winding up a throw is drawn by the throw Weapon, from
// a projectile that has no item yet (so det_projDraw can't tell it's small). When that weapon is the player's current one and the item it
// came from (Player::currWeaponItem, +0x76c0) is a small bomb, draw it yellow; otherwise put back the
// stock texture, in case the same weapon is later used for a regular bomb.
static bool is_player_entity(const void* ent);   // (Bomber tree, below)
static bool is_player_any(const void* ent);      // (Bomber tree, below)
static void sprite_from_yellow(uint8_t* spr) {
    if (!spr) return;
    void*& tex = *reinterpret_cast<void**>(spr + 0xfc);
    for (int i = 0; tex && i < g_yellowCount; ++i)
        if (g_yellowTex[i] == tex) { tex = const_cast<void*>(g_yellowSrc[i]); return; }
}
static void __cdecl small_bomb_weapon_sprite(uint8_t* w) {
    uint8_t* p = *reinterpret_cast<uint8_t**>(w + 0x248);              // Weapon::parent
    // A player first (a pointer compare): a weapon can outlive its wielder (a lobby character re-made by
    // the class picker), and reading through a freed parent crashed the draw.
    if (!is_player_any(p)) return;
    const bool shadow = w[0x29c] != 0;     // a Party shadow's copy: small if the bomb you wound up was
    if (!shadow && *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON_SB) != w) return;
    // The bomb in hand is the weapon's waiting projectile (Weapon::currProjectile, +0x258; a bomb, type 14,
    // with no item attached until it's thrown), drawn by the weapon. Its sprite is Projectile+0x2c8.
    uint8_t* proj = *reinterpret_cast<uint8_t**>(w + 0x258);
    if (!proj || proj[0x1f8] != 14) return;
    uint8_t* spr = *reinterpret_cast<uint8_t**>(proj + 0x2c8);
    if (shadow ? clone_small_bomb_weapon(w) : is_small_bomb(*reinterpret_cast<void**>(p + 0x76c0))) sprite_to_yellow(spr);
    else sprite_from_yellow(spr);
}
static void* g_weaponDrawTramp = nullptr;
__declspec(naked) static void det_weaponDraw() {
    __asm {
        pushad
        push ecx
        call small_bomb_weapon_sprite
        add  esp, 4
        popad
        jmp  dword ptr [g_weaponDrawTramp]
    }
}
// Projectile::kill, bomb case (0x32eb28): ebx = projectile, ecx = the explosion SpellEntity.
static void bomber_on_explosion(const uint8_t* proj, uint8_t* spell);   // Bomber tree (below)
static int bomber_level_of(const void* ent);                            // Bomber tree (below)
static void small_bomb_set_damage(const uint8_t* proj, uint8_t* spell);
static void __cdecl small_bomb_explosion(const uint8_t* proj, uint8_t* spell) {
    if (spell) bomber_on_explosion(proj, spell);
    small_bomb_set_damage(proj, spell);
    shadow_bomb_explosion(proj, spell);                  // last: halves what the above set, drops its entry
}
static void small_bomb_set_damage(const uint8_t* proj, uint8_t* spell) {
    if (!spell || !(is_small_bomb_proj(proj) || shadow_small_proj(proj))) return;
    // SpellEntity damage is min + rand % (max - min + 1). A regular bomb sets only min (99) and keeps the
    // ctor's max (2), which rolls 99-194. Small: exactly 20, or 40 with the explosion gloves
    // (Projectile::extraExplosive, +0x2a1), which double min right after this.
    // Bomber level 4 (Contact Fuse) doubles it too: 40, or 80 with the gloves.
    int dmg = SMALL_BOMB_DAMAGE;
    if (bomber_level_of(*reinterpret_cast<void* const*>(proj + 0x2a4)) >= 4) dmg *= 2;
    *reinterpret_cast<int*>(spell + 0x1fc) = dmg;                                     // minDamage
    *reinterpret_cast<int*>(spell + 0x200) = dmg * (proj[0x2a1] ? 2 : 1);             // maxDamage
    spell[0x469] = 0;                                          // destructiveExplosion off (as bomb arrows)
    logmsg("[smallbomb] explosion: damage %d%s, no terrain", dmg, proj[0x2a1] ? " (x2 max, explosion gloves)" : "");
}
static uintptr_t g_killBombResume = 0;
__declspec(naked) static void det_killBomb() {
    __asm {
        pushad
        push ecx
        push ebx
        call small_bomb_explosion
        add  esp, 8
        popad
        movss xmm1, dword ptr [ebp-0x18]          // replayed
        jmp  dword ptr [g_killBombResume]
    }
}
// Inventory::doStackItem: `mov eax,[ecx+0x20c]; cmp eax,[edi+0x20c]` (then je = same stack). Same type
// AND same small flag, so small and regular bombs stack apart. Leaves ZF as the answer.
__declspec(naked) static void stub_stackSameType() {
    __asm {
        mov  eax, dword ptr [ecx+0x20c]
        cmp  eax, dword ptr [edi+0x20c]
        jne  done
        push edx
        mov  dl, byte ptr [ecx+0x20b]
        cmp  dl, byte ptr [edi+0x20b]
        pop  edx
    done:
        ret
    }
}
// Inventory::doStackItem starts with haveItemOfType(type) and, when that's true, runs Item::pickUp on the new
// item before looking for the stack to add it to. With small and regular bombs stacking apart, a regular bomb
// picked up while you only hold small ones passed that check, found no stack, and the pickup then failed
// after the item had already been taken: it vanished. This stands in for that call (0x6096a1): true only
// when the bag holds a stack the new item really joins (same type and same small flag). edi = the new item.
static int __cdecl have_matching_stack(const uint8_t* inv, const uint8_t* item) {
    uint8_t* const* cols = *reinterpret_cast<uint8_t* const* const*>(inv + 0x300);   // [7] columns of 5 shared_ptr<Item>
    if (!cols || !item) return 0;
    const int type = *reinterpret_cast<const int*>(item + 0x20c);
    for (int c = 0; c < 7; c++)
        for (int r = 0; r < 5; r++) {
            const uint8_t* it = *reinterpret_cast<uint8_t* const*>(cols[c] + r * 8);
            if (it && it != item && *reinterpret_cast<const int*>(it + 0x20c) == type && it[OFF_ITEM_SMALL] == item[OFF_ITEM_SMALL])
                return 1;
        }
    return 0;
}
__declspec(naked) static void stub_haveStackable() {    // thiscall ecx = inventory, [esp+4] = type, ret 4
    __asm {
        push edx
        push edi
        push ecx
        call have_matching_stack
        add  esp, 8
        pop  edx
        ret  4
    }
}
// Dropping one item off a stack (Inventory::dropItemAt, 0x60e058) lowers the stack's count and makes a fresh
// item of the same type for the floor (make_shared<Item>(x, y, type), 0x42dad0), so one small bomb dropped
// off a small stack became a regular bomb. The call is wrapped: after it, the new item takes the old one's
// small flag (and its cost and look). ebx = the stack being dropped from, ecx = &result.
static uintptr_t g_dropMakeRet = 0;
static uint8_t* g_dropMakeOld = nullptr;
static void** g_dropMakeRes = nullptr;
static void __cdecl drop_one_keep_small(void** res, const uint8_t* old) {
    uint8_t* item = res ? static_cast<uint8_t*>(res[0]) : nullptr;
    if (!item || !old || old[OFF_ITEM_SMALL] != 1) return;
    item[OFF_ITEM_SMALL] = 1;
    det_setCost(item, nullptr);
    small_bomb_dress(item);
    logmsg("[smallbomb] dropped one small bomb off a stack: %p stays small", item);
}
__declspec(naked) static void stub_dropMakeItem() {
    __asm {
        pop  dword ptr [g_dropMakeRet]
        mov  dword ptr [g_dropMakeOld], ebx
        mov  dword ptr [g_dropMakeRes], ecx
        mov  eax, g_base
        add  eax, 0x0002dad0
        call eax                                 // make_shared<Item>(x, y, type), cdecl: args stay for the caller
        pushad
        push dword ptr [g_dropMakeOld]
        push dword ptr [g_dropMakeRes]
        call drop_one_keep_small
        add  esp, 8
        popad
        jmp  dword ptr [g_dropMakeRet]
    }
}
// Item::use: `cmp eax,0x64; jne next` is "using a bomb on something" (bomb + arrows = bomb arrows).
// A small bomb can't be used on anything: it leaves through the exit a bomb used on something other than
// arrows takes (0x62448b: result "not used", the bomb stays). It used to take the not-a-bomb branch, whose
// fall-through is the generic "used up" ending, so a small bomb put on arrows vanished and made nothing.
// eax = this item's type, esi = this.
static uintptr_t g_useBombCase = 0, g_useNotBomb = 0, g_useNothing = 0;
__declspec(naked) static void det_useBomb() {
    __asm {
        cmp  eax, 0x64
        jne  notbomb
        cmp  byte ptr [esi+0x20b], 1
        je   nothing
        jmp  dword ptr [g_useBombCase]
    notbomb:
        jmp  dword ptr [g_useNotBomb]
    nothing:
        jmp  dword ptr [g_useNothing]
    }
}
// Item::updateTextBox: the bomb case (type 0x64) puts the stat line "99 Damage On Explosion" in a
// message at [ebp-0x70] (`mov [ebp-0x70],0; mov [ebp-0x6c],<text>`). A small bomb gets its own line.
// The first 7 bytes (the [ebp-0x70] store) are replaced, so the relocated text address isn't touched.
// edi = this item.
static const char kSmallBombStat[] = "20 Damage On Explosion";
static uintptr_t g_textBoxBombResume = 0;   // the vanilla `mov [ebp-0x6c], <99 text>`
static uintptr_t g_textBoxBombSkip   = 0;   // just past it
__declspec(naked) static void det_textBoxBomb() {
    __asm {
        mov  dword ptr [ebp-0x70], 0             // the replaced store
        cmp  byte ptr [edi+0x20b], 1             // a small bomb (the type is already 0x64 here)
        jne  vanilla
        mov  dword ptr [ebp-0x6c], offset kSmallBombStat
        jmp  dword ptr [g_textBoxBombSkip]
    vanilla:
        jmp  dword ptr [g_textBoxBombResume]
    }
}
// ---- Forgiving shrine breaking (Shackled, Scholar) ----------------------------------------------------------
// Shrine::destroyEffect takes 200 from the god's piety (`add eax,-200` at 0x387b84, eax = the piety,
// edx = Shrine::godType). The Shackled's piety only grows 1 per uncurse scroll and the Scholar's 1 per
// scroll and 3 per spell book, so that debt never clears in a run. With the option on they lose 8 and 6
// instead. Runs where the shrine breaks (the host), so players without the mod are covered.
static const int GOD_CURSE_TYPE = 4, GOD_SPELL_TYPE = 5;
__declspec(naked) static void det_shrineBreakCost() {
    __asm {
        cmp  byte ptr [g_gentleShrineBreak], 0
        je   full
        cmp  edx, GOD_CURSE_TYPE
        jne  notcurse
        sub  eax, 8
        ret
    notcurse:
        cmp  edx, GOD_SPELL_TYPE
        jne  full
        sub  eax, 6
        ret
    full:
        sub  eax, 200
        ret
    }
}
// ---- Keep Enchant buffs at the campfire ---------------------------------------------------------------------
// Player::setLevel, entering an intermission (Level::intermission), ends every status effect except Healing,
// Poison and Dead: the loop at 0x6c7440 runs StatusEffect::startOrEndEffect(0) on the rest. With the option on,
// the Enchant self-buffs (STATUS_ENCHANTED_FIRE 25, ICE 26, ELEC 27) skip that too, the same as the kept three.
// The hook replaces `cmp byte [ecx+0x210],0` (lastUntilExitLevel, 7 bytes), ecx = the StatusEffect. eax is free
// there (every path after it reloads eax). Host setting, synced like the rest.
static const int STATUS_ENCHANTED_FIRE = 25, STATUS_ENCHANTED_ELEC = 27;
static uintptr_t g_campfireStatusResume = 0;   // = g_base + 0x002c744a (the jne after the stolen cmp)
static uintptr_t g_campfireStatusKeep   = 0;   // = g_base + 0x002c7464 (next effect, this one kept)
__declspec(naked) static void det_campfireStatus() {
    __asm {
        cmp  byte ptr [g_keepEnchants], 0
        je   vanilla
        mov  eax, [ecx+4]                        // StatusEffect::type
        cmp  eax, STATUS_ENCHANTED_FIRE
        jb   vanilla
        cmp  eax, STATUS_ENCHANTED_ELEC
        ja   vanilla
        jmp  dword ptr [g_campfireStatusKeep]
    vanilla:
        cmp  byte ptr [ecx+0x210], 0             // the stolen instruction (lastUntilExitLevel)
        jmp  dword ptr [g_campfireStatusResume]
    }
}
static void install_keep_enchants() {
    const uint8_t pro[7] = {0x80, 0xB9, 0x10, 0x02, 0x00, 0x00, 0x00};   // cmp byte [ecx+0x210],0
    g_campfireStatusResume = g_base + 0x002c744a;
    g_campfireStatusKeep   = g_base + 0x002c7464;
    void* t = install_detour(0x002c7443, (void*)&det_campfireStatus, 7, pro, 7);
    logmsg("[mage] keep enchants at campfire hook %s (on=%d)", t ? "installed" : "FAILED", (int)g_keepEnchants);
}
// ---- Charm self-enchant gives Intelligence --------------------------------------------------------------------
// Player::enchant (0x2fec00) switches on the spell id (byte [skill+2]). Magic Missile (8) adds STATUS_STRENGTH
// at 2.0 for 1200 frames (Unit::addStatusEffect, magnitude in xmm3). Charm (14) has no case and falls to the
// fallback at 0x2ff36a (a log line, then a 60-frame STATUS_FROZEN at 0.05). This sends Charm to the same buff
// with STATUS_MAGIC_POWER instead, which StatusEffect::startOrEndEffect adds to statBonuses[5], Intelligence.
// At the hook ebx = the player, esi = the skill. The tail at 0x2ff3e6 builds the null instigator and calls
// addStatusEffect, expecting `sub esp,8; mov eax,esp; push duration; push type` already done.
static float g_charmEnchantInt = 2.0f;   // the same 2.0 as Magic Missile's Strength (a variable, for the asm load)
static void*     g_enchantDefaultTramp = nullptr;   // the stolen `cmp dword [log level],3`, then back
static uintptr_t g_enchantAddStatus    = 0;         // = g_base + 0x002ff3e6
__declspec(naked) static void det_enchantDefault() {
    __asm {
        cmp  byte ptr [esi+2], 14                // SKILL_CHARM
        jne  vanilla
        movss xmm3, dword ptr [g_charmEnchantInt]
        sub  esp, 8
        mov  eax, esp
        push 0x4b0                               // CHARM_ENCHANT_FRAMES
        push 1                                   // STATUS_MAGIC_POWER
        jmp  dword ptr [g_enchantAddStatus]
    vanilla:
        jmp  dword ptr [g_enchantDefaultTramp]
    }
}
static void install_charm_enchant() {
    const uint8_t pro[2] = {0x83, 0x3D};   // cmp dword ptr [imm32], imm8 (the address is relocated, so not compared)
    g_enchantAddStatus = g_base + 0x002ff3e6;
    g_enchantDefaultTramp = install_detour(0x002ff36a, (void*)&det_enchantDefault, 7, pro, 2);
    logmsg("[mage] charm enchant INT hook %s", g_enchantDefaultTramp ? "installed" : "FAILED");
}
static void install_gentle_shrine_break() {
    const uint8_t was[5] = {0x05, 0x38, 0xFF, 0xFF, 0xFF};     // add eax, -200
    uint8_t now[5] = {0xE8};
    *reinterpret_cast<int32_t*>(now + 1) =
        static_cast<int32_t>(reinterpret_cast<uint8_t*>(&det_shrineBreakCost) - reinterpret_cast<uint8_t*>(g_base + 0x00387b84 + 5));
    bool ok = patch_replace("shrine break piety cost", 0x00387b84, was, now, sizeof(was));
    logmsg("[shrine] break cost hook %s (gentle=%d)", ok ? "patched" : "FAILED", (int)g_gentleShrineBreak);
}
static void install_small_bomb() {
    const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};       // push ebp; mov ebp,esp; push -1
    const uint8_t costPro[5] = {0x55, 0x8B, 0xEC, 0x51, 0x53};   // push ebp; mov ebp,esp; push ecx; push ebx
    g_itemCtorTramp     = reinterpret_cast<itemCtor_t>(install_detour(0x00216000, (void*)&det_itemCtor, 5, pro, 5));
    g_itemCopyTramp     = reinterpret_cast<itemCopyCtor_t>(install_detour(0x002164f0, (void*)&det_itemCopy, 5, pro, 5));
    g_setNameDescTramp  = reinterpret_cast<setNameDesc_t>(install_detour(0x00217290, (void*)&det_setNameDesc, 5, pro, 5));
    g_setCostTramp      = reinterpret_cast<thisOnly_t>(install_detour(0x00229170, (void*)&det_setCost, 5, costPro, 5));
    g_itemSaveTramp     = reinterpret_cast<thisPtr_t>(install_detour(0x0022cc90, (void*)&det_itemSave, 5, pro, 5));
    g_itemLoadTramp     = reinterpret_cast<thisPtr_t>(install_detour(0x0022d2d0, (void*)&det_itemLoad, 5, pro, 5));
    g_itemGetStateTramp = reinterpret_cast<getState_t>(install_detour(0x00229ca0, (void*)&det_itemGetState, 5, pro, 5));
    g_itemSetStateTramp = reinterpret_cast<thisPtr_t>(install_detour(0x00229f20, (void*)&det_itemSetState, 5, pro, 5));
    g_projDrawTramp     = reinterpret_cast<thisPtr_t>(install_detour(0x00322e60, (void*)&det_projDraw, 5, pro, 5));
    {
        const uint8_t getPro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
        g_projGetStateTramp = reinterpret_cast<getState_t>(install_detour(0x0032a900, (void*)&det_projGetState, 6, getPro, 6));
        g_projSetStateTramp = reinterpret_cast<thisPtr_t>(install_detour(0x0032add0, (void*)&det_projSetState, 5, pro, 5));
        logmsg("[smallbomb] thrown bomb net state %d/%d", !!g_projGetStateTramp, !!g_projSetStateTramp);
    }
    const uint8_t drawPro[6]   = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};   // push ebp; mov ebp,esp; and esp,-16
    const uint8_t drawAtPro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};   // push ebx; mov ebx,esp; sub esp,8
    g_itemDrawTramp   = install_detour(0x0022c310, (void*)&det_itemDraw, 6, drawPro, 6);
    {
        const uint8_t wpro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_weaponDrawTramp = install_detour(0x003f1110, (void*)&det_weaponDraw, 5, wpro, 5);
        logmsg("[smallbomb] weapon draw hook %s", g_weaponDrawTramp ? "installed" : "FAILED");
    }
    g_itemDrawAtTramp = install_detour(0x0022ee10, (void*)&det_itemDrawAt, 6, drawAtPro, 6);
    logmsg("[smallbomb] item draw %d drawAtPosition %d", !!g_itemDrawTramp, !!g_itemDrawAtTramp);
    logmsg("[smallbomb] ctor %d copy %d name %d cost %d save %d load %d getState %d setState %d draw %d",
           !!g_itemCtorTramp, !!g_itemCopyTramp, !!g_setNameDescTramp, !!g_setCostTramp, !!g_itemSaveTramp,
           !!g_itemLoadTramp, !!g_itemGetStateTramp, !!g_itemSetStateTramp, !!g_projDrawTramp);

    auto jmpPatch = [](const char* name, uintptr_t rva, const uint8_t* expect, int len, uint8_t op, void* dest) {
        uint8_t buf[16]; memset(buf, 0x90, sizeof(buf));
        buf[0] = op;
        *reinterpret_cast<int32_t*>(buf + 1) =
            static_cast<int32_t>(reinterpret_cast<uint8_t*>(dest) - reinterpret_cast<uint8_t*>(g_base + rva + 5));
        bool ok = patch_replace(name, rva, expect, buf, len);
        logmsg("[smallbomb] %s %s", name, ok ? "patched" : "FAILED");
    };
    g_killBombResume = g_base + 0x0032eb2d;
    const uint8_t k[] = {0xF3,0x0F,0x10,0x4D,0xE8};                                   // movss xmm1,[ebp-0x18]
    jmpPatch("kill: bomb explosion", 0x0032eb28, k, sizeof(k), 0xE9, (void*)&det_killBomb);
    const uint8_t s[] = {0x8B,0x81,0x0C,0x02,0x00,0x00,0x3B,0x87,0x0C,0x02,0x00,0x00};  // mov eax,[ecx+20c]; cmp eax,[edi+20c]
    jmpPatch("doStackItem: same type", 0x0020973b, s, sizeof(s), 0xE8, (void*)&stub_stackSameType);
    bool hs = redirect_call(0x002096a1, g_base + 0x0020f3f0, (void*)&stub_haveStackable);   // haveItemOfType
    logmsg("[smallbomb] doStackItem: matching-stack check %s", hs ? "installed" : "FAILED");
    bool dm = redirect_call(0x0020e058, g_base + 0x0002dad0, (void*)&stub_dropMakeItem);
    logmsg("[smallbomb] drop one off a stack: keep small %s", dm ? "installed" : "FAILED");
    g_useBombCase = g_base + 0x00225778;
    g_useNotBomb  = g_base + 0x0022591d;
    g_useNothing  = g_base + 0x0022448b;   // "not used" exit
    const uint8_t u[] = {0x83,0xF8,0x64,0x0F,0x85,0xA5,0x01,0x00,0x00};                // cmp eax,0x64; jne +0x1a5
    jmpPatch("use: no small bomb arrows", 0x0022576f, u, sizeof(u), 0xE9, (void*)&det_useBomb);
    g_textBoxBombResume = g_base + 0x0022dec3;
    g_textBoxBombSkip   = g_base + 0x0022deca;
    const uint8_t tb[] = {0xC7,0x45,0x90,0x00,0x00,0x00,0x00};                          // mov [ebp-0x70],0
    jmpPatch("text box: small bomb damage line", 0x0022debc, tb, sizeof(tb), 0xE9, (void*)&det_textBoxBomb);
}
// The Woodsman starts with 5 small bombs, and so does a Random character that rolled the Bomber tree
// (with random_match_weapon on). Equipped as the ranged weapon unless there already is one (a bow).
static void give_small_bombs(void* player) {
    if (!player || !g_makeItemVA || !g_invPickUpVA || !g_addEntityTramp) return;
    const bool equip = !has_ranged_weapon(player);
    void* level = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_LEVEL2);
    if (!level) return;
    float x = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_X2);
    float y = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_Y2);
    int type = ITEMTYPE_BOMB, count = 5;
    void* sp[2] = {nullptr, nullptr};
    make_item_shared(&sp, &level, &x, &y, &type, &count);
    if (!sp[0]) return;
    uint8_t* item = static_cast<uint8_t*>(sp[0]);
    item[OFF_ITEM_SMALL] = 1;
    det_setCost(item, nullptr);
    small_bomb_dress(item);
    g_addEntityTramp(level, &sp);
    if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)sp[1] + 4));
    void* inv = reinterpret_cast<uint8_t*>(player) + OFF_PLAYER_INVENTORY;
    inv_pickup_item(inv, sp[0], sp[1]);
    if (g_invEquipVA && equip) {                   // no ranged weapon otherwise: equip them so they throw
        if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)sp[1] + 4));
        inv_equip_item(inv, sp[0], sp[1]);
    }
    release_shared_block(sp[1]);
    logmsg("[woodsman] gave 5 small bombs to player=%p%s", player, equip ? " (equipped)" : "");
}
// Debug start kit (start_regens / start_all_spellbooks / start_weapons_*). Each item is made at the
// player's feet and added to the level, then picked up into the bag; one that doesn't fit stays on
// the ground there. skill >= 0 makes it a spellbook of that spell (Item::setSkill).
static const char* item_name(const void* item) {     // Item::name, std::string at +0x480 (MSVC SSO)
    const uint8_t* str = static_cast<const uint8_t*>(item) + 0x480;
    return *reinterpret_cast<const uint32_t*>(str + 0x14) >= 16 ? *reinterpret_cast<const char* const*>(str)
                                                              : reinterpret_cast<const char*>(str);
}
// Give an item an attribute the way the Equip shrine gives its Thor's Hammer the Lightning one
// (Shrine::stepEquip 0x784752): operator new(0xd0), ItemAttribute::ItemAttribute(type) (thiscall,
// the value in xmm2, ret 4), then Item::addAttribute(attr) (thiscall, ret 4), which keeps the pointer.
static const int ATTRIBUTE_BLINK     = 65;   // the Chaos shrine's Blink Dagger (Shrine::stepChaos 0x782924)
static const int ATTRIBUTE_LIGHTNING = 66;
static void add_item_attribute(void* item, int type) {
    void* (__cdecl *gameNew)(size_t) = reinterpret_cast<void* (__cdecl*)(size_t)>(g_base + 0x004ccfa2);
    void* attr = gameNew(0xd0);
    if (!attr) return;
    int attrType = type;
    uintptr_t attrCtor = g_base + 0x00235fb0, addAttr = g_base + 0x002234c0;
    __asm {
        xorps xmm2, xmm2
        push  attrType
        mov   ecx, attr
        call  attrCtor
        push  eax
        mov   ecx, item
        call  addAttr
    }
}
// Thor's Hammer made like the Equip shrine's: a god gift (Item::godGift +0x200) with Lightning.
static void thor_hammer_dress(void* item) {
    uint8_t* it = static_cast<uint8_t*>(item);
    it[0x200] = 1;
    auto count = [&]() { return (int)((*reinterpret_cast<uintptr_t*>(it + 0x214) - *reinterpret_cast<uintptr_t*>(it + 0x210)) / 4); };
    const int before = count();
    add_item_attribute(item, ATTRIBUTE_LIGHTNING);
    logmsg("[thor] hammer %p: attributes %d -> %d", item, before, count());
}
static void give_bag_item(void* player, int type, int count, int skill = -1) {
    void* level = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_LEVEL2);
    if (!level) return;
    float x = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_X2);
    float y = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(player) + OFF_ENT_Y2);
    void* sp[2] = {nullptr, nullptr};
    make_item_shared(&sp, &level, &x, &y, &type, &count);
    if (!sp[0]) return;
    if (skill >= 0 && g_realSetSkill) reinterpret_cast<void (__fastcall*)(void*, void*, int)>(g_realSetSkill)(sp[0], nullptr, skill);
    if (type == 90) thor_hammer_dress(sp[0]);
    // The Blink Dagger's blink is its Blink attribute, which only the Chaos shrine adds (the dagger itself has
    // none). The Spear and Arm Cannon get no attribute anywhere in the stock game, so they need nothing.
    if (type == 89) add_item_attribute(sp[0], ATTRIBUTE_BLINK);
    logmsg("[debug] start kit: %d x%d \"%s\"", type, count, item_name(sp[0]));
    g_addEntityTramp(level, &sp);
    if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>((uint8_t*)sp[1] + 4));
    inv_pickup_item(reinterpret_cast<uint8_t*>(player) + OFF_PLAYER_INVENTORY, sp[0], sp[1]);
    release_shared_block(sp[1]);
}
static void give_debug_start_kit(void* player) {
    if (!player || !g_makeItemVA || !g_invPickUpVA || !g_addEntityTramp) return;
    if (g_startRegens) {
        give_bag_item(player, 6, 999);                       // ITEMTYPE_POTION_HEAL, "Potion of Regeneration"
        logmsg("[debug] start kit: 999 regens for player=%p", player);
    }
    if (g_startAllBooks) {
        int n = 0;
        for (int s = 0; s < 16; s++, n++) give_bag_item(player, ITEM_TYPE_SPELLBOOK, 1, s);
        if (g_wideningApplied)                               // Portal / Telekinesis / Psychic Push, if on
            for (int i = 0; i < N_SPELLS; i++)
                if (g_enabled[i] && g_spells[i].id >= 16) { give_bag_item(player, ITEM_TYPE_SPELLBOOK, 1, g_spells[i].id); n++; }
        logmsg("[debug] start kit: %d spellbooks for player=%p", n, player);
    }
    for (int c = 0; c < N_WEAPON_KIT; c++) {
        if (!(g_startWeaponCats & (1u << c))) continue;
        int n = 0;
        for (int k = 0; k < 10 && WEAPON_KIT[c].types[k]; k++, n++) give_bag_item(player, WEAPON_KIT[c].types[k], 1);
        logmsg("[debug] start kit: %d %s for player=%p", n, WEAPON_KIT[c].name, player);
    }
    // Arrows for the bows, and for the special kit's Arm Cannon: Item::getWeapon makes it a plain bow
    // ("player-draw-bow"), so it shoots arrows. Equipping it (Item::equip) lets you walk and jump while
    // drawing (Player +0x9a8 / +0x9ac).
    const uint32_t arrowKits = (1u << 5) | (1u << 8);   // start_weapons_bows, start_weapons_special
    if (g_startWeaponCats & arrowKits) give_bag_item(player, 3, 99);   // ITEMTYPE_ARROW
}
typedef void (__cdecl *setStartItems_t)(void* spPtr, void* spCtrl);
static setStartItems_t g_setStartItemsTramp = nullptr;

// PlayerCustomizer::populateAffinities(shared_ptr<Player>, vector<AffinityType>) -- __cdecl, both args
// BY VALUE: 5 dwords {player, ctrl, begin, end, cap}, and the callee releases the shared_ptr and frees
// the vector (the caller does `add esp, 0x14`). It adds one affinity per list entry, then appends the
// fixed baseline affinities. This runs ONLY for characters with a non-empty custom affinity list (i.e.
// Random characters); fixed classes take setStartingAffinities instead and never reach here.
//   We drop every AFFINITY_NO_TREES marker from the list (compacting in place; the vector is ours to
// edit and is freed by begin/cap, which we don't touch). A 0-tree roll arrives as exactly one marker,
// so zero rolled trees land and the character keeps only the baselines. This keys off the list, not
// the local ini, so host and client build the same character. Lists without a marker pass untouched.
//   All 5 dwords are forwarded. An earlier 4-arg version left `cap` as whatever was on our stack, and
// the stock code frees the vector using that value.
typedef void (__cdecl *populateAff_t)(void* player, void* ctrl, int* begin, int* end, int* cap);
static populateAff_t g_populateAffTramp = nullptr;
static void __cdecl det_populateAffinities(void* player, void* ctrl, int* begin, int* end, int* cap) {
    if (begin && end > begin) {
        int* out = begin;
        for (int* it = begin; it < end; ++it)
            if (*it != AFFINITY_NO_TREES) *out++ = *it;
        end = out;
    }
    g_populateAffTramp(player, ctrl, begin, end, cap);
}
// ---- Axe skill tree (a new AffinityType 26) -----------------------------------------------------
// Axes are the one weapon family with no tree. This adds one built from the Club tree, but only for axes:
//   1 Fatiguing Blows  harder hits that stun more   (Club's level 1)
//   2 Axe Throw        up + attack throws the axe; it comes back like a thrown dagger (Dagger's level 2).
//   3 Charged Attack   hold attack to charge, swings and throws (Club's level 2)
//                      It charges like a swing, and aims up/down by what you hold as it leaves your hand
//   4 Faster Charge    charges faster               (Club's level 4)
// The game's own types are 0..25 (CLUB = 25), so 26 is free. Affinity::getNewAffinity only knows 0..25;
// we answer 26 ourselves with an Affinity built exactly like the Club one (same ctor, size and icon),
// pointing at our own copy of AffinityClub's vtable with two slots replaced: initSkillStrings (runs
// Club's, then renames the strings) and levelUp (only bumps the level). The perks don't use flags in
// AffinityAttributes; each check below reads the Axe tree's level straight off the player instead, so
// whatever sets the level (level-up, save load, network) is automatically right.
//   "Is this an axe" = the weapon's WeaponProperties name is "axe" or "axe2". Axes have no typeFlags bit
// (clubs are 0x80, daggers 0x02), and isHeavy also covers the spear, black sword and Thunder God hammer.
//   Charging needs a charge keyframe. Clubs swing with "player-swing", which has one; axes use
// "player-heavy-swing", which has none, so we set Weapon::chargeAttackFrame to its wind-up keyframe (5)
// whenever an axe charge starts. Only the Weapon ctors set that field, so this never leaks to others.
//   A machine without the mod can't build type 26 (its factory has no case for it), so a co-op player
// with the Axe tree needs everyone on the mod, and a save holding the tree needs the mod to load.
static const int AFFINITY_CLUB = 25;
static const int AFFINITY_AXE  = 26;
static const int AXE_MAX_LEVEL = 4;
static const int AXE_ICON_FRAME = 0x18;                       // Club's icon frame (no axe icon exists yet)
static const int AXE_CHARGE_KEYFRAME = 5;                     // player-heavy-swing's wind-up keyframe (drawn back)
static const int AXE_THROW_CHARGE_KEYFRAME = 3;               // a throw charges here instead: axe raised over the head
static const uintptr_t RVA_GET_NEW_AFFINITY  = 0x000ecb70;   // Affinity::getNewAffinity(type, int) (ecx, edx)
static const uintptr_t RVA_AFFINITY_CTOR     = 0x000ec060;   // Affinity::Affinity(AffinityType, unsigned maxLevel)
static const uintptr_t RVA_SPRITE_SET_FRAME  = 0x003b9c20;   // Sprite::setFrame(int)
static const uintptr_t RVA_STRING_ASSIGN     = 0x0000b2b0;   // std::string::assign(const char*, size_t)
static const uintptr_t RVA_CLUB_VTABLE       = 0x007165b4;   // AffinityClub::`vftable'
static const uintptr_t RVA_SET_STARTING_AFFS = 0x00309f40;   // PlayerCustomizer::setStartingAffinities (cdecl)
static const size_t OFF_PLAYER_AFFS          = 0x870;        // Player::affinities vector<Affinity*>
static const size_t OFF_PLAYER_CURRWEAPON    = 0x76b8;       // Player::currWeapon (shared_ptr<Weapon>, raw ptr)
static const size_t OFF_WEAPON_ATTACKSCRIPT  = 0x318;        // Weapon::attackScript
static const size_t OFF_WEAPON_PROPS         = 0x31c;        // Weapon::weaponProperties

typedef void  (__fastcall *affCtor_t)(void* self, void* edx, int type, int maxLevel);
typedef void  (__fastcall *spriteSetFrame_t)(void* self, void* edx, int frame);
typedef void* (__fastcall *strAssign_t)(void* self, void* edx, const char* p, size_t n);
typedef void  (__fastcall *affInit_t)(void* self, void* edx);
typedef void* (__fastcall *affDtor_t)(void* self, void* edx, unsigned flags);
typedef void* (__fastcall *getNewAff_t)(int type, int arg);
typedef void  (__cdecl *setStartAffs_t)(void* player, void* ctrl);

// MSVC std::string: inline buffer when capacity (+0x14) < 16, else a heap pointer; size at +0x10.
static const char* game_str(const uint8_t* s, size_t* len) {
    if (len) *len = *reinterpret_cast<const uint32_t*>(s + 0x10);
    uint32_t cap = *reinterpret_cast<const uint32_t*>(s + 0x14);
    return cap >= 16 ? *reinterpret_cast<const char* const*>(s) : reinterpret_cast<const char*>(s);
}
static bool game_str_is(const uint8_t* s, const char* want) {
    size_t n; const char* p = game_str(s, &n);
    return n == strlen(want) && memcmp(p, want, n) == 0;
}
static bool is_axe_props(const uint8_t* props) {
    return props && (game_str_is(props, "axe") || game_str_is(props, "axe2"));
}
// The Spearheaded Baton counts as an axe too. It shares the "spear" WeaponProperties with the real Spear
// (both items are built from it); the baton swings ("player-swing"), the Spear stabs ("player-stab"),
// so the weapon's attack script (Weapon+0x318, name string first) tells them apart.
static bool is_baton(const uint8_t* weapon, const uint8_t* props) {
    if (!weapon || !props || !game_str_is(props, "spear")) return false;
    const uint8_t* script = *reinterpret_cast<const uint8_t* const*>(weapon + 0x318);
    return script && game_str_is(script, "player-swing");
}
static bool is_axe_weapon(const uint8_t* weapon, const uint8_t* props) {
    return is_axe_props(props) || is_baton(weapon, props);
}
static bool is_axe_weapon(const uint8_t* weapon) {
    return weapon && is_axe_weapon(weapon, *reinterpret_cast<const uint8_t* const*>(weapon + 0x31c));
}
// Level of the player's Axe tree (0 if they don't have it).
static int axe_tree_level(const uint8_t* player) {
    if (!player) return 0;
    uint8_t* const* b = *reinterpret_cast<uint8_t* const* const*>(player + OFF_PLAYER_AFFS);
    uint8_t* const* e = *reinterpret_cast<uint8_t* const* const*>(player + OFF_PLAYER_AFFS + 4);
    if (!b || e <= b) return 0;
    for (uint8_t* const* it = b; it < e; ++it)
        if (*it && *reinterpret_cast<int*>(*it + 4) == AFFINITY_AXE) return *reinterpret_cast<int*>(*it + 0x24);
    return 0;
}

// Our vtable: [0] = AffinityClub's RTTI locator, [1..4] = the 4 virtuals (dtor, initSkillStrings, levelUp, sync).
static void* g_axeVtbl[5];
static affInit_t g_clubInitStrings = nullptr;
static const char* const kAxeText[][2] = {
    { "Club", "Axe" },
    { "Club attacks deal more damage and stun enemies more.", "Axe attacks deal 3 more damage and stun enemies more." },
    { "Shockwave", "Axe Throw" },
    { "Fully charged attacks unleash a powerful shockwave.",
      "Hold up and attack to throw your axe. Thrown axes return to their owner." },
    { "Hold the attack button to charge up your swing.",
      "Hold the attack button to charge up your swing or throw. A full charge doubles the damage." },
};
static void axe_rename(uint8_t* s) {
    for (const auto& t : kAxeText)
        if (game_str_is(s, t[0])) {
            reinterpret_cast<strAssign_t>(g_base + RVA_STRING_ASSIGN)(s, nullptr, t[1], strlen(t[1]));
            return;
        }
}
static void __fastcall axe_initSkillStrings(uint8_t* self, void*) {
    g_clubInitStrings(self, nullptr);                 // fills name + 4 skill names/descriptions (game allocator)
    axe_rename(self + 0xc);                           // Affinity::name
    static const size_t kVecs[2] = { 0x34, 0x40 };   // skillNames, skillDescriptions (vector<string>)
    for (size_t vo : kVecs) {
        uint8_t* b = *reinterpret_cast<uint8_t**>(self + vo);
        uint8_t* e = *reinterpret_cast<uint8_t**>(self + vo + 4);
        for (uint8_t* s = b; b && s + 0x18 <= e; s += 0x18) axe_rename(s);
        // Axe order: level 2 = Axe Throw (Club's Shockwave slot, renamed), level 3 = Charged Attack. MSVC's
        // release std::string holds no pointer to itself, so swapping the raw 0x18 bytes is a plain swap.
        if (b && b + 3 * 0x18 <= e) {
            uint8_t tmp[0x18];
            memcpy(tmp, b + 0x18, 0x18); memcpy(b + 0x18, b + 0x30, 0x18); memcpy(b + 0x30, tmp, 0x18);
        }
    }
    static bool logged = false;   // once per session: what the menu will show
    if (!logged) {
        logged = true;
        logmsg("[axe] tree name: %s", game_str(self + 0xc, nullptr));
        for (size_t vo : kVecs) {
            uint8_t* b = *reinterpret_cast<uint8_t**>(self + vo);
            uint8_t* e = *reinterpret_cast<uint8_t**>(self + vo + 4);
            for (uint8_t* s = b; b && s + 0x18 <= e; s += 0x18) logmsg("[axe]   %s", game_str(s, nullptr));
        }
    }
}
static void __fastcall axe_levelUp(uint8_t* self, void*, void* /*attributes*/) {
    ++*reinterpret_cast<int*>(self + 0x24);           // perks read this level directly (see above)
}
// ---- The mod's own UI art (Woodsman picker icon + title, Axe and Bomber tree icons) ----
// Drawn by hand (_local/art/woodsman/), baked into woodsman_art.h as raw RGBA by
// _local/scripts/make_woodsman_art_h.py. Each becomes its own sf::Texture (the game's statically linked
// SFML: Texture(), create(w,h), update(pixels)), built the first time it's needed, on the game thread.
// A sprite shows one by pointing its texture at it and taking frame 0, so the game's sheets stay untouched.
#include "woodsman_art.h"
typedef void (__fastcall *texCtor_t)(void* self, void* edx);
typedef bool (__fastcall *texCreate_t)(void* self, void* edx, unsigned w, unsigned h);
typedef void (__fastcall *texUpdate_t)(void* self, void* edx, const uint8_t* pixels);
static const uintptr_t RVA_TEXTURE_CTOR   = 0x00416730;   // sf::Texture::Texture()
static const uintptr_t RVA_TEXTURE_CREATE = 0x00416cd0;   // sf::Texture::create(unsigned, unsigned)
static const uintptr_t RVA_TEXTURE_UPDATE = 0x004179a0;   // sf::Texture::update(const Uint8*)
static const size_t OFF_SPRITE_TEXTURE = 0xfc;            // Sprite (an sf::Sprite): m_texture
static const size_t OFF_SPRITE_FRAME   = 0x118;           // Sprite::frame (setFrame skips an unchanged frame)
enum { MODTEX_CLASS_ICON, MODTEX_CLASS_TITLE, MODTEX_AXE_ICON, MODTEX_BOMBER_ICON, MODTEX_COUNT };
static __declspec(align(8)) uint8_t g_modTexMem[MODTEX_COUNT][0x40];   // sf::Texture is 0x28 bytes
static void* g_modTex[MODTEX_COUNT];
static bool  g_modTexTried[MODTEX_COUNT];
static void* mod_texture(int i) {
    if (g_modTexTried[i]) return g_modTex[i];
    g_modTexTried[i] = true;
    static const uint8_t* const px[MODTEX_COUNT] = {WOODSMAN_CLASS_ICON_RGBA, WOODSMAN_CLASS_TITLE_RGBA, AXE_TREE_ICON_RGBA, BOMBER_TREE_ICON_RGBA};
    static const unsigned w[MODTEX_COUNT] = {WOODSMAN_CLASS_ICON_W, WOODSMAN_CLASS_TITLE_W, AXE_TREE_ICON_W, BOMBER_TREE_ICON_W};
    static const unsigned h[MODTEX_COUNT] = {WOODSMAN_CLASS_ICON_H, WOODSMAN_CLASS_TITLE_H, AXE_TREE_ICON_H, BOMBER_TREE_ICON_H};
    void* t = g_modTexMem[i];
    reinterpret_cast<texCtor_t>(g_base + RVA_TEXTURE_CTOR)(t, nullptr);
    if (!reinterpret_cast<texCreate_t>(g_base + RVA_TEXTURE_CREATE)(t, nullptr, w[i], h[i])) {
        logmsg("[art] texture %d (%ux%u) could not be created; using the stand-in", i, w[i], h[i]);
        return nullptr;
    }
    reinterpret_cast<texUpdate_t>(g_base + RVA_TEXTURE_UPDATE)(t, nullptr, px[i]);
    g_modTex[i] = t;
    logmsg("[art] texture %d (%ux%u) ready", i, w[i], h[i]);
    return t;
}
static void* chal_axe_icon() { return mod_texture(MODTEX_AXE_ICON); }
// Point a game Sprite at `tex` and show `frame` of it (re-applied even if the frame number is unchanged).
static void sprite_show(uint8_t* spr, void* tex, int frame) {
    *reinterpret_cast<void**>(spr + OFF_SPRITE_TEXTURE) = tex;
    *reinterpret_cast<int*>(spr + OFF_SPRITE_FRAME) = -1;
    reinterpret_cast<spriteSetFrame_t>(g_base + RVA_SPRITE_SET_FRAME)(spr, nullptr, frame);
}

// ---- Background picker icons for the mod's own backgrounds ----
// Drawn in _local/art/backgrounds/ (draw_bg_icons.py), baked into bg_icons_art.h by
// _local/scripts/make_bg_icons_h.py. The picker draws every cell with one Sprite (PlayerMenu+0x1cc4) on the
// game's gui/character_menu/background_icons.png, calling setFrame per cell, and the draw reads the
// sprite's texture pointer each time. bg_icon_frame hands back BG_ICON_FRAME_BASE + n for a background
// with its own icon, and the cell's setFrame call (redirected to bg_icon_set_frame) points the sprite at
// that icon's texture, then back at the game's sheet for the next stock cell. Without a texture the
// cell keeps its borrowed stock icon.
#include "bg_icons_art.h"
enum { BG_ICON_COUNT = 5, BG_ICON_FRAME_BASE = 0x10000 };
static const size_t OFF_SPRITE_PADDED = 0x140;   // Sprite: frames have a 1px border (setFrame adds 2 per frame, 1 to x/y)
static __declspec(align(8)) uint8_t g_bgIconTexMem[BG_ICON_COUNT][0x40];   // sf::Texture is 0x28 bytes
static void* g_bgIconTex[BG_ICON_COUNT];
static bool  g_bgIconTried[BG_ICON_COUNT];
static void* g_bgIconSheet = nullptr;   // the game's background_icons.png texture, put back after our cells
static int bg_icon_index(int type) {
    switch (type) {
    case BG_WELL_READ:        return 0;
    case BG_DASHER:           return 1;
    case BG_BLOODSHED:        return 2;
    case BG_MORE_EXPERIENCED: return 3;
    case BG_WOODSMAN:         return 4;   // Demolitionist
    default:                  return -1;
    }
}
// Built the first time the picker draws it (on the game thread). A padded sprite reads frame 0 at (1,1),
// so the texture gets the same 1px transparent border.
static void* bg_icon_texture(int n, bool padded) {
    if (n < 0 || n >= BG_ICON_COUNT) return nullptr;
    if (g_bgIconTried[n]) return g_bgIconTex[n];
    g_bgIconTried[n] = true;
    static const uint8_t* const px[BG_ICON_COUNT] = {BG_ICON_WELL_READ_RGBA, BG_ICON_DASHER_RGBA, BG_ICON_BLOODSHED_RGBA,
                                                     BG_ICON_MORE_EXPERIENCED_RGBA, BG_ICON_DEMOLITIONIST_RGBA};
    const unsigned w = 24, h = 24, pad = padded ? 1 : 0, tw = w + 2 * pad, th = h + 2 * pad;
    static uint8_t buf[26 * 26 * 4];
    memset(buf, 0, sizeof(buf));
    for (unsigned y = 0; y < h; y++) memcpy(buf + ((y + pad) * tw + pad) * 4, px[n] + y * w * 4, w * 4);
    void* t = g_bgIconTexMem[n];
    reinterpret_cast<texCtor_t>(g_base + RVA_TEXTURE_CTOR)(t, nullptr);
    if (!reinterpret_cast<texCreate_t>(g_base + RVA_TEXTURE_CREATE)(t, nullptr, tw, th)) {
        logmsg("[art] background icon %d (%ux%u) could not be created, using the borrowed icon", n, tw, th);
        return nullptr;
    }
    reinterpret_cast<texUpdate_t>(g_base + RVA_TEXTURE_UPDATE)(t, nullptr, buf);
    g_bgIconTex[n] = t;
    logmsg("[art] background icon %d (%ux%u) ready", n, tw, th);
    return t;
}
static int bg_icon_own_frame(int type) {
    const int n = bg_icon_index(type);
    if (n < 0 || !g_bgDraw.menu) return -1;
    const uint8_t* spr = g_bgDraw.menu + 0x1cc4;
    return bg_icon_texture(n, spr[OFF_SPRITE_PADDED] != 0) ? BG_ICON_FRAME_BASE + n : -1;
}
static bool bg_icon_is_ours(const void* tex) {
    for (int i = 0; i < BG_ICON_COUNT; i++) if (tex && tex == g_bgIconTex[i]) return true;
    return false;
}
static void __fastcall bg_icon_set_frame(uint8_t* spr, void*, int frame) {
    void** tex = reinterpret_cast<void**>(spr + OFF_SPRITE_TEXTURE);
    const bool ours = bg_icon_is_ours(*tex);
    if (!ours) g_bgIconSheet = *tex;
    const int n = frame - BG_ICON_FRAME_BASE;
    if (n >= 0 && n < BG_ICON_COUNT && g_bgIconTex[n]) {
        *tex = g_bgIconTex[n];
        *reinterpret_cast<int*>(spr + OFF_SPRITE_FRAME) = -1;
        frame = 0;
    } else if (ours && g_bgIconSheet) {
        *tex = g_bgIconSheet;
        *reinterpret_cast<int*>(spr + OFF_SPRITE_FRAME) = -1;
    }
    reinterpret_cast<spriteSetFrame_t>(g_base + RVA_SPRITE_SET_FRAME)(spr, nullptr, frame);
}

// Build an uninitialized Axe Affinity, the way getNewAffinity builds the Club one. Callers run
// initSkillStrings (vtable slot 1) afterwards, as they do for every factory result.
static uint8_t* make_axe_affinity() {
    if (!g_axeVtbl[1] || !g_opnew) return nullptr;
    uint8_t* a = static_cast<uint8_t*>(g_opnew(0x1e8));
    if (!a) return nullptr;
    reinterpret_cast<affCtor_t>(g_base + RVA_AFFINITY_CTOR)(a, nullptr, AFFINITY_AXE, AXE_MAX_LEVEL);
    *reinterpret_cast<void***>(a) = &g_axeVtbl[1];
    if (void* tex = mod_texture(MODTEX_AXE_ICON)) sprite_show(a + 0x4c, tex, 0);   // the Axe tree's own icon
    else reinterpret_cast<spriteSetFrame_t>(g_base + RVA_SPRITE_SET_FRAME)(a + 0x4c, nullptr, AXE_ICON_FRAME);
    return a;
}
static getNewAff_t g_getNewAffTramp = nullptr;
static uint8_t* make_bomber_affinity();
static uint8_t* make_woods_affinity(int type);
static void* __fastcall det_getNewAffinity(int type, int arg) {
    if (type == AFFINITY_AXE) return make_axe_affinity();
    if (type == 27) return make_bomber_affinity();             // AFFINITY_BOMBER
    if (type == 28 || type == 29) return make_woods_affinity(type);   // AFFINITY_BRUTALIST / SCAVENGER
    return g_getNewAffTramp(type, arg);
}
// setStartingAffinities builds each class's trees inline (not through getNewAffinity) and has no Woodsman
// case, so after it runs we add the Woodsman's Axe tree. Random characters are built by populateAffinities.
typedef void (__fastcall *vecEmplace_t)(void* vec, void* edx, void* where, const void* val);
static const uintptr_t RVA_VEC4_EMPLACE = 0x00078480;   // vector<Affinity*>::_Emplace_reallocate(where, &val)
static setStartAffs_t g_setStartAffsTramp = nullptr;
static void __cdecl det_setStartingAffinities(void* player, void* ctrl) {
    g_setStartAffsTramp(player, ctrl);
    uint8_t* p = static_cast<uint8_t*>(player);
    if (!p || *reinterpret_cast<int*>(p + 0x34c) != CLASS_WOODSMAN) return;
    uint8_t* axe = make_axe_affinity();
    if (!axe) return;
    axe_initSkillStrings(axe, nullptr);
    *reinterpret_cast<int*>(axe + 0x24) = g_woodsmanAxeLevel;      // 0 normally; the test option unlocks levels
    // First in the list, the way the other classes' own trees come before the stat trees (str, dex, ...).
    void** vec = reinterpret_cast<void**>(p + OFF_PLAYER_AFFS);    // begin, end, cap
    void** beg = static_cast<void**>(vec[0]);
    void** end = static_cast<void**>(vec[1]);
    if (beg && end != vec[2]) { memmove(beg + 1, beg, (end - beg) * sizeof(void*)); *beg = axe; vec[1] = end + 1; }
    else reinterpret_cast<vecEmplace_t>(g_base + RVA_VEC4_EMPLACE)(vec, nullptr, beg ? beg : end, &axe);
    logmsg("[woodsman] Axe tree added (player=%p, level %d)", p, g_woodsmanAxeLevel);
    // Then Bomber, Brutalist and Scavenger, in that order, right after the Axe tree.
    struct { int type; int level; } extra[3] = {
        { 27, g_woodsmanBomberLevel }, { 28, g_woodsmanBrutalistLevel }, { 29, g_woodsmanScavengerLevel } };
    for (int i = 0; i < 3; ++i) {
        uint8_t* t = extra[i].type == 27 ? make_bomber_affinity() : make_woods_affinity(extra[i].type);
        if (!t) continue;
        reinterpret_cast<affInit_t>((*reinterpret_cast<void***>(t))[1])(t, nullptr);
        *reinterpret_cast<int*>(t + 0x24) = extra[i].level;
        beg = static_cast<void**>(vec[0]); end = static_cast<void**>(vec[1]);
        void** where = (beg && end - beg > i) ? beg + 1 + i : end;
        if (beg && end != vec[2]) { memmove(where + 1, where, (end - where) * sizeof(void*)); *where = t; vec[1] = end + 1; }
        else reinterpret_cast<vecEmplace_t>(g_base + RVA_VEC4_EMPLACE)(vec, nullptr, where, &t);
        logmsg("[woodsman] tree %d added (player=%p, level %d)", extra[i].type, p, extra[i].level);
    }
}

// ---- Bomber skill tree (AffinityType 27), the Woodsman's second tree ---------------------------------
//   1 Scavenged Fuses  enemies you kill have a 10% chance to drop a small bomb
//   2 Chain Reaction   enemies your bombs kill drop a small bomb (95%) or a regular bomb (5%)
//   3 Incendiary       your bombs blast 30% wider, set enemies on fire and don't hurt players
//   4 Contact Fuse     your bombs fly twice as far and go off when they touch an enemy; small bombs do x2
// Built like the Axe tree: an Affinity with AffinityClub's layout and a copy of its vtable, with
// initSkillStrings replaced (Club's runs, then every string is overwritten) and levelUp only bumping the
// level. The perks read the level straight off the player. Icon: the game's bomb sprite at tree icon size
// (14x14), painted teal (_local/art/woodsman/tree_icon_bomber_14x14.png).
// "Your bombs" = the bomb projectile's instigator (Projectile+0x2a4) is that player. Kills are seen in
// Unit::hurt (hp goes from > 0 to <= 0); a kill is a bomb kill when the damage source is the explosion
// SpellEntity a bomb made (remembered in a small ring as each bomb goes off), the bomb Projectile itself (a
// direct hit), or the enemy burns to death within 10 s of a hit by your bomb. Drops happen on the host.
static const int AFFINITY_BOMBER = 27;
static const int BOMBER_MAX_LEVEL = 4;
static void* g_bomberVtbl[5];
static const char* const kBomberNames[4] = { "Scavenged Fuses", "Chain Reaction", "Incendiary", "Contact Fuse" };
static const char* const kBomberDescs[4] = {
    "Enemies you kill have a small chance to drop a small bomb.",
    "Enemies killed by your bombs drop a small bomb, or rarely a regular bomb.",
    "Your bombs have a 30% larger blast, set enemies on fire and don't hurt you or your allies.",
    "Your bombs are thrown twice as far and explode when they touch an enemy. Small bombs deal double damage.",
};
static void __fastcall bomber_initSkillStrings(uint8_t* self, void*) {
    g_clubInitStrings(self, nullptr);                 // allocates the name + 4 names/descriptions
    strAssign_t assign = reinterpret_cast<strAssign_t>(g_base + RVA_STRING_ASSIGN);
    assign(self + 0xc, nullptr, "Bomber", 6);
    for (int v = 0; v < 2; ++v) {
        const char* const* txt = v ? kBomberDescs : kBomberNames;
        uint8_t* b = *reinterpret_cast<uint8_t**>(self + (v ? 0x40 : 0x34));
        uint8_t* e = *reinterpret_cast<uint8_t**>(self + (v ? 0x44 : 0x38));
        for (int i = 0; b && i < 4 && b + (i + 1) * 0x18 <= e; ++i) assign(b + i * 0x18, nullptr, txt[i], strlen(txt[i]));
    }
}
static uint8_t* make_bomber_affinity() {
    if (!g_bomberVtbl[1] || !g_opnew) return nullptr;
    uint8_t* a = static_cast<uint8_t*>(g_opnew(0x1e8));
    if (!a) return nullptr;
    reinterpret_cast<affCtor_t>(g_base + RVA_AFFINITY_CTOR)(a, nullptr, AFFINITY_BOMBER, BOMBER_MAX_LEVEL);
    *reinterpret_cast<void***>(a) = &g_bomberVtbl[1];
    if (void* tex = mod_texture(MODTEX_BOMBER_ICON)) sprite_show(a + 0x4c, tex, 0);   // the game's bomb, teal
    else reinterpret_cast<spriteSetFrame_t>(g_base + RVA_SPRITE_SET_FRAME)(a + 0x4c, nullptr, AXE_ICON_FRAME);
    return a;
}
static int tree_level(const uint8_t* player, int type) {
    if (!player) return 0;
    uint8_t* const* b = *reinterpret_cast<uint8_t* const* const*>(player + OFF_PLAYER_AFFS);
    uint8_t* const* e = *reinterpret_cast<uint8_t* const* const*>(player + OFF_PLAYER_AFFS + 4);
    for (uint8_t* const* it = b; b && it < e; ++it)
        if (*it && *reinterpret_cast<int*>(*it + 4) == type) return *reinterpret_cast<int*>(*it + 0x24);
    return 0;
}
static bool is_player_entity(const void* ent) {
    if (!ent || !g_ge) return false;
    uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN + 4);
    for (uint8_t* e = pb; pb && pe && e < pe; e += PLAYER_VEC_STRIDE)
        if (*reinterpret_cast<void**>(e) == ent) return true;
    return false;
}
// A player in either GameEngine: g_ge (the only one in single player) or, on an MP host, the server's,
// which is where co-op damage is decided.
static bool is_player_any(const void* ent) {
    if (is_player_entity(ent)) return true;
    void* srv = g_lastServer;
    if (!ent || !srv || GetTickCount() - g_lastServerStep > 500) return false;
    uint8_t* g = static_cast<uint8_t*>(srv) + OFF_SERVER_GE;
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN + 4);
    for (uint8_t* e = pb; pb && pe && e < pe; e += PLAYER_VEC_STRIDE)
        if (*reinterpret_cast<void**>(e) == ent) return true;
    return false;
}
// In either GameEngine: on an MP host bombs go off in the server's, whose players aren't in g_ge.
static int bomber_level_of(const void* ent) {
    return is_player_any(ent) ? tree_level(static_cast<const uint8_t*>(ent), AFFINITY_BOMBER) : 0;
}
// Recent bomb explosions (SpellEntity -> who threw the bomb), for telling bomb kills apart. `spares`: a
// Bomber 3 bomb, whose blast passes players. In co-op each game hurts its own player, and the other games'
// copy of a blast is a network SpellEntity that never went through Projectile::kill there, so the host marks
// it in the explosion's net state (bit 2 of EntityState::flags2; an explosion, SpellType 3, sends only bits
// 0-1 there) and det_spellSetState files the copy here, its caster (the thrower) as the thrower.
static const uint32_t BOMBER_SPARES_NET_BIT = 0x4;
// A shadow bomb's blast (no knockback on players or bombs, see shadow_pushes) is marked the same way, bit 3.
static const uint32_t SHADOW_BLAST_NET_BIT = 0x8;
static bool shadow_blast_is(const uint8_t* spell);                                        // (Party, below)
static void shadow_blast_record(const void* spell, float cx, float cy, bool fromNet);
static void shadow_blast_forget_net(const void* spell);
// An entry is only good while its explosion can still be around (a couple of seconds): the address of a
// finished one gets reused by new objects, and a weapon there counted as an Incendiary blast (axe hits set
// enemies burning). The source must also still be a SpellEntity.
static const DWORD BOMB_BLAST_LIFE_MS = 2000;
static const uintptr_t RVA_SPELLENTITY_VTABLE = 0x0071ef58;   // SpellEntity::`vftable'
// cx/cy: where the bomb went off (the centre of the bomb, or of the blast for a net copy), for its push.
static struct BombBlast { const void* spell; const void* thrower; bool spares, fromNet; DWORD at; float cx, cy; } g_bombBlasts[16];
static int g_bombBlastNext = 0;
static BombBlast* bomb_blast_entry(const void* spell) {
    if (!spell || *static_cast<const uintptr_t*>(spell) != g_base + RVA_SPELLENTITY_VTABLE) return nullptr;
    const DWORD now = GetTickCount();
    for (auto& b : g_bombBlasts) if (b.spell && b.spell == spell && now - b.at <= BOMB_BLAST_LIFE_MS) return &b;
    return nullptr;
}
static float ent_cx(const void* e) { const uint8_t* p = static_cast<const uint8_t*>(e); return *reinterpret_cast<const float*>(p + 0xac) + *reinterpret_cast<const float*>(p + 0xc0) * 0.5f; }
static float ent_cy(const void* e) { const uint8_t* p = static_cast<const uint8_t*>(e); return *reinterpret_cast<const float*>(p + 0xb0) + *reinterpret_cast<const float*>(p + 0xc4) * 0.5f; }
static void bomb_blast_record(const void* spell, const void* thrower, bool spares, bool fromNet, float cx, float cy) {
    BombBlast* b = bomb_blast_entry(spell);
    if (!b) { b = &g_bombBlasts[g_bombBlastNext]; g_bombBlastNext = (g_bombBlastNext + 1) % 16; }
    *b = { spell, thrower, spares, fromNet, GetTickCount(), cx, cy };
}
// A bomb going off makes two spells (Projectile::kill, bomb case at 0x32eb28): the explosion (SPELL_EXPLOSION,
// the damage) and, at the bomb's centre, a SPELL_PUSH (faction 2, its caster the thrower) that shoves every
// unit within about 70 px (doCollision case 0: radius sqrt(2 * 50^2), strength (1 - d/r)^3). The push is what
// threw players into walls, and it reaches far past the blast. It is a Bomber 3+ bomb's push when a spared
// blast went off at the same spot in the last second (by the same thrower, where both are known).
static const DWORD BOMB_PUSH_LIFE_MS = 1000;
static const float BOMB_PUSH_MATCH_PX = 24.0f;
static bool bomb_push_spares(const uint8_t* spell) {
    if (*reinterpret_cast<const int*>(spell + 0x224) != 0) return false;            // SPELL_PUSH
    const float x = ent_cx(spell), y = ent_cy(spell);
    const void* caster = *reinterpret_cast<void* const*>(spell + 0x218);             // SpellEntity::caster
    const DWORD now = GetTickCount();
    for (const auto& b : g_bombBlasts) {
        if (!b.spell || !b.spares || now - b.at > BOMB_PUSH_LIFE_MS) continue;
        if (caster && b.thrower && caster != b.thrower) continue;
        if (fabsf(b.cx - x) <= BOMB_PUSH_MATCH_PX && fabsf(b.cy - y) <= BOMB_PUSH_MATCH_PX) return true;
    }
    return false;
}
static const int INCENDIARY_BURN_FRAMES = 60;   // 3 ignitions' worth of the game's burn
static void bomber_on_explosion(const uint8_t* proj, uint8_t* spell) {
    const void* thrower = *reinterpret_cast<void* const*>(proj + 0x2a4);   // Projectile::instigator
    const bool incendiary = bomber_level_of(thrower) >= 3;
    bomb_blast_record(spell, thrower, incendiary, false, ent_cx(proj), ent_cy(proj));
    if (!incendiary) return;
    // Level 3: 30% wider blast (the explosion's box, Entity w/h at +0xc0/+0xc4, grown around its centre)
    // and fire: everything the blast hurts is set burning in det_unitHurt (explosions don't feed the spell's
    // elementalDmgAccumulationFire into the target, so setting that did nothing).
    float* x = reinterpret_cast<float*>(spell + 0xac); float* y = reinterpret_cast<float*>(spell + 0xb0);
    float* w = reinterpret_cast<float*>(spell + 0xc0); float* h = reinterpret_cast<float*>(spell + 0xc4);
    *x -= *w * 0.15f; *y -= *h * 0.15f; *w *= 1.3f; *h *= 1.3f;
    logmsg("[bomber] incendiary blast %.0fx%.0f", *w, *h);
}
static const void* bomb_blast_thrower(const void* source) {
    const BombBlast* b = bomb_blast_entry(source);
    return b ? b->thrower : nullptr;
}
static bool bomb_blast_spares(const void* spell) {
    const BombBlast* b = bomb_blast_entry(spell);
    return b && b->spares;
}
typedef void* (__fastcall *spellGetState_t)(void* self, void* edx);
typedef void  (__fastcall *spellSetState_t)(void* self, void* edx, void* st);
static spellGetState_t g_spellGetStateTramp = nullptr;
static spellSetState_t g_spellSetStateTramp = nullptr;
static void* __fastcall det_spellGetState(void* self, void* edx) {
    void* st = g_spellGetStateTramp(self, edx);
    uint8_t* s = static_cast<uint8_t*>(self);
    if (*reinterpret_cast<int*>(s + 0x224) == 3 && bomb_blast_spares(s))
        *reinterpret_cast<uint32_t*>(s + 0x70) |= BOMBER_SPARES_NET_BIT;   // state (+0x54) flags2 (+0x1c)
    if (shadow_blast_is(s))
        *reinterpret_cast<uint32_t*>(s + 0x70) |= SHADOW_BLAST_NET_BIT;
    return st;
}
static void __fastcall det_spellSetState(void* self, void* edx, void* st) {
    g_spellSetStateTramp(self, edx, st);
    uint8_t* s = static_cast<uint8_t*>(self);
    if (!st || *reinterpret_cast<int*>(s + 0x224) != 3) return;
    const uint32_t f2 = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(st) + 0x1c);
    if (f2 & SHADOW_BLAST_NET_BIT) {
        if (!shadow_blast_is(s)) logmsg("[brutalist] party: net blast %p is a shadow bomb's (no knockback)", s);
        shadow_blast_record(s, ent_cx(s), ent_cy(s), true);
    } else {
        shadow_blast_forget_net(s);                                        // a reused address
    }
    const bool mark = (f2 & BOMBER_SPARES_NET_BIT) != 0;
    BombBlast* b = bomb_blast_entry(s);
    if (mark) {
        const void* caster = *reinterpret_cast<void* const*>(s + 0x218);   // SpellEntity::caster
        if (!b || !b->spares) logmsg("[bomber] net blast %p from %p: spares players", s, caster);
        bomb_blast_record(s, caster, true, true, ent_cx(s), ent_cy(s));
    } else if (b && b->fromNet) {
        b->spell = nullptr;                                                // a reused address
    }
}
// A bomb hitting an enemy directly: the damage source is the bomb Projectile itself (PROJECTILE_BOMB = 14).
static const uintptr_t RVA_PROJECTILE_VTABLE = 0x0071e970;   // Projectile::`vftable'
static const void* bomb_projectile_thrower(const void* source) {
    const uint8_t* p = static_cast<const uint8_t*>(source);
    if (!p || *reinterpret_cast<const uintptr_t*>(p) != g_base + RVA_PROJECTILE_VTABLE || p[0x1f8] != 14) return nullptr;
    return *reinterpret_cast<void* const*>(p + 0x2a4);                     // Projectile::instigator
}
// A bomb thrown by a Bomber 3+ player: its thrower's level where this game knows it, else the host's net mark
// (see SPARES_PROJ_NET_BIT).
static bool bomb_proj_spares(const uint8_t* proj) {
    if (!proj || proj[0x1f8] != 14) return false;
    if (proj[OFF_PROJ_SMALL_NET] & PROJ_NET_SPARES) return true;
    const void* thrower = *reinterpret_cast<void* const*>(proj + 0x2a4);    // Projectile::instigator
    return thrower && bomber_level_of(thrower) >= 3;
}
// Level 3 (Incendiary): your bombs don't hurt players, you or your allies. The blast skips players in
// SpellEntity::doCollision (det_spellCollision, so no knockback either); this catches any other hit by
// your bomb (a direct hit by the bomb itself) at the top of Player::hurt.
static bool bomber_spares_player(const uint8_t* player, const uint8_t* meta) {
    if (!player || !meta) return false;
    const void* source = *reinterpret_cast<void* const*>(meta + 0xc);      // DamageEventMeta::source
    const void* thrower = bomb_blast_thrower(source);
    if (!thrower) thrower = bomb_projectile_thrower(source);
    const bool projSpares = bomb_projectile_thrower(source) && bomb_proj_spares(static_cast<const uint8_t*>(source));
    if (!bomb_blast_spares(source) && !projSpares &&
        (!thrower || !is_player_any(thrower) || tree_level(static_cast<const uint8_t*>(thrower), AFFINITY_BOMBER) < 3))
        return false;
    logmsg("[bomber] no friendly fire: %s bomb hit on player %p skipped", thrower == player ? "own" : "ally's", player);
    return true;
}
// Enemies your bombs hit recently (blast or direct), so a death by the fire they started still counts as a
// bomb kill: the burn's damage carries no bomb, so a burning enemy hit by your bomb within the last 10 s is
// put down to that bomb.
static struct { const void* unit; const void* thrower; DWORD tick; } g_bombHits[32];
static int g_bombHitNext = 0;
static const DWORD BOMB_FIRE_CREDIT_MS = 10000;
static void bomb_hit_remember(const void* unit, const void* thrower) {
    for (auto& h : g_bombHits) if (h.unit == unit) { h.thrower = thrower; h.tick = GetTickCount(); return; }
    g_bombHits[g_bombHitNext] = { unit, thrower, GetTickCount() };
    g_bombHitNext = (g_bombHitNext + 1) % 32;
}
static const void* bomb_fire_thrower(const uint8_t* unit) {
    typedef bool (__fastcall *hasStatus_t)(const void* self, void* edx, int type);   // Unit::hasStatusEffect, ret 4
    if (!reinterpret_cast<hasStatus_t>(g_base + 0x003e8410)(unit, nullptr, 6)) return nullptr;   // STATUS_BURNING
    for (const auto& h : g_bombHits)
        if (h.unit == unit && GetTickCount() - h.tick <= BOMB_FIRE_CREDIT_MS) return h.thrower;
    return nullptr;
}
// Small bombs a kill made for a Bomber player: that player picks one up by touching it (Item::step,
// det_itemStep), as arrows are when you carry some. Each entry holds a reference to its item, so the address
// can't be reused while it's listed. An entry goes when its player picks it up, and an old one is dropped
// (and its reference released) when the ring wraps. Only the host fills it (drops happen there).
struct AutoBomb { uint8_t* item; void* ctrl; uint8_t* owner; DWORD bagAt; };   // bagAt: 0 = picked up by touch, else into the bag at that tick
static AutoBomb g_autoBombs[32];
static int g_autoBombNext = 0;
static volatile long g_autoBombCount = 0;      // listed entries (det_itemStep returns after one test when 0)
static void auto_bomb_clear(AutoBomb& a) {
    if (!a.item) return;
    void* ctrl = a.ctrl;
    a = AutoBomb{};
    InterlockedDecrement(&g_autoBombCount);
    release_shared_block(ctrl);
}
static void auto_bomb_add(uint8_t* item, void* ctrl, uint8_t* owner, DWORD bagAt = 0) {
    AutoBomb& a = g_autoBombs[g_autoBombNext];
    g_autoBombNext = (g_autoBombNext + 1) % 32;
    auto_bomb_clear(a);
    if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));
    a = AutoBomb{ item, ctrl, owner, bagAt };
    InterlockedIncrement(&g_autoBombCount);
}
// Drop a bomb (small or regular) at a spot on the level, as a loose item. With an owner (the Bomber player
// whose kill made it): at Bomber 4 it goes into the owner's bag (left where it is if the bag is full), and
// below that a small one is listed for picking up by touch. The bag move waits 0.4 s: a joined player's game
// puts an item in its bag when the item's net state names it the holder, and ignores that for an item it has
// never seen, which a bomb made and picked up in the same frame is.
static void drop_bomb_at(void* level, float x, float y, bool smallBomb, uint8_t* owner = nullptr, int lvl = 0) {
    if (!level || !g_makeItemVA || !g_addEntityTramp) return;
    int type = ITEMTYPE_BOMB, count = 1;
    void* sp[2] = {nullptr, nullptr};
    make_item_shared(&sp, &level, &x, &y, &type, &count);
    if (!sp[0]) return;
    if (smallBomb) {
        uint8_t* item = static_cast<uint8_t*>(sp[0]);
        item[OFF_ITEM_SMALL] = 1;
        det_setCost(item, nullptr);
        small_bomb_dress(item);
    }
    g_addEntityTramp(level, &sp);
    if (owner && lvl >= 4 && g_invPickUpVA) {
        auto_bomb_add(static_cast<uint8_t*>(sp[0]), sp[1], owner, (GetTickCount() + 400) | 1);
    } else if (owner && smallBomb) {
        auto_bomb_add(static_cast<uint8_t*>(sp[0]), sp[1], owner);
    }
    release_shared_block(sp[1]);
}
// Unit::addStatusEffect(type, frames, shared_ptr<Entity> source) + xmm3 magnitude, thiscall, ret 0x10 (0x3e7f40).
// Called where damage is decided (the host's server game in co-op); the game sends status effects to the others
// in the entity state. STATUS_BURNING 6 (each ignition is 20 frames), STATUS_FAIRY_FIRE 10 (the green glow).
static const int STATUS_BURNING = 6, STATUS_FAIRY_FIRE = 10;
__declspec(naked) static void unit_add_status(void* unit, int type, int frames, float magnitude) {
    __asm {
        push ebp
        mov  ebp, esp
        movss xmm3, dword ptr [ebp+0x14]
        push 0                          // source: empty shared_ptr
        push 0
        push dword ptr [ebp+0x10]
        push dword ptr [ebp+0x0c]
        mov  ecx, dword ptr [ebp+0x08]
        mov  eax, g_base
        add  eax, 0x003e7f40
        call eax
        pop  ebp
        ret
    }
}
// Challenge rule "only bombs do damage": is this damage source a bomb's blast or the bomb itself?
static bool is_bomb_damage(const void* source) {
    if (bomb_blast_entry(source)) return true;
    const uint8_t* p = static_cast<const uint8_t*>(source);
    return p && *reinterpret_cast<const uintptr_t*>(p) == g_base + RVA_PROJECTILE_VTABLE && p[0x1f8] == 14;
}
typedef int (__fastcall *unitHurt_t)(void* self, void* edx, const void* meta);
static unitHurt_t g_unitHurtTramp = nullptr;
static const void* brutalist_pre_hurt(uint8_t* u, const uint8_t* meta, uint8_t* copy);   // Brutalist (below)
static void brutalist_post_hurt(uint8_t* u, const uint8_t* meta, float hp0);
static int __fastcall det_unitHurt(void* self, void* edx, const void* meta) {
    uint8_t* u = static_cast<uint8_t*>(self);
    const float hp0 = *reinterpret_cast<float*>(u + 0x10c);
    const bool target = u[0x160] && u[0x226];       // a real enemy, not a breakable doodad (as the contact fuse)
    // Read the damage's bomb (if any) before the hurt runs: the source may be the bomb itself.
    const uint8_t* m = static_cast<const uint8_t*>(meta);
    const void* source = m ? *reinterpret_cast<void* const*>(m + 0xc) : nullptr;     // DamageEventMeta::source
    const void* bombThrower = bomb_blast_thrower(source);                          // its blast
    if (!bombThrower) bombThrower = bomb_projectile_thrower(source);               // a direct hit
    alignas(4) uint8_t metaCopy[0x20];
    const bool enemy = target && m && !is_player_any(u);
    const void* useMeta = enemy ? brutalist_pre_hurt(u, m, metaCopy) : meta;   // Executioner may raise it
    alignas(4) uint8_t halfCopy[0x20];
    if (m && shadow_ent_is(source)) {          // Party: the shadow's arrows, shots and spells hit for half
        memcpy(halfCopy, useMeta, 0x1c);
        int* d = reinterpret_cast<int*>(halfCopy);
        const int was = *d;
        if (*d > 0) *d = (*d + 1) / 2;
        useMeta = halfCopy;
        logmsg("[brutalist] party: shadow's %d hit %p for %d (was %d)", *reinterpret_cast<const uint8_t*>(
               static_cast<const uint8_t*>(source) + 0x50), u, *d, was);
    }
    // Challenge rule: only bombs (the blast or the bomb itself) hurt enemies.
    alignas(4) uint8_t noDmgCopy[0x20];
    const bool blocked = g_ruleBombsOnly && enemy && hp0 > 0.0f && !is_bomb_damage(source);
    if (g_ruleBombsOnly && enemy && !is_bomb_damage(source)) {
        memcpy(noDmgCopy, useMeta, 0x1c);
        *reinterpret_cast<int*>(noDmgCopy) = 0;
        useMeta = noDmgCopy;
    }
    // Contact Fuse: a level 4 bomb that hits an enemy goes off, also for enemies the per-step check can't see
    // (bosses like the baby dragon aren't in the level's targetable monster list).
    if (enemy && bomb_projectile_thrower(source) && bomber_level_of(bomb_projectile_thrower(source)) >= 4) {
        int* fuse = reinterpret_cast<int*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(source)) + 0x244);
        if (*fuse > 0) { *fuse = 0; logmsg("[bomber] contact fuse: direct hit on %p", u); }
    }
    if (blocked) *reinterpret_cast<float*>(u + 0x10c) = hp0 + 1.0f;   // the game makes every hit at least 1: that 1 is what it takes
    int r = g_unitHurtTramp(self, edx, useMeta);
    if (blocked && *reinterpret_cast<float*>(u + 0x10c) > 0.0f) *reinterpret_cast<float*>(u + 0x10c) = hp0;
    if (enemy) brutalist_post_hurt(u, static_cast<const uint8_t*>(useMeta), hp0);   // Momentum, Sunder
    // Incendiary: the blast sets what it hits burning (the game's own burn, so it looks and spreads as normal fire).
    if (enemy && !u[0xa2] && *reinterpret_cast<float*>(u + 0x10c) > 0.0f) {
        const BombBlast* bb = bomb_blast_entry(source);
        if (bb && bb->spares) { unit_add_status(u, STATUS_BURNING, INCENDIARY_BURN_FRAMES, 0.05f); logmsg("[bomber] incendiary: %p set burning", u); }
    }
    if (!target || u[0xa2] || !meta || is_player_any(u)) return r;
    if (bombThrower && hp0 > 0.0f) bomb_hit_remember(u, bombThrower);
    if (hp0 <= 0.0f || *reinterpret_cast<float*>(u + 0x10c) > 0.0f) return r;
    const void* killer = *reinterpret_cast<void* const*>(m + 0x14);       // DamageEventMeta::instigator
    if (!bombThrower) bombThrower = bomb_fire_thrower(u);                   // burned to death after a bomb
    if (bombThrower) killer = bombThrower;
    const int lvl = bomber_level_of(killer);
    if (lvl <= 0) return r;
    // Respawned enemies (Level::respawnMonsters, Entity::isRespawned +0x1e0) drop no loot, and a bomb dropped
    // for one vanished when picked up, so they drop no bombs either.
    if (u[0x1e0]) { logmsg("[bomber] respawned enemy %p: no bomb drop", u); return r; }
    bool drop = false, smallBomb = true;
    if (bombThrower && lvl >= 2) {
        drop = true;
        smallBomb = !u[0x217] && (rand() % 100) >= 5;                                // 95% small, 5% regular, a boss (Unit::isBoss) always regular
    }
    else drop = (bombThrower || !u[0x217]) && (rand() % 100) < 10;                   // level 1: 10% (a boss only to a bomb)
    if (!drop) return r;
    void* level = *reinterpret_cast<void**>(u + OFF_ENT_LEVEL2);
    float cx = *reinterpret_cast<float*>(u + 0xac) + *reinterpret_cast<float*>(u + 0xc0) * 0.5f;
    float cy = *reinterpret_cast<float*>(u + 0xb0) + *reinterpret_cast<float*>(u + 0xc4) * 0.5f;
    drop_bomb_at(level, cx, cy, smallBomb, static_cast<uint8_t*>(const_cast<void*>(killer)), lvl);
    logmsg("[bomber] %s kill of %p (vtbl rva 0x%x) dropped a %s bomb (level %d)", bombThrower ? "bomb" : "plain", u,
           (unsigned)(*reinterpret_cast<uintptr_t*>(u) - g_base), smallBomb ? "small" : "regular", lvl);
    return r;
}
// Projectile::stepBomb, level 4: on the bomb's first step, double its throw velocity (Entity vx/vy at
// +0xb4/+0xb8); every step, if it overlaps a live enemy, zero its fuse (+0x244) so this step explodes it.
// Projectile+0x2a3 is padding; the ctor hook clears it and it marks "already boosted".
static void* g_projCtorTramp = nullptr;
__declspec(naked) static void det_projCtor() {
    __asm {
        mov  word ptr [ecx+0x2a2], 0     // +0x2a2 small over the net, +0x2a3 contact-fuse boosted
        jmp  dword ptr [g_projCtorTramp]
    }
}
static void* g_stepBombTramp = nullptr;
static uint8_t* volatile g_lastBombProj = nullptr;   // the bomb that stepped last, and when (test harness: goto_bomb)
static volatile DWORD g_lastBombTick = 0;
static void __cdecl bomber_step_bomb(uint8_t* proj) {
    g_lastBombProj = proj; g_lastBombTick = GetTickCount();
    if (proj[0xa2]) return;                                       // the host steers bombs
    if (bomber_level_of(*reinterpret_cast<void**>(proj + 0x2a4)) < 4) return;
    if (proj[0x2a3] != 0xB7) {
        proj[0x2a3] = 0xB7;
        *reinterpret_cast<float*>(proj + 0xb4) *= 2.0f;
        *reinterpret_cast<float*>(proj + 0xb8) *= 2.0f;
        logmsg("[bomber] contact-fuse bomb thrown x2");
    }
    if (*reinterpret_cast<int*>(proj + 0x244) == 0) return;
    uint8_t* level = *reinterpret_cast<uint8_t**>(proj + OFF_ENT_LEVEL2);
    uint8_t** mons = level ? *reinterpret_cast<uint8_t***>(level + 0xfd0) : nullptr;   // vector<shared_ptr<Entity>>*
    if (!mons) return;
    // The bomb's box over this whole step (where it is and where its speed takes it, plus a pixel): stepBomb
    // moves it and its collision bounces it off an enemy (the impact hit) before the next check, so testing
    // only where it is now caught the enemy after it had already bounced away.
    const float vx = *reinterpret_cast<float*>(proj + 0xb4), vy = *reinterpret_cast<float*>(proj + 0xb8);
    const float bx = *reinterpret_cast<float*>(proj + 0xac) + (vx < 0 ? vx : 0) - 1.0f;
    const float by = *reinterpret_cast<float*>(proj + 0xb0) + (vy < 0 ? vy : 0) - 1.0f;
    const float bw = *reinterpret_cast<float*>(proj + 0xc0) + (vx < 0 ? -vx : vx) + 2.0f;
    const float bh = *reinterpret_cast<float*>(proj + 0xc4) + (vy < 0 ? -vy : vy) + 2.0f;
    const int faction = *reinterpret_cast<int*>(proj + 0x158);
    for (uint8_t* it = mons[0]; it && it < mons[1]; it += 8) {
        uint8_t* e = *reinterpret_cast<uint8_t**>(it);
        // Same test as Level::getMonsterClosestTo: a live, targetable unit (+0x160, +0x226; doodads in this
        // list fail it), not dead (+0x148), of another faction (+0x158).
        if (!e || !e[0x160] || !e[0x226] || e[0x148] || *reinterpret_cast<int*>(e + 0x158) == faction) continue;
        const float ex = *reinterpret_cast<float*>(e + 0xac), ey = *reinterpret_cast<float*>(e + 0xb0);
        const float ew = *reinterpret_cast<float*>(e + 0xc0), eh = *reinterpret_cast<float*>(e + 0xc4);
        if (bx < ex + ew && ex < bx + bw && by < ey + eh && ey < by + bh) {
            *reinterpret_cast<int*>(proj + 0x244) = 0;           // fuse out: stepBomb explodes it now
            logmsg("[bomber] contact fuse: enemy %p (vtbl rva 0x%x, faction %d) at %.0f,%.0f %.0fx%.0f; bomb %.0f,%.0f faction %d",
                   e, (unsigned)(*reinterpret_cast<uintptr_t*>(e) - g_base), *reinterpret_cast<int*>(e + 0x158), ex, ey, ew, eh, bx, by, faction);
            return;
        }
    }
}
__declspec(naked) static void det_stepBomb() {
    __asm {
        pushad
        push ecx
        call bomber_step_bomb
        add  esp, 4
        popad
        jmp  dword ptr [g_stepBombTramp]
    }
}
// Item::step (thiscall, no args), after the stock step: a listed small bomb its owner touches goes into the
// owner's bag, under the same rules as Player::doCollision's arrow pickup (not dead +0x148, not held
// +0x256, not in a shop +0x55c). Every item steps, so it returns after one test while the list is empty.
typedef void (__fastcall *itemStep_t)(void* self, void* edx);
static itemStep_t g_itemStepTramp = nullptr;
static void __fastcall det_itemStep(void* self, void* edx) {
    g_itemStepTramp(self, edx);
    if (!g_autoBombCount) return;
    uint8_t* it = static_cast<uint8_t*>(self);
    for (auto& a : g_autoBombs) {
        if (a.item != it) continue;
        uint8_t* o = a.owner;
        if (it[0x148] || !is_player_any(o) || *reinterpret_cast<void**>(o + OFF_ENT_LEVEL2) != *reinterpret_cast<void**>(it + OFF_ENT_LEVEL2)) {
            auto_bomb_clear(a);                                // gone, or its player is gone or elsewhere
            return;
        }
        auto held = [&](size_t off) { uint8_t* c = *reinterpret_cast<uint8_t**>(it + off); return c && *reinterpret_cast<int*>(c + 4) != 0; };
        if (held(0x53c) || held(0x548)) { auto_bomb_clear(a); return; }   // Item::holder / holderEntity: someone has it already
        if (it[0x256] || it[0x55c] || o[0x148] || *reinterpret_cast<float*>(o + 0x10c) <= 0.0f) return;   // Unit::hp (the server's copy of a remote player keeps +0xb80 at 0)
        if (a.bagAt) {                                         // Bomber 4: into the bag once its time comes
            if ((LONG)(GetTickCount() - a.bagAt) < 0) return;
            void* ctrl = a.ctrl;
            if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));   // the by-value pickUp arg
            inv_pickup_item(o + OFF_PLAYER_INVENTORY, it, ctrl);
            logmsg("[bomber] contact fuse: %s bomb %p went to player %p's bag", it[OFF_ITEM_SMALL] ? "small" : "regular", it, o);
            auto_bomb_clear(a);
            return;
        }
        const float ix = *reinterpret_cast<float*>(it + 0xac), iy = *reinterpret_cast<float*>(it + 0xb0);
        const float iw = *reinterpret_cast<float*>(it + 0xc0), ih = *reinterpret_cast<float*>(it + 0xc4);
        const float px = *reinterpret_cast<float*>(o + 0xac), py = *reinterpret_cast<float*>(o + 0xb0);
        const float pw = *reinterpret_cast<float*>(o + 0xc0), ph = *reinterpret_cast<float*>(o + 0xc4);
        if (!(ix < px + pw && px < ix + iw && iy < py + ph && py < iy + ih)) return;
        void* ctrl = a.ctrl;
        if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));   // the by-value pickUp arg
        inv_pickup_item(o + OFF_PLAYER_INVENTORY, it, ctrl);
        logmsg("[bomber] player %p picked up its small bomb %p by touch", o, it);
        auto_bomb_clear(a);
        return;
    }
}
// Small bombs come back to the bow slot. Inventory::dropDecrement (thiscall, out shared_ptr<Item>*, then
// the item by value, ret 0xc) is how Player::stopAttack throws one of a stack: a small bomb thrown from the
// ranged slot (Inventory::currRangeItem +0x340) marks its player, and a small bomb that player picks up
// later while the ranged slot is empty and the bag has no other small bombs is equipped there (det_invPickUp,
// as the stock game does when a thrown boomerang comes back).
static const size_t OFF_INV_CURR_RANGE_ITEM = 0x340;
static const void* g_sbRangedUsers[8];
static int g_sbRangedNext = 0;
static bool sb_ranged_user(const void* player) {
    for (const void* q : g_sbRangedUsers) if (q == player) return true;
    return false;
}
typedef void* (__fastcall *dropDecrement_t)(void* inv, void* edx, void* out, void* itemPtr, void* itemCtrl);
static dropDecrement_t g_dropDecTramp = nullptr;
static void* __fastcall det_dropDecrement(void* inv, void* edx, void* out, void* itemPtr, void* itemCtrl) {
    uint8_t* v = static_cast<uint8_t*>(inv);
    if (is_small_bomb(itemPtr) && *reinterpret_cast<void**>(v + OFF_INV_CURR_RANGE_ITEM) == itemPtr) {
        const void* player = v - OFF_PLAYER_INVENTORY;
        if (!sb_ranged_user(player)) {
            g_sbRangedUsers[g_sbRangedNext] = player;
            g_sbRangedNext = (g_sbRangedNext + 1) % 8;
            logmsg("[woodsman] player %p throws small bombs from the bow slot", player);
        }
    }
    return g_dropDecTramp(inv, edx, out, itemPtr, itemCtrl);
}
static bool bag_has_small_bomb(const uint8_t* player) {
    uint8_t* const* cols = *reinterpret_cast<uint8_t* const* const*>(player + OFF_PLAYER_BAG);
    for (int c = 0; cols && c < 7; c++)
        for (int r = 0; cols[c] && r < 5; r++)
            if (is_small_bomb(*reinterpret_cast<void* const*>(cols[c] + r * 8))) return true;
    return false;
}
// Inventory::equipItem(shared_ptr<Item>, 1), thiscall, ret 0xc: as Projectile::doCollision equips a caught boomerang.
__declspec(naked) static void inv_equip_item_1(void* inv, void* itemPtr, void* itemCtrl) {
    __asm {
        push ebp
        mov  ebp, esp
        push 1
        push dword ptr [ebp+0x10]      // itemCtrl
        push dword ptr [ebp+0x0c]      // itemPtr
        mov  ecx, [ebp+0x08]           // inv (this)
        mov  eax, g_invEquipVA
        call eax
        mov  esp, ebp
        pop  ebp
        ret
    }
}
// det_invPickUp: before the pickup, whether this small bomb should go to the bow slot after it.
static bool sb_should_equip(void* inv, const void* item) {
    const uint8_t* v = static_cast<const uint8_t*>(inv);
    const uint8_t* player = v - OFF_PLAYER_INVENTORY;
    return g_invEquipVA && is_small_bomb(item) && sb_ranged_user(player)
        && !*reinterpret_cast<void* const*>(v + OFF_INV_CURR_RANGE_ITEM) && !bag_has_small_bomb(player);
}
static void sb_equip_after_pickup(void* inv, void* item, void* ctrl) {   // ctrl: a reference that is ours
    const uint8_t* v = static_cast<const uint8_t*>(inv);
    if (*reinterpret_cast<void* const*>(v + OFF_INV_CURR_RANGE_ITEM)) { release_shared_block(ctrl); return; }
    inv_equip_item_1(inv, item, ctrl);                                    // takes our reference
    logmsg("[woodsman] small bomb %p back in player %p's bow slot", item, v - OFF_PLAYER_INVENTORY);
}
static void install_bomber_tree() {
    void** club = reinterpret_cast<void**>(g_base + RVA_CLUB_VTABLE);
    for (int i = 0; i < 5; i++) g_bomberVtbl[i] = club[i - 1];
    g_bomberVtbl[2] = reinterpret_cast<void*>(&bomber_initSkillStrings);
    g_bomberVtbl[3] = reinterpret_cast<void*>(&axe_levelUp);
    const uint8_t hurtPro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};       // push ebx; mov ebx,esp; sub esp,8
    const uint8_t pro[5]     = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    const uint8_t stepPro[6] = {0x8A, 0x91, 0x39, 0x01, 0x00, 0x00};       // mov dl,[ecx+0x139]
    g_unitHurtTramp = reinterpret_cast<unitHurt_t>(install_detour(0x003e6aa0, (void*)&det_unitHurt, 6, hurtPro, 6));
    g_projCtorTramp = install_detour(0x0031ff10, (void*)&det_projCtor, 5, pro, 5);
    g_stepBombTramp = install_detour(0x00332180, (void*)&det_stepBomb, 6, stepPro, 6);
    g_itemStepTramp = reinterpret_cast<itemStep_t>(install_detour(0x0022b6b0, (void*)&det_itemStep, 5, pro, 5));
    g_dropDecTramp = reinterpret_cast<dropDecrement_t>(install_detour(0x0020e4c0, (void*)&det_dropDecrement, 5, pro, 5));
    logmsg("[bomber] item step %s, dropDecrement %s", g_itemStepTramp ? "ok" : "FAILED", g_dropDecTramp ? "ok" : "FAILED");
    const uint8_t getPro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};       // push ebp; mov ebp,esp; and esp,-8
    g_spellGetStateTramp = reinterpret_cast<spellGetState_t>(install_detour(0x003a1190, (void*)&det_spellGetState, 6, getPro, 6));
    g_spellSetStateTramp = reinterpret_cast<spellSetState_t>(install_detour(0x003a18e0, (void*)&det_spellSetState, 5, pro, 5));
    logmsg("[bomber] hurt %d projCtor %d stepBomb %d blast net state %d/%d", !!g_unitHurtTramp, !!g_projCtorTramp,
           !!g_stepBombTramp, !!g_spellGetStateTramp, !!g_spellSetStateTramp);
}

// ---- Brutalist (AffinityType 28) and Scavenger (29), the Woodsman's third and fourth trees ----------
// Built like the Bomber tree (AffinityClub's layout, a copy of its vtable with initSkillStrings and levelUp
// replaced); the perks read the level straight off the player.
//   Brutalist (4 levels)
//     1 Momentum     each attack that hits makes the next one faster (+MOMENTUM_IAS attack speed a stack,
//                    up to 3). One miss is forgiven, a second in a row ends the streak, and it fades
//                    after 5 s without a hit. Rides on Player::increasedAttackSpeed (+0x940), which
//                    Player::attack copies to the weapon when a swing starts (frame times x (1 - ias)).
//     2 Sunder       each hit lowers the enemy's defense (Unit+0x21c, an int; below 0 it adds damage) by
//                    10% of the damage dealt, for 5 s. Stacks without limit; a hit never refreshes an older
//                    stack. Host side (where enemies take damage).
//     3 Executioner  +20% damage against enemies under 30% health.
//     4 Party        the game's own switched-off afterimage (Player+0xb80, never set by the game): a shadow
//                    copy trails you and repeats your attacks.
//   Scavenger (3 levels)
//     1 Hearthside   resting at a bonfire heals 5 more (the moment Player+0xc94 "rested here" is set)
//     2 Lockpick     locked doors open without a key: Player::haveBossKey answers yes, and
//                    Player::removeBossKey keeps the key you hold. Chests check the key elsewhere.
//     3 Recycler     a weapon or armor the anvil (GOD_EQUIP) or The Deranged (GOD_CHAOS) accepts pays the
//                    team 1-4 gold if anyone has Scavenger 3, wherever they are. Host side, like the shrine. Each food eaten
//                    also heals 4 more (scavenger_food_heal).
static const int AFFINITY_BRUTALIST = 28;
static const int AFFINITY_SCAVENGER = 29;
static const float MOMENTUM_IAS = 0.08f;
static const int   MOMENTUM_MAX = 3;
static const DWORD MOMENTUM_FADE_MS = 5000;
static const DWORD SUNDER_MS = 5000;
static const int   SCAVENGER_BONFIRE_HEAL = 5;   // Hearthside: extra healing when resting at a bonfire
static const int   SCAVENGER_FOOD_HEAL = 4;      // Recycler: extra healing for each food eaten
static const int   RECYCLE_GOLD_MIN = 1, RECYCLE_GOLD_MAX = 4;   // a gold pickup of 1-4, dropped at the shrine
static void* g_brutalistVtbl[5];
static void* g_scavengerVtbl[5];
static const char* const kBrutalistNames[4] = { "Momentum", "Sunder", "Executioner", "Party" };
static const char* const kBrutalistDescs[4] = {
    "Each hit in a row makes your next attack faster, up to 3 times. One miss is forgiven. Fades after 5 seconds.",
    "Your hits lower the enemy's defense by a tenth of the damage dealt for 5 seconds. Stacks without limit.",
    "Deal 20% more damage to enemies below 30% health.",
    "A shadow of yourself follows you and copies your attacks.",
};
static const char* const kScavengerNames[4] = { "Hearthside", "Lockpick", "Recycler", "" };
static const char* const kScavengerDescs[4] = {
    "Resting at a bonfire heals you 5 more.",
    "Locked doors open for you without a key.",
    "Weapons and armor given to the anvil or The Deranged give you a bit of gold. Food heals you 4 more.",
    "",
};
static void __fastcall woods_initSkillStrings(uint8_t* self, void*) {
    g_clubInitStrings(self, nullptr);                 // allocates the name + 4 names/descriptions
    const bool brut = *reinterpret_cast<int*>(self + 4) == AFFINITY_BRUTALIST;
    // Scavenger has 3 levels. Affinity::maxLevel (+0x2c) is set to 3 only now: Club's string setup
    // assumes 4 levels and corrupts the heap when the tree is built with 3.
    if (!brut) *reinterpret_cast<int*>(self + 0x2c) = 3;
    strAssign_t assign = reinterpret_cast<strAssign_t>(g_base + RVA_STRING_ASSIGN);
    const char* name = brut ? "Brutalist" : "Scavenger";
    assign(self + 0xc, nullptr, name, strlen(name));
    for (int v = 0; v < 2; ++v) {
        const char* const* txt = v ? (brut ? kBrutalistDescs : kScavengerDescs) : (brut ? kBrutalistNames : kScavengerNames);
        uint8_t* b = *reinterpret_cast<uint8_t**>(self + (v ? 0x40 : 0x34));
        uint8_t* e = *reinterpret_cast<uint8_t**>(self + (v ? 0x44 : 0x38));
        for (int i = 0; b && i < 4 && b + (i + 1) * 0x18 <= e; ++i) assign(b + i * 0x18, nullptr, txt[i], strlen(txt[i]));
    }
}
static uint8_t* make_woods_affinity(int type) {
    void** vt = type == AFFINITY_BRUTALIST ? g_brutalistVtbl : g_scavengerVtbl;
    if (!vt[1] || !g_opnew) return nullptr;
    uint8_t* a = static_cast<uint8_t*>(g_opnew(0x1e8));
    if (!a) return nullptr;
    reinterpret_cast<affCtor_t>(g_base + RVA_AFFINITY_CTOR)(a, nullptr, type, 4);   // 4 even for Scavenger: see woods_initSkillStrings
    *reinterpret_cast<void***>(a) = &vt[1];
    // Stand-in icons: Berserk's for Brutalist, Alchemy's for Scavenger.
    reinterpret_cast<spriteSetFrame_t>(g_base + RVA_SPRITE_SET_FRAME)(a + 0x4c, nullptr, type == AFFINITY_BRUTALIST ? 0x12 : 0x08);
    return a;
}

// -- Momentum: per-player streak state --
struct MomentumState { void* player; int stacks; int misses; bool hit; bool prevSwing; DWORD lastHit; float applied; int synced; DWORD syncedAt; };
static MomentumState g_momentum[8];
static MomentumState* momentum_for(void* player) {
    for (auto& m : g_momentum) if (m.player == player) return &m;
    for (auto& m : g_momentum) if (!m.player) { m = {}; m.player = player; return &m; }
    MomentumState* m = &g_momentum[(reinterpret_cast<uintptr_t>(player) >> 4) & 7];
    *m = {}; m->player = player;
    return m;
}
// A Momentum count came from the server in the last second (a remote player whose Brutalist level this game
// may not know: momentum_state_in).
static bool momentum_synced_lately(const void* player) {
    for (auto& m : g_momentum) if (m.player == player) return m.syncedAt && GetTickCount() - m.syncedAt < 1000;
    return false;
}
// Player::updateStats does not rebuild +0x940 (attack speed) from scratch: it keeps what is there.
// So the Momentum bonus comes off just before it runs and goes back on once right after (adding it
// again on top stacked +0.24 a rebuild that never faded). Stats change rarely, not every frame, so
// the per-frame part is woodsman_tick below.
static float woodsman_stats_pre(uint8_t* p) {
    for (auto& m : g_momentum) if (m.player == p && m.applied != 0.0f) {
        *reinterpret_cast<float*>(p + 0x940) -= m.applied;
        return m.applied;
    }
    return 0.0f;
}
static void woodsman_stats(uint8_t* p, float lifted) {
    if (lifted == 0.0f) return;
    *reinterpret_cast<float*>(p + 0x940) += lifted;                // put the Momentum bonus back on
    logmsg("[brutalist] momentum bonus %.2f kept through a stats rebuild: ias %.2f player=%p", lifted, *reinterpret_cast<float*>(p + 0x940), p);
}
// Every frame, for every player: the afterimage switch, the Momentum streak (an attack ends when the
// weapon's swinging flag drops), and its attack-speed bonus applied as a change to +0x940.
// -- Party: a shadow copy that replays you, CLONE_DELAY frames late --
// The game's cut prototype (Player::afterimages, +0xb80) draws the shadow from Player::afterImageFrames
// (+0x7860, vector<Sprite>, a sprite snapshot pushed by pushShadowCloneSprite, trimmed to afterimages*40,
// index 0 the oldest). Stock only pushes on frames you move, so the shadow trailed you like a pet; now it
// pushes every frame, so it walks your exact path 40 frames behind. Its weapons were copies of yours that
// swung the moment you did and were wiped when your swing ended; both of its clone loops (Player::attack,
// Player::step) are skipped and the copies are made here instead. At your startSwing (Player::attack's
// call, 0x2d3ae2) the weapon is copied with its swing arguments, and CLONE_DELAY frames later the copy is
// added to the level at the shadow's spot and swung the same way. The copy constructor can't put the copy
// in your weapon list (see the setParent patch below), and only listed weapons get their hit shapes built
// each frame (Unit::updateWeaponChildren -> Weapon::resetScriptOrigin), which is why the shadow's swings
// never hit: Weapon::setParent is called again once the copy is owned. Its swing is stepped here each frame
// (Weapon::stepSwing, as Player::step does for its own weapons). Shadow hits do half damage (stock).
// Being parented to you, its weapon is laid out from your position, so for those calls your position is
// swapped for the shadow's (clone_origin_begin): the swing comes off its body and a thrown axe flies home to
// it. Your button presses during the swing (holding and letting go of a charge) and your throw's aim are
// recorded and replayed on its copy at the same point of its swing, and its axe's catch only ends its own
// swing (stock it cancelled your attack and took your weapon, so your axe never came back). The axe charge
// itself (set just after startSwing) is copied over when yours starts, and letting go of a bow or a bomb
// (Weapon::stopSwing) is replayed too, so the shadow fires and throws its own; its small bombs stay small.
static const int CLONE_DELAY = 40;
static const uintptr_t RVA_WEAPON_START_SWING = 0x003f25f0;   // Weapon::startSwing(a, b, faction) + xmm2, ret 0xc
static const uintptr_t RVA_WEAPON_COPY_SHARED = 0x00305d00;   // make_shared<Weapon>(Weapon&): ecx = &result, edx = src
static const uintptr_t RVA_WEAPON_SET_CLONE   = 0x003f58c0;   // Weapon::setClone() (shadow = 1)
static const uintptr_t RVA_WEAPON_SET_PARENT  = 0x003f3a50;   // Weapon::setParent(shared_ptr<Unit>) by value, ret 8
static const uintptr_t RVA_WEAPON_SET_POS     = 0x003f3d30;   // Weapon::setPosition(const Vector2f&), ret 4
static const uintptr_t RVA_SPRITE_GET_POS     = 0x003b9de0;   // Sprite::getPosition(Vector2f* out), ret 4
static const uintptr_t RVA_WEAPON_STEP_SWING  = 0x003ef970;   // Weapon::stepSwing(bool facingLeft, bool), ret 8
typedef void (__thiscall *weaponStepSwing_t)(void* self, int facingLeft, int b);
typedef void (__fastcall *weaponCopy_t)(void* result, void* src);
typedef void (__thiscall *weaponNoArg_t)(void* self);
typedef void (__thiscall *weaponSetParent_t)(void* self, void* ptr, void* ctrl);
typedef void (__thiscall *weaponSetPos_t)(void* self, const float* v);
typedef float* (__thiscall *spriteGetPos_t)(void* self, float* out);
struct CloneSwing { uint8_t* player; void* sp[2]; int due; int a, b, c; float f; bool started; int age; bool swung; float x, y; bool thrown;
    // Your swing as it plays out, to replay on the shadow's copy: your charge is held and let go by your
    // button, which only reaches your own weapon (Weapon::canActivateWand +0x224 and chargingAttack +0x28c,
    // per frame from your startSwing), and a throw's aim byte (+0x2a7, see axe_latch_aim).
    uint8_t* orig; int rec, hn, aim; uint8_t h224[256], h28c[256];
    // Your weapon's aim angle (+0x2d0) each frame: the game turns only the aim of the weapon you hold, from
    // your up/down keys, so the shadow's bow never aimed. Replayed on the copy at the same point.
    float h2d0[256];
    // Your weapon's charge timer (+0x294) each frame. A rod fires on let-go only with the timer at 14+, and in
    // the server's game a remote player's rod tops out at exactly 14, so the copy counting on its own was a frame
    // short or not depending on timing (the shadow's rod shot came and went in co-op). It never falls behind yours.
    int h294[256];
    // An axe's charge is switched on by Player::attack just after startSwing (axe_charge_apply), so the copy
    // made at startSwing never had it: the charge flag, its hold keyframe (+0x290) and head start (+0x294)
    // are taken from your weapon the first frame it charges and put on the copy at the same point.
    bool capSet, capApplied; int cap290, cap294;
    // Bows and bombs fire when you let go (Player::stopAttack -> Weapon::stopSwing): the frame of your
    // swing that happened on, replayed on the copy. smallBomb: the bomb you wound up was a small one.
    int stopAt; bool stopped, smallBomb; uint8_t prevCharge;
    // Holy light (Divine Weapon): the frame of your swing it came out on and your weapon speed then.
    int holyAt; bool holyDone; float holySpeed;
    // The level you swung on, and the level load count then. A level change (stairs, the campfire) drops the
    // swing: its copy belongs to the old level, and 40 frames of replay carried it into the new one at your old
    // spot, still pointing into the freed old level (2026-11-16: a client crashed entering the campfire, and
    // the host's heap was corrupted). The count also catches a new level made at the old one's address.
    void* level; long epoch; };
static thread_local CloneSwing g_clones[16];
static volatile long g_levelEpoch = 0;   // GameEngine::loadNextLevel calls, in either game
static thread_local int g_cloneFrame = 0;
static int g_shadowThrows = 0;   // shadow throws seen in this game (the test harness reads it)
static uintptr_t g_startSwingVA = 0;
__declspec(naked) static void call_start_swing(void* w, int a, int b, int c, float f) {
    __asm {
        push ebp
        mov  ebp, esp
        movss xmm2, dword ptr [ebp+0x18]
        push dword ptr [ebp+0x14]
        push dword ptr [ebp+0x10]
        push dword ptr [ebp+0x0c]
        mov  ecx, dword ptr [ebp+0x08]
        call dword ptr [g_startSwingVA]
        pop  ebp
        ret
    }
}
// The shadow's spot: the oldest snapshot's position plus half your size (as Player::step placed its weapons).
static bool clone_spot(const uint8_t* p, float* pos, uint8_t* flip) {
    uint8_t* fb = *reinterpret_cast<uint8_t* const*>(p + 0x7860);
    uint8_t* fe = *reinterpret_cast<uint8_t* const*>(p + 0x7864);
    if (!fb || fe <= fb) return false;
    reinterpret_cast<spriteGetPos_t>(g_base + RVA_SPRITE_GET_POS)(fb, pos);
    pos[0] += *reinterpret_cast<const float*>(p + 0xc0) * 0.5f;
    pos[1] += *reinterpret_cast<const float*>(p + 0xc4) * 0.5f;
    if (flip) *flip = fb[0xa8];
    return true;
}
// Where the shadow stands, in your own position terms (Entity +0xac/+0xb0). Your position is kept every frame
// (woodsman_tick), and the shadow is where you were as many frames ago as the game has snapshots to draw it
// from (index 0 of afterImageFrames; a new level clears them). Sprite positions can't be used for this: a
// flipped sprite's position is shifted by its width, so turning around moved the shadow's spot.
// Bear's Stomp / Eagle's Rise in co-op: the flags (+0x990, +0x999) are only on a player's own copy, which only
// shows things (+0xa2), and the server's copy, where hits are decided, never gets them, so in co-op a client's
// stomp and rise hurt nothing (also unmodded). A client's own player goes to the server in
// Player::serializeClientSide, which sends the current spell index (+0x8a0) as a full 32 bits: bit 30 of it now
// says "stomping or rising" (xor, so -1 for no spell survives), and the server takes it off again before
// Player::deserializeServerSide uses the index (body_send_skill / body_recv_skill). The server's game uses it for
// that player's body hits (own_body_hits) and its shadow's (the trail, bit 4). An unmodded host just ignores the
// odd index for that packet (Player::setCurrSkill checks its range).
struct BodySync { const uint8_t* p; bool on; DWORD at; };
static BodySync g_bodySync[16];
static bool body_synced(const uint8_t* p) {
    for (auto& b : g_bodySync) if (b.p == p) return b.on && GetTickCount() - b.at < 1000;
    return false;
}
static void body_sync_note(const uint8_t* p, bool on) {
    BodySync* s = nullptr;
    for (auto& b : g_bodySync) if (b.p == p) { s = &b; break; }
    if (!s && !on) return;
    if (!s) for (auto& b : g_bodySync) if (!b.p || GetTickCount() - b.at > 5000) { b = BodySync{ p, false, 0 }; s = &b; break; }
    if (!s) return;
    if (s->on != on) logmsg("[brutalist] body sync: player %p %s", p, on ? "stomping/rising" : "done");
    s->on = on; s->at = GetTickCount();
}
// serializeClientSide at 0x2ebc22: `push dword ptr [edi+0x8a0]` (edi = the player) becomes a call here, which
// leaves the index on the stack in its place, with bit 30 flipped while stomping or rising.
__declspec(naked) static void body_send_skill() {
    __asm {
        mov  dword ptr [g_bodyOwnSent], edi
        mov  eax, dword ptr [edi + 0x8a0]
        cmp  byte ptr [edi + 0x990], 0
        jne  body
        cmp  byte ptr [edi + 0x999], 0
        je   done
    body:
        xor  eax, 0x40000000
    done:
        xchg eax, dword ptr [esp]          // the index where the push put it; eax = our return address
        jmp  eax
    }
}
static void __cdecl body_recv_note(const uint8_t* p, uint32_t raw) {
    if (is_player_any(p)) body_sync_note(p, (((raw >> 30) ^ (raw >> 31)) & 1) != 0);
}
// deserializeServerSide at 0x2ec517: `mov eax,[ebp-0x1c]` (the index read) + `cmp eax,[edi+0x8a0]` becomes a
// call here: note the bit, take it off, and compare as before (the je after it reads these flags).
__declspec(naked) static void body_recv_skill() {
    __asm {
        mov  eax, dword ptr [ebp - 0x1c]
        pushad
        push eax
        push edi
        call body_recv_note
        add  esp, 8
        popad
        mov  ecx, eax
        shr  ecx, 1
        xor  ecx, eax
        and  ecx, 0x40000000               // bit 30 ^ bit 31, at bit 30
        xor  eax, ecx
        mov  dword ptr [ebp - 0x1c], eax
        cmp  eax, dword ptr [edi + 0x8a0]
        ret
    }
}
// act: your Bear's Stomp (+0x990, bit 1) and Eagle's Rise (+0x999, bit 2) that frame, or (bit 4) either one as
// synced from your own game (see above), for the shadow's body hits.
struct CloneTrail { const uint8_t* p; float pos[64][2]; uint8_t act[64]; int head, n; };
static thread_local CloneTrail g_trails[8];
static void clone_trail_push(const uint8_t* p) {
    CloneTrail* t = nullptr;
    for (auto& tr : g_trails) if (tr.p == p) { t = &tr; break; }
    if (!t) for (auto& tr : g_trails) if (!tr.p || !is_player_any(const_cast<uint8_t*>(tr.p))) { tr = CloneTrail{}; tr.p = p; t = &tr; break; }
    if (!t) return;
    t->pos[t->head][0] = *reinterpret_cast<const float*>(p + 0xac);
    t->pos[t->head][1] = *reinterpret_cast<const float*>(p + 0xb0);
    t->act[t->head] = (p[0x990] ? 1 : 0) | (p[0x999] ? 2 : 0);
    if (!t->act[t->head] && !p[0xa2] && body_synced(p)) t->act[t->head] = 4;
    t->head = (t->head + 1) % 64;
    if (t->n < 64) ++t->n;
}
static bool clone_body(const uint8_t* p, float* pos, uint8_t* act = nullptr) {
    uint8_t* fb = *reinterpret_cast<uint8_t* const*>(p + 0x7860);
    uint8_t* fe = *reinterpret_cast<uint8_t* const*>(p + 0x7864);
    const int frames = (fb && fe > fb) ? (int)((fe - fb) / 0x194) : 0;
    for (auto& t : g_trails) {
        if (t.p != p || !t.n || !frames) continue;
        const int k = t.n < frames ? t.n : frames;            // k-1 frames before the newest
        const int i = ((t.head - k) % 64 + 64) % 64;
        pos[0] = t.pos[i][0]; pos[1] = t.pos[i][1];
        if (act) *act = t.act[i];
        return true;
    }
    return false;
}
static CloneSwing* clone_of(const uint8_t* w) {
    if (!w || !w[0x29c]) return nullptr;                                     // Weapon::shadow
    for (auto& c : g_clones) if (c.player && c.sp[0] == w) return &c;
    return nullptr;
}
// Weapon::resetScriptOrigin lays a weapon's box and sprite out from its parent's position, and a thrown one
// homes back to it. The shadow's weapons are parented to you (so they're in your weapon list and hit), so for
// the length of that call your position is swapped for the shadow's: its swings come off its body and its
// thrown axe flies back to it.
struct CloneOriginSwap { uint8_t* p; float x, y; };
static thread_local CloneOriginSwap g_cloneSwapNow = { nullptr, 0, 0 };   // the swap in effect (for the catch log)
static CloneOriginSwap clone_origin_begin(const uint8_t* w) {
    CloneOriginSwap s{ nullptr, 0, 0 };
    if (g_cloneSwapNow.p) return s;              // already swapped (resetScriptOrigin inside stepSwing)
    CloneSwing* c = clone_of(w);
    float body[2];
    if (!c || *reinterpret_cast<uint8_t* const*>(w + 0x248) != c->player || !clone_body(c->player, body)) return s;
    s.p = c->player;
    s.x = *reinterpret_cast<float*>(s.p + 0xac); s.y = *reinterpret_cast<float*>(s.p + 0xb0);
    *reinterpret_cast<float*>(s.p + 0xac) = body[0]; *reinterpret_cast<float*>(s.p + 0xb0) = body[1];
    g_cloneSwapNow = s;
    return s;
}
static void clone_origin_end(const CloneOriginSwap& s) {
    if (!s.p) return;
    *reinterpret_cast<float*>(s.p + 0xac) = s.x; *reinterpret_cast<float*>(s.p + 0xb0) = s.y;
    g_cloneSwapNow.p = nullptr;
}
// Weapon::endDaggerThrow (the catch) cancels the parent's attack and hands it the weapon back
// (Player::cancelAttack, Player::nullifyWeapon). For the shadow's axe that was you, which broke your own
// thrown axe's return. A shadow weapon's catch ends its flight and its swing (as cancelAttack does yours;
// a swing still under way with the throw flag would throw again), and clone_tick drops it.
// Weapon::doCollision also catches a returning weapon that touches its parent, which for the shadow's axe is
// you, wherever the shadow is: that catch is ignored, and the shadow's axe is caught only when it reaches the
// shadow (the proximity catch in Weapon::resetScriptOrigin, run with the shadow's position swapped in).
static thread_local int g_inResetOrigin = 0;
typedef void (__fastcall *endDaggerThrow_t)(void* self, void* edx);
static endDaggerThrow_t g_endThrowTramp = nullptr;
static void __fastcall det_endDaggerThrow(void* self, void* edx) {
    uint8_t* w = static_cast<uint8_t*>(self);
    if (w[0x29c]) {
        if (!g_inResetOrigin) return;                            // touched you, not the shadow: keep flying
        uint8_t* p = *reinterpret_cast<uint8_t**>(w + 0x248);
        float bd[2] = { 0, 0 };
        if (is_player_any(p)) clone_body(p, bd);
        logmsg("[brutalist] party: frame %d shadow caught its thrown weapon at %.0f,%.0f (shadow at %.0f,%.0f, you at %.0f,%.0f)", g_cloneFrame,
               *reinterpret_cast<float*>(w + 0x344), *reinterpret_cast<float*>(w + 0x348), bd[0], bd[1],
               g_cloneSwapNow.p == p ? g_cloneSwapNow.x : 0.f, g_cloneSwapNow.p == p ? g_cloneSwapNow.y : 0.f);
        w[0x2a6] = 0; w[0x2a5] = 0; w[0x269] = 0;                // thrown, doDaggerThrow, swinging
        return;
    }
    g_endThrowTramp(self, edx);
    // In co-op a player's copy on another game (and the host's own player in its local game) swings by the
    // server's updates, and its swing can still be running when the axe comes back: with the throw flag still
    // set, the swing threw it again (a full charge threw three times, slowing you each time). Caught means
    // this swing's throw is done.
    if (w[0x269] && w[0x2a5]) {
        w[0x2a5] = 0;
        logmsg("[axe] caught mid-swing: no second throw (weapon %p)", w);
    }
}
static void clone_free(CloneSwing& c) {
    if (c.sp[0] && c.started) static_cast<uint8_t*>(c.sp[0])[0x148] = 1;   // Entity::die: the level drops it
    release_shared_block(c.sp[1]);
    c = CloneSwing{};
}
static void __cdecl clone_record(uint8_t* w, int a, int b, int c, float f) {
    uint8_t* p = *reinterpret_cast<uint8_t**>(w + 0x248);                   // Weapon::parent
    if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0) return;
    CloneSwing* slot = nullptr;
    for (auto& cs : g_clones) if (!cs.player) { slot = &cs; break; }
    if (!slot) return;
    void* sp[2] = {nullptr, nullptr};
    reinterpret_cast<weaponCopy_t>(g_base + RVA_WEAPON_COPY_SHARED)(sp, w);
    if (!sp[0]) return;
    float x = *reinterpret_cast<float*>(p + 0xac), y = *reinterpret_cast<float*>(p + 0xb0);   // for the log
    *slot = CloneSwing{ p, { sp[0], sp[1] }, g_cloneFrame + CLONE_DELAY, a, b, c, f, false, 0, false, x, y };
    slot->orig = w; slot->rec = g_cloneFrame; slot->hn = 0; slot->aim = -1; slot->stopAt = -1; slot->holyAt = -1;
    slot->smallBomb = is_small_bomb(*reinterpret_cast<void**>(p + 0x76c0));    // Player::currWeaponItem
    slot->level = *reinterpret_cast<void**>(p + OFF_ENT_LEVEL2);
    slot->epoch = g_levelEpoch;
    // Weapon +0x350 lets a weapon run its effect cues (Weapon::stepEffectCues: a rod's shot, a wand's cast). In
    // co-op the copy constructor leaves it 0, so in the server's game the shadow's rod never fired. Where hits are
    // decided (your weapon isn't display-only) the copy takes yours.
    if (!w[0xa2]) static_cast<uint8_t*>(sp[0])[0x350] = w[0x350];
}
// Player::stopAttack lets go of your current weapon (a bow fires, a bomb is thrown) with Weapon::stopSwing,
// and then did the same for the shadow's weapons in its clone list, which is no longer used. Note when it
// happened to a weapon a shadow is copying, to do it to the copy that many frames into its own swing.
typedef void (__fastcall *weaponStopSwing_t)(void* self, void* edx);
static weaponStopSwing_t g_stopSwingTramp = nullptr;
static void __fastcall det_stopSwing(void* self, void* edx) {
    for (auto& c : g_clones)
        if (c.player && c.orig == self && c.stopAt < 0) c.stopAt = g_cloneFrame - c.rec;
    g_stopSwingTramp(self, edx);
}
// Holy light: Player::onWeaponJustStartedLastDmgFrame (0x303c50; thiscall, xmm1 = weapon speed, plain ret),
// run by Player::step for your current weapon only. With a Divine Weapon charge (status effect 0x1c) it uses
// one and fires a sword-laser projectile (type 0x12) from the weapon. When yours fires, the frame is noted, and
// the shadow does it the same number of frames into its swing: the call is repeated with its weapon as your
// current one, facing its way, from its spot, and as the server's copy of a remote player (serverSide +0xa3
// with serverPreparedDivineWeapon +0x7960), which fires without using a charge. All of it is put back after.
static void* g_lastDmgTramp = nullptr;
static float g_ldXmm1 = 0;
static thread_local int g_holyReplay = 0;
typedef void* (__thiscall *getStatus_t)(void* unit, int type);
static void __cdecl holy_note(uint8_t* p, float speed) {
    if (g_holyReplay || !is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0) return;
    uint8_t* w = *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    if (!w || p[0x808] || !*reinterpret_cast<int*>(p + 0xa08)) return;     // isSkeleton, no Divine Weapon
    const uint8_t* script = *reinterpret_cast<uint8_t**>(w + 0x318);
    if (!script || script[0x95]) return;                                   // bows don't
    const bool charged = reinterpret_cast<getStatus_t>(g_base + 0x003e8460)(p, 0x1c) != nullptr;
    if (!charged && !(p[0xa3] && p[0x7960])) return;
    for (auto& c : g_clones)
        if (c.player == p && c.orig == w && c.holyAt < 0) {
            c.holyAt = g_cloneFrame - c.rec; c.holySpeed = speed;
            logmsg("[brutalist] party: holy light from your swing %d frames in", c.holyAt);
        }
}
__declspec(naked) static void det_lastDmgFrame() {
    __asm {
        movss dword ptr [g_ldXmm1], xmm1
        pushad
        push dword ptr [g_ldXmm1]
        push ecx
        call holy_note
        add  esp, 8
        popad
        movss xmm1, dword ptr [g_ldXmm1]
        jmp  dword ptr [g_lastDmgTramp]
    }
}
__declspec(naked) static void call_last_dmg(uint8_t* p, float speed) {
    __asm {
        push ebp
        mov  ebp, esp
        movss xmm1, dword ptr [ebp+0xc]
        mov  ecx, dword ptr [ebp+8]
        call dword ptr [g_lastDmgTramp]
        pop  ebp
        ret
    }
}
static void holy_replay(CloneSwing& c, uint8_t* w) {
    uint8_t* p = c.player;
    uint8_t** cw = reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    uint8_t* const was = *cw;
    const uint8_t a3 = p[0xa3], prep = p[0x7960], face = p[0x225];
    *cw = w; p[0xa3] = 1; p[0x7960] = 1; p[0x225] = w[0x268];
    CloneOriginSwap s = clone_origin_begin(w);
    ++g_shadowActing; ++g_holyReplay;
    call_last_dmg(p, c.holySpeed);
    --g_holyReplay; --g_shadowActing;
    clone_origin_end(s);
    *cw = was; p[0xa3] = a3; p[0x7960] = prep; p[0x225] = face;
    logmsg("[brutalist] party: frame %d shadow's holy light (%d frames in)", g_cloneFrame, c.age);
}
// Bear's Stomp: Player::stopBearStomp(bool landed) (0x301220, thiscall, ret 4) makes the landing shockwave
// (SpellEntity SPELL_BEAR_STOMP, 80x80 at your feet), dust and a sound, and clears the stomp (+0x990) and the
// set of enemies its fall already hit (+0x78fc). A landing is noted and replayed from the shadow's spot 40
// frames later: the stomp flag, the net effect toggle (+0xc99) and that set are kept out of it (an empty
// stand-in set is swapped in), so nothing of yours changes.
// The screen shake and the sound are NetEvents it makes only where hits are decided (not +0xa2), and a client's
// own stomp never lands in the server's game (that copy never has the flag), so in co-op nobody got either, the
// host included (checked in the base game: coop/vanilla_stomp_*, with the probe build). Your own landing is run
// as a deciding copy in your own game (a display-only one), so both play at once, for you only (the flag toggle
// +0xc99 is kept as it was).
typedef void (__fastcall *bearStomp_t)(void* p, void* edx, int landed);
static bearStomp_t g_stompTramp = nullptr;
struct StompReplay { uint8_t* p; int due; };
static thread_local StompReplay g_stomps[8];
static thread_local int g_stompReplay = 0;
struct TreeHead { void* l; void* par; void* r; uint8_t color, isnil, pad[2]; void* val[2]; };
static thread_local TreeHead g_emptyHead;
static void __fastcall det_stopBearStomp(void* self, void* edx, int landed) {
    uint8_t* p = static_cast<uint8_t*>(self);
    if (!g_stompReplay && (landed & 0xff) && p[0x990] && is_player_any(p) && *reinterpret_cast<int*>(p + 0xb80) > 0)
        for (auto& st : g_stomps)
            if (!st.p) { st = StompReplay{ p, g_cloneFrame + CLONE_DELAY }; logmsg("[brutalist] party: your stomp landed"); break; }
    if (!g_stompReplay && (landed & 0xff) && p[0xa2] && p == g_bodyOwnSent) {
        const uint8_t net = p[0xc99], a2 = p[0xa2];
        p[0xa2] = 0;
        g_stompTramp(self, edx, landed);
        p[0xa2] = a2; p[0xc99] = net;
        logmsg("[brutalist] stomp: your landing shake and sound");
        return;
    }
    g_stompTramp(self, edx, landed);
}
// Bear's Stomp and Eagle's Rise hurt with your body: while either is on (+0x990, +0x999), Player::doCollision
// hurts each enemy you touch once (the set at +0x78fc, cleared when it ends) for 3 x +0x90c, rounded at random,
// -2..+2, at least 1, with you as the source. The shadow has no body, so it does the same by hand: on the frames
// it replays one of yours, any enemy that overlaps your box at its spot is hurt once, for half. As in the game,
// only where hits are decided (not in a game that only shows that player, +0xa2).
struct ShadowBodyHits { const uint8_t* p; uint8_t* hit[24]; int n; uint8_t prev; };
static thread_local ShadowBodyHits g_bodyHits[8];
static int body_hit_damage(const uint8_t* p) {
    const float s = *reinterpret_cast<const float*>(p + 0x90c) * 3.0f;
    int d = (int)s;
    if (s - (float)d > (float)rand() / (RAND_MAX + 1.0f)) ++d;
    d += rand() % 5 - 2;
    return d < 1 ? 1 : d;
}
static const char* body_act_name(uint8_t act) { return (act & 1) ? "stomp" : (act & 2) ? "rise" : "stomp/rise"; }
// Hurts each enemy that overlaps the player's box at pos and isn't in h yet, once (for half if half).
static void body_hit_enemies(uint8_t* p, const float* pos, uint8_t act, bool half, ShadowBodyHits* h, const char* who) {
    uint8_t* level = *reinterpret_cast<uint8_t**>(p + OFF_ENT_LEVEL2);
    uint8_t** mons = level ? *reinterpret_cast<uint8_t***>(level + 0xfd0) : nullptr;
    if (p[0xa2] || !mons) return;
    const float w = *reinterpret_cast<float*>(p + 0xc0), ht = *reinterpret_cast<float*>(p + 0xc4);
    const float bx = pos[0] - 1.0f, by = pos[1] - 1.0f, bw = w + 2.0f, bh = ht + (((act & 2) && !(act & 1)) ? 2.0f : 6.0f);
    const int faction = *reinterpret_cast<int*>(p + 0x158);
    uint8_t* hit[16]; int n = 0;
    for (uint8_t* it = mons[0]; it && it < mons[1] && n < 16; it += 8) {
        uint8_t* e = *reinterpret_cast<uint8_t**>(it);
        if (!e || !e[0x160] || !e[0x226] || e[0x148] || *reinterpret_cast<float*>(e + 0x10c) <= 0.0f) continue;
        if (*reinterpret_cast<int*>(e + 0x158) == faction) continue;
        bool done = false;
        for (int k = 0; k < h->n; k++) if (h->hit[k] == e) done = true;
        if (done || h->n >= 24) continue;
        const float ex = *reinterpret_cast<float*>(e + 0xac), ey = *reinterpret_cast<float*>(e + 0xb0);
        const float ew = *reinterpret_cast<float*>(e + 0xc0), eh = *reinterpret_cast<float*>(e + 0xc4);
        if (ex < bx + bw && ex + ew > bx && ey < by + bh && ey + eh > by) { hit[n++] = e; h->hit[h->n++] = e; }
    }
    for (int i = 0; i < n; i++) {        // collected first: a death can change the monster list
        alignas(4) uint8_t meta[0x1c] = {};
        const int full = body_hit_damage(p);
        const int dmg = half ? (full + 1) / 2 : full;
        *reinterpret_cast<int*>(meta) = dmg;
        *reinterpret_cast<uint8_t**>(meta + 0xc) = p;                                      // the source: you
        *reinterpret_cast<void**>(meta + 0x10) = *reinterpret_cast<void**>(p + 0xc);
        reinterpret_cast<unitHurt_t>(g_base + 0x003e6aa0)(hit[i], nullptr, meta);
        logmsg("[brutalist] party: %s %s hit %p for %d (yours would be %d)", who, body_act_name(act), hit[i], dmg, full);
    }
}
static void shadow_body_tick() {
    for (auto& t : g_trails) {
        uint8_t* p = const_cast<uint8_t*>(t.p);
        if (!p) continue;
        ShadowBodyHits* h = nullptr;
        for (auto& x : g_bodyHits) if (x.p == p) { h = &x; break; }
        float body[2]; uint8_t act = 0;
        if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0 || !clone_body(p, body, &act)) act = 0;
        if (!act) { if (h) *h = ShadowBodyHits{}; continue; }
        if (!h) for (auto& x : g_bodyHits) if (!x.p || !is_player_any(x.p)) { x = ShadowBodyHits{}; x.p = p; h = &x; break; }
        if (!h) continue;
        if (act != h->prev) {
            h->prev = act;
            logmsg("[brutalist] party: frame %d shadow %s at %.0f,%.0f", g_cloneFrame,
                   (act & 1) ? "stomping" : (act & 2) ? "rising" : "stomping/rising (synced)", body[0], body[1]);
        }
        body_hit_enemies(p, body, act, true, h, "shadow");
    }
}
// A player's own stomp / rise in the server's game, from the synced state (the game's own body hits need the
// flags, which that copy never has). Full damage, each enemy once per stomp or rise, as the game does it.
static thread_local ShadowBodyHits g_ownBodyHits[8];
static void own_body_hits(uint8_t* p) {
    ShadowBodyHits* h = nullptr;
    for (auto& x : g_ownBodyHits) if (x.p == p) { h = &x; break; }
    const bool on = !p[0xa2] && !p[0x990] && !p[0x999] && body_synced(p);
    if (!on) { if (h) *h = ShadowBodyHits{}; return; }
    if (!h) for (auto& x : g_ownBodyHits) if (!x.p || !is_player_any(x.p)) { x = ShadowBodyHits{}; x.p = p; h = &x; break; }
    if (!h) return;
    const float pos[2] = { *reinterpret_cast<float*>(p + 0xac), *reinterpret_cast<float*>(p + 0xb0) };
    body_hit_enemies(p, pos, 4, false, h, "synced");
}
// Your spells: Player::useSkill calls one cast function per spell (thiscall, plain ret: xmm1 = strength, some
// also xmm2, a number from the spell's data; Summon Monster takes xmm2 and the spell's data on the stack, ret 4,
// and reads only its level, +0x71c). Each is hooked, and a cast that returns to its call in useSkill (not a Mana
// Orb's, not a rod's) is cast again from the shadow's spot, facing the way you faced, 40 frames later, as the
// shadow's (half damage, half healing). Summons are left as normal summons. Blink, Fire Shield and Charm aren't
// copied (not attacks). Mana and cooldowns are spent in useSkill, so the copy costs nothing.
struct SpellHookDef { uintptr_t rva, site; const char* name; bool summon; };
static const SpellHookDef kSpellHooks[] = {
    { 0x002d8860, 0x002d7f96, "Ice Bolt", false },
    { 0x002d8e50, 0x002d7fb4, "Fireball", false },
    { 0x002d9fe0, 0x002d7fe4, "Summon Monster", true },
    { 0x002da4f0, 0x002d800a, "Lightning", false },
    { 0x002daca0, 0x002d8030, "Chain Lightning", false },
    { 0x002db660, 0x002d804e, "Spirits", false },
    { 0x002d9480, 0x002d8074, "Magic Missile", false },
    { 0x002e3290, 0x002d808d, "Throw Bone", false },
    { 0x002e1300, 0x002d8397, "Shockwave", false },
    { 0x002e17e0, 0x002d83ba, "Blue Firebolt", false },
    { 0x002e2020, 0x002d83d5, "Heal", false },
    { 0x002e21e0, 0x002d83f8, "Elec Lance", false },
    { 0x002e2880, 0x002d8411, "Frost Nova", false },
    { 0x002e2c90, 0x002d842a, "Flame Pillar", false },
};
static const int SPELL_HOOKS = sizeof(kSpellHooks) / sizeof(kSpellHooks[0]);
static void* g_spellTramp[16];
static float g_spX1 = 0, g_spX2 = 0;
static thread_local int g_spellReplay = 0;
static int g_spellTestCall = 0;        // the test harness casting one directly (not from useSkill)
// skill: your current spell when you cast (Player +0x87c vector of spells, +0x8a0 the current one), which the
// cast functions read (Ice Bolt its +0x720, Summon gets it as its argument). The replay uses it only if it's
// still in your list, made current for the call, so a spell switched or gone in those 40 frames is still right
// (or the copy is skipped, never read from a freed spell).
struct SpellReplay { uint8_t* p; int idx, due; float x1, x2; uint8_t face; const uint8_t* skill; };
static thread_local SpellReplay g_spellReplays[16];
static const uint8_t* const* player_skills(const uint8_t* p, int* n) {
    const uint8_t* const* b = *reinterpret_cast<const uint8_t* const* const*>(p + 0x87c);
    const uint8_t* const* e = *reinterpret_cast<const uint8_t* const* const*>(p + 0x880);
    *n = (b && e > b) ? (int)(e - b) : 0;
    return b;
}
static const uint8_t* player_current_skill(const uint8_t* p) {
    int n; const uint8_t* const* b = player_skills(p, &n);
    const int cur = *reinterpret_cast<const int*>(p + 0x8a0);
    return (cur >= 0 && cur < n) ? b[cur] : nullptr;
}
static void __cdecl spell_note(int i, uint8_t* p, float x1, float x2, uintptr_t ret, const uint8_t* arg) {
    if (g_spellReplay || g_shadowActing || i < 0 || i >= SPELL_HOOKS) return;
    if (ret - g_base != kSpellHooks[i].site && !g_spellTestCall) return;
    if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0) return;
    for (auto& r : g_spellReplays)
        if (!r.p) {
            r = SpellReplay{ p, i, g_cloneFrame + CLONE_DELAY, x1, x2, p[0x225], player_current_skill(p) };
            if (!r.skill) { r = SpellReplay{}; break; }
            logmsg("[brutalist] party: you cast %s (strength %.2f)", kSpellHooks[i].name, kSpellHooks[i].summon ? x2 : x1);
            break;
        }
}
// One entry stub per spell: keep xmm1/xmm2, note the cast (with its return address and stack argument), go on.
#define SPELL_STUB(i) __declspec(naked) static void det_spell##i() { \
    __asm movss dword ptr [g_spX1], xmm1 \
    __asm movss dword ptr [g_spX2], xmm2 \
    __asm pushad \
    __asm push dword ptr [esp+0x24] \
    __asm push dword ptr [esp+0x24] \
    __asm push dword ptr [g_spX2] \
    __asm push dword ptr [g_spX1] \
    __asm push ecx \
    __asm push i \
    __asm call spell_note \
    __asm add esp, 0x18 \
    __asm popad \
    __asm movss xmm1, dword ptr [g_spX1] \
    __asm movss xmm2, dword ptr [g_spX2] \
    __asm jmp dword ptr [g_spellTramp + i*4] }
SPELL_STUB(0) SPELL_STUB(1) SPELL_STUB(2) SPELL_STUB(3) SPELL_STUB(4) SPELL_STUB(5) SPELL_STUB(6)
SPELL_STUB(7) SPELL_STUB(8) SPELL_STUB(9) SPELL_STUB(10) SPELL_STUB(11) SPELL_STUB(12) SPELL_STUB(13)
static void (*const kSpellStubs[])() = { det_spell0, det_spell1, det_spell2, det_spell3, det_spell4, det_spell5,
    det_spell6, det_spell7, det_spell8, det_spell9, det_spell10, det_spell11, det_spell12, det_spell13 };
// Calls a cast function: ecx = player, xmm1, xmm2, and the stack argument if there is one (Summon cleans it).
__declspec(naked) static void call_spell(void* fn, uint8_t* p, float x1, float x2, void* arg) {
    __asm {
        push ebp
        mov  ebp, esp
        movss xmm1, dword ptr [ebp+0x10]
        movss xmm2, dword ptr [ebp+0x14]
        mov  ecx, dword ptr [ebp+0x0c]
        push dword ptr [ebp+0x18]       // ignored by all but Summon, which pops it (mov esp,ebp covers both)
        call dword ptr [ebp+0x08]
        mov  esp, ebp
        pop  ebp
        ret
    }
}
static void spell_tick() {
    for (auto& r : g_spellReplays) {
        if (!r.p || g_cloneFrame < r.due) continue;
        const SpellReplay c = r;
        r = SpellReplay{};
        uint8_t* p = c.p;
        float body[2];
        if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0 || !clone_body(p, body)) continue;
        const SpellHookDef& d = kSpellHooks[c.idx];
        int n, at = -1; const uint8_t* const* sk = player_skills(p, &n);
        for (int k = 0; k < n; k++) if (sk[k] == c.skill) at = k;
        if (at < 0) { logmsg("[brutalist] party: shadow's %s skipped (that spell is gone)", d.name); continue; }
        // Skill +0x0 is `equipped`: the cast functions read the current spell only if it's equipped (else they
        // read through null, e.g. Player::castFrostNova+0x178 -> [0+0x71c]). Unequipped in those 40 frames: skip.
        if (!c.skill[0]) { logmsg("[brutalist] party: shadow's %s skipped (that spell was unequipped)", d.name); continue; }
        int* cur = reinterpret_cast<int*>(p + 0x8a0);
        const int wasCur = *cur;
        *cur = at;
        const float x = *reinterpret_cast<float*>(p + 0xac), y = *reinterpret_cast<float*>(p + 0xb0);
        const uint8_t face = p[0x225];
        *reinterpret_cast<float*>(p + 0xac) = body[0]; *reinterpret_cast<float*>(p + 0xb0) = body[1];
        p[0x225] = c.face;
        ++g_spellReplay;
        if (!d.summon) ++g_shadowActing;     // a summon is a normal summon (full damage)
        call_spell(g_spellTramp[c.idx], p, c.x1, c.x2, const_cast<uint8_t*>(c.skill));
        if (!d.summon) --g_shadowActing;
        --g_spellReplay;
        *reinterpret_cast<float*>(p + 0xac) = x; *reinterpret_cast<float*>(p + 0xb0) = y;
        p[0x225] = face;
        *cur = wasCur;
        logmsg("[brutalist] party: frame %d shadow cast %s at %.0f,%.0f", g_cloneFrame, d.name, body[0], body[1]);
    }
}
static void stomp_tick() {
    for (auto& st : g_stomps) {
        if (!st.p || g_cloneFrame < st.due) continue;
        uint8_t* p = st.p;
        st = StompReplay{};
        float body[2];
        if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0 || !clone_body(p, body)) continue;
        const float x = *reinterpret_cast<float*>(p + 0xac), y = *reinterpret_cast<float*>(p + 0xb0);
        const uint8_t stomping = p[0x990], net = p[0xc99];
        void** head = reinterpret_cast<void**>(p + 0x78fc);
        void* const realHead = *head;
        const int realSize = *reinterpret_cast<int*>(p + 0x7900);
        g_emptyHead.l = g_emptyHead.par = g_emptyHead.r = &g_emptyHead;
        g_emptyHead.color = 1; g_emptyHead.isnil = 1;
        *head = &g_emptyHead; *reinterpret_cast<int*>(p + 0x7900) = 0;
        *reinterpret_cast<float*>(p + 0xac) = body[0]; *reinterpret_cast<float*>(p + 0xb0) = body[1];
        p[0x990] = 1;
        ++g_shadowActing; ++g_stompReplay;
        g_stompTramp(p, nullptr, 1);
        --g_stompReplay; --g_shadowActing;
        *reinterpret_cast<float*>(p + 0xac) = x; *reinterpret_cast<float*>(p + 0xb0) = y;
        p[0x990] = stomping; p[0xc99] = net;
        *head = realHead; *reinterpret_cast<int*>(p + 0x7900) = realSize;
        logmsg("[brutalist] party: frame %d shadow stomp landed at %.0f,%.0f", g_cloneFrame, body[0], body[1]);
    }
}
// Healing: SPELL_HEAL (the Wand of Healing) heals in SpellEntity::doCollision and SPELL_HEAL_CIRCLE in
// SpellEntity::stepHealCircle, each through the healed unit's virtual heal (vtable +0x6c: Player::heal or
// Unit::heal, thiscall, int amount, ret 4). Which spell is running is noted on the way into those two, and a
// heal called from exactly those two places by one of the shadow's spells is halved.
static const uint8_t* g_curSpell = nullptr;
static void* g_spellCollTramp = nullptr;
static void* g_healCircleTramp = nullptr;
// Bomber level 3: a blast from your bomb skips players (you and allies) altogether. The explosion case of
// doCollision pushes the target away before it hurts it, so the knockback (and the damage of hitting a
// wall from it) is only avoided by skipping the collision. The bomb's separate SPELL_PUSH (bomb_push_spares)
// skips players the same way. `other` is doCollision's const shared_ptr<Entity>&.
static bool thor_bolt_skips(const uint8_t* spell, void* const* other);   // (Fix Thor's Hammer, below)
static bool shadow_push_is(const uint8_t* spell);
// The shadow's bombs don't knock players back or move bombs. Its push (SPELL_PUSH, which only shoves) skips
// them. Its blast still hits them (damage, and setting off a bomb), and their velocity is put back after:
// Player::applyImpulse adds to +0xb4/+0xb8 and clears +0x490, and a projectile's moves the same velocity.
static bool shadow_pushes(const uint8_t* spell, void* const* other) {
    const uint8_t* e = static_cast<const uint8_t*>(*other);
    const bool player = is_player_any(e);
    const bool bomb = !player && bomb_projectile_thrower(e) != nullptr;
    if (!player && !bomb) return false;
    if (player && (bomb_blast_spares(spell) || bomb_push_spares(spell))) return false;   // the Bomber skip has it
    if (shadow_push_is(spell)) {
        static const void* lastPush = nullptr; static const void* lastPushed = nullptr;
        if (lastPush != spell || lastPushed != e) {
            lastPush = spell; lastPushed = e;
            logmsg("[brutalist] party: shadow bomb push passes %s %p", player ? "player" : "bomb", e);
        }
        return true;
    }
    if (!shadow_blast_is(spell)) return false;
    uint8_t* t = const_cast<uint8_t*>(e);
    const float vx = *reinterpret_cast<float*>(t + 0xb4), vy = *reinterpret_cast<float*>(t + 0xb8);
    const uint8_t b490 = player ? t[0x490] : 0;
    reinterpret_cast<void (__fastcall*)(const void*, void*, void* const*)>(g_spellCollTramp)(spell, nullptr, other);
    *reinterpret_cast<float*>(t + 0xb4) = vx; *reinterpret_cast<float*>(t + 0xb8) = vy;
    if (player) t[0x490] = b490;
    static const void* lastBlast = nullptr; static const void* lastHit = nullptr;
    if (lastBlast != spell || lastHit != e) {
        lastBlast = spell; lastHit = e;
        logmsg("[brutalist] party: shadow bomb blast on %s %p (no knockback)", player ? "player" : "bomb", e);
    }
    return true;
}
static int __cdecl bomber_blast_skips(const uint8_t* spell, void* const* other) {
    if (!other || !*other) return 0;
    if (thor_bolt_skips(spell, other)) return 1;        // Thor's Hammer bolts spare you and your side
    if (shadow_pushes(spell, other)) return 1;          // handled (the blast ran the collision itself)
    if (!is_player_any(*other)) return 0;
    if (bomb_push_spares(spell)) {                       // the bomb's push: no knockback
        static const void* lastPush = nullptr; static const void* lastPushed = nullptr;
        if (lastPush != spell || lastPushed != *other) {
            lastPush = spell; lastPushed = *other;
            logmsg("[bomber] no friendly fire: bomb push %p passes player %p (no knockback)", spell, *other);
        }
        return 1;
    }
    if (!bomb_blast_spares(spell)) return 0;
    const void* thrower = bomb_blast_thrower(spell);
    static const void* lastSpell = nullptr; static const void* lastPlayer = nullptr;
    if (lastSpell != spell || lastPlayer != *other) {
        lastSpell = spell; lastPlayer = *other;
        logmsg("[bomber] no friendly fire: %s blast passes player %p (no damage, no knockback)",
               thrower == *other ? "own" : "ally's", *other);
    }
    return 1;
}
__declspec(naked) static void det_spellCollision() {
    __asm {
        mov  dword ptr [g_curSpell], ecx
        pushad
        push dword ptr [esp+0x24] // other (past the 8 saved registers and our return address)
        push ecx                 // this (SpellEntity)
        call bomber_blast_skips
        add  esp, 8
        test eax, eax
        jnz  skip
        popad
        jmp  dword ptr [g_spellCollTramp]
    skip:
        popad
        ret  4                   // doCollision is void (thiscall, one argument)
    }
}
// The bomb itself hitting a player (a direct hit, before it goes off): Player::hurt drops the damage
// (bomber_spares_player), but Projectile::doCollision had already pushed the player. A Bomber 3+ bomb
// skips players in its collision altogether, so it flies through them. Level 4's double-speed throw made
// these hits common on allies.
static void* g_projCollTramp = nullptr;
static int __cdecl bomber_bomb_skips(const uint8_t* proj, void* const* other) {
    if (!other || !*other || !proj || proj[0x1f8] != 14 || !is_player_any(*other)) return 0;
    const void* thrower = *reinterpret_cast<void* const*>(proj + 0x2a4);     // Projectile::instigator
    if (!(proj[OFF_PROJ_SMALL_NET] & PROJ_NET_SPARES) &&                    // the host's mark (a remote thrower)
        (!thrower || !is_player_any(thrower) || tree_level(static_cast<const uint8_t*>(thrower), AFFINITY_BOMBER) < 3)) return 0;
    static const void* lastProj = nullptr; static const void* lastPlayer = nullptr;
    if (lastProj != proj || lastPlayer != *other) {
        lastProj = proj; lastPlayer = *other;
        logmsg("[bomber] no friendly fire: %s bomb flies through player %p (no knockback)",
               thrower == *other ? "own" : "ally's", *other);
    }
    return 1;
}
__declspec(naked) static void det_projCollision() {
    __asm {
        pushad
        push dword ptr [esp+0x24] // other
        push ecx                 // this (Projectile)
        call bomber_bomb_skips
        add  esp, 8
        test eax, eax
        jnz  skip
        popad
        jmp  dword ptr [g_projCollTramp]
    skip:
        popad
        ret  4
    }
}
__declspec(naked) static void det_healCircle() {
    __asm {
        mov  dword ptr [g_curSpell], ecx
        jmp  dword ptr [g_healCircleTramp]
    }
}
typedef void (__fastcall *healFn_t)(void* self, void* edx, int amount);
static healFn_t g_playerHealTramp = nullptr, g_unitHealTramp = nullptr;
static int shadow_heal(int amount, uintptr_t ret) {
    const uintptr_t r = ret - g_base;
    if ((r != 0x0039daf8 && r != 0x003ae718) || amount <= 0 || !shadow_ent_is(g_curSpell)) return amount;
    const int half = (amount + 1) / 2;
    logmsg("[brutalist] party: shadow's healing %d (was %d)", half, amount);
    return half;
}
static int scavenger_food_heal(const void* player, int amount, uintptr_t ret);   // Scavenger (below)
static void __fastcall det_playerHeal(void* self, void* edx, int amount) {
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    g_playerHealTramp(self, edx, scavenger_food_heal(self, shadow_heal(amount, ret), ret));
}
static void __fastcall det_unitHeal(void* self, void* edx, int amount) {
    g_unitHealTramp(self, edx, shadow_heal(amount, reinterpret_cast<uintptr_t>(_ReturnAddress())));
}
// The shadow's small bombs, in hand and thrown (the in-hand bomb is drawn yellow only for your current
// weapon, and a thrown one is told apart by the item it carries, which the copy's may not).
static bool clone_small_bomb_weapon(const uint8_t* w) {
    if (!w || !w[0x29c]) return false;
    for (auto& c : g_clones) if (c.player && c.sp[0] == w) return c.smallBomb;
    return false;
}
// The shadow's bombs are real bombs: stock Projectile::shadow (+0x22c) makes a projectile die on its first
// touch (Projectile::doCollision) and skip all of Projectile::kill, explosion included, with a puff instead
// (deathEffect), so a flagged bomb vanished on landing. They're told apart by this list instead (an entry
// is dropped when its bomb explodes), for the small-bomb look and half damage.
struct ShadowBomb { const uint8_t* proj; bool isSmall; };
// The shadow's explosions (and the spot, for telling its SPELL_PUSH apart, as bomb_push_spares does).
// A net copy's spot is the blast's centre (the host's push is at the bomb's, close enough for the match).
static struct { const void* spell; DWORD at; float cx, cy; bool fromNet; } g_shadowBlasts[8];
static int g_shadowBlastNext = 0;
static void shadow_blast_record(const void* spell, float cx, float cy, bool fromNet) {
    for (auto& b : g_shadowBlasts)
        if (b.spell == spell) { b = { spell, GetTickCount(), cx, cy, fromNet }; return; }
    g_shadowBlasts[g_shadowBlastNext] = { spell, GetTickCount(), cx, cy, fromNet };
    g_shadowBlastNext = (g_shadowBlastNext + 1) % 8;
}
static void shadow_blast_forget_net(const void* spell) {
    for (auto& b : g_shadowBlasts) if (b.spell == spell && b.fromNet) b.spell = nullptr;
}
static bool shadow_blast_is(const uint8_t* spell) {
    if (!spell || *reinterpret_cast<const uintptr_t*>(spell) != g_base + RVA_SPELLENTITY_VTABLE) return false;
    if (*reinterpret_cast<const int*>(spell + 0x224) != 3) return false;               // SPELL_EXPLOSION
    const DWORD now = GetTickCount();
    for (const auto& b : g_shadowBlasts) if (b.spell == spell && now - b.at <= BOMB_BLAST_LIFE_MS) return true;
    return false;
}
static bool shadow_push_is(const uint8_t* spell) {
    if (!spell || *reinterpret_cast<const uintptr_t*>(spell) != g_base + RVA_SPELLENTITY_VTABLE) return false;
    if (*reinterpret_cast<const int*>(spell + 0x224) != 0) return false;               // SPELL_PUSH
    const float x = ent_cx(spell), y = ent_cy(spell);
    const DWORD now = GetTickCount();
    for (const auto& b : g_shadowBlasts)
        if (b.spell && now - b.at <= BOMB_PUSH_LIFE_MS && fabsf(b.cx - x) <= BOMB_PUSH_MATCH_PX && fabsf(b.cy - y) <= BOMB_PUSH_MATCH_PX)
            return true;
    return false;
}
static thread_local ShadowBomb g_shadowBombs[16];
static thread_local int g_shadowBombNext = 0;
static ShadowBomb* shadow_bomb_entry(const uint8_t* proj) {
    if (!proj || proj[0x1f8] != 14) return nullptr;                         // PROJECTILE_BOMB
    for (auto& q : g_shadowBombs) if (q.proj == proj) return &q;
    return nullptr;
}
static bool shadow_small_proj(const uint8_t* proj) {
    const ShadowBomb* q = shadow_bomb_entry(proj);
    return q && q->isSmall;
}
// Projectile::kill's bomb case, after the small-bomb damage: the shadow's hits are half damage (stock
// Weapon::doCollision rule), so its blast is too. SpellEntity damage = min + rand % (max - min + 1); halving
// both keeps the regular bomb's 99-194 roll at about 49-95 (the gloves double min right after this).
static void shadow_bomb_explosion(const uint8_t* proj, uint8_t* spell) {
    ShadowBomb* q = shadow_bomb_entry(proj);
    if (!q) return;
    q->proj = nullptr;
    if (!spell) return;
    shadow_blast_record(spell, ent_cx(proj), ent_cy(proj), false);
    int* mn = reinterpret_cast<int*>(spell + 0x1fc);
    int* mx = reinterpret_cast<int*>(spell + 0x200);
    const int was = *mn;
    *mn = (*mn + 1) / 2;
    *mx = (*mx + 1) / 2;
    logmsg("[brutalist] party: shadow bomb exploded (%s): damage %d -> %d", q->isSmall ? "small" : "bomb", was, *mn);
}
static float g_ssXmm[4];
__declspec(naked) static void det_playerStartSwing() {
    __asm {
        movss dword ptr [g_ssXmm], xmm0
        movss dword ptr [g_ssXmm+4], xmm1
        movss dword ptr [g_ssXmm+8], xmm2
        movss dword ptr [g_ssXmm+12], xmm3
        pushad
        push dword ptr [g_ssXmm+8]          // f
        push dword ptr [esp+4+32+0xc]       // c
        push dword ptr [esp+8+32+8]         // b
        push dword ptr [esp+0xc+32+4]       // a
        push ecx                            // the weapon
        call clone_record
        add  esp, 0x14
        popad
        movss xmm0, dword ptr [g_ssXmm]
        movss xmm1, dword ptr [g_ssXmm+4]
        movss xmm2, dword ptr [g_ssXmm+8]
        movss xmm3, dword ptr [g_ssXmm+12]
        jmp  dword ptr [g_startSwingVA]
    }
}
static void clone_tick() {
    ++g_cloneFrame;
    static thread_local long s_epoch = 0;
    const long epoch = g_levelEpoch;
    if (epoch != s_epoch) {                       // a level loaded: stomps waiting to replay are from the old one
        s_epoch = epoch;
        for (auto& st : g_stomps) st = StompReplay{};
        for (auto& r : g_spellReplays) r = SpellReplay{};
    }
    stomp_tick();
    spell_tick();
    shadow_body_tick();
    for (auto& c : g_clones) {
        if (!c.player) continue;
        uint8_t* p = c.player;
        uint8_t* w = static_cast<uint8_t*>(c.sp[0]);
        if (!is_player_any(p) || *reinterpret_cast<int*>(p + 0xb80) <= 0) { clone_free(c); continue; }
        if (c.epoch != epoch || *reinterpret_cast<void**>(p + OFF_ENT_LEVEL2) != c.level) {
            logmsg("[brutalist] party: level changed, shadow swing dropped (%s)", c.started ? "under way" : "not started");
            clone_free(c);
            continue;
        }
        if (c.orig) {   // follow your swing while that weapon is still your current one
            if (*reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON) != c.orig) c.orig = nullptr;
            else {
                const int r = g_cloneFrame - c.rec;
                if (r >= 0 && r < 256) {
                    c.h224[r] = c.orig[0x224]; c.h28c[r] = c.orig[0x28c];
                    c.h2d0[r] = *reinterpret_cast<float*>(c.orig + 0x2d0); c.hn = r + 1;
                    c.h294[r] = *reinterpret_cast<int*>(c.orig + 0x294);
                }
                if (!c.capSet && c.orig[0x28c]) {
                    c.capSet = true;
                    c.cap290 = *reinterpret_cast<int*>(c.orig + 0x290);
                    c.cap294 = *reinterpret_cast<int*>(c.orig + 0x294);
                }
                if (c.orig[0x2a6] && c.aim < 0) c.aim = c.orig[0x2a7];
            }
        }
        float pos[2]; uint8_t flip = 0;
        const bool spot = clone_spot(p, pos, &flip);
        if (!c.started) {
            if (g_cloneFrame < c.due) continue;
            void* level = *reinterpret_cast<void**>(p + OFF_ENT_LEVEL2);
            if (!level || !spot || !g_addEntityTramp) { clone_free(c); continue; }
            g_addEntityTramp(level, c.sp);
            w[0x268] = flip;                                                     // Weapon::facingLeft
            reinterpret_cast<weaponNoArg_t>(g_base + RVA_WEAPON_SET_CLONE)(w);
            void* pctrl = *reinterpret_cast<void**>(p + 0xc);                    // the player's weak_this
            if (pctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(pctrl) + 4));
            reinterpret_cast<weaponSetParent_t>(g_base + RVA_WEAPON_SET_PARENT)(w, p, pctrl);   // into your weapon list
            ++g_shadowActing;                       // what its swing makes (a bow's arrow) is the shadow's
            call_start_swing(w, c.a, c.b, c.c, c.f);
            --g_shadowActing;
            uint8_t* proj = *reinterpret_cast<uint8_t**>(w + 0x258);             // Weapon::currProjectile
            if (proj) shadow_ent_add(proj, *reinterpret_cast<void**>(w + 0x25c));  // its arrow / bomb in hand
            // A wand keeps the charges your wand had when you swung: the copy's own, so yours aren't spent.
            // Weapon::totalDamageFactor is only ever lowered for a sword pogo (Player::step, on your current
            // weapon); the copy took whatever it was mid-step, sometimes 0, which floored its hits at 1.
            *reinterpret_cast<float*>(w + 0x360) = 1.0f;
            c.started = true;
            float body[2] = { 0, 0 };
            clone_body(p, body);
            uint8_t* box = w;   // the weapon's laid-out spot (+0x344/+0x348) vs its body, to show it's on the shadow
            const uint8_t* props = *reinterpret_cast<uint8_t**>(w + 0x31c);
            logmsg("[brutalist] party: shadow swing at %.0f,%.0f, weapon at %.0f,%.0f, you at %.0f,%.0f "
                   "(you swung at %.0f,%.0f, %d frames ago; wand type %d)", body[0], body[1],
                   *reinterpret_cast<float*>(box + 0x344), *reinterpret_cast<float*>(box + 0x348),
                   *reinterpret_cast<float*>(p + 0xac), *reinterpret_cast<float*>(p + 0xb0),
                   c.x, c.y, g_cloneFrame - c.due + CLONE_DELAY, props && ((props[0x5c] >> 2) & 1) ? props[0x45] : -1);
            continue;
        }
        // A wand fires at its effect cue if Weapon::canActivateWand (+0x224) is set. Yours is cleared by your
        // own cast in the frame it fires, so replaying it frame by frame could miss: the shadow's wand keeps it.
        const uint8_t* wprops = *reinterpret_cast<uint8_t**>(w + 0x31c);
        const bool wand = wprops && ((wprops[0x5c] >> 2) & 1);
        if (wand) w[0x224] = 1;
        if (c.age < c.hn) {                       // your button, the same number of frames into the swing
            if (!wand) w[0x224] = c.h224[c.age];
            int* tm = reinterpret_cast<int*>(w + 0x294);
            if (w[0x28c] && c.h294[c.age] > *tm) *tm = c.h294[c.age];
            if (!c.h28c[c.age]) w[0x28c] = 0;
            else if (c.capSet && !c.capApplied) {   // your charge started here
                c.capApplied = true;
                w[0x28c] = 1;
                *reinterpret_cast<int*>(w + 0x290) = c.cap290;
                *reinterpret_cast<int*>(w + 0x294) = c.cap294;
            }
        } else if (!c.orig) w[0x28c] = 0;         // your swing is over: so is any charge
        if (!w[0x2a6] && c.hn > 0) {             // your aim, the same number of frames in (held at its last)
            *reinterpret_cast<float*>(w + 0x2d0) = c.h2d0[c.age < c.hn ? c.age : c.hn - 1];
            *reinterpret_cast<float*>(w + 0x2cc) = 0.0f;                         // aim speed
            w[0x210] = 0; w[0x211] = 0; w[0x2c4] = 0;                            // aiming up / down / to a target
        }
        if (c.stopAt >= 0 && c.age >= c.stopAt && !c.stopped) {   // you let go here: fire / throw
            c.stopped = true;
            uint8_t* proj = *reinterpret_cast<uint8_t**>(w + 0x258);             // Weapon::currProjectile
            if (proj) {                                                          // as Player::stopAttack did
                const uint8_t t = proj[0x1f8];
                if (t == 0 || t == 0x1e) *reinterpret_cast<int*>(proj + 0x208) = *reinterpret_cast<int*>(p + 0x9b4);
                if (t == 14) {                                                   // a bomb: real, listed (see above)
                    proj[0x22c] = 0;
                    g_shadowBombs[g_shadowBombNext] = ShadowBomb{ proj, c.smallBomb };
                    g_shadowBombNext = (g_shadowBombNext + 1) % 16;
                }
            }
            CloneOriginSwap s = clone_origin_begin(w);   // from the shadow's hands
            ++g_shadowActing;
            g_stopSwingTramp(w, nullptr);
            --g_shadowActing;
            clone_origin_end(s);
            if (proj) logmsg("[brutalist] party: frame %d shadow let go (%s, %d frames in, aim %.0f)", g_cloneFrame,
                             proj[0x1f8] == 14 ? (c.smallBomb ? "small bomb" : "bomb") : "arrow/shot", c.age,
                             *reinterpret_cast<float*>(w + 0x2d0));
        }
        if (c.holyAt >= 0 && c.age >= c.holyAt && !c.holyDone) { c.holyDone = true; holy_replay(c, w); }
        // A swing is advanced by its wielder (Player::step does it for your weapon and its old clone list).
        {
            CloneOriginSwap s = clone_origin_begin(w);
            ++g_shadowActing;                       // wand and rod shots fire from its swing's effect cues
            reinterpret_cast<weaponStepSwing_t>(g_base + RVA_WEAPON_STEP_SWING)(w, w[0x268], 0);
            --g_shadowActing;
            clone_origin_end(s);
        }
        if (w[0x269] || w[0x2a6]) c.swung = true;
        if (w[0x28c] != c.prevCharge) {
            c.prevCharge = w[0x28c];
            logmsg("[brutalist] party: frame %d shadow charge %s (%d frames in, keyframe %d, timer %d)", g_cloneFrame,
                   w[0x28c] ? "held" : "let go", c.age, w[0x27c], *reinterpret_cast<int*>(w + 0x294));
        }
        if (w[0x2a6] && !c.thrown) {
            c.thrown = true;
            g_shadowThrows++;
            logmsg("[brutalist] party: frame %d shadow threw (weapon %p, player %p)", g_cloneFrame, w, c.player);
        }
        // Over once the swing has ended and a thrown weapon is back (Weapon::isDaggerThrown +0x2a6).
        if ((c.swung && !w[0x269] && !w[0x2a6]) || ++c.age > 240) {
            if (c.thrown) logmsg("[brutalist] party: shadow throw back after %d frames", c.age);
            clone_free(c);
        }
    }
}
// jarvisMarch(const vector<Vector2f>& in, vector<Vector2f>& out) (fastcall: ecx = in, edx = out) walks the
// hull until it gets back to its first point, compared with ==. A NaN point never compares equal, so it
// looped forever, logging "this probably should never happen" past 100 points, until the game's watchdog
// killed it (a hang, 2026-11-15 dump: a Party shadow's weapon copy laid out with NaN x, inside
// make_shared<Weapon> -> setParent -> resetScriptOrigin). A hull from non-finite points becomes a tiny
// triangle at the finite part of them (or 0), handed in as a separate vector so the caller's points are
// untouched; resetScriptOrigin lays the shape out again next frame.
typedef void (__fastcall *jarvis_t)(const void* in, void* out);
static jarvis_t g_jarvisTramp = nullptr;
static void __fastcall det_jarvisMarch(const void* in, void* out) {
    float* const* v = static_cast<float* const*>(in);
    float* b = v[0]; float* e = v[1];
    bool bad = false; double sx = 0, sy = 0; int nx = 0, ny = 0;
    if (b && e > b + 4)                                              // 3+ points: the march runs
        for (float* q = b; q + 1 < e; q += 2) {
            if (std::isfinite(q[0])) { sx += q[0]; nx++; } else bad = true;
            if (std::isfinite(q[1])) { sy += q[1]; ny++; } else bad = true;
        }
    if (!bad) { g_jarvisTramp(in, out); return; }
    static int s_logged = 0;
    if (s_logged < 20) {
        ++s_logged;
        logmsg("[crashfix] jarvisMarch given %d points with NaN/inf (e.g. %.1f,%.1f) from +0x%x: using a stand-in triangle",
               (int)((e - b) / 2), b[0], b[1], (unsigned)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base));
    }
    const float cx = nx ? (float)(sx / nx) : 0.f, cy = ny ? (float)(sy / ny) : 0.f;
    float tri[6] = { cx, cy, cx + 1.f, cy, cx, cy + 1.f };
    float* fake[3] = { tri, tri + 6, tri + 6 };                     // std::vector: begin, end, capacity
    g_jarvisTramp(fake, out);
}
// The shadow is drawn from Player::afterImageFrames (+0x7860), which Player::step fills with
// Player::pushShadowCloneSprite (0x2fe040) and trims to afterimages (+0xb80) * 40 frames. A remote player in co-op
// never gets there on this machine (it's moved by Player::interpolate), so it had no shadow here and its shadow's
// swings had nowhere to come from. The game's own pushes are noted; a Party player that didn't get one this frame
// gets it from woodsman_tick instead, the same way.
struct ShadowPushMark { const uint8_t* p; int frame; };
static thread_local ShadowPushMark g_shadowPushed[8];
typedef void (__fastcall *playerVoid2_t)(void* self, void* edx);
static void __fastcall det_pushShadowClone(uint8_t* p, void*) {
    ShadowPushMark* m = nullptr;
    for (auto& s : g_shadowPushed) if (s.p == p) { m = &s; break; }
    if (!m) for (auto& s : g_shadowPushed) if (!s.p || !is_player_any(const_cast<uint8_t*>(s.p))) { m = &s; break; }
    if (m) { m->p = p; m->frame = g_cloneFrame; }
    reinterpret_cast<playerVoid2_t>(g_base + 0x002fe040)(p, nullptr);
}
static bool shadow_pushed_lately(const uint8_t* p) {
    for (auto& s : g_shadowPushed) if (s.p == p) return g_cloneFrame - s.frame <= 2;
    return false;
}
static void shadow_push_remote(uint8_t* p) {
    typedef unsigned (__fastcall *dqSize_t)(void* self, void* edx);
    typedef void** (__fastcall *dqBegin_t)(void* self, void* edx, void** out);
    typedef void* (__fastcall *dqErase_t)(void* self, void* edx, void** out, void* where);
    uint8_t* vec = p + 0x7860;
    reinterpret_cast<playerVoid2_t>(g_base + 0x002fe040)(p, nullptr);           // Player::pushShadowCloneSprite
    const unsigned keep = (unsigned)*reinterpret_cast<int*>(p + 0xb80) * 40;
    for (int guard = 0; guard < 64 && reinterpret_cast<dqSize_t>(g_base + 0x00045930)(vec, nullptr) > keep; guard++) {
        void* it = nullptr; void* out = nullptr;
        reinterpret_cast<dqBegin_t>(g_base + 0x00045950)(vec, nullptr, &it);
        reinterpret_cast<dqErase_t>(g_base + 0x00045960)(vec, nullptr, &out, it);
    }
}
static void install_clone() {
    g_startSwingVA = g_base + RVA_WEAPON_START_SWING;
    bool r = redirect_call(0x002d3ae2, g_startSwingVA, (void*)&det_playerStartSwing);
    // Another player's swing in co-op reaches this game through Player::interpolate's own startSwing call (a = b = 0):
    // record that too, so everyone's shadow copies everyone's swings, not just your own.
    bool ri = redirect_call(0x002f0b78, g_startSwingVA, (void*)&det_playerStartSwing);
    bool rp = redirect_call(0x002e9eb5, g_base + 0x002fe040, (void*)&det_pushShadowClone);   // Player::step's afterimage push
    const uint8_t atkOld[6] = {0x0F, 0x86, 0xC3, 0x01, 0x00, 0x00}, atkNew[6] = {0xE9, 0xC4, 0x01, 0x00, 0x00, 0x90};
    const uint8_t stpOld[6] = {0x0F, 0x86, 0xB1, 0x01, 0x00, 0x00}, stpNew[6] = {0xE9, 0xB2, 0x01, 0x00, 0x00, 0x90};
    const uint8_t recOld[2] = {0x76, 0x07}, recNew[2] = {0x90, 0x90};
    bool a = patch_replace("party: no instant clone swing", 0x002d3857, atkOld, atkNew, 6);   // jbe -> jmp past the loop
    bool b = patch_replace("party: no step clone weapons", 0x002e7bca, stpOld, stpNew, 6);
    bool c = patch_replace("party: snapshot every frame", 0x002e9eb1, recOld, recNew, 2);    // not only when moving
    const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_endThrowTramp = reinterpret_cast<endDaggerThrow_t>(install_detour(0x003f9900, (void*)&det_endDaggerThrow, 5, pro, 5));
    g_stopSwingTramp = reinterpret_cast<weaponStopSwing_t>(install_detour(0x003f34c0, (void*)&det_stopSwing, 5, pro, 5));
    g_lastDmgTramp = install_detour(0x00303c50, (void*)&det_lastDmgFrame, 5, pro, 5);
    g_stompTramp = reinterpret_cast<bearStomp_t>(install_detour(0x00301220, (void*)&det_stopBearStomp, 5, pro, 5));
    {
        int ok = 0;
        for (int i = 0; i < SPELL_HOOKS; i++) {
            g_spellTramp[i] = install_detour(kSpellHooks[i].rva, (void*)kSpellStubs[i], 5, pro, 5);
            if (g_spellTramp[i]) ++ok;
        }
        logmsg("[brutalist] party: spell hooks %d/%d", ok, SPELL_HOOKS);
    }
    {   // co-op stomp / rise sync (BodySync)
        const uint8_t sendOld[6] = {0xFF, 0xB7, 0xA0, 0x08, 0x00, 0x00};
        uint8_t sendNew[6] = {0xE8, 0, 0, 0, 0, 0x90};
        *reinterpret_cast<int32_t*>(sendNew + 1) = (int32_t)(reinterpret_cast<uintptr_t>(&body_send_skill) - (g_base + 0x002ebc22 + 5));
        const uint8_t recvOld[9] = {0x8B, 0x45, 0xE4, 0x3B, 0x87, 0xA0, 0x08, 0x00, 0x00};
        uint8_t recvNew[9] = {0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
        *reinterpret_cast<int32_t*>(recvNew + 1) = (int32_t)(reinterpret_cast<uintptr_t>(&body_recv_skill) - (g_base + 0x002ec517 + 5));
        bool sd = patch_replace("body sync: send", 0x002ebc22, sendOld, sendNew, 6);
        bool rv = patch_replace("body sync: receive", 0x002ec517, recvOld, recvNew, 9);
        logmsg("[brutalist] stomp/rise sync: send %d receive %d", sd, rv);
    }
    g_spellCollTramp   = install_detour(0x0039c730, (void*)&det_spellCollision, 5, pro, 5);
    g_healCircleTramp  = install_detour(0x003ae480, (void*)&det_healCircle, 5, pro, 5);
    g_projCollTramp    = install_detour(0x00325140, (void*)&det_projCollision, 5, pro, 5);   // Projectile::doCollision
    g_playerHealTramp  = reinterpret_cast<healFn_t>(install_detour(0x002f8e50, (void*)&det_playerHeal, 5, pro, 5));
    g_unitHealTramp    = reinterpret_cast<healFn_t>(install_detour(0x003e7cd0, (void*)&det_unitHeal, 5, pro, 5));
    logmsg("[brutalist] party: holy light hook %s, stomp hook %s, half-healing hooks %d%d%d%d", g_lastDmgTramp ? "installed" : "FAILED",
           g_stompTramp ? "installed" : "FAILED", g_spellCollTramp != nullptr, g_healCircleTramp != nullptr,
           g_playerHealTramp != nullptr, g_unitHealTramp != nullptr);
    logmsg("[woodsman] party clone: startSwing hook %d (net copies %d, remote afterimages %d), attack loop %d, step loop %d, every-frame snapshots %d, catch hook %d, "
           "let-go hook %d", r, ri, rp, a, b, c, g_endThrowTramp != nullptr, g_stopSwingTramp != nullptr);
    g_jarvisTramp = reinterpret_cast<jarvis_t>(install_detour(0x000eb270, (void*)&det_jarvisMarch, 5, pro, 5));
    logmsg("[crashfix] jarvisMarch NaN guard %s", g_jarvisTramp ? "installed" : "FAILED");
}

// A thrown axe that never comes back: its flight (the throw timer, +0x2a8) is advanced and the catch is
// checked only while the game lays the weapon out each frame (Weapon::resetScriptOrigin, for the weapons
// in its wielder's list). One stuck in the air left you holding nothing until something else (winding up
// a bomb) replaced it. A throw home takes about 60 frames; if yours is still out after AXE_STUCK_FRAMES,
// or its timer stops moving for AXE_FROZEN_FRAMES, or the weapon has been killed, it's caught for you the
// way the game catches it (Weapon::endDaggerThrow), with a log line saying which.
static const int AXE_STUCK_FRAMES = 360, AXE_FROZEN_FRAMES = 45;
static struct { const uint8_t* player; const uint8_t* weapon; int frames, lastTimer, still; } g_axeOut[8];
static void axe_unstick(uint8_t* p) {
    uint8_t* w = *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    int slot = -1;
    for (int i = 0; i < 8 && slot < 0; ++i) if (g_axeOut[i].player == p) slot = i;
    if (!w || !w[0x2a6] || w[0x29c] || !is_axe_weapon(w)) { if (slot >= 0) g_axeOut[slot].player = nullptr; return; }
    if (slot < 0) for (int i = 0; i < 8 && slot < 0; ++i) if (!g_axeOut[i].player) slot = i;
    if (slot < 0) return;
    auto& s = g_axeOut[slot];
    const int timer = *reinterpret_cast<int*>(w + 0x2a8);
    if (s.player != p || s.weapon != w) { s.player = p; s.weapon = w; s.frames = 0; s.lastTimer = timer; s.still = 0; }
    ++s.frames;
    if (timer == s.lastTimer) ++s.still; else { s.still = 0; s.lastTimer = timer; }
    const char* why = w[0x148] ? "the weapon was killed" : s.frames > AXE_STUCK_FRAMES ? "out too long"
                    : s.still > AXE_FROZEN_FRAMES ? "its flight stopped" : nullptr;
    if (!why) return;
    logmsg("[axe] stuck throw caught for %p (%s): %d frames out, timer %d (still %d), axe at %.0f,%.0f, you at %.0f,%.0f, "
           "returning %d, dead %d, parent %p", p, why, s.frames, timer, s.still,
           *reinterpret_cast<float*>(w + 0x344), *reinterpret_cast<float*>(w + 0x348),
           *reinterpret_cast<float*>(p + 0xac), *reinterpret_cast<float*>(p + 0xb0), w[0x370], w[0x148],
           *reinterpret_cast<void**>(w + 0x248));
    s.player = nullptr;
    if (g_endThrowTramp) g_endThrowTramp(w, nullptr);
    else { w[0x2a6] = 0; w[0x269] = 0; }
}
static void woodsman_tick_ge(uint8_t* g);
// Every player in this game, and on an MP host also every player in the server's game: that's where co-op
// damage is decided, so the Party shadow, Momentum and the rest have to run on those copies too.
static void woodsman_tick() {
    clone_tick();
    if (g_ge) woodsman_tick_ge(reinterpret_cast<uint8_t*>(g_ge));
}
// The server's game on an MP host, on the server thread (Server::step): the same per-frame work for its
// players. Its shadows' swings add entities and projectiles to the server's level, so they must run on the
// thread that owns it (from the client thread they raced the server's own updates: heap corruption).
static void sunder_tick_level(void* level, void* skip);
static void woodsman_server_tick(void* server) {
    if (!server) return;
    uint8_t* sge = static_cast<uint8_t*>(server) + OFF_SERVER_GE;
    clone_tick();
    woodsman_tick_ge(sge);
    sunder_tick_level(*reinterpret_cast<void**>(sge + OFF_GE_LEVEL), nullptr);
}
static void woodsman_tick_ge(uint8_t* g) {
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN + 4);
    const DWORD now = GetTickCount();
    for (uint8_t* e = pb; pb && pe && e < pe; e += PLAYER_VEC_STRIDE) {
        uint8_t* p = *reinterpret_cast<uint8_t**>(e);
        if (!p) continue;
        const int brut = tree_level(p, AFFINITY_BRUTALIST);
        if (brut >= 4) *reinterpret_cast<int*>(p + 0xb80) = 1;    // afterimages: one shadow copy
        if (*reinterpret_cast<int*>(p + 0xb80) > 0) {
            if (!shadow_pushed_lately(p)) shadow_push_remote(p);   // co-op: a copy Player::step doesn't snapshot
            clone_trail_push(p);                                  // where the shadow will stand
        }
        if (!p[0xa2]) axe_unstick(p);                             // (your own player; a remote one's owner does it)
        own_body_hits(p);                                         // co-op: a stomp / rise synced from its own game
        if (brut < 1 && !(g == reinterpret_cast<uint8_t*>(g_ge) && momentum_synced_lately(p))) {
            for (auto& m : g_momentum)                            // a synced count gone quiet: take its speed back off
                if (m.player == p && m.applied != 0.0f) { *reinterpret_cast<float*>(p + 0x940) -= m.applied; m.applied = 0.0f; m.stacks = 0; }
            continue;
        }
        MomentumState* m = momentum_for(p);
        const uint8_t* w = *reinterpret_cast<uint8_t* const*>(p + OFF_PLAYER_CURRWEAPON);
        const bool swing = w && w[0x269];
        if (g == reinterpret_cast<uint8_t*>(g_ge) && m->syncedAt && now - m->syncedAt < 1000) {
            // In co-op hits are only decided in the server's game, so this copy takes the server's count
            // (momentum_state_in) instead of keeping a streak of its own that never sees a hit.
            const bool changed = m->synced != m->stacks;
            m->stacks = m->synced; m->misses = 0; m->hit = false; m->prevSwing = swing; m->lastHit = now;
            const float want = MOMENTUM_IAS * m->stacks;
            *reinterpret_cast<float*>(p + 0x940) += want - m->applied;
            m->applied = want;
            if (changed) logmsg("[brutalist] momentum %d (from the server) ias=%.2f player=%p", m->stacks, *reinterpret_cast<float*>(p + 0x940), p);
            continue;
        }
        bool logIt = false;
        const char* why = "";
        if (m->prevSwing && !swing) {                               // an attack just ended
            if (m->hit) { if (m->stacks < MOMENTUM_MAX) ++m->stacks; m->misses = 0; }
            else if (m->stacks && ++m->misses >= 2) { m->stacks = 0; m->misses = 0; }
            why = m->hit ? "hit" : "miss"; logIt = true;
            m->hit = false;
        }
        m->prevSwing = swing;
        if (m->stacks && now - m->lastHit > MOMENTUM_FADE_MS) { m->stacks = 0; m->misses = 0; why = "faded"; logIt = true; }
        const float want = MOMENTUM_IAS * m->stacks;
        *reinterpret_cast<float*>(p + 0x940) += want - m->applied;
        m->applied = want;
        if (logIt) logmsg("[brutalist] momentum %d (%s, misses %d) ias=%.2f player=%p", m->stacks, why, m->misses, *reinterpret_cast<float*>(p + 0x940), p);
    }
}
static void momentum_hit(uint8_t* player) {
    if (tree_level(player, AFFINITY_BRUTALIST) < 1) return;
    MomentumState* m = momentum_for(player);
    m->hit = true;
    m->lastHit = GetTickCount();
}
// Momentum in co-op: the server's copy of each player keeps the streak, and every game needs the count to
// put the attack speed on its own copy (the one you see and swing with). It rides in the player state the
// game already sends, in the owner byte (EntityState +0x38, sent as 8 bits). For a player that byte is
// only Player::playerIndex (0..3), so its top 3 bits (0xE0) are free. (It used to ride in the top of the
// background byte, flags6 bits 13-15, which now carries background types up to 255.)
// Player::getEntityState packs the count there, and Player::setEntityState takes it back out before the
// game reads the owner.
//   Party rides in the top bit (0x80) and the count in the two below it (0x60, up to MOMENTUM_MAX 3). Other
// games don't learn a remote player's tree level-ups, so a client saw the host's Brutalist below 4 and never
// switched the host's shadow on (2026-12-20 co-op log: no shadow swings for the host at all). The server's copy
// has the real levels, so the bit switches the shadow on (Player::afterimages +0xb80) in every other game.
static const uint32_t MOMENTUM_STATE_MASK = 0x60;
static const int      MOMENTUM_STATE_SHIFT = 5;
static const uint32_t PARTY_STATE_BIT = 0x80;
static const uint32_t BRUT_STATE_MASK = MOMENTUM_STATE_MASK | PARTY_STATE_BIT;
static const size_t   OFF_STATE_OWNER = 0x38;
// Woodsman for unmodded games: the class rides in the low 4 bits of flags5 (EntityState +0x28, sent as 32 bits),
// and a game without the mod has no sprites for class 7, so a Woodsman was invisible there. Every Woodsman goes
// out as the Houndmaster (class 4) with bit 15 of flags5 set, a bit the game never sets or reads (getEntityState
// fills bits 8-14 only, and setEntityState / interpolate read only those). A modded game turns 4 + the bit back into
// 7 before Player::setEntityState reads it, and an unmodded one just draws a Houndmaster. The Party shadow stays
// unseen there: each game draws it itself, and an unmodded one never switches it on.
static const size_t   OFF_STATE_FLAGS5 = 0x28;
static const uint32_t STATE_CLASS_MASK = 0x0f;
static const uint32_t WOODSMAN_STATE_BIT = 0x8000;
static const uint32_t WOODSMAN_STATE_SWAPPED = 0x100;   // in momentum_state_in's result: put 4 + the bit back after
static void* g_playerGetStateTramp = nullptr;
static void* g_playerSetStateTramp = nullptr;
static void __cdecl momentum_state_out(uint8_t* player, uint8_t* st) {
    if (!player || !st) return;
    uint8_t& own = st[OFF_STATE_OWNER];
    own &= (uint8_t)~BRUT_STATE_MASK;
    int n = 0;
    for (auto& m : g_momentum) if (m.player == player) n = m.stacks;
    if (n < 0) n = 0;
    if (n > MOMENTUM_MAX) n = MOMENTUM_MAX;
    own |= (uint8_t)(n << MOMENTUM_STATE_SHIFT);
    if (tree_level(player, AFFINITY_BRUTALIST) >= 4 || *reinterpret_cast<int*>(player + 0xb80) > 0) own |= (uint8_t)PARTY_STATE_BIT;
    uint32_t& f5 = *reinterpret_cast<uint32_t*>(st + OFF_STATE_FLAGS5);
    if ((f5 & STATE_CLASS_MASK) == (uint32_t)CLASS_WOODSMAN)
        f5 = (f5 & ~STATE_CLASS_MASK) | (uint32_t)CLASS_BEASTMASTER | WOODSMAN_STATE_BIT;
}
static uint32_t __cdecl momentum_state_in(uint8_t* player, uint8_t* st) {
    if (!player || !st) return 0;
    uint8_t& own = st[OFF_STATE_OWNER];
    uint32_t bits = own & BRUT_STATE_MASK;
    own &= (uint8_t)~BRUT_STATE_MASK;                              // the game reads a clean player index
    uint32_t& f5 = *reinterpret_cast<uint32_t*>(st + OFF_STATE_FLAGS5);
    if (f5 & WOODSMAN_STATE_BIT) {                                 // a Woodsman sent as the Houndmaster
        f5 = (f5 & ~(STATE_CLASS_MASK | WOODSMAN_STATE_BIT)) | (uint32_t)CLASS_WOODSMAN;
        bits |= WOODSMAN_STATE_SWAPPED;
    }
    if (is_player_entity(player)) {                                // not the server's own copies
        const int count = (int)((bits & MOMENTUM_STATE_MASK) >> MOMENTUM_STATE_SHIFT);
        // A count, or a Brutalist tree this game knows of: the level here may be stale (see above).
        if (count > 0 || tree_level(player, AFFINITY_BRUTALIST) >= 1 || momentum_synced_lately(player)) {
            MomentumState* m = momentum_for(player);
            m->synced = count;
            m->syncedAt = GetTickCount();
        }
        if ((bits & PARTY_STATE_BIT) && *reinterpret_cast<int*>(player + 0xb80) <= 0) {
            *reinterpret_cast<int*>(player + 0xb80) = 1;           // afterimages: one shadow copy
            logmsg("[brutalist] party: shadow on for player %p (from the server)", player);
        }
    }
    return bits;                                                   // put back after, for the next delta
}
__declspec(naked) static void det_playerGetState() {                // thiscall, no args, returns the state
    __asm {
        push ecx
        call dword ptr [g_playerGetStateTramp]
        pop  ecx
        push eax
        push eax
        push ecx
        call momentum_state_out
        add  esp, 8
        pop  eax
        ret
    }
}
__declspec(naked) static void det_playerSetState() {                // thiscall(const EntityState*), ret 4
    __asm {
        push ecx
        push dword ptr [esp+8]
        push ecx
        call momentum_state_in
        add  esp, 8
        mov  ecx, [esp]
        push eax
        push dword ptr [esp+0x0c]
        call dword ptr [g_playerSetStateTramp]
        pop  eax
        pop  ecx
        mov  edx, [esp+4]
        or   byte ptr [edx+0x38], al     // put the count back (OFF_STATE_OWNER) for the next delta
        test eax, 0x100                  // WOODSMAN_STATE_SWAPPED: and the Houndmaster + bit 15 (flags5, +0x28)
        jz   done
        and  dword ptr [edx+0x28], 0xfffffff0
        or   dword ptr [edx+0x28], 0x8004
    done:
        ret  4
    }
}

// -- Sunder: defense taken off enemies, put back as each stack runs out --
struct SunderStack { float amount; DWORD expires; };
struct SunderUnit { uint8_t* unit; void* level; int applied; int n; SunderStack st[24]; };
static SunderUnit g_sunder[32];
static void* current_level() {
    return g_ge ? *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(g_ge) + OFF_GE_LEVEL) : nullptr;
}
static bool unit_in_level(const uint8_t* unit, const uint8_t* level) {
    uint8_t** mons = level ? *reinterpret_cast<uint8_t** const*>(level + 0xfd0) : nullptr;
    for (uint8_t* it = mons ? mons[0] : nullptr; it && it < mons[1]; it += 8)
        if (*reinterpret_cast<uint8_t**>(it) == unit) return true;
    return false;
}
static void sunder_apply(SunderUnit& s) {
    float total = 0.0f;
    for (int i = 0; i < s.n; ++i) total += s.st[i].amount;
    const int want = (int)(total + 0.5f);
    *reinterpret_cast<int*>(s.unit + 0x21c) -= want - s.applied;    // Unit::defense
    s.applied = want;
}
static void sunder_add(uint8_t* unit, float amount) {
    void* level = *reinterpret_cast<void**>(unit + OFF_ENT_LEVEL2);
    SunderUnit* s = nullptr;
    for (auto& e : g_sunder) if (e.unit == unit && e.level == level) { s = &e; break; }
    if (!s) for (auto& e : g_sunder) if (!e.unit) { s = &e; *s = {}; s->unit = unit; s->level = level; break; }
    if (!s) return;                                                 // 32 enemies already sundered
    if (s->n == 24) { memmove(s->st, s->st + 1, sizeof(SunderStack) * 23); s->n = 23; }   // oldest out
    s->st[s->n++] = { amount, GetTickCount() + SUNDER_MS };
    sunder_apply(*s);
    unit_add_status(unit, STATUS_FAIRY_FIRE, SUNDER_MS * 60 / 1000, 1.0f);   // the green glow while sundered
    logmsg("[brutalist] sunder %p: %d stacks, defense now %d", unit, s->n, *reinterpret_cast<int*>(unit + 0x21c));
}
// Every frame: drop expired stacks. An entry whose level is gone, or whose enemy left the level (died and
// was removed), is forgotten without touching it. Each game does its own level on its own thread: on an MP
// host the hits (and so the stacks) are in the server's game, run from woodsman_server_tick.
static void sunder_tick_level(void* level, void* skip) {
    const DWORD now = GetTickCount();
    for (auto& s : g_sunder) {
        if (!s.unit || (skip && s.level == skip)) continue;
        if (s.level != level || !unit_in_level(s.unit, static_cast<uint8_t*>(level))) { s.unit = nullptr; continue; }
        int k = 0;
        for (int i = 0; i < s.n; ++i) if ((int)(s.st[i].expires - now) > 0) s.st[k++] = s.st[i];
        if (k == s.n) continue;
        s.n = k;
        sunder_apply(s);
        if (!s.n) s.unit = nullptr;
    }
}
static void sunder_tick() {
    void* srvLevel = nullptr;                     // the server thread's (left alone here)
    if (void* srv = g_lastServer)
        if (GetTickCount() - g_lastServerStep <= 500)
            srvLevel = *reinterpret_cast<void**>(static_cast<uint8_t*>(srv) + OFF_SERVER_GE + OFF_GE_LEVEL);
    sunder_tick_level(current_level(), srvLevel);
}

// -- Unit::hurt pieces (called from det_unitHurt) --
// Executioner: a copy of the damage meta with the amount raised 20% (the original may be shared by several
// targets, e.g. one explosion). Returns the meta to use.
static const void* brutalist_pre_hurt(uint8_t* u, const uint8_t* meta, uint8_t* copy) {
    if (!meta || u[0xa2]) return meta;
    const uint8_t* inst = *reinterpret_cast<uint8_t* const*>(meta + 0x14);
    if (!is_player_any(inst) || tree_level(inst, AFFINITY_BRUTALIST) < 3) return meta;
    const float hp = *reinterpret_cast<float*>(u + 0x10c), maxHp = *reinterpret_cast<float*>(u + 0x110);
    const int dmg = *reinterpret_cast<const int*>(meta);
    if (hp <= 0.0f || maxHp <= 0.0f || hp >= maxHp * 0.3f || dmg <= 0) return meta;
    memcpy(copy, meta, 0x1c);
    int up = (int)(dmg * 1.2f + 0.5f);
    if (up <= dmg) up = dmg + 1;
    *reinterpret_cast<int*>(copy) = up;
    logmsg("[brutalist] executioner %d -> %d (hp %.0f/%.0f)", dmg, up, hp, maxHp);
    return copy;
}
static void brutalist_post_hurt(uint8_t* u, const uint8_t* meta, float hp0) {
    const uint8_t* inst = *reinterpret_cast<uint8_t* const*>(meta + 0x14);
    if (!is_player_any(inst)) return;
    const int lvl = tree_level(inst, AFFINITY_BRUTALIST);
    if (lvl < 1) return;
    const void* source = *reinterpret_cast<void* const*>(meta + 0xc);
    const void* weapon = *reinterpret_cast<void* const*>(inst + OFF_PLAYER_CURRWEAPON);
    if (source && source == weapon && *reinterpret_cast<const int*>(meta) > 0) momentum_hit(const_cast<uint8_t*>(inst));
    const float dealt = hp0 - *reinterpret_cast<float*>(u + 0x10c);
    const uint8_t* src = static_cast<const uint8_t*>(source);
    if (src && src[0x50] == 90 && src[0x29c])                      // Entity::type WEAPON, Weapon::shadow
        logmsg("[brutalist] party: shadow hit %p for %.0f", u, dealt);
    if (lvl < 2 || u[0xa2]) return;
    if (dealt > 0.0f && *reinterpret_cast<float*>(u + 0x10c) > 0.0f) sunder_add(u, dealt * 0.1f);
}

// -- Scavenger --
typedef void (__fastcall *playerHeal_t)(void* self, void* edx, int amount);
// The heal comes once per campfire: on the first rest, or, for a player who only got Scavenger 1 from that
// rest's level up, the next time they sit down there. A slot is claimed by a player at their first rest and is
// only touched by the game that owns that player. A player without one (loaded in after resting) gets nothing.
struct CampRest { uint8_t* volatile player; const uint8_t* fire; int frame; bool healed; };
static CampRest g_campRests[32];
static volatile long g_campRestNext = 0;
static CampRest* camp_rest_of(uint8_t* p) {
    for (auto& r : g_campRests) if (r.player == p) return &r;
    return nullptr;
}
static bool scavenger_bonfire_heal(uint8_t* p) {
    if (tree_level(p, AFFINITY_SCAVENGER) < 1) return false;
    void** vt = *reinterpret_cast<void***>(p);
    reinterpret_cast<playerHeal_t>(vt[0x6c / 4])(p, nullptr, SCAVENGER_BONFIRE_HEAL);   // Player::heal
    logmsg("[scavenger] bonfire rest: +%d healing", SCAVENGER_BONFIRE_HEAL);
    return true;
}
static void __cdecl scavenger_bonfire_rest(uint8_t* p, const uint8_t* fire) {
    if (!p || p[0xa2]) return;
    const bool healed = scavenger_bonfire_heal(p);
    CampRest* r = camp_rest_of(p);
    if (!r) {
        r = &g_campRests[(InterlockedIncrement(&g_campRestNext) - 1) & 31];
        r->player = p;
    }
    r->fire = fire; r->frame = *reinterpret_cast<const int*>(fire + 0x1f8); r->healed = healed;
}
// Every frame a player sits at a campfire (Bonfire::step reads "rested here already", Player+0xc94). It has to
// be per frame: other games' players sit by their net state, so there's no one place that sits them down. A gap
// in the campfire's own frame count (+0x1f8) means they got up in between.
static void __cdecl scavenger_bonfire_sit(uint8_t* p, const uint8_t* fire) {
    if (p[0xa2] || !p[0xc94]) return;
    CampRest* r = camp_rest_of(p);
    if (!r || r->healed) return;
    const int frame = *reinterpret_cast<const int*>(fire + 0x1f8);
    const bool satDown = r->fire != fire || frame - r->frame > 2 || frame < r->frame;
    r->fire = fire; r->frame = frame;
    if (satDown) r->healed = scavenger_bonfire_heal(p);
}
static void* g_bonfireSitTramp = nullptr;
__declspec(naked) static void det_bonfireSit() {   // at `cmp byte [esi+0xc94],0` (esi = player, edi = bonfire)
    __asm {
        pushad
        push edi
        push esi
        call scavenger_bonfire_sit
        add  esp, 8
        popad
        jmp  dword ptr [g_bonfireSitTramp]
    }
}
static void* g_bonfireRestTramp = nullptr;
__declspec(naked) static void det_bonfireRest() {   // at `mov ecx,esi; mov byte [esi+0xc94],1` (esi = player, edi = bonfire)
    __asm {
        pushad
        push edi
        push esi
        call scavenger_bonfire_rest
        add  esp, 8
        popad
        jmp  dword ptr [g_bonfireRestTramp]
    }
}
// Recycler (Scavenger 3) also makes food heal 4 more. The foods that heal do it through Player::heal from fixed spots
// (Item::use for what you eat from the bag, Item::pickUp for the pork chop, eaten as it's picked up), so
// the heal hook adds the 4 when it's called from one of them. The cooked eye and the rotten chicken only
// give a status effect (no heal), so their addStatusEffect calls are wrapped to heal 4 after.
// Candy (removed from the game) and potions are left out.
static int scavenger_food_heal(const void* player, int amount, uintptr_t ret) {
    const uintptr_t r = ret - g_base;
    const char* food = r == 0x00228a16 ? "pork chop" : r == 0x00225a78 ? "roasted chicken"
                     : r == 0x00225ec3 ? "sashimi" : r == 0x00226002 ? "cooked rat" : nullptr;
    if (!food || amount <= 0 || tree_level(static_cast<const uint8_t*>(player), AFFINITY_SCAVENGER) < 3) return amount;
    logmsg("[scavenger] %s heals %d (+%d)", food, amount + SCAVENGER_FOOD_HEAL, SCAVENGER_FOOD_HEAL);
    return amount + SCAVENGER_FOOD_HEAL;
}
static uintptr_t g_foodStatusRet = 0;
static uint8_t* g_foodStatusPlayer = nullptr;
static void __cdecl scavenger_food_status(uint8_t* p) {
    if (!p || tree_level(p, AFFINITY_SCAVENGER) < 3) return;
    void** vt = *reinterpret_cast<void***>(p);
    reinterpret_cast<playerHeal_t>(vt[0x6c / 4])(p, nullptr, SCAVENGER_FOOD_HEAL);   // Player::heal
    logmsg("[scavenger] food without healing (eye or rotten chicken): +%d", SCAVENGER_FOOD_HEAL);
}
__declspec(naked) static void stub_foodStatus() {   // replaces `call Unit::addStatusEffect` (ecx = player, ret 0x10)
    __asm {
        pop  dword ptr [g_foodStatusRet]
        mov  dword ptr [g_foodStatusPlayer], ecx
        mov  eax, g_base
        add  eax, 0x003e7f40
        call eax
        pushad
        push dword ptr [g_foodStatusPlayer]
        call scavenger_food_status
        add  esp, 4
        popad
        jmp  dword ptr [g_foodStatusRet]
    }
}
// Snake Eater (background 10, Player+0x824) eats the rotten chicken safely: Item::use's
// `addStatusEffect(STATUS_POISON, 7200 frames)` at 0x225bf9 is dropped and they heal 10 instead. Everyone
// else is still poisoned. The Scavenger 3 bonus (+4) applies after either way.
static const int BG_SNAKEEATER = 10, SNAKEEATER_ROTTEN_HEAL = 10;
static int g_rottenSkipped = 0;
static uint32_t g_rottenXmm3 = 0;   // addStatusEffect's magnitude, kept across the C check
static int __cdecl snakeeater_rotten(uint8_t* p) {
    if (!p || !player_has_bg(p, BG_SNAKEEATER)) return 0;
    void** vt = *reinterpret_cast<void***>(p);
    reinterpret_cast<playerHeal_t>(vt[0x6c / 4])(p, nullptr, SNAKEEATER_ROTTEN_HEAL);   // Player::heal
    logmsg("[snakeeater] rotten chicken: +%d, no poison", SNAKEEATER_ROTTEN_HEAL);
    return 1;
}
__declspec(naked) static void stub_rottenChicken() {   // replaces `call Unit::addStatusEffect` (ecx = player, ret 0x10)
    __asm {
        pop  dword ptr [g_foodStatusRet]
        mov  dword ptr [g_foodStatusPlayer], ecx
        movss dword ptr [g_rottenXmm3], xmm3
        pushad
        push ecx
        call snakeeater_rotten
        add  esp, 4
        mov  dword ptr [g_rottenSkipped], eax
        popad
        movss xmm3, dword ptr [g_rottenXmm3]
        cmp  dword ptr [g_rottenSkipped], 0
        je   poison
        add  esp, 0x10                  // the type, duration and (null) instigator shared_ptr
        jmp  after
    poison:
        mov  eax, g_base
        add  eax, 0x003e7f40
        call eax
    after:
        pushad
        push dword ptr [g_foodStatusPlayer]
        call scavenger_food_status
        add  esp, 4
        popad
        jmp  dword ptr [g_foodStatusRet]
    }
}
typedef bool (__fastcall *haveKey_t)(void* self, void* edx);
typedef void (__fastcall *removeKey_t)(void* self, void* edx);
static haveKey_t g_haveKeyTramp = nullptr;
static removeKey_t g_removeKeyTramp = nullptr;
static bool __fastcall det_haveBossKey(uint8_t* p, void* edx) {
    if (tree_level(p, AFFINITY_SCAVENGER) >= 2) return true;
    if (g_ruleNoKeys) return false;   // challenge rule: keys can't be used (Scavenger's lockpicking still opens)
    return g_haveKeyTramp(p, edx);
}
static void __fastcall det_removeBossKey(uint8_t* p, void* edx) {
    if (tree_level(p, AFFINITY_SCAVENGER) >= 2) { logmsg("[scavenger] locked door opened, key kept"); return; }
    g_removeKeyTramp(p, edx);
}
// Shrine::useItem(shared_ptr<Item>) -- thiscall, the shared_ptr by value (callee releases it), ret 8;
// a result < 0 is a rejection. The item may be gone afterwards, so it is judged before the call.
static void* g_useItemTramp = nullptr;
static uintptr_t g_useItemRet = 0;
static uint8_t* g_recycleShrine = nullptr;
static void __cdecl recycle_pre(uint8_t* shrine, const uint8_t* item) {
    g_recycleShrine = nullptr;
    if (!shrine || !item || shrine[0xa2]) return;
    const int god = *reinterpret_cast<int*>(shrine + 0x318);       // Shrine::godType
    if (god != 0 && god != 3) return;                              // GOD_CHAOS (The Deranged), GOD_EQUIP (anvil)
    const int type = *reinterpret_cast<const int*>(item + 0x20c);  // Item::itemType
    const int slot = *reinterpret_cast<const int*>(item + 0x204);  // Item::equipSlot
    const bool weapon = type > 43 && type < 98;                    // ITEMTYPE_WEAPON_START .. _END
    const bool armor = slot == 0 || slot == 2 || slot == 3 || slot == 6;   // head, chest, hands, feet
    if (weapon || armor) g_recycleShrine = shrine;
}
static void __cdecl recycle_post(int result) {
    uint8_t* shrine = g_recycleShrine;
    g_recycleShrine = nullptr;
    if (!shrine || result < 0) return;
    const float sx = *reinterpret_cast<float*>(shrine + 0xac) + *reinterpret_cast<float*>(shrine + 0xc0) * 0.5f;
    const float sy = *reinterpret_cast<float*>(shrine + 0xb0) + *reinterpret_cast<float*>(shrine + 0xc4) * 0.5f;
    // The players of the game this shrine is in: on an MP host that's the server's, whose copies have every
    // player's real tree levels. g_ge's copy of a remote player never learns its level-ups, so a client who
    // levelled into Recycler was never found there.
    void* shrineLevel = *reinterpret_cast<void**>(shrine + OFF_ENT_LEVEL2);
    uint8_t* g = nullptr;
    if (void* srv = g_lastServer) {
        uint8_t* sge = static_cast<uint8_t*>(srv) + OFF_SERVER_GE;
        if (shrineLevel && *reinterpret_cast<void**>(sge + OFF_GE_LEVEL) == shrineLevel) g = sge;
    }
    if (!g) g = reinterpret_cast<uint8_t*>(g_ge);
    if (!g) return;
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN + 4);
    // A team ability: anyone on the team with Scavenger 3, wherever they are in the level.
    uint8_t* best = nullptr;
    for (uint8_t* e = pb; pb && pe && e < pe && !best; e += PLAYER_VEC_STRIDE) {
        uint8_t* p = *reinterpret_cast<uint8_t**>(e);
        if (p && tree_level(p, AFFINITY_SCAVENGER) >= 3) best = p;
    }
    if (!best) return;
    // A loose gold pickup (ITEMTYPE_GOLD 0; Item::count is its value), dropped where the item went in.
    void* level = *reinterpret_cast<void**>(shrine + OFF_ENT_LEVEL2);
    if (!level || !g_makeItemVA || !g_addEntityTramp) return;
    int type = 0, count = RECYCLE_GOLD_MIN + rand() % (RECYCLE_GOLD_MAX - RECYCLE_GOLD_MIN + 1);
    float x = sx, y = sy;
    void* sp[2] = {nullptr, nullptr};
    make_item_shared(&sp, &level, &x, &y, &type, &count);
    if (!sp[0]) return;
    g_addEntityTramp(level, &sp);
    release_shared_block(sp[1]);
    logmsg("[scavenger] recycled at shrine (god %d, result %d): dropped %d gold", *reinterpret_cast<int*>(shrine + 0x318), result, count);
}
__declspec(naked) static void det_shrineUseItem() {
    __asm {
        push ecx
        push dword ptr [esp+8]          // the Item (shared_ptr's raw pointer)
        push ecx
        call recycle_pre
        add  esp, 8
        pop  ecx
        pop  dword ptr [g_useItemRet]   // our caller's return address; the shared_ptr is now on top
        call dword ptr [g_useItemTramp] // Shrine::useItem pops the shared_ptr (ret 8)
        push eax
        push eax
        call recycle_post
        add  esp, 4
        pop  eax
        jmp  dword ptr [g_useItemRet]
    }
}

// -- Random characters: the Woodsman's trees in the roll pool --
// Re-rolls the list randomizeAffinities just made (same length) from the stock pool plus 26..29. As a client
// of a host without the mod the stock roll stays: that host builds the character from this list, and its
// getNewAffinity has no case for 26..29.
static uint32_t g_woodsRollSeed = 0;
static void reroll_with_woodsman_trees(void* menu) {
    if (!g_randWoodsmanTrees || !menu || !bg_server_ours()) return;
    int** vec = reinterpret_cast<int**>(reinterpret_cast<uint8_t*>(menu) + OFF_MENU_ROLLED_AFFS);
    int* b = vec[0]; int* e = vec[1];
    if (!b || e <= b || (e == b + 1 && *b == AFFINITY_NO_TREES)) return;
    int pool[32]; int n = 0;
    static const int kStock[16] = { 0, 1, 2, 3, 5, 11, 12, 13, 14, 15, 16, 18, 19, 20, 21, 25 };
    for (int t : kStock) pool[n++] = t;
    if (!g_woodsRollSeed) g_woodsRollSeed = GetTickCount() ^ 0x2545f491u;
    auto next = [](uint32_t& s) { s = s * 1103515245u + 12345u; return (s >> 16) & 0x7fff; };
    if (next(g_woodsRollSeed) % 6 == 0) { pool[n++] = 22; pool[n++] = 23; pool[n++] = 24; }   // as stock: 1 in 6
    for (int t = AFFINITY_AXE; t <= AFFINITY_SCAVENGER; ++t) pool[n++] = t;
    for (int i = n - 1; i > 0; --i) { int j = next(g_woodsRollSeed) % (i + 1); int t = pool[i]; pool[i] = pool[j]; pool[j] = t; }
    const int take = (int)(e - b) < n ? (int)(e - b) : n;
    for (int i = 0; i < take; ++i) b[i] = pool[i];
    logmsg("[random] rolled with Woodsman trees: %d %d %d %d", take > 0 ? b[0] : -1, take > 1 ? b[1] : -1, take > 2 ? b[2] : -1, take > 3 ? b[3] : -1);
}

// A roll made before joining an unmodded host can still hold Woodsman trees. Each one is swapped, in the menu's
// own list, for a stock tree the list doesn't have, so this game and the host build the same character.
static void drop_woodsman_trees(void* menu) {
    int** vec = reinterpret_cast<int**>(reinterpret_cast<uint8_t*>(menu) + OFF_MENU_ROLLED_AFFS);
    int* b = vec[0]; int* e = vec[1];
    static const int kStock[16] = { 0, 1, 2, 3, 5, 11, 12, 13, 14, 15, 16, 18, 19, 20, 21, 25 };
    for (int* it = b; it && it < e; ++it) {
        if (*it < AFFINITY_AXE || *it > AFFINITY_SCAVENGER) continue;
        const int was = *it;
        const unsigned start = GetTickCount() % 16;
        *it = AFFINITY_NO_TREES;                    // if every stock tree is taken (a harmless type, see there)
        for (unsigned i = 0; i < 16; ++i) {
            const int t = kStock[(start + i) % 16];
            bool have = false;
            for (int* q = b; q < e; ++q) if (*q == t) { have = true; break; }
            if (!have) { *it = t; break; }
        }
        logmsg("[random] host has no matching VUltra: tree %d swapped for %d", was, *it);
    }
}

static void install_woods_trees() {
    void** club = reinterpret_cast<void**>(g_base + RVA_CLUB_VTABLE);
    for (int i = 0; i < 5; i++) g_brutalistVtbl[i] = g_scavengerVtbl[i] = club[i - 1];
    g_brutalistVtbl[2] = g_scavengerVtbl[2] = reinterpret_cast<void*>(&woods_initSkillStrings);
    g_brutalistVtbl[3] = g_scavengerVtbl[3] = reinterpret_cast<void*>(&axe_levelUp);
    const uint8_t rest[9]   = {0x8B, 0xCE, 0xC6, 0x86, 0x94, 0x0C, 0x00, 0x00, 0x01};   // mov ecx,esi; mov byte [esi+0xc94],1
    const uint8_t haveK[8]  = {0x6A, 0x01, 0x81, 0xC1, 0xA0, 0x04, 0x00, 0x00};         // push 1; add ecx,0x4a0
    const uint8_t remK[8]   = {0x53, 0x56, 0x8D, 0x99, 0xA0, 0x04, 0x00, 0x00};         // push ebx; push esi; lea ebx,[ecx+0x4a0]
    const uint8_t pro[5]    = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_bonfireRestTramp = install_detour(0x00100025, (void*)&det_bonfireRest, 9, rest, 9);
    const uint8_t sit[] = {0x80,0xBE,0x94,0x0C,0x00,0x00,0x00};
    g_bonfireSitTramp = install_detour(0x000ffff9, (void*)&det_bonfireSit, 7, sit, 7);
    logmsg("[scavenger] sitting down again %s", g_bonfireSitTramp ? "installed" : "FAILED");
    g_haveKeyTramp   = reinterpret_cast<haveKey_t>(install_detour(0x003006e0, (void*)&det_haveBossKey, 8, haveK, 8));
    g_removeKeyTramp = reinterpret_cast<removeKey_t>(install_detour(0x003006f0, (void*)&det_removeBossKey, 8, remK, 8));
    g_useItemTramp   = install_detour(0x00380570, (void*)&det_shrineUseItem, 5, pro, 5);
    const bool fr = redirect_call(0x00225bf9, g_base + 0x003e7f40, (void*)&stub_rottenChicken);   // rotten chicken
    const bool fe = redirect_call(0x00225d57, g_base + 0x003e7f40, (void*)&stub_foodStatus);   // cooked eye
    logmsg("[scavenger] food heal: rotten chicken %d, cooked eye %d", fr, fe);
    // Party: the game's afterimage attack builds its shadow weapon as a copy of yours (Weapon's copy ctor),
    // and the copy ctor calls Weapon::setParent before any shared_ptr owns the new weapon. setParent locks
    // the weapon's own weak_ptr to add it to the parent's weapon list, which throws bad_weak_ptr there and
    // ends the game (the prototype was switched off). When the lock fails we skip the list and still set
    // the parent: `je <throw>` -> `je <set parent>`. A weapon that is owned (every normal one) locks fine.
    const uint8_t spOld[6] = {0x0F, 0x84, 0x70, 0x02, 0x00, 0x00};   // je 0x7f3d24 (_Throw_bad_weak_ptr)
    const uint8_t spNew[6] = {0x0F, 0x84, 0xDA, 0x01, 0x00, 0x00};   // je 0x7f3c8e (mov ecx,this; set parent)
    bool sp = patch_replace("party: clone weapon parent", 0x003f3aae, spOld, spNew, 6);
    logmsg("[woodsman] afterimage weapon fix %s", sp ? "applied" : "FAILED");
    logmsg("[woodsman] brutalist/scavenger hooks: bonfire %d key %d/%d shrine %d", !!g_bonfireRestTramp,
           !!g_haveKeyTramp, !!g_removeKeyTramp, !!g_useItemTramp);
}

// Player::attack, level 1 (the stun bonus). Stock: `if (isClub) { if (clubBonusStun) <apply> } else <next
// weapon check>`. <apply> sets the weapon's stun (+0x234) to 4 and its flat bonus damage (+0x228/+0x22c,
// added to the min/max roll in Weapon::doCollision) to 3. An axe with Axe tree >= 1 gets the same: stun 4
// and +3 damage (it was +25% to the hit for a while, too strong).
static const int AXE_LV1_BONUS = 3;   // Axe level 1: flat damage added to the min/max roll (as the Club's)
static uintptr_t g_axeStunApply = 0, g_axeStunSkip = 0, g_axeStunNotClub = 0, g_axeStunJmp = 0;
static uintptr_t __cdecl axe_stun_route(const uint8_t* player, const uint8_t* props) {
    if (props[0x5c] & 0x80) return player[0x9e8] ? g_axeStunApply : g_axeStunSkip;   // club, clubBonusStun
    uint8_t* w = *reinterpret_cast<uint8_t* const*>(player + OFF_PLAYER_CURRWEAPON);
    if (is_axe_weapon(w, props) && axe_tree_level(player) >= 1) {
        *reinterpret_cast<float*>(w + 0x234) = 4.0f;
        *reinterpret_cast<int*>(w + 0x228) = AXE_LV1_BONUS;
        *reinterpret_cast<int*>(w + 0x22c) = AXE_LV1_BONUS;
        return g_axeStunSkip;
    }
    if (w && is_axe_weapon(w, props)) {             // an axe without the tree (picked up from a Woodsman): no +3
        *reinterpret_cast<int*>(w + 0x228) = 0;
        *reinterpret_cast<int*>(w + 0x22c) = 0;
    }
    return g_axeStunNotClub;
}
__declspec(naked) static void det_axeStun() {   // at Player::attack 0x2d3388: edx = props, edi = player
    __asm {
        pushad
        push edx
        push edi
        call axe_stun_route
        add  esp, 8
        mov  g_axeStunJmp, eax
        popad
        jmp  dword ptr [g_axeStunJmp]
    }
}
// ---- Axe throw recoil ----
// Player::moveHorizontal stops a heavy weapon's wielder on the ground (props +0x5c bits 3-4, which the axe's
// spear props have) for as long as Player::attacking (+0x785c) is set. An axe throw keeps that set for the whole
// flight: the swing holds its release keyframe (frame timer frozen) until the axe is back, while
// Weapon::daggerThrowTimer (+0x2a8, zeroed at the release in stepSwing) counts the flight frames up. A plain
// throw's flight measured about 36 frames, so after a quarter of that moveHorizontal sees you as not attacking.
static const int AXE_THROW_RECOIL_FRAMES = 9;
static bool axe_throw_recoil_over(const uint8_t* p) {
    const uint8_t* w = *reinterpret_cast<const uint8_t* const*>(p + OFF_PLAYER_CURRWEAPON);
    if (!w || !w[0x2a6]) return false;                                   // isDaggerThrown: the axe is in the air
    if (*reinterpret_cast<const int*>(w + 0x2a8) < AXE_THROW_RECOIL_FRAMES) return false;
    return is_axe_props(*reinterpret_cast<const uint8_t* const*>(w + 0x31c));   // not batons or daggers
}
// Does work only while you're mid-attack with a thrown weapon in the air, and then a name check.
typedef void (__fastcall *moveHorizontal_t)(void* self, void* edx, int left);
static moveHorizontal_t g_moveHorizTramp = nullptr;
static void __fastcall det_moveHorizontal(void* self, void* edx, int left) {
    uint8_t* p = static_cast<uint8_t*>(self);
    if (p[0x785c] && axe_throw_recoil_over(p)) {
        p[0x785c] = 0;
        g_moveHorizTramp(self, edx, left);
        p[0x785c] = 1;
        return;
    }
    g_moveHorizTramp(self, edx, left);
}
// Player::attack, levels 2-4. Replaces the whole stock club block (charge + fast charge) with the same
// logic plus the axe version. Level 2 sets Weapon::doDaggerThrow from "up held" exactly as the Dagger
// tree does. A throw charges like a swing (the charge keyframe comes before the release keyframe).
static uintptr_t g_axeChargeResume = 0;
static void __cdecl axe_charge_apply(uint8_t* player, const uint8_t* props, uint8_t* weapon) {
    if (props[0x5c] & 0x80) {                                      // club: stock behaviour, unchanged
        if (player[0x9e9]) {                                       // clubCanCharge
            weapon[0x28c] = 1;                                     // chargingAttack
            // Thor's Hammer (a club only through install_thor_hammer_club) swings with player-heavy-swing,
            // which has no charge keyframe, so it holds where an axe swing does.
            const uint8_t* script = *reinterpret_cast<const uint8_t* const*>(weapon + OFF_WEAPON_ATTACKSCRIPT);
            if (game_str_is(props, "thunder-hammer") && script && game_str_is(script, "player-heavy-swing"))
                *reinterpret_cast<int*>(weapon + 0x290) = AXE_CHARGE_KEYFRAME;
            if (player[0x9eb]) {                                   // clubFastCharge
                uint8_t* cw = *reinterpret_cast<uint8_t**>(player + OFF_PLAYER_CURRWEAPON);
                *reinterpret_cast<int*>(cw + 0x294) = 0x28;        // chargeAttackTimer head start
            }
        }
        return;
    }
    if (!is_axe_weapon(weapon, props)) return;
    const bool baton = !is_axe_props(props);   // its club swing already has a charge keyframe; keep the stock one
    int lvl = axe_tree_level(player);
    if (lvl <= 0) return;
    if (lvl >= 2)   // (diagnostic: a run where up + attack stopped throwing)
        logmsg("[axe] attack: level %d, up %d down %d left %d right %d, weapon %p (shadow %d), movementDisabled %d, emoting %d",
               lvl, player[0x49c], player[0x49b], player[0x49d], player[0x49e], weapon, weapon[0x29c], player[0x7e9], player[0x320]);
    bool throwing = false;
    if (lvl >= 2) { weapon[0x2a5] = player[0x49c]; throwing = player[0x49c] != 0; }   // doDaggerThrow = up held
    if (lvl >= 3) {                                                  // throws charge too: release to throw
        weapon[0x28c] = 1;                                          // chargingAttack
        // Where the swing holds while charging (chargeAttackFrame). A throw holds with the axe raised over
        // the head, a swing with it drawn back, so you can tell which one you're charging.
        if (!baton) *reinterpret_cast<int*>(weapon + 0x290) = throwing ? AXE_THROW_CHARGE_KEYFRAME : AXE_CHARGE_KEYFRAME;
        if (lvl >= 4) *reinterpret_cast<int*>(weapon + 0x294) = 0x28;
    }
}
__declspec(naked) static void det_axeCharge() {   // at Player::attack 0x2d3612: ecx = props, edx = weapon, edi = player
    __asm {
        pushad
        push edx
        push ecx
        push edi
        call axe_charge_apply
        add  esp, 12
        popad
        jmp  dword ptr [g_axeChargeResume]
    }
}
// Player::cancelAttack (stock: pressing swap, cycle-ranged or cycle-skill mid-swing cancels it, and so do a
// few Player::step cases). It only clears Weapon+0x269 (swinging), not chargingAttack +0x28c, so a charged
// swing stayed frozen on its charge frame and letting go did nothing (Player::stopAttack needs +0x269).
// While a charged swing is held, a button press no longer cancels it: you keep charging and letting go
// swings. Any other cancel also lets go of the charge, so the swing finishes instead of freezing. A
// charging axe throw is the exception: every cancel cancels it, and so does pressing swap on its own
// (det_handlePlayerInput).
typedef void (__fastcall *cancelAttack_t)(void* self, void* edx);
static cancelAttack_t g_cancelAttackTramp = nullptr;
static void __fastcall det_cancelAttack(void* self, void* edx) {
    uint8_t* p = static_cast<uint8_t*>(self);
    uint8_t* w = *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
    const bool press = ret == 0x002d5468 || ret == 0x002d589d || ret == 0x002d5cc1;   // cycleWeapon / cycleRange / cycleSkill
    // (Weapon::endDaggerThrow, the catch, cancels too, just after the axe comes back: that's not a throw in the hand.)
    if (w && w[0x269] && w[0x28c] && w[0x2a5] && !w[0x2a6] && ret != 0x003f9973 && is_axe_weapon(w)) {
        // A charging axe throw is cancelled like any stock swing: the charge and the throw flag go too, so
        // nothing is thrown later. (A charged swing keeps its charge, below.)
        logmsg("[axe] throw cancelled (%s +0x%x, charge %d)", press ? "button press" : "game", static_cast<unsigned>(ret),
               w[0x28c] ? *reinterpret_cast<int*>(w + 0x294) : 0);
        w[0x28c] = 0; w[0x2a5] = 0;
        g_cancelAttackTramp(self, edx);
        return;
    }
    if (w && w[0x269] && w[0x28c]) {
        if (press) {
            logmsg("[axe] button press kept the charge (held %d frames)", *reinterpret_cast<int*>(w + 0x294));
            return;
        }
        w[0x28c] = 0;
        logmsg("[axe] charge let go by a cancel (from +0x%x)", static_cast<unsigned>(ret));
    }
    g_cancelAttackTramp(self, edx);
}
// GameEngine::handlePlayerInput(Input*, playerIndex, controllerIndex). While swap (action 8) is held, the
// melee/ranged/skill buttons cycle your items instead, and stock skips their release checks altogether, so
// letting go of a held charge while swap was down never reached Player::stopMeleeAttack / stopAttack: the
// swing froze until you pressed attack again. Run the skipped release ourselves.
typedef void (__fastcall *handlePlayerInput_t)(void* self, void* edx, void* in, int playerIdx, int ctrl);
typedef bool (__fastcall *inputAct_t)(void* self, void* edx, int action, unsigned ctrl);
typedef void (__fastcall *playerVoid_t)(void* self, void* edx);
static handlePlayerInput_t g_handleInputTramp = nullptr;
static void __fastcall det_handlePlayerInput(void* self, void* edx, void* in, int playerIdx, int ctrl) {
    g_handleInputTramp(self, edx, in, playerIdx, ctrl);
    if (!self || !in || playerIdx < 0) return;
    uint8_t** pb = *reinterpret_cast<uint8_t***>(static_cast<uint8_t*>(self) + 0x874);
    uint8_t** pe = *reinterpret_cast<uint8_t***>(static_cast<uint8_t*>(self) + 0x878);
    if (!pb || pb + playerIdx * 2 >= pe) return;
    uint8_t* p = pb[playerIdx * 2];                                  // vector<shared_ptr<Player>>
    if (!p) return;
    auto isHeld     = reinterpret_cast<inputAct_t>(g_base + 0x001fb3f0);
    auto isReleased = reinterpret_cast<inputAct_t>(g_base + 0x001fb490);
    if (!isHeld(in, nullptr, 8, ctrl)) return;                       // swap not held: stock handled it
    uint8_t* w = *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    // Swap pressed while an axe throw is charging cancels the throw. Stock only cancels when the press
    // actually switches an item (Player::cycleWeapon etc.), which with one weapon it doesn't.
    auto isPressed = reinterpret_cast<inputAct_t>(g_base + 0x001fb430);
    if (w && w[0x269] && w[0x28c] && w[0x2a5] && !w[0x2a6] && !w[0x29c] && is_axe_weapon(w) && isPressed(in, nullptr, 8, ctrl)) {
        logmsg("[axe] throw cancelled (swap pressed, charge %d)", *reinterpret_cast<int*>(w + 0x294));
        w[0x28c] = 0; w[0x2a5] = 0;
        g_cancelAttackTramp(p, nullptr);
        return;
    }
    if (p[0x78f8] && isReleased(in, nullptr, 5, ctrl)) {             // melee was held (meleeAttack) and let go
        logmsg("[axe] melee let go while swap held: releasing (charge %d)", w ? w[0x28c] : -1);
        reinterpret_cast<playerVoid_t>(g_base + 0x002d4b60)(p, nullptr);   // Player::stopMeleeAttack
    }
    if (w && w[0x269] && (isReleased(in, nullptr, 6, ctrl) || isReleased(in, nullptr, 7, ctrl))) {
        logmsg("[axe] ranged/skill let go while swap held: releasing");
        reinterpret_cast<playerVoid_t>(g_base + 0x002d3d20)(p, nullptr);   // Player::stopAttack
    }
}
// In-place replacements for `mov al,[reg+0x5c]; shr al,N; and al,1` type checks: al = the answer, ZF
// set from it (the stock je follows), every other register (and eax's upper bytes) kept.
// The weapon comes along so the Spearheaded Baton (see is_baton) is recognised too.
static int __cdecl club_or_axe(const uint8_t* props, const uint8_t* weapon) {
    return (props[0x5c] & 0x80) || is_axe_weapon(weapon, props);
}
static int __cdecl dagger_or_axe(const uint8_t* props, const uint8_t* weapon) {
    return (props[0x5c] & 0x02) || is_axe_weapon(weapon, props);
}
// Network copy of a swing (Player::interpolate): an axe counts as a dagger only when the swing is a throw,
// so a normal axe swing still reaches the checks after the dagger branch.
static int __cdecl dagger_or_thrown_axe(const uint8_t* props, const uint8_t* net, const uint8_t* weapon) {
    return (props[0x5c] & 0x02) || (net && net[7] && is_axe_weapon(weapon, props));
}
// Each stub: props in eax (ecx for the last), the weapon in the register named.
#define AXE_CHECK_STUB(name, fn, weaponReg)          \
__declspec(naked) static void name() {               \
    __asm { push ecx }                               \
    __asm { push edx }                               \
    __asm { push eax }                               \
    __asm { push weaponReg }                         \
    __asm { push eax }                               \
    __asm { call fn }                                \
    __asm { add  esp, 8 }                            \
    __asm { mov  ecx, eax }                          \
    __asm { pop  eax }                               \
    __asm { mov  al, cl }                            \
    __asm { pop  edx }                               \
    __asm { pop  ecx }                               \
    __asm { and  al, 1 }                             \
    __asm { ret }                                    \
}
AXE_CHECK_STUB(stub_clubOrAxe_eax,       club_or_axe,   esi)   // Weapon::stepSwing: the "fully charged" ding (esi = weapon)
AXE_CHECK_STUB(stub_daggerOrAxe_eax,     dagger_or_axe, esi)   // Weapon::stepSwing throw (esi = weapon)
AXE_CHECK_STUB(stub_daggerOrAxe_eax_ecx, dagger_or_axe, ecx)   // Player::attack throw damage (ecx = currWeapon)
// Player::getEntityState (what the server sends about a player): `mov cl,[edx+0x5c]; shr cl,1; and cl,1`, the
// dagger test in front of "this swing is a throw" (state bit 0x1000000 from Weapon::doDaggerThrow +0x2a5). An axe
// failed it, so another game saw your axe throw as a plain swing. Props in edx, weapon in esi; cl and ZF out,
// every other register kept (eax holds the state bits being built).
__declspec(naked) static void stub_daggerOrAxe_cl_state() {
    __asm {
        push eax
        push ecx
        push edx
        push esi                // the weapon
        push edx                // its props
        call dagger_or_axe
        add  esp, 8
        pop  edx
        pop  ecx
        mov  cl, al
        pop  eax
        and  cl, 1
        ret
    }
}
#undef AXE_CHECK_STUB
__declspec(naked) static void stub_daggerOrThrownAxe_ecx() {   // Player::interpolate: props in ecx, weapon in edx, net state at [ebp-0x14]
    __asm {
        push ecx
        push edx
        push eax
        push edx
        push dword ptr [ebp-0x14]
        push ecx
        call dagger_or_thrown_axe
        add  esp, 12
        mov  edx, eax
        pop  eax
        mov  al, dl
        pop  edx
        pop  ecx
        and  al, 1
        ret
    }
}
// ---- Axe throw aim (up / straight / down) ----
// When the axe leaves the hand (Weapon::stepSwing sets isDaggerThrown), record the aim from what the
// thrower holds: up = 1, down = 2, neither = 0. It goes in Weapon+0x2a7, padding between isDaggerThrown
// (+0x2a6) and daggerThrowTimer (+0x2a8). The outbound flight (Weapon::resetScriptOrigin) sets the
// velocity to (+-4, 0) every frame for 15 frames; for an aimed axe we tilt that 45 degrees up or down.
// The return trip homes back to the thrower as before. Daggers always get aim 0 (stock flight).
// Bit 0x80 of the byte marks an axe: a fully charged axe throw flies at 1.5x speed (about 50% farther);
// anything short of full is 1x. The charge is recorded at the throw (bits 2-6: 31 full, 0 not), because
// the game zeroes the timer when the swing animation ends, a few frames into the flight.
static const size_t OFF_WEAPON_PARENT = 0x248;   // Weapon::parent (the wielder)
static const size_t OFF_WEAPON_AIM    = 0x2a7;   // our byte: bits 0-1 aim (0 straight, 1 up, 2 down, 3 straight up),
                                                 // bits 2-6 charge 0..31, 0x80 = axe
// The flying axe keeps whatever swing keyframe (+0x27c) is current, and the heavy swing can still step on
// past the release pose after it leaves the hand. Its later keyframes (11) hold the axe low, so depending
// on timing it flew at ankle height (measured: box centred 5.5 below the thrower's centre, under the floor
// line) instead of chest height (release keyframe 9). So the keyframe at release is remembered here per
// weapon and held for the whole flight (axe_aim_tilt, every Weapon::step).
// The thrower's body height at the throw (top, bottom) is kept too, for the wall test (axe_wall_point).
struct AxeFlightPose { const uint8_t* weapon; uint8_t keyframe; float top, bottom; bool logged; bool body; float bx, by; };
static AxeFlightPose g_axeFlightPose[16] = {};
static void axe_remember_pose(const uint8_t* weapon, uint8_t kf, const uint8_t* thrower = nullptr) {
    int slot = 0;
    for (int i = 0; i < 16; i++) {
        if (g_axeFlightPose[i].weapon == weapon) { slot = i; break; }
        if (!g_axeFlightPose[i].weapon) slot = i;
    }
    float top = -1.0f, bottom = -1.0f, bx = 0.0f, by = 0.0f;
    if (thrower) {
        top = *reinterpret_cast<const float*>(thrower + 0xb0);
        bottom = top + *reinterpret_cast<const float*>(thrower + 0xc4);
        bx = *reinterpret_cast<const float*>(thrower + 0xac) + *reinterpret_cast<const float*>(thrower + 0xc0) * 0.5f;
        by = (top + bottom) * 0.5f;
    }
    g_axeFlightPose[slot] = { weapon, kf, top, bottom, false, thrower != nullptr, bx, by };
}
static AxeFlightPose* axe_flight_slot(const uint8_t* weapon) {
    for (auto& f : g_axeFlightPose) if (f.weapon == weapon) return &f;
    return nullptr;
}
static int axe_flight_pose(const uint8_t* weapon) {
    for (int i = 0; i < 16; i++) if (g_axeFlightPose[i].weapon == weapon) return g_axeFlightPose[i].keyframe;
    return -1;
}
// Weapon::resetScriptOrigin lays out the weapon's box from the current keyframe's shapes, after the swing may
// have stepped on this frame, so the pose is pinned here too (else the hitbox flies low while the sprite
// doesn't).
typedef void (__fastcall *resetScriptOrigin_t)(void* self, void* edx);
static resetScriptOrigin_t g_resetOriginTramp = nullptr;
static void __fastcall det_resetScriptOrigin(void* self, void* edx) {
    uint8_t* w = static_cast<uint8_t*>(self);
    if (w[0x2a6]) {
        const int kf = axe_flight_pose(w);
        if (kf >= 0) w[0x27c] = (uint8_t)kf;
    } else {
        for (int i = 0; i < 16; i++)                         // back in hand: forget it, so a later weapon
            if (g_axeFlightPose[i].weapon == w) g_axeFlightPose[i].weapon = nullptr;   // at this address isn't pinned
    }
    CloneOriginSwap s = clone_origin_begin(w);   // a Party shadow weapon is laid out from the shadow's body
    ++g_inResetOrigin;
    g_resetOriginTramp(self, edx);
    --g_inResetOrigin;
    clone_origin_end(s);
}
// The throw direction your held keys give right now: holdingUp alone = straight up (3); up with left/right =
// 45 degrees up (1); holdingDown = 45 down (2); else forward (0).
static uint8_t axe_aim_from_input(const uint8_t* p) {
    return p[0x49c] ? ((p[0x49d] || p[0x49e]) ? 1 : 3) : (p[0x49b] ? 2 : 0);
}
static void __cdecl axe_latch_aim(uint8_t* weapon) {
    uint8_t aim = 0;
    if (CloneSwing* c = clone_of(weapon)) {     // a Party shadow throws the way you did, not the way you aim now
        if (c->aim >= 0) {
            weapon[OFF_WEAPON_AIM] = (uint8_t)c->aim;
            if (is_axe_weapon(weapon)) {   // the shadow's body (you, moved to its spot for the call) for the wall test
                const CloneOriginSwap s = clone_origin_begin(weapon);
                axe_remember_pose(weapon, weapon[0x27c], (s.p || g_cloneSwapNow.p) ? c->player : nullptr);
                clone_origin_end(s);
            }
            return;
        }
    }
    if (is_axe_weapon(weapon)) {
        const uint8_t* p = *reinterpret_cast<uint8_t**>(weapon + OFF_WEAPON_PARENT);
        // holdingUp alone = straight up (3); up with left/right = 45 degrees up (1); holdingDown = 45 down (2)
        if (p) aim = axe_aim_from_input(p);
        // Only a full charge gets the range bonus; anything less throws at the normal distance.
        int t = *reinterpret_cast<int*>(weapon + 0x294), mx = *reinterpret_cast<int*>(weapon + 0x2ec);
        int q = (mx > 0 && t >= mx) ? 31 : 0;        aim |= (uint8_t)(0x80 | (q << 2));
        axe_remember_pose(weapon, weapon[0x27c], p);
    }
    weapon[OFF_WEAPON_AIM] = aim;
}
// Aim arrow while an axe throw is wound up. Player::draw shows the aim cursor (the sprite at Player+0x7060,
// aim_cursor.png) only for a thrown item with a projectile in hand (a bomb): origin (3,16), at the projectile
// offset by (+-0x718c, -0x7190), rotated by facing * the throw angle, flipped with you, drawn with the
// sprite's own texture (+0xfc) and quad (+0xac). Same sprite, same steps, for the axe: from your middle,
// pointing the way the throw will go if you let go now.
typedef void (__fastcall *playerDraw_t)(void* self, void* edx, void* target);
static playerDraw_t g_playerDrawTramp = nullptr;
typedef void (__thiscall *tf2f_t)(void* self, float a, float b);
typedef void (__thiscall *tf1f_t)(void* self, float a);
typedef const void* (__thiscall *tfGet_t)(const void* self);
typedef void (__thiscall *spriteFlip_t)(void* self, bool f);
typedef void (__thiscall *spriteNoArg_t)(void* self);
typedef void (__thiscall *rtDrawVerts_t)(void* target, const void* verts, size_t n, int type, const void* states);
typedef void (__cdecl *tfMul_t)(void* t, const void* other);
static bool axe_throw_wound_up(const uint8_t* p, const uint8_t* w) {
    return w && !w[0x29c] && is_axe_weapon(w) && w[0x269] && w[0x2a5] && !w[0x2a6];   // charged or not (level 2 can't charge)
}
static void __fastcall det_playerDraw(void* self, void* edx, void* target) {
    g_playerDrawTramp(self, edx, target);
    uint8_t* p = static_cast<uint8_t*>(self);
    if (!target || p[0x78c0] || p[0x274]) return;                       // not drawn (as stock skips)
    uint8_t* w = *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON);
    if (!axe_throw_wound_up(p, w)) return;
    uint8_t* spr = p + 0x7060;
    static const float kDeg[4] = { 0.f, 45.f, -45.f, 90.f };             // forward, 45 up, 45 down, straight up
    const bool left = p[0x225] != 0;
    const float ang = (left ? 1.f : -1.f) * kDeg[axe_aim_from_input(p) & 3];
    const float off = *reinterpret_cast<float*>(p + 0x718c);
    float x = *reinterpret_cast<float*>(p + 0xac) + *reinterpret_cast<float*>(p + 0xc0) * 0.5f;
    float y = *reinterpret_cast<float*>(p + 0xb0) + *reinterpret_cast<float*>(p + 0xc4) * 0.5f - *reinterpret_cast<float*>(p + 0x7190);
    reinterpret_cast<tf2f_t>(g_base + 0x00412b10)(spr, 3.f, 16.f);       // setOrigin
    reinterpret_cast<spriteFlip_t>(g_base + 0x003b9ac0)(spr, left);      // Sprite::setFlipped
    x += spr[0xa8] ? off : -off;                                         // as stock, from the flip state
    reinterpret_cast<tf2f_t>(g_base + 0x00412b70)(spr, x, y);            // setPosition
    reinterpret_cast<tf1f_t>(g_base + 0x00412ba0)(spr, ang);             // setRotation
    reinterpret_cast<spriteNoArg_t>(g_base + 0x003b9f00)(spr);           // Sprite::lazyLoadTexture
    void* tex = *reinterpret_cast<void**>(spr + 0xfc);
    if (!tex) return;
    alignas(16) uint8_t states[0x60];
    memcpy(states, reinterpret_cast<const void*>(g_base + 0x0078d648), sizeof(states));   // RenderStates::Default
    *reinterpret_cast<void**>(states + 0x58) = tex;
    reinterpret_cast<tfMul_t>(g_base + 0x00411c30)(states + 0x18,
        reinterpret_cast<tfGet_t>(g_base + 0x00412960)(spr));            // states.transform *= getTransform()
    reinterpret_cast<rtDrawVerts_t>(g_base + 0x00413d80)(target, spr + 0xac, 4, 4, states);
}
static uintptr_t g_throwStartResume = 0, g_throwFlightResume = 0;
__declspec(naked) static void det_throwStart() {   // replaces `mov byte [esi+0x2a6],1`; a je follows, so keep flags
    __asm {
        pushfd
        pushad
        push esi
        call axe_latch_aim
        add  esp, 4
        popad
        popfd
        mov  byte ptr [esi+0x2a6], 1
        jmp  dword ptr [g_throwStartResume]
    }
}
static const float kAimCos = 0.70710678f;   // 45 degrees
static const float kAimUpX  = 0.001f;        // straight up: keep a sliver of vx so the facing (its sign) holds
static const float kOne = 1.0f;
// Replaces the outbound `vx = xmm0 (+-4); vy = 0` (sets [edi+0xb4]/[edi+0xb8] and xmm5/xmm2 for the code
// after it). eax, xmm1 and xmm6 are free here (the code after reloads them before reading).
static const float kChargeStep = 0.5f / 31.0f;   // charge 31 (full) = +50%, 0 = none
__declspec(naked) static void det_throwFlight() {
    __asm {
        movzx eax, byte ptr [edi+0x2a7]
        test  eax, 0x80                          // axe? scale speed by the recorded charge
        jz    aim
        shr   eax, 2
        and   eax, 31
        cvtsi2ss xmm1, eax
        mulss xmm1, dword ptr [kChargeStep]
        addss xmm1, dword ptr [kOne]
        mulss xmm0, xmm1                         // vx *= 1 + 0.5 * charge
        movzx eax, byte ptr [edi+0x2a7]
        and   eax, 3
    aim:
        test  eax, eax
        jz    straight
        cmp   eax, 3
        jne   diag
        movaps xmm1, xmm0                        // straight up: vy = -|vx|, vx ~ 0 (same sign)
        mulss xmm1, xmm1
        sqrtss xmm2, xmm1
        xorps xmm1, xmm1
        subss xmm1, xmm2
        movaps xmm2, xmm1
        mulss xmm0, dword ptr [kAimUpX]
        jmp   setv
    diag:
        mulss xmm0, dword ptr [kAimCos]          // 45 degrees: vx *= cos, |vy| = |vx|
        movaps xmm2, xmm0
        movaps xmm1, xmm0
        mulss xmm1, xmm1
        sqrtss xmm2, xmm1                        // xmm2 = |vx| (down: +y)
        cmp   eax, 1
        jne   setv
        xorps xmm1, xmm1
        subss xmm1, xmm2
        movaps xmm2, xmm1                        // up: -y
    setv:
        movss dword ptr [edi+0xb4], xmm0
        movaps xmm5, xmm0
        movss dword ptr [edi+0xb8], xmm2
        jmp   dword ptr [g_throwFlightResume]
    straight:
        movss dword ptr [edi+0xb4], xmm0
        movaps xmm5, xmm0
        mov   dword ptr [edi+0xb8], 0
        xorps xmm2, xmm2
        jmp   dword ptr [g_throwFlightResume]
    }
}
// ---- Thrown axe wall catch ----
// On the way out, a thrown dagger/axe bounces back home the moment the centre of its hitbox is in a solid tile
// (Weapon::resetScriptOrigin: Level::isSolid(centre / 16)). The axe's box is much bigger than a dagger's, so
// next to a wall it caught almost every throw. For an axe the wall test point is pulled back along its
// flight by AXE_WALL_INSET (at most half the box along that way): it has to get that deep into the wall
// before it catches. A straight throw also keeps the point inside the thrower's body height at the throw
// (AXE_WALL_BODY_MARGIN in from the top and bottom): the box centre sat at head height, so in a tunnel one
// tile high it was in the ceiling the moment it left the hand. Enemy hits still use the whole box. Replaces the centre computation (x + w*0.5,
// y + h*0.5; xmm2 = x, xmm1 = y, still in pixels); the stock *0.0625 is done here too.
static const float AXE_WALL_INSET = 8.0f;
static const float AXE_WALL_BODY_MARGIN = 3.0f;
static const float kTile = 0.0625f;
static void __cdecl axe_wall_point(const uint8_t* w, float* out) {
    const float x = *reinterpret_cast<const float*>(w + 0xac), y = *reinterpret_cast<const float*>(w + 0xb0);
    const float bw = *reinterpret_cast<const float*>(w + 0xc0), bh = *reinterpret_cast<const float*>(w + 0xc4);
    float cx = x + bw * 0.5f, cy = y + bh * 0.5f;
    if (w[OFF_WEAPON_AIM] & 0x80) {                          // an axe throw (axe_latch_aim)
        AxeFlightPose* f = axe_flight_slot(w);
        const float vx = *reinterpret_cast<const float*>(w + 0xb4), vy = *reinterpret_cast<const float*>(w + 0xb8);
        const float len = sqrtf(vx * vx + vy * vy);
        if (len > 0.0001f) {
            const float dx = vx / len, dy = vy / len;
            const float half = 0.5f * (fabsf(dx) * bw + fabsf(dy) * bh);
            const float in = AXE_WALL_INSET < half ? AXE_WALL_INSET : half;
            cx -= dx * in; cy -= dy * in;
            // Never behind the thrower's middle (along the flight, outbound only): just after the throw the box
            // still covers your back, and with your back to a wall the point was in that wall.
            if (f && f->body) {
                const float t = (cx - f->bx) * dx + (cy - f->by) * dy;
                if (t < 0.0f) { cx -= dx * t; cy -= dy * t; }
            }
        }
        const float cy0 = cy;
        if (f && (w[OFF_WEAPON_AIM] & 3) == 0 && f->bottom - f->top > 2.0f * AXE_WALL_BODY_MARGIN) {
            const float lo = f->top + AXE_WALL_BODY_MARGIN, hi = f->bottom - AXE_WALL_BODY_MARGIN;
            if (cy < lo) cy = lo; else if (cy > hi) cy = hi;
        }
        if (f && !f->logged) {
            f->logged = true;
            logmsg("[axe] wall test: box %.1f,%.1f %.1fx%.1f, thrower body y %.1f-%.1f, point %.1f,%.1f (centre y %.1f), aim %d",
                   x, y, bw, bh, f->top, f->bottom, cx, cy, cy0, w[OFF_WEAPON_AIM] & 3);
        }
    }
    out[0] = cx * kTile; out[1] = cy * kTile;
}
static uintptr_t g_wallPointResume = 0;
__declspec(naked) static void det_axeWallPoint() {   // at resetScriptOrigin 0x3f6794, edi = weapon, ecx = level
    __asm {
        sub    esp, 8                       // out[2]
        pushad
        sub    esp, 96
        movups [esp], xmm0
        movups [esp+16], xmm3
        movups [esp+32], xmm4
        movups [esp+48], xmm5
        movups [esp+64], xmm6
        movups [esp+80], xmm7
        lea    eax, [esp+96+32]             // out, above pushad
        push   eax
        push   edi
        call   axe_wall_point
        add    esp, 8
        movups xmm0, [esp]
        movups xmm3, [esp+16]
        movups xmm4, [esp+32]
        movups xmm5, [esp+48]
        movups xmm6, [esp+64]
        movups xmm7, [esp+80]
        add    esp, 96
        popad
        movss  xmm2, dword ptr [esp]        // x / 16
        movss  xmm1, dword ptr [esp+4]      // y / 16
        add    esp, 8
        jmp    dword ptr [g_wallPointResume]
    }
}
// ---- Axe return speed ----
// A thrown dagger/axe flies out at a constant speed for 15 frames (that alone sets how far it goes), stops,
// and then flies home at (timer-15) * 0.1 a frame toward the owner (Weapon::resetScriptOrigin), capped at
// 4.0. An axe (0x80 in the aim byte) keeps exactly that pull for its first AXE_RETURN_HANG frames, so it
// hangs at the far end like a dagger, then adds AXE_RETURN_EXTRA per further frame, capped at
// AXE_RETURN_MAX: home in about 29 frames instead of 43. The catch radius is 10, so 6.5 a frame can't
// overshoot it.
static const float AXE_RETURN_HANG  = 6.0f;
static const float AXE_RETURN_EXTRA = 0.2f;
static const float AXE_RETURN_MAX   = 6.5f;
static const float kZeroF = 0.0f;
static float g_stockReturnAccel = 0.1f, g_stockReturnMax = 4.0f;
static uintptr_t g_returnAccelResume = 0, g_returnMaxResume = 0;
__declspec(naked) static void det_returnAccel() {   // replaces `mulss xmm0,[0.1]` (xmm0 = timer-15; edi = weapon; xmm1 free)
    __asm {
        test  byte ptr [edi+0x2a7], 0x80
        jz    stock
        movaps xmm1, xmm0
        subss xmm1, dword ptr [AXE_RETURN_HANG]
        maxss xmm1, dword ptr [kZeroF]
        mulss xmm1, dword ptr [AXE_RETURN_EXTRA]
        mulss xmm0, dword ptr [g_stockReturnAccel]
        addss xmm0, xmm1
        jmp   dword ptr [g_returnAccelResume]
    stock:
        mulss xmm0, dword ptr [g_stockReturnAccel]
        jmp   dword ptr [g_returnAccelResume]
    }
}
__declspec(naked) static void det_returnMax() {     // replaces `movss xmm1,[4.0]` (edi = weapon)
    __asm {
        test  byte ptr [edi+0x2a7], 0x80
        jz    stock
        movss xmm1, dword ptr [AXE_RETURN_MAX]
        jmp   dword ptr [g_returnMaxResume]
    stock:
        movss xmm1, dword ptr [g_stockReturnMax]
        jmp   dword ptr [g_returnMaxResume]
    }
}
// ---- Axe charge damage ----
// Weapon::doCollision adds (chargeTimer / chargeMax) * 5 to the rolled damage, for anything that charges
// (stock: clubs). A full charge takes 1.5 s, so +5 hardly pays for it on an axe. For an axe the bonus is the
// rolled damage instead (at least 5): a full charge doubles the hit, a half charge adds half. Thrown axes keep
// their charge in flight, so a charged throw gets it too. Replaces `mulss xmm1,[5.0]` (xmm1 = charge ratio,
// xmm2 = rolled damage, edi = weapon); the code after needs xmm6, so every xmm is kept.
static float g_chargeRoll = 0.0f, g_chargeMul = 5.0f, g_stockChargeMul = 5.0f;
static void __cdecl axe_charge_mul(const uint8_t* weapon) {
    g_chargeMul = g_stockChargeMul;
    if (is_axe_weapon(weapon) && g_chargeRoll > g_chargeMul) g_chargeMul = g_chargeRoll;
}
static uintptr_t g_chargeBonusResume = 0;
__declspec(naked) static void det_chargeBonus() {
    __asm {
        movss  dword ptr [g_chargeRoll], xmm2
        pushad
        sub    esp, 128
        movups [esp], xmm0
        movups [esp+16], xmm1
        movups [esp+32], xmm2
        movups [esp+48], xmm3
        movups [esp+64], xmm4
        movups [esp+80], xmm5
        movups [esp+96], xmm6
        movups [esp+112], xmm7
        push   edi
        call   axe_charge_mul
        add    esp, 4
        movups xmm0, [esp]
        movups xmm1, [esp+16]
        movups xmm2, [esp+32]
        movups xmm3, [esp+48]
        movups xmm4, [esp+64]
        movups xmm5, [esp+80]
        movups xmm6, [esp+96]
        movups xmm7, [esp+112]
        add    esp, 128
        popad
        mulss  xmm1, dword ptr [g_chargeMul]
        jmp    dword ptr [g_chargeBonusResume]
    }
}
// ---- Momentum icon on the HUD ----
// While your Momentum streak lasts, the HUD shows the Speedy rabbit with your other statuses. It's only
// drawn: PlayerMenu::drawHud draws each StatusEffect in the player's list (Unit+0x23c) with
// StatusEffect::drawIconAt, and for that loop the list is swapped for a copy with one more entry, a Speedy
// that was built but never started (so no speed). Nothing is added to the player, so nothing reaches other
// games (a real status is copied to them as a working one). The streak lives in the game that decides hits:
// your own in single player, the server's on an MP host (the same slot in its player list). A client doesn't
// know its streak, so it shows no icon.
static const int STATUS_SPEEDY = 4;
struct MomIcon { const void* player; uint8_t* eff; };   // a stand-in Speedy per player it was built with
static MomIcon g_momIcons[4];
static uint8_t* g_momHudPlayer = nullptr;
static void* g_momHudSaved[3];
static void* g_momHudList[65];
static int momentum_stacks_of(const uint8_t* p) {
    for (auto& m : g_momentum) if (m.player == p) return m.stacks;
    return 0;
}
static int momentum_hud_stacks(const uint8_t* p) {
    int st = momentum_stacks_of(p);
    void* srv = g_lastServer;
    if (st || !g_ge || !srv || GetTickCount() - g_lastServerStep > 500) return st;
    uint8_t* g = reinterpret_cast<uint8_t*>(g_ge);
    uint8_t* sg = static_cast<uint8_t*>(srv) + OFF_SERVER_GE;
    uint8_t* pb = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(g + OFF_GE_PLAYERS_BEGIN + 4);
    uint8_t* sb = *reinterpret_cast<uint8_t**>(sg + OFF_GE_PLAYERS_BEGIN);
    uint8_t* se = *reinterpret_cast<uint8_t**>(sg + OFF_GE_PLAYERS_BEGIN + 4);
    for (int i = 0; pb && pe && pb + i * PLAYER_VEC_STRIDE < pe; ++i)
        if (*reinterpret_cast<uint8_t**>(pb + i * PLAYER_VEC_STRIDE) == p) {
            if (sb && se && sb + i * PLAYER_VEC_STRIDE < se) return momentum_stacks_of(*reinterpret_cast<uint8_t**>(sb + i * PLAYER_VEC_STRIDE));
            break;
        }
    return 0;
}
typedef bool (__thiscall *spFromWeak_t)(void* sp, const void* weak);
typedef void* (__thiscall *statusCtor_t)(void* self, const void* sp, int type, int frames, float magnitude);
typedef void (__thiscall *deleteObj_t)(void* self, int flags);
static uint8_t* momentum_icon_effect(uint8_t* p) {
    for (auto& mi : g_momIcons) if (mi.eff && mi.player == p) return mi.eff;
    MomIcon* slot = nullptr;                                 // a free slot, or one whose player is gone
    for (auto& mi : g_momIcons) if (!mi.eff || !is_player_any(mi.player)) { slot = &mi; break; }
    if (!slot) slot = &g_momIcons[0];
    if (slot->eff) { reinterpret_cast<deleteObj_t>(**reinterpret_cast<void***>(slot->eff))(slot->eff, 1); slot->eff = nullptr; }
    if (!g_opnew) return nullptr;
    void* sp[2] = { nullptr, nullptr };
    if (!reinterpret_cast<spFromWeak_t>(g_base + 0x0001c7e0)(sp, p + 8) || !sp[0]) return nullptr;   // Unit's weak_this
    uint8_t* e = static_cast<uint8_t*>(g_opnew(0x214));
    if (e) reinterpret_cast<statusCtor_t>(g_base + 0x003bf640)(e, sp, STATUS_SPEEDY, 6000, 0.0f);
    release_shared_block(sp[1]);
    slot->eff = e; slot->player = p;
    logmsg("[brutalist] momentum icon made for %p", p);
    return e;
}
static void __cdecl momentum_hud_begin(uint8_t* menu) {
    uint8_t* p = *reinterpret_cast<uint8_t**>(menu + 0x20);              // the HUD's player
    if (!p || !is_player_entity(p) || momentum_hud_stacks(p) <= 0) return;
    uint8_t* eff = momentum_icon_effect(p);
    if (!eff) return;
    // drawIconAt pulses an icon's alpha from its frames left (+0x1ec), and the stand-in is never stepped, so
    // it's counted down here (kept above the last 2 s, where icons shake as they run out).
    int& left = *reinterpret_cast<int*>(eff + 0x1ec);
    if (--left < 200) left = 6000;
    void** v = reinterpret_cast<void**>(p + 0x23c);                         // begin, end, capacity
    void** b = static_cast<void**>(v[0]); void** e = static_cast<void**>(v[1]);
    const int n = (b && e > b) ? (int)(e - b) : 0;
    if (n >= 64) return;
    for (int i = 0; i < n; ++i) g_momHudList[i] = b[i];
    g_momHudList[n] = eff;
    g_momHudSaved[0] = v[0]; g_momHudSaved[1] = v[1]; g_momHudSaved[2] = v[2];
    v[0] = g_momHudList; v[1] = v[2] = g_momHudList + n + 1;
    g_momHudPlayer = p;
}
static void __cdecl momentum_hud_end() {
    if (!g_momHudPlayer) return;
    void** v = reinterpret_cast<void**>(g_momHudPlayer + 0x23c);
    v[0] = g_momHudSaved[0]; v[1] = g_momHudSaved[1]; v[2] = g_momHudSaved[2];
    g_momHudPlayer = nullptr;
}
static uintptr_t g_hudBeginResume = 0, g_hudEndResume = 0, g_hudEndSkip = 0;
__declspec(naked) static void det_hudStatusBegin() {   // PlayerMenu::drawHud 0x30eb71, edi = the menu
    __asm {
        pushad
        push edi
        call momentum_hud_begin
        add  esp, 4
        popad
        mov  edx, dword ptr [edi+0x20]                 // replaced: mov edx,[edi+0x20]; mov ecx,edx
        mov  ecx, edx
        jmp  dword ptr [g_hudBeginResume]
    }
}
__declspec(naked) static void det_hudStatusEnd() {     // 0x30ec91, where the loop (and its skips) end
    __asm {
        pushad
        call momentum_hud_end
        popad
        cmp  dword ptr [edi+0x54], 0                   // replaced: cmp [edi+0x54],0; jne 0x30eda3
        jne  skip
        jmp  dword ptr [g_hudEndResume]
    skip:
        jmp  dword ptr [g_hudEndSkip]
    }
}
// ---- Axe throw aim tilt ----
// While charging an axe throw, tilt the axe toward where it will go: up held alone = upright, up + left/right = 45 up, down held =
// 45 down, neither = level. It uses the bow's Weapon::aimAngle (+0x2d0, degrees, positive = up), which
// Weapon::updateSprite already applies to the whole held pose. The angle eases toward the target, stays
// frozen once the axe leaves the hand (so it flies tilted the way it's going), and is 0 for anything else
// an axe does, so normal swings and their hitboxes are untouched. Daggers and other weapons: no change.
// Hooked in Weapon::step right after the stock aim update and before its clamp (-45..74 for melee).
static const size_t OFF_WEAPON_AIMANGLE = 0x2d0;
static const float  AXE_AIM_TILT_DEG    = 45.0f;
static const float  AXE_AIM_UP_DEG      = 80.0f;   // straight up (up held alone)
static void __cdecl axe_aim_tilt(uint8_t* weapon) {
    if (!is_axe_weapon(weapon)) return;
    float& ang = *reinterpret_cast<float*>(weapon + OFF_WEAPON_AIMANGLE);
    if (!weapon[0x2a5]) { ang = 0.0f; return; }              // not a throw (doDaggerThrow)
    if (weapon[0x2a6]) {                                     // in flight: keep the tilt it left with,
        const int kf = axe_flight_pose(weapon);              // and the release pose (see AxeFlightPose)
        if (kf >= 0) weapon[0x27c] = (uint8_t)kf;
        return;
    }
    if (!weapon[0x269]) { ang = 0.0f; return; }              // not swinging
    if (clone_of(weapon)) return;                            // a Party shadow's: your recorded aim (clone_tick)
    const uint8_t* p = *reinterpret_cast<uint8_t**>(weapon + OFF_WEAPON_PARENT);
    float target = 0.0f;
    if (p) {
        const uint8_t aim = axe_aim_from_input(p);
        target = aim == 1 ? AXE_AIM_TILT_DEG : aim == 3 ? AXE_AIM_UP_DEG : aim == 2 ? -AXE_AIM_TILT_DEG : 0.0f;
    }
    ang += (target - ang) * 0.4f;
    if (ang - target < 0.5f && target - ang < 0.5f) ang = target;
}
static uintptr_t g_aimTiltResume = 0, g_aimClampMaxPtr = 0;
__declspec(naked) static void det_aimTilt() {   // at Weapon::step 0x3f0c61, esi = weapon
    __asm {
        pushad
        sub    esp, 128
        movups [esp], xmm0
        movups [esp+16], xmm1
        movups [esp+32], xmm2
        movups [esp+48], xmm3
        movups [esp+64], xmm4
        movups [esp+80], xmm5
        movups [esp+96], xmm6
        movups [esp+112], xmm7
        push   esi
        call   axe_aim_tilt
        add    esp, 4
        movups xmm0, [esp]
        movups xmm1, [esp+16]
        movups xmm2, [esp+32]
        movups xmm3, [esp+48]
        movups xmm4, [esp+64]
        movups xmm5, [esp+80]
        movups xmm6, [esp+96]
        movups xmm7, [esp+112]
        add    esp, 128
        popad
        mov    eax, dword ptr [g_aimClampMaxPtr]          // replaced: movss xmm0,[90.0]; mov eax,[esi+0x31c]
        movss  xmm0, dword ptr [eax]
        mov    eax, dword ptr [esi+0x31c]
        jmp    dword ptr [g_aimTiltResume]
    }
}

// The game only applies aimAngle to a pose when the attack script is marked aimable ([script+0x95], the bow
// scripts), and the heavy swing isn't, so the angle alone changes nothing on screen. Weapon::updateSprite's
// `sprite.setRotation(keyframe degrees)` (0x3f92b7) is redirected here to add the tilt to the axe sprite
// itself: purely visual, hitboxes don't use it. Facing left the sprite is mirrored, so the sign flips.
// While charging: up stands the axe upright, level holds it back over the head, down drops the head low.
// A thrown axe spins end over end while it flies (forward the way it's going), timed from when this copy
// first saw it in the air, so every game spins it the same way whether or not its flight timer runs there.
static const float AXE_SPIN_DEG_PER_MS = 1.44f;   // 24 degrees a frame at 60 fps
static struct { const uint8_t* weapon; DWORD start; } g_axeSpin[16] = {};
static float axe_spin_deg(const uint8_t* weapon) {
    const DWORD now = GetTickCount();
    int slot = -1, free = -1;
    for (int i = 0; i < 16; i++) {
        if (g_axeSpin[i].weapon == weapon) { slot = i; break; }
        if (free < 0 && (!g_axeSpin[i].weapon || now - g_axeSpin[i].start > 10000)) free = i;
    }
    if (slot < 0) { slot = free >= 0 ? free : 0; g_axeSpin[slot] = { weapon, now }; }
    const float d = (float)((now - g_axeSpin[slot].start) % 250u) * AXE_SPIN_DEG_PER_MS;   // 250 ms = one turn
    return weapon[0x268] ? -d : d;                                                           // facingLeft spins the other way
}
static void axe_spin_forget(const uint8_t* weapon) {
    for (auto& s : g_axeSpin) if (s.weapon == weapon) s.weapon = nullptr;
}
static uintptr_t g_setRotation = 0;
static void __cdecl axe_sprite_tilt(const uint8_t* weapon, float* deg) {
    if ((!weapon[0x2a5] && !weapon[0x2a6]) || !is_axe_weapon(weapon)) return;
    if (weapon[0x2a6]) *deg += axe_spin_deg(weapon);                // in flight
    else axe_spin_forget(weapon);                                   // wound up: the next flight spins from 0
    if (!weapon[0x2a5]) return;
    float a = *reinterpret_cast<const float*>(weapon + OFF_WEAPON_AIMANGLE);
    *deg += weapon[0x268] ? -a : a;   // facingLeft (checked in screenshots: aiming up raises the axe head)
}
__declspec(naked) static void stub_axeSpriteRotation() {   // ecx = sprite, [esp+4] = degrees, esi = weapon
    __asm {
        pushad
        lea  eax, [esp+36]
        push eax
        push esi
        call axe_sprite_tilt
        add  esp, 8
        popad
        jmp  dword ptr [g_setRotation]
    }
}

// Write `jmp dest` (or `call dest`) over len expected bytes at rva, NOP-padding the rest. `prefix` bytes
// of the original are kept in front of the call (for P5, whose check has an unrelated mov in the middle).
static bool axe_patch(const char* name, uintptr_t rva, const uint8_t* expect, int len, uint8_t op, void* dest,
                      const uint8_t* prefix = nullptr, int prefixLen = 0) {
    uint8_t buf[64];
    if (len > (int)sizeof(buf) || prefixLen + 5 > len) return false;
    memset(buf, 0x90, len);
    if (prefixLen) memcpy(buf, prefix, prefixLen);
    uint8_t* at = reinterpret_cast<uint8_t*>(g_base + rva) + prefixLen;
    buf[prefixLen] = op;
    *reinterpret_cast<int32_t*>(buf + prefixLen + 1) =
        static_cast<int32_t>(reinterpret_cast<uint8_t*>(dest) - (at + 5));
    bool ok = patch_replace(name, rva, expect, buf, len);
    logmsg("[axe] %s %s", name, ok ? "patched" : "FAILED");
    return ok;
}
// Fix Thor's Hammer ([player] fix_thor_hammer, on by default, live).
//   Club: its "thunder-hammer" WeaponProperties have type-flags 0, so stock it gets none of the Club tree.
// Weapon::initializeWeaponProperties(const string& name) gives every Weapon its own heap copy of the named
// properties (Weapon+0x31c), so we let it run, then set the club bit (0x80 at +0x5c) on that copy. Every
// club check (the stock ones and ours) reads that bit. It swings with player-heavy-swing (no charge
// keyframe), so axe_charge_apply gives it the axe's. The Club Shockwave comes from Player::stopAttack (a club
// released at full charge on the ground), so the hammer gets the whole tree, Shockwave included.
//   Lightning: a weapon with ATTRIBUTE_LIGHTNING (the Equip shrine's hammer, and the debug kit's) calls a
// bolt in Player::step (0x2e7948), but only on the swing AFTER a hit, at the enemy that hit remembered
// (Unit::potentialTargets, filled by onCurrWeaponStopSwinging), and the bolt starts at the ceiling or 256
// px up. The bolt (SPELL_LIGHTNING) reaches down at most 12 tiles from where it starts, so in an open room
// it stopped about 64 px above the enemy. With the fix: the stock bolt is off (its getAttribute call at
// 0x2e7957 answers "none"), and every swing that ends having hit a unit calls the bolt on that unit right
// then, starting at most 160 px up, so it always reaches the floor under the enemy. Same spell and damage as stock,
// but cast on the players' faction (see thor_cast_bolt).
static const uintptr_t RVA_WEAPON_INIT_PROPS = 0x003f9b70;   // Weapon::initializeWeaponProperties (thiscall, ret 4)
static const uintptr_t RVA_WEAPON_GET_ATTR   = 0x003f5970;   // Weapon::getAttribute(AttributeType) (thiscall, ret 4)
static const uintptr_t RVA_STOP_SWINGING     = 0x003048b0;   // Player::onCurrWeaponStopSwinging() (thiscall)
static const float THOR_BOLT_CLIMB = 256.0f;                 // as stock: start up to 256 px above the target
// SPELL_LIGHTNING reaches at most 12 tiles down from where it starts (SpellEntity::initializeProperties,
// `lea eax, [esi+0Ch]` at 0x3a63c1), less than the 256 px climb, so in an open room the stock bolt stopped in
// mid-air. While we make our bolt and add it to the level (where it measures itself), that 12 is 24 (384 px).
// It still stops at the first solid tile (the floor under the enemy). The Lightning spell and every other
// bolt keep 12. Rift harness: 256 up, 272 long.
static uint8_t* g_boltReachImm = nullptr;
static const uint8_t THOR_BOLT_REACH_TILES = 24;
static void bolt_reach(uint8_t tiles) {
    if (!g_boltReachImm) return;
    *g_boltReachImm = tiles;
    FlushInstructionCache(GetCurrentProcess(), g_boltReachImm, 1);
}
typedef void (__fastcall *weaponInitProps_t)(void* self, void* edx, void* name);
static weaponInitProps_t g_weaponInitPropsTramp = nullptr;
static void __fastcall det_weaponInitProps(void* self, void* edx, void* name) {
    g_weaponInitPropsTramp(self, edx, name);
    uint8_t* props = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(self) + OFF_WEAPON_PROPS);
    if (g_fixThorHammer && props && game_str_is(props, "thunder-hammer")) props[0x5c] |= 0x80;
}
static void* weapon_get_attr(void* weapon, int type) {
    return reinterpret_cast<void* (__fastcall*)(void*, void*, int)>(g_base + RVA_WEAPON_GET_ATTR)(weapon, nullptr, type);
}
// Player::step's call to getAttribute(ATTRIBUTE_LIGHTNING): "none" while the fix is on (we cast it ourselves).
static void* __fastcall stockBoltGetAttr(void* weapon, void* edx, int type) {
    return g_fixThorHammer ? nullptr : weapon_get_attr(weapon, type);
}
static bool level_point_solid(void* level, float x, float y) {   // Level::isPointSolid: ecx, x in xmm1, y in xmm2
    uintptr_t fn = g_base + 0x0024b240;
    bool r;
    __asm {
        movss xmm1, x
        movss xmm2, y
        mov   ecx, level
        call  fn
        mov   r, al
    }
    return r;
}
// Our bolts, for a few seconds each (a bolt lasts well under one). SpellEntity::doCollision is where a spell
// hurts what it touches, and neutral spells hurt everyone, so det_spellCollision skips the collision of our
// bolts with players and anything on the players' side (FACTION_PLAYER: allies, summons, pets).
struct ThorBolt { const void* spell; ULONGLONG until; };
static ThorBolt g_thorBolts[16];
static void thor_bolt_track(const void* spell) {
    const ULONGLONG now = GetTickCount64();
    ThorBolt* slot = &g_thorBolts[0];   // a free or expired slot, else the oldest (not a live bolt at random)
    for (auto& b : g_thorBolts) {
        if (!b.spell || b.until < now) { slot = &b; break; }
        if (b.until < slot->until) slot = &b;
    }
    slot->spell = spell; slot->until = now + 3000;
}
static bool thor_bolt_is_ours(const void* spell) {
    const ULONGLONG now = GetTickCount64();
    for (auto& b : g_thorBolts) if (b.spell == spell && b.until >= now) return true;
    return false;
}
// A bolt is ours when we made it in this game, or when its caster (+0x218) is a player: in co-op the bolt
// other games get is a network copy at another address (its caster resolved to that game's copy of the
// swinger), and that copy used to hit the swinger and allies there. A player-cast lightning sparing the
// player's side is what our own bolt does anyway.
static bool thor_bolt_skips(const uint8_t* spell, void* const* other) {   // called from det_spellCollision
    if (!spell || !other || !*other || *reinterpret_cast<const int*>(spell + 0x224) != 16) return false;   // SPELL_LIGHTNING
    if (!thor_bolt_is_ours(spell) && !is_player_any(*reinterpret_cast<void* const*>(spell + 0x218))) return false;
    const uint8_t* o = static_cast<const uint8_t*>(*other);
    if (!o[0x161] || !(is_player_any(o) || *reinterpret_cast<const int*>(o + 0x158) == 0)) return false;   // a unit on our side
    static const void* lastSpell = nullptr; static const void* lastUnit = nullptr;
    if (lastSpell != spell || lastUnit != o) { lastSpell = spell; lastUnit = o; logmsg("[thor] bolt %p spares %p", spell, o); }
    return true;
}
// The bolt, as Player::step builds it: make_shared<SpellEntity>(shared_from_unit(), SPELL_LIGHTNING, faction 2,
// x, y) (0x3061a0: ecx = out, edx = &source, args &type &faction &x &y, caller pops), added to the level, with
// its damage (+0x1fc / +0x200) from the player's stat 5.
static void thor_cast_bolt(uint8_t* p, const uint8_t* target) {
    void* level = *reinterpret_cast<void**>(p + OFF_ENT_LEVEL2);
    if (!level) return;
    const float tx = *reinterpret_cast<const float*>(target + 0xac), ty = *reinterpret_cast<const float*>(target + 0xb0);
    const float cx = tx + *reinterpret_cast<const float*>(target + 0xc0) * 0.5f;   // the column the bolt is drawn in
    float x = cx - 12.5f;
    // Climb in 16 px steps to the last open spot under the ceiling. The bolt measures its length from the
    // tile it starts in down to the first solid one, so one started inside the ceiling (as the stock climb
    // does) has no length at all: under a low ceiling there was no bolt.
    float y = ty;
    while (y - 16.0f >= ty - THOR_BOLT_CLIMB && !level_point_solid(level, cx, y - 16.0f)) y -= 16.0f;
    void* src[2] = { nullptr, nullptr };
    void* res[2] = { nullptr, nullptr };
    // Faction 0 (the players' side), not stock's 2 (neutral, hurts everyone). Every game's copy takes its
    // faction from the host's entity state (SpellEntity::setEntityState writes +0x158), and the stock lightning
    // collision skips its own faction, so the bolt spares players even in games without the mod.
    int spellType = 16, faction = 0;
    uintptr_t fromUnit = g_base + 0x003ead70, makeSpell = g_base + 0x003061a0;
    bolt_reach(THOR_BOLT_REACH_TILES);
    __asm {
        lea   eax, src
        push  eax
        mov   ecx, p
        call  fromUnit
        lea   eax, y
        push  eax
        lea   eax, x
        push  eax
        lea   eax, faction
        push  eax
        lea   eax, spellType
        push  eax
        lea   edx, src
        lea   ecx, res
        call  makeSpell
        add   esp, 16
    }
    release_shared_block(src[1]);
    uint8_t* spell = static_cast<uint8_t*>(res[0]);
    if (!spell) { bolt_reach(12); release_shared_block(res[1]); return; }
    g_addEntityTramp(level, res);   // the bolt measures itself here (SpellEntity::setLevel -> initializeProperties)
    bolt_reach(12);
    thor_bolt_track(spell);
    auto getStat = reinterpret_cast<int (__fastcall*)(void*, void*, int)>(g_base + 0x002cbd40);
    *reinterpret_cast<int*>(spell + 0x1fc) = 10 - (int)((float)getStat(p, nullptr, 5) * -0.5f);
    *reinterpret_cast<int*>(spell + 0x200) = 13 - (int)((float)getStat(p, nullptr, 5) * -0.8f);
    logmsg("[thor] lightning bolt at %.1f,%.1f (%.0f up, %.0f long) on %p at %.1f,%.1f", x, y, ty - y,
           *reinterpret_cast<const float*>(spell + 0xc4), target, tx, ty);
    release_shared_block(res[1]);
}
typedef void (__fastcall *stopSwinging_t)(void* self, void* edx);
static stopSwinging_t g_stopSwingingTramp = nullptr;
static void __fastcall det_stopSwinging(void* self, void* edx) {
    uint8_t* p = static_cast<uint8_t*>(self);
    uint8_t* w = p ? *reinterpret_cast<uint8_t**>(p + OFF_PLAYER_CURRWEAPON) : nullptr;
    if (g_fixThorHammer && w && !p[0xa2] && weapon_get_attr(w, ATTRIBUTE_LIGHTNING)) {
        uint8_t** b = *reinterpret_cast<uint8_t***>(w + 0x1c8);   // Weapon: units hit this swing (shared_ptr<Unit>)
        uint8_t** e = *reinterpret_cast<uint8_t***>(w + 0x1cc);
        if (b && e > b && b[0] && b[0][0x161] && !b[0][0xa2]) thor_cast_bolt(p, b[0]);   // isUnit, not dead
    }
    g_stopSwingingTramp(self, edx);
}
static void install_thor_hammer_club() {
    const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};   // push ebp; mov ebp,esp; push -1
    g_weaponInitPropsTramp = reinterpret_cast<weaponInitProps_t>(
        install_detour(RVA_WEAPON_INIT_PROPS, (void*)&det_weaponInitProps, 5, pro, 5));
    g_stopSwingingTramp = reinterpret_cast<stopSwinging_t>(
        install_detour(RVA_STOP_SWINGING, (void*)&det_stopSwinging, 5, pro, 5));
    bool sb = redirect_call(0x002e7957, g_base + RVA_WEAPON_GET_ATTR, (void*)&stockBoltGetAttr);
    {   // the bolt's reach (12 tiles), written only around our own bolt's creation
        uint8_t* at = reinterpret_cast<uint8_t*>(g_base + 0x003a63c1);
        const uint8_t want[3] = {0x8D, 0x46, 0x0C};                      // lea eax, [esi+0Ch]
        DWORD oldp;
        if (memcmp(at, want, 3) == 0 && VirtualProtect(at, 3, PAGE_EXECUTE_READWRITE, &oldp)) g_boltReachImm = at + 2;
    }
    logmsg("[vultra] Fix Thor's Hammer: club flag %s, bolt on hit %s, stock bolt off %s, bolt reach %s (fix %d)",
           g_weaponInitPropsTramp ? "installed" : "FAILED", g_stopSwingingTramp ? "installed" : "FAILED",
           sb ? "installed" : "FAILED", g_boltReachImm ? "installed" : "FAILED", (int)g_fixThorHammer);
}
static void install_axe_tree() {
    // vtable copy (RTTI locator + 4 slots), with our initSkillStrings and levelUp.
    void** club = reinterpret_cast<void**>(g_base + RVA_CLUB_VTABLE);
    for (int i = 0; i < 5; i++) g_axeVtbl[i] = club[i - 1];
    g_clubInitStrings = reinterpret_cast<affInit_t>(club[1]);
    g_axeVtbl[2] = reinterpret_cast<void*>(&axe_initSkillStrings);
    g_axeVtbl[3] = reinterpret_cast<void*>(&axe_levelUp);

    const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};   // push ebp; mov ebp,esp; push -1
    g_getNewAffTramp = reinterpret_cast<getNewAff_t>(install_detour(RVA_GET_NEW_AFFINITY, (void*)&det_getNewAffinity, 5, pro, 5));
    g_setStartAffsTramp = reinterpret_cast<setStartAffs_t>(install_detour(RVA_SET_STARTING_AFFS, (void*)&det_setStartingAffinities, 5, pro, 5));
    logmsg("[axe] factory hook %s, starting-trees hook %s",
           g_getNewAffTramp ? "installed" : "FAILED", g_setStartAffsTramp ? "installed" : "FAILED");
    if (!g_getNewAffTramp) return;   // without the factory the tree can't exist; leave the weapons stock

    g_axeStunApply   = g_base + 0x002d339b;
    g_axeStunSkip    = g_base + 0x002d340e;
    g_axeStunNotClub = g_base + 0x002d33c7;
    g_axeChargeResume = g_base + 0x002d3645;
    {
        const uint8_t cpro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
        g_cancelAttackTramp = reinterpret_cast<cancelAttack_t>(install_detour(0x002d46a0, (void*)&det_cancelAttack, 6, cpro, 6));
        g_handleInputTramp = reinterpret_cast<handlePlayerInput_t>(install_detour(0x001c5040, (void*)&det_handlePlayerInput, 5, pro, 5));
        g_playerDrawTramp = reinterpret_cast<playerDraw_t>(install_detour(0x002f21b0, (void*)&det_playerDraw, 5, pro, 5));
        logmsg("[axe] throw aim arrow hook %s", g_playerDrawTramp ? "installed" : "FAILED");
        g_moveHorizTramp = reinterpret_cast<moveHorizontal_t>(install_detour(0x002cde30, (void*)&det_moveHorizontal, 5, pro, 5));
        logmsg("[axe] throw recoil hook %s", g_moveHorizTramp ? "installed" : "FAILED");
        logmsg("[axe] cancel-keeps-charge hook %s, release-while-swap hook %s",
               g_cancelAttackTramp ? "installed" : "FAILED", g_handleInputTramp ? "installed" : "FAILED");
    }
    const uint8_t p1[] = {0x8A,0x42,0x5C,0xC0,0xE8,0x07,0x24,0x01,0x74,0x35,0x80,0xBF,0xE8,0x09,0x00,0x00,0x00,0x74,0x73};
    const uint8_t p2[] = {0x8A,0x41,0x5C,0xC0,0xE8,0x07,0x24,0x01,0x74,0x29,0x80,0xBF,0xE9,0x09,0x00,0x00,0x00,0x74,0x20,
                          0xC6,0x82,0x8C,0x02,0x00,0x00,0x01,0x80,0xBF,0xEB,0x09,0x00,0x00,0x00,0x74,0x10,0x8B,0x87,0xB8,
                          0x76,0x00,0x00,0xC7,0x80,0x94,0x02,0x00,0x00,0x28,0x00,0x00,0x00};
    const uint8_t p4[] = {0x8A,0x40,0x5C,0xC0,0xE8,0x07,0x24,0x01};
    const uint8_t p5[] = {0x8A,0x40,0x5C,0x8B,0x8E,0x18,0x03,0x00,0x00,0xD0,0xE8,0x24,0x01};
    const uint8_t p6[] = {0x8A,0x41,0x5C,0xD0,0xE8,0x24,0x01};
    const uint8_t p7[] = {0x8A,0x40,0x5C,0xD0,0xE8,0x24,0x01};
    axe_patch("attack: stun (lv1)",          0x002d3388, p1, sizeof(p1), 0xE9, (void*)&det_axeStun);
    axe_patch("attack: charge/throw (lv2-4)", 0x002d3612, p2, sizeof(p2), 0xE9, (void*)&det_axeCharge);
    axe_patch("stepSwing: charged ding",     0x003f033a, p4, sizeof(p4), 0xE8, (void*)&stub_clubOrAxe_eax);
    axe_patch("stepSwing: throw",            0x003f076e, p5, sizeof(p5), 0xE8, (void*)&stub_daggerOrAxe_eax, p5 + 3, 6);
    axe_patch("interpolate: net throw",      0x002f09e8, p6, sizeof(p6), 0xE8, (void*)&stub_daggerOrThrownAxe_ecx);
    const uint8_t pState[] = {0x8A,0x4A,0x5C,0xD0,0xE9,0x80,0xE1,0x01};
    axe_patch("entity state: net throw sent", 0x002ee4f7, pState, sizeof(pState), 0xE8, (void*)&stub_daggerOrAxe_cl_state);
    // (No "attack: throw damage" patch: that check picks the thrown-dagger damage stat, +0x910, over the
    // melee one, +0x90c. A thrown axe stays on the melee stat (strength), the same as its swings.)
    (void)p7;
    const uint8_t p8[] = {0xC6,0x86,0xA6,0x02,0x00,0x00,0x01};   // mov byte [esi+0x2a6],1
    const uint8_t p9[] = {0xF3,0x0F,0x11,0x87,0xB4,0x00,0x00,0x00,0x0F,0x28,0xE8,0xC7,0x87,0xB8,0x00,0x00,0x00,
                          0x00,0x00,0x00,0x00,0x0F,0x57,0xD2,0xEB,0x81};   // vx = xmm0; xmm5 = xmm0; vy = 0; xmm2 = 0; jmp
    g_throwStartResume  = g_base + 0x003f07de;
    g_throwFlightResume = g_base + 0x003f6656;
    axe_patch("stepSwing: throw aim",        0x003f07d7, p8, sizeof(p8), 0xE9, (void*)&det_throwStart);
    axe_patch("flight: aimed outbound",      0x003f66bb, p9, sizeof(p9), 0xE9, (void*)&det_throwFlight);
    // movss xmm1,[edi+0xc4]; movss xmm2,[edi+0xc0]; mulss xmm1,xmm7; mulss xmm2,xmm7; addss xmm1,[edi+0xb0];
    // addss xmm2,[edi+0xac]; mulss xmm1,[1/16]; mulss xmm2,[1/16] (the last two absolute, so only 40 bytes are
    // matched and the stub jumps past all 56)
    const uint8_t p11[] = {0xF3,0x0F,0x10,0x8F,0xC4,0x00,0x00,0x00, 0xF3,0x0F,0x10,0x97,0xC0,0x00,0x00,0x00,
                           0xF3,0x0F,0x59,0xCF, 0xF3,0x0F,0x59,0xD7, 0xF3,0x0F,0x58,0x8F,0xB0,0x00,0x00,0x00,
                           0xF3,0x0F,0x58,0x97,0xAC,0x00,0x00,0x00};
    g_wallPointResume = g_base + 0x003f67cc;
    axe_patch("flight: axe wall point",      0x003f6794, p11, sizeof(p11), 0xE9, (void*)&det_axeWallPoint);
    // mov eax,[esi+0x31c]; movss xmm0,[0xb20604] (the 90-degree clamp; absolute, so it's relocated)
    uint8_t p10[] = {0x8B,0x86,0x1C,0x03,0x00,0x00,0xF3,0x0F,0x10,0x05,0x00,0x00,0x00,0x00};
    *reinterpret_cast<uint32_t*>(p10 + 10) = static_cast<uint32_t>(g_base + 0x00720604);
    g_aimClampMaxPtr = g_base + 0x00720604;
    g_aimTiltResume  = g_base + 0x003f0c6f;
    axe_patch("step: throw aim tilt",        0x003f0c61, p10, sizeof(p10), 0xE9, (void*)&det_aimTilt);
    {   // the return trip's pull and speed cap (absolute operands, so relocated)
        uint8_t pa[8] = {0xF3,0x0F,0x59,0x05,0,0,0,0}, pm[8] = {0xF3,0x0F,0x10,0x0D,0,0,0,0};
        *reinterpret_cast<uint32_t*>(pa + 4) = static_cast<uint32_t>(g_base + 0x0071f8c4);
        *reinterpret_cast<uint32_t*>(pm + 4) = static_cast<uint32_t>(g_base + 0x007203b4);
        g_stockReturnAccel = *reinterpret_cast<float*>(g_base + 0x0071f8c4);
        g_stockReturnMax   = *reinterpret_cast<float*>(g_base + 0x007203b4);
        g_returnAccelResume = g_base + 0x003f65a7;
        g_returnMaxResume   = g_base + 0x003f662a;
        axe_patch("flight: return pull",  0x003f659f, pa, sizeof(pa), 0xE9, (void*)&det_returnAccel);
        axe_patch("flight: return speed", 0x003f6622, pm, sizeof(pm), 0xE9, (void*)&det_returnMax);
    }
    {   // Momentum icon on the HUD: around PlayerMenu::drawHud's status-icon loop
        const uint8_t hb[5]  = {0x8B, 0x57, 0x20, 0x8B, 0xCA};
        const uint8_t he[10] = {0x83, 0x7F, 0x54, 0x00, 0x0F, 0x85, 0x08, 0x01, 0x00, 0x00};
        g_hudBeginResume = g_base + 0x0030eb76;
        g_hudEndResume   = g_base + 0x0030ec9b;
        g_hudEndSkip     = g_base + 0x0030eda3;
        axe_patch("hud: momentum icon (start)", 0x0030eb71, hb, sizeof(hb), 0xE9, (void*)&det_hudStatusBegin);
        axe_patch("hud: momentum icon (end)",   0x0030ec91, he, sizeof(he), 0xE9, (void*)&det_hudStatusEnd);
    }
    {   // Momentum count in the synced player state (momentum_state_out / momentum_state_in)
        const uint8_t sp[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_playerGetStateTramp = install_detour(0x002ee2c0, (void*)&det_playerGetState, 5, sp, 5);
        g_playerSetStateTramp = install_detour(0x002eef10, (void*)&det_playerSetState, 5, sp, 5);
        logmsg("[brutalist] momentum state sync %s", g_playerGetStateTramp && g_playerSetStateTramp ? "installed" : "FAILED");
    }
    {   // charge bonus in Weapon::doCollision (absolute operand, so relocated)
        uint8_t pc[8] = {0xF3,0x0F,0x59,0x0D,0,0,0,0};
        *reinterpret_cast<uint32_t*>(pc + 4) = static_cast<uint32_t>(g_base + 0x0071ef50);
        g_stockChargeMul = *reinterpret_cast<float*>(g_base + 0x0071ef50);
        g_chargeBonusResume = g_base + 0x003fa7f3;
        axe_patch("doCollision: axe charge bonus", 0x003fa7eb, pc, sizeof(pc), 0xE9, (void*)&det_chargeBonus);
    }
    g_resetOriginTramp = reinterpret_cast<resetScriptOrigin_t>(install_detour(0x003f6250, (void*)&det_resetScriptOrigin, 5, pro, 5));
    logmsg("[axe] resetScriptOrigin: flight pose hook %s", g_resetOriginTramp ? "installed" : "FAILED");
    g_setRotation = g_base + 0x00412ba0;   // sf::Transformable::setRotation(float)
    bool rot = redirect_call(0x003f92b7, g_setRotation, (void*)&stub_axeSpriteRotation);
    logmsg("[axe] updateSprite: tilt rotation %s", rot ? "patched" : "FAILED");
}

// ---- Stages per act and bosses per act ([difficulty]) ---------------------------------------------
// GameEngine::loadNextLevel makes a dungeon floor with LevelGenerator::generateFloor(seed, floorIndex)
// (pushed at 0x1c3bd0) and then adds 1 to floorIndex. generateFloor takes act = floor / 3, and the stage in
// the act (floor % 3) decides the floor: stage 1 (floors 1, 4, 7, 10) has the locked door to the branch,
// stage 2 (2, 5, 8, 11) the boss. Floor 12 is the final fight. Rather than change the generator, the floor
// asked for is swapped just before that push, so the game's counter (and everything that reads it: the
// campfires, floor names, scaling) always holds a stock floor number. With S stages an act is S - 2 stage 0
// floors, then the locked door floor, then the boss floor. S = 2 starts at the locked door floor, S = 1 is
// only the boss floor. The locked door's branch level and the final fight are left alone.
static int g_stageAct = -1;          // the act the extra stage 0 floors were counted for
static int g_stageRepeatsLeft = 0;   // stage 0 floors still to make in that act after the current one
static void __cdecl stage_remap(uint8_t* ge) {
    int& f = *reinterpret_cast<int*>(ge + OFF_FLOORINDEX);
    const int S = g_stagesPerAct;
    if (S == 3 || f < 0 || f >= 12) return;
    const int act = f / 3, stage = f % 3;
    int want = f;
    if (stage == 0) {
        g_stageAct = act;
        g_stageRepeatsLeft = S > 3 ? S - 3 : 0;
        want = S >= 3 ? act * 3 : S == 2 ? act * 3 + 1 : act * 3 + 2;
    } else if (stage == 1) {
        if (g_stageAct == act && g_stageRepeatsLeft > 0) { --g_stageRepeatsLeft; want = act * 3; }
        else if (S == 1) want = act * 3 + 2;
    }
    if (want != f) {
        logmsg("[stages] act %d: floor %d -> %d (%d stages, %d more stage 0 floors)", act, f, want, S, g_stageRepeatsLeft);
        f = want;
    }
}
static void* g_genFloorTramp = nullptr;
__declspec(naked) static void det_genFloor() {   // at `push dword ptr [edi+0x3c0]`, edi = GameEngine
    __asm {
        pushad
        push edi
        call stage_remap
        add  esp, 4
        popad
        jmp  dword ptr [g_genFloorTramp]
    }
}
// Bosses per act: LevelGenerator::addRandomEnemies calls addBoss(level, roomX, roomY) (thiscall, ret 0xc)
// once, for the boss room (0x28d99c). It is called that many times. Each call picks a boss for the act,
// skipping ones already spawned (LevelGenerator+0x34) like stock, and adds it to the level. The level keeps
// its live bosses in a set (Level+0x1038), so several at once is something the game handles.
static uintptr_t g_addBossVA = 0;
// Keys per level: every boss drops its treasure key through Level::spawnBossReward (0x2594e0, ecx = level,
// xmm1 / xmm2 = x / y, no stack arguments), once when it dies. The level's K keys are shared out over its N
// bosses so the last one always completes the total: the i-th to die drops K*i/N - K*(i-1)/N (rounded down).
// 1 key and 2 bosses: 0, 1. 2 keys: 1, 1. 3 keys: 1, 2. A boss that didn't come from the boss room code
// (side levels) is on its own and drops all K. Keyed by level, and forgotten when the level is destroyed.
// Locked because on an MP host the server's game runs on its own thread.
struct BossKeys { void* level; int bosses, killed; };
static BossKeys g_bossKeys[8];
static SRWLOCK g_bossKeysLock = SRWLOCK_INIT;
static void boss_keys_set(void* level, int bosses) {   // bosses 0: forget the level
    AcquireSRWLockExclusive(&g_bossKeysLock);
    BossKeys* slot = nullptr;
    for (auto& b : g_bossKeys) if (b.level == level) slot = &b;
    if (!slot && bosses) for (auto& b : g_bossKeys) if (!b.level) { slot = &b; break; }
    if (slot) *slot = bosses ? BossKeys{ level, bosses, 0 } : BossKeys{};
    ReleaseSRWLockExclusive(&g_bossKeysLock);
}
static void* g_bossRewardTramp = nullptr;
static void __cdecl boss_reward(void* level, float x, float y) {
    const int keys = g_keysPerLevel;
    int n = 1, i = 1;
    AcquireSRWLockExclusive(&g_bossKeysLock);
    for (auto& b : g_bossKeys) if (b.level == level && b.killed < b.bosses) { n = b.bosses; i = ++b.killed; break; }
    ReleaseSRWLockExclusive(&g_bossKeysLock);
    const int drop = keys * i / n - keys * (i - 1) / n;
    logmsg("[keys] boss %d of %d died: %d key(s) (%d per level)", i, n, drop, keys);
    for (int k = 0; k < drop; k++) {
        float kx = x + (k & 1 ? 5.0f : -5.0f) * (float)((k + 1) / 2);   // side by side, not all on one spot
        __asm {
            movss xmm1, kx
            movss xmm2, y
            mov   ecx, level
            call  dword ptr [g_bossRewardTramp]
        }
    }
}
__declspec(naked) static void det_bossReward() {
    __asm {
        push ebp
        mov  ebp, esp
        sub  esp, 8
        movss dword ptr [esp+4], xmm2
        movss dword ptr [esp], xmm1
        push ecx
        call boss_reward
        mov  esp, ebp
        pop  ebp
        ret
    }
}
typedef void (__fastcall *levelDtor_t)(void* self, void* edx);
static levelDtor_t g_levelDtorTramp = nullptr;
static void __fastcall det_levelDtor(void* self, void* edx) {
    boss_keys_set(self, 0);   // a new level can get the same address
    g_levelDtorTramp(self, edx);
}
static void __fastcall det_addBoss(void* gen, void*, void* level, int rx, int ry) {
    typedef void (__fastcall *addBoss_t)(void*, void*, void*, int, int);
    const int n = g_bossesPerAct;
    boss_keys_set(level, n);
    for (int i = 0; i < n; i++) reinterpret_cast<addBoss_t>(g_addBossVA)(gen, nullptr, level, rx, ry);
    if (n > 1) logmsg("[stages] boss room %d,%d: %d bosses", rx, ry, n);
}
// ---- Challenge rules ([challenges]) ----------------------------------------------------------------------------
// Each player's own game applies the rules to its own player (the rules are synced from the host like the
// rest of the config). Every equip and every use of an item goes through Inventory::useItemAt(x, y,
// useOnInventory, noEffects), the click on an inventory cell: Item::use (potions, scrolls, books, food),
// equipMeleeWeapon, equipRangedWeapon and Item::equip (worn gear) are all called from it, and so are
// Inventory::equipItem and Inventory::setStartingWeapon, which the start kit uses. Refusing the click there
// leaves the item in the pack. Inventory+0x300 is the item grid (shared_ptr<Item> items[x][y]), +0x2cc
// movingItem (the click only drops what is being moved), +0x2f4 usingItemOnItem with the item being used
// at +0x2ec/+0x2f0 (a scroll used on another item: the clicked cell is its target). Item+0x20c itemType,
// +0x204 equipSlot (0-6 worn: head, neck, chest, hands, two rings, feet).
static volatile bool g_ruleInStartKit = false;   // inside PlayerCustomizer::setStartingItems (det_setStartingItems)
static const char* rule_blocks_item(const uint8_t* item) {
    const int t = *reinterpret_cast<const int*>(item + 0x20c);
    const unsigned slot = *reinterpret_cast<const unsigned*>(item + 0x204);
    if (g_ruleNoArmor && slot <= 6) return "no armor";
    if (g_ruleNoWeapons && t > 44 && t < 91) return "no weapons";             // ITEMTYPE_MELEE_WEAPON_START.._END
    if (g_ruleNoBows && t > 92 && t < 97) return "no bows";                   // ITEMTYPE_RANGED_WEAPON_START.._END
    if (g_ruleNoBombs && t == ITEMTYPE_BOMB) return "no bombs";
    if (g_ruleNoPotions && t > 5 && t < 32) return "no potions";              // ITEMTYPE_POTION_START.._END
    if (g_ruleNoScrolls && t > 33 && t < 42) return "no scrolls";             // ITEMTYPE_SCROLL_START.._END
    if (g_ruleNoBooks && t == 216) return "no spell books";                   // ITEMTYPE_SPELL_BOOK
    if (g_ruleNoFood && (t == 217 || (t >= 224 && t <= 228))) return "no food";   // pork chop, chickens, eye, sashimi, candy
    if (g_ruleInStartKit && g_ruleStartUnequipped && t > 44 && t < 97 && t != 91 && t != 92)
        return "start with weapons unequipped";
    return nullptr;
}
// Inventory::isItemEquipped(shared_ptr<Item>) -- thiscall, the shared_ptr by value (callee releases it).
__declspec(naked) static bool inv_is_equipped(void* inv, void* itemPtr, void* itemCtrl) {
    __asm {
        push ebp
        mov  ebp, esp
        push dword ptr [ebp+0x10]
        push dword ptr [ebp+0x0c]
        mov  ecx, [ebp+0x08]
        mov  eax, g_base
        add  eax, 0x002130c0
        call eax
        mov  esp, ebp
        pop  ebp
        ret
    }
}
// The restriction rules' challenges. chal_rule_on: that ChalSet's rules are on now.
static bool chal_rule_on(int set) {
    switch (set) {
    case CS_NO_ARMOR:       return g_ruleNoArmor;
    case CS_NO_WEAPONS:     return g_ruleNoWeapons;
    case CS_NO_RANGED:      return g_ruleNoBows && g_ruleNoBombs;
    case CS_NO_CONSUMABLES: return g_ruleNoPotions && g_ruleNoScrolls;
    case CS_NO_SPELLS:      return g_ruleNoBooks && g_ruleNoStartSpells;
    case CS_NO_TREES:       return g_ruleNoSkillTrees;
    case CS_NO_BACKGROUNDS: return g_ruleNoBackgrounds;
    case CS_NO_KEYS:        return g_ruleNoKeys;
    case CS_NO_CARRYING:    return g_ruleNoCarrying && g_ruleNoFairies;
    case CS_BOMBS_ONLY:     return g_ruleBombsOnly;
    }
    return false;
}
// A character as the run starts: nothing on it from before the rule was turned on (gear, spells, a background, skill
// levels), and for the bombs one its unlimited bombs. What is equipped, as Inventory::isItemEquipped looks: +0x338 and
// +0x340 (the weapon slots), and the worn gear, vector<shared_ptr<Item>> +0x30c.
static bool chal_rule_char_ok(const uint8_t* p, int set) {
    const uint8_t* inv = p + OFF_PLAYER_INVENTORY;
    auto bad = [set](const uint8_t* item) {
        if (!item) return false;
        const int t = *reinterpret_cast<const int*>(item + 0x20c);
        return set == CS_NO_ARMOR   ? *reinterpret_cast<const unsigned*>(item + 0x204) <= 6
             : set == CS_NO_WEAPONS ? t > 44 && t < 91
             : (t > 92 && t < 97) || t == ITEMTYPE_BOMB;   // CS_NO_RANGED
    };
    switch (set) {
    case CS_NO_ARMOR: case CS_NO_WEAPONS: case CS_NO_RANGED: {
        if (bad(*reinterpret_cast<const uint8_t* const*>(inv + 0x338)) || bad(*reinterpret_cast<const uint8_t* const*>(inv + 0x340))) return false;
        const uint8_t* const* b = *reinterpret_cast<const uint8_t* const* const*>(inv + 0x30c);
        const uint8_t* const* e = *reinterpret_cast<const uint8_t* const* const*>(inv + 0x310);
        for (; b && b < e; b += 2) if (bad(*b)) return false;
        return true;
    }
    case CS_NO_SPELLS: {
        void* const* b = *reinterpret_cast<void* const* const*>(p + 0x87c);   // Player::skills
        void* const* e = *reinterpret_cast<void* const* const*>(p + 0x880);
        for (; b && b < e; ++b) if (*b) return false;
        return true;
    }
    case CS_NO_TREES: {
        const uint8_t* const* b = *reinterpret_cast<const uint8_t* const* const*>(p + OFF_PLAYER_AFFS);
        const uint8_t* const* e = *reinterpret_cast<const uint8_t* const* const*>(p + OFF_PLAYER_AFFS + 4);
        for (; b && b < e; ++b) if (*b && *reinterpret_cast<const int*>(*b + 0x24) > 0) return false;
        return true;
    }
    case CS_NO_BACKGROUNDS:   // extras: chal_char_ok
        return p[BGP_OFF_PLR_BG] == 0;
    case CS_BOMBS_ONLY: {
        if (p[0xa2]) return true;   // another player's: their own game looks
        const uint8_t* const* const* cols = *reinterpret_cast<const uint8_t* const* const* const*>(inv + 0x300);
        for (int x = 0; cols && x < 7; x++)
            for (int y = 0; cols[x] && y < 5; y++)
                if (const uint8_t* item = cols[x][y * 2])
                    if (*reinterpret_cast<const int*>(item + 0x20c) == ITEMTYPE_BOMB && item[OFF_ITEM_PERMCURSE]) return true;
        return false;
    }
    }
    return true;
}
typedef void (__fastcall *useItemAt_t)(void* inv, void* edx, int x, int y, int useOnInventory, int noEffects);
static useItemAt_t g_useItemAtTramp = nullptr;
static void __fastcall det_useItemAt(void* inv, void* edx, int x, int y, int useOnInventory, int noEffects);

// ---- Ascetic: confirm before breaking the vow ------------------------------------------------------------------
// Inventory::useItemAt breaks an Ascetic's vow (Player::breakAsceticVow, Player+0x8d8 asceticVow) when it
// equips an equipable item that isn't a melee weapon or a bow-slot item: worn gear. Only the game that runs
// the player does it (breakAsceticVow skips a player with Entity::clientSide +0xa2 set), so the question is
// asked there too. When that player's menu confirm (PlayerMenu::attack) would equip such an item, the equip
// waits and a Yes / No box shows over that player's own menu (drawn after PlayerMenu::drawMenu, so it covers
// nobody else's). That menu's buttons answer it: a direction switches between the two, confirm picks one,
// back or closing the menu is No. No is picked to start with. Yes runs the held useItemAt.
struct AsceticAsk { uint8_t* menu; void* inv; const void* item; int x, y, useOnInv, noEffects; bool yes; };
static AsceticAsk g_asceticAsk[4];
// g_asceticAttackMenu (with the picker's hooks, above): inside PlayerMenu::attack, its menu (game thread only)
static bool g_asceticBypass = false;             // a Yes running the held equip
static const size_t OFF_MENU_OPEN = 0x335d;      // PlayerMenu::menuOpen
static const size_t OFF_MENU_INV_SPRITE = 0xb68; // PlayerMenu::baseInventorySprite (a Sprite: Transformable at +0, w/h ints +0x110/+0x114)
static const size_t OFF_PLAYER_ASCETIC_VOW = 0x8d8;
static const int BG_ASCETIC = 9;
static AsceticAsk* ascetic_ask_for(const void* menu) {
    for (auto& a : g_asceticAsk) if (a.menu && a.menu == menu) return &a;
    return nullptr;
}
static void* ascetic_cell_item(void* inv, int x, int y) {
    void*** grid = *reinterpret_cast<void****>(static_cast<uint8_t*>(inv) + 0x300);
    return unsigned(x) < 7 && unsigned(y) < 5 && grid && grid[x] ? grid[x][y * 2] : nullptr;
}
// det_useItemAt: hold this equip for the question? Only a press of the player's own menu confirm.
static bool ascetic_holds(void* inv, int x, int y, int useOnInv, int noEffects) {
    uint8_t* m = g_asceticAttackMenu;
    if (!m || g_asceticBypass || noEffects || g_ruleInStartKit) return false;
    uint8_t* v = static_cast<uint8_t*>(inv);
    uint8_t* p = v - OFF_PLAYER_INVENTORY;
    if (menu_player(m) != p || p[0xa2] || !p[OFF_PLAYER_ASCETIC_VOW] || p[0x808] || !player_has_bg(p, BG_ASCETIC)) return false;
    if (v[0x2cc] || v[0x2f4] || unsigned(x) >= 7 || unsigned(y) >= 5) return false;   // moving an item, or using one on another
    void*** grid = *reinterpret_cast<void****>(v + 0x300);
    void** cell = grid && grid[x] ? grid[x] + y * 2 : nullptr;
    const uint8_t* item = cell ? static_cast<const uint8_t*>(cell[0]) : nullptr;
    if (!item || !item[0x1ff]) return false;                                            // Item::equipable
    const int t = *reinterpret_cast<const int*>(item + 0x20c);
    if ((t > 44 && t < 91) || t == 231 || (t > 92 && t < 97) || (t >= 100 && t <= 104)) return false;   // melee, bow slot (as useItemAt tells them)
    void* ctrl = cell[1];
    if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));   // by-value arg
    if (inv_is_equipped(inv, cell[0], ctrl)) return false;                             // taking it off breaks nothing
    AsceticAsk* a = ascetic_ask_for(m);
    if (!a) for (auto& e : g_asceticAsk) if (!e.menu) { a = &e; break; }
    if (!a) return false;
    *a = AsceticAsk{ m, inv, item, x, y, useOnInv, noEffects, false };
    logmsg("[ascetic] player %p: equipping item type %d would break the vow, asking", p, t);
    return true;
}
// A press on a menu with a question showing. Returns true when the question took it.
enum { ASK_SWITCH, ASK_CONFIRM, ASK_BACK, ASK_CLOSE };
static bool ascetic_press(void* menu, int key) {
    AsceticAsk* a = ascetic_ask_for(menu);
    if (!a) return false;
    if (key == ASK_SWITCH) { a->yes = !a->yes; return true; }
    const AsceticAsk held = *a;
    *a = AsceticAsk{};
    if (key == ASK_CONFIRM && held.yes) {
        if (ascetic_cell_item(held.inv, held.x, held.y) != held.item) {   // moved or gone meanwhile
            logmsg("[ascetic] the item moved before the answer: nothing equipped");
            return true;
        }
        logmsg("[ascetic] Yes: equipping, the vow breaks");
        g_asceticBypass = true;
        det_useItemAt(held.inv, nullptr, held.x, held.y, held.useOnInv, held.noEffects);
        g_asceticBypass = false;
    } else {
        logmsg("[ascetic] No: the item stays in the pack");
    }
    return key != ASK_CLOSE;   // closing the menu still closes it
}
static void ascetic_menu_gone(const void* menu) {
    for (auto& a : g_asceticAsk) if (a.menu == menu) a = AsceticAsk{};
}
static ChalText g_askText, g_askYes[2], g_askNo[2];   // [0] not picked, [1] picked
static void* g_askFont = nullptr;
static void ascetic_draw(uint8_t* m, void* target) {
    AsceticAsk* a = ascetic_ask_for(m);
    if (!a || !target) return;
    if (!m[OFF_MENU_OPEN]) { ascetic_menu_gone(m); return; }   // closed some other way: No
    if (!chal_texts_ready()) return;
    if (g_askFont != g_chalFont) {
        g_askFont = g_chalFont;
        chal_text_build(g_askText, "Break your Ascetic vow?", 8, 235, 225, 200);
        chal_text_build(g_askYes[0], "Yes", 8, 140, 140, 140);
        chal_text_build(g_askYes[1], "Yes", 8, 255, 220, 110);
        chal_text_build(g_askNo[0], "No", 8, 140, 140, 140);
        chal_text_build(g_askNo[1], "No", 8, 255, 220, 110);
    }
    const uint8_t* s = m + OFF_MENU_INV_SPRITE;   // the inventory panel, as drawMenu placed it this frame
    const float sx = *reinterpret_cast<const float*>(s + 0x18), sy = *reinterpret_cast<const float*>(s + 0x1c);
    const float px = *reinterpret_cast<const float*>(s + 0xc) - *reinterpret_cast<const float*>(s + 0x4) * sx;
    const float py = *reinterpret_cast<const float*>(s + 0x10) - *reinterpret_cast<const float*>(s + 0x8) * sy;
    const float pw = *reinterpret_cast<const int*>(s + 0x110) * sx, ph = *reinterpret_cast<const int*>(s + 0x114) * sy;
    const float PAD = 4.f, GAP = 16.f, H = 28.f;
    ChalText& yes = g_askYes[a->yes ? 1 : 0];
    ChalText& no = g_askNo[a->yes ? 0 : 1];
    const float optW = yes.w + GAP + no.w;
    const float w = std::floor((g_askText.w > optW ? g_askText.w : optW) + PAD * 2.f);
    const float x = std::floor(px + (pw - w) * 0.5f), y = std::floor(py + (ph - H) * 0.5f);
    chal_rect(target, x - 1.f, y - 1.f, w + 2.f, H + 2.f, 220, 60, 50, 255);   // red border: it breaks something
    chal_rect(target, x, y, w, H, 20, 20, 30, 240);
    chal_text_draw(g_askText, target, x + (w - g_askText.w) * 0.5f, y + 2.f, 1.f);
    const float ox = x + (w - optW) * 0.5f;
    chal_text_draw(yes, target, ox, y + 14.f, 1.f);
    chal_text_draw(no, target, ox + yes.w + GAP, y + 14.f, 1.f);
}
// PlayerMenu's other buttons (attack, jump, up and down are hooked by the background picker, which asks first).
typedef void (__fastcall *pmArg_t)(void* self, void* edx, int arg);
typedef void (__fastcall *pmDraw_t)(void* self, void* edx, void* target);
static pmVoid_t g_askLeftTramp = nullptr, g_askRightTramp = nullptr, g_askToggleTramp = nullptr;
static pmArg_t  g_askCancelTramp = nullptr, g_askCycleTramp = nullptr;
static pmDraw_t g_askDrawTramp = nullptr;
static void __fastcall det_askLeft(void* self, void* edx)   { if (!ascetic_press(self, ASK_SWITCH)) g_askLeftTramp(self, edx); }
static void __fastcall det_askRight(void* self, void* edx)  { if (!ascetic_press(self, ASK_SWITCH)) g_askRightTramp(self, edx); }
static void __fastcall det_askToggle(void* self, void* edx) { ascetic_press(self, ASK_CLOSE); g_askToggleTramp(self, edx); }
static void __fastcall det_askCancel(void* self, void* edx, int arg) { if (!ascetic_press(self, ASK_BACK)) g_askCancelTramp(self, edx, arg); }
static void __fastcall det_askCycle(void* self, void* edx, int arg)  { if (!ascetic_ask_for(self)) g_askCycleTramp(self, edx, arg); }
static void __fastcall det_askDraw(void* self, void* edx, void* target) {
    g_askDrawTramp(self, edx, target);
    if (g_asceticAsk[0].menu || g_asceticAsk[1].menu || g_asceticAsk[2].menu || g_asceticAsk[3].menu)
        ascetic_draw(static_cast<uint8_t*>(self), target);
}
static void install_ascetic_ask() {
    const uint8_t pro5[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};                // push ebp; mov ebp,esp; push -1
    const uint8_t pro6[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};          // push ebp; mov ebp,esp; and esp,-8
    const uint8_t drawPro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};       // push ebx; mov ebx,esp; sub esp,8
    g_askLeftTramp   = reinterpret_cast<pmVoid_t>(install_detour(0x0031b2d0, (void*)&det_askLeft, 5, pro5, 5));     // PlayerMenu::left
    g_askRightTramp  = reinterpret_cast<pmVoid_t>(install_detour(0x0031b610, (void*)&det_askRight, 5, pro5, 5));    // PlayerMenu::right
    g_askToggleTramp = reinterpret_cast<pmVoid_t>(install_detour(0x0031d710, (void*)&det_askToggle, 5, pro5, 5));   // PlayerMenu::toggleMenu
    g_askCancelTramp = reinterpret_cast<pmArg_t>(install_detour(0x0031c9c0, (void*)&det_askCancel, 6, pro6, 6));    // PlayerMenu::cancel(int)
    g_askCycleTramp  = reinterpret_cast<pmArg_t>(install_detour(0x0031db10, (void*)&det_askCycle, 5, pro5, 5));     // PlayerMenu::cycleView(int)
    g_askDrawTramp   = reinterpret_cast<pmDraw_t>(install_detour(0x00311240, (void*)&det_askDraw, 6, drawPro, 6)); // PlayerMenu::drawMenu(target)
    logmsg("[ascetic] vow question hooks: left %s right %s toggle %s cancel %s cycle %s draw %s",
           g_askLeftTramp ? "ok" : "FAILED", g_askRightTramp ? "ok" : "FAILED", g_askToggleTramp ? "ok" : "FAILED",
           g_askCancelTramp ? "ok" : "FAILED", g_askCycleTramp ? "ok" : "FAILED", g_askDrawTramp ? "ok" : "FAILED");
}

static void __fastcall det_useItemAt(void* inv, void* edx, int x, int y, int useOnInventory, int noEffects) {
    uint8_t* v = static_cast<uint8_t*>(inv);
    const bool itemRules = g_ruleNoArmor || g_ruleNoWeapons || g_ruleNoBows || g_ruleNoBombs ||
        g_ruleNoPotions || g_ruleNoScrolls || g_ruleNoBooks || g_ruleNoFood ||
        (g_ruleInStartKit && g_ruleStartUnequipped);
    if (v && !v[0x2cc] && unsigned(x) < 7 && unsigned(y) < 5 &&
        (itemRules || player_has_bg(v - OFF_PLAYER_INVENTORY, BG_DASHER))) {
        const bool onItem = v[0x2f4] != 0;
        const int ix = onItem ? *reinterpret_cast<int*>(v + 0x2ec) : x;
        const int iy = onItem ? *reinterpret_cast<int*>(v + 0x2f0) : y;
        void*** grid = *reinterpret_cast<void****>(v + 0x300);
        void** cell = unsigned(ix) < 7 && unsigned(iy) < 5 && grid && grid[ix] ? grid[ix] + iy * 2 : nullptr;
        const uint8_t* item = cell ? static_cast<const uint8_t*>(cell[0]) : nullptr;
        const char* why = item ? rule_blocks_item(item) : nullptr;
        if (!why && item) why = bg_blocks_item(v, item);   // Dasher
        if (why) {
            void* ctrl = cell[1];
            if (ctrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(ctrl) + 4));   // by-value arg
            if (!inv_is_equipped(inv, cell[0], ctrl)) {   // equipped already (the rule turned on mid-run): let it come off
                if (onItem) v[0x2f4] = 0;
                logmsg("[rules] %s: item type %d left in the pack", why, *reinterpret_cast<const int*>(item + 0x20c));
                return;
            }
        }
    }
    if (ascetic_holds(inv, x, y, useOnInventory, noEffects)) return;   // asked first (the Yes runs it)
    g_useItemAtTramp(inv, edx, x, y, useOnInventory, noEffects);
}
// No skill trees: PlayerMenu::attack spends a point when the player has one (`cmp dword [edi+0x7fc], 0`,
// Player::affinityPoints, then `jle` past it). With the rule on it acts as if there were none.
static uintptr_t g_skillPtBack = 0, g_skillPtSkip = 0;
__declspec(naked) static void stub_skillPoint() {
    __asm {
        cmp  byte ptr [g_ruleNoSkillTrees], 0
        jne  skip
        cmp  dword ptr [edi+0x7fc], 0
        jle  skip
        jmp  dword ptr [g_skillPtBack]
    skip:
        jmp  dword ptr [g_skillPtSkip]
    }
}
// No carrying / no fairy pickups: Player::interact picks up the first unit in reach (Player+0x775c, a vector of
// shared_ptr<Unit>) that nobody holds (Unit::pickedUpBy +0x22c). The candidate check is where the rules skip
// a chicken (106), rat (18), eyebat (10) or box (a doodad, 5), and a fairy cage (7). A freed fairy is
// grabbed before that, from Player+0x7754 (the fairy touched), and the rule skips it as if there were none.
static bool __cdecl rule_blocks_carry(const uint8_t* unit) {
    if (!unit) return false;
    const uint8_t t = unit[OFF_ENT_TYPE_B];
    if (g_ruleNoCarrying && (t == ENT_TYPE_CHICKEN || t == ENT_TYPE_RAT || t == ENT_TYPE_BAT || t == 5)) return true;
    if (g_ruleNoFairies && t == 7) return true;
    return false;
}
static uintptr_t g_carryNext = 0, g_carryTake = 0, g_carryHeld = 0;
static volatile int g_carryBlocked = 0;
__declspec(naked) static void stub_carryPick() {   // ebx = the candidate unit
    __asm {
        pushad
        push ebx
        call rule_blocks_carry
        add  esp, 4
        movzx eax, al
        mov  dword ptr [g_carryBlocked], eax
        popad
        cmp  dword ptr [g_carryBlocked], 0
        jne  next
        mov  ecx, dword ptr [ebx+0x22c]
        test ecx, ecx
        je   take
        jmp  dword ptr [g_carryHeld]      // the original `cmp dword [ecx+4], 0`
    take:
        jmp  dword ptr [g_carryTake]
    next:
        jmp  dword ptr [g_carryNext]      // inc eax: the next candidate
    }
}
static uintptr_t g_fairyBack = 0, g_fairySkip = 0;
__declspec(naked) static void stub_fairyPick() {
    __asm {
        cmp  byte ptr [g_ruleNoFairies], 0
        jne  skip
        mov  eax, dword ptr [esi+0x7754]
        test eax, eax
        je   skip
        jmp  dword ptr [g_fairyBack]
    skip:
        jmp  dword ptr [g_fairySkip]
    }
}
// No starting spells: PlayerCustomizer::initializePlayer gives the Mage (class 2) Frost Nova and Elec Lance
// (SkillType 11, 10), an Acolyte of Light (background 29) Heal (18) and a Dasher Dash (0). bg_init_end takes them away again.
// The game's Player::removeSkillOfType only ever removes Throw Bone (the type is built in), so this does what
// it does for any type: Player+0x87c skills (Skill*, its type a byte at +2), +0x888 controlledSkills (the
// entry set to null), +0x894 skillQuickSlots (the entry erased), +0x8a0 currSkill (back to 0), then the
// Skill is destroyed (Skill::~Skill, then the sized delete of 0x72c bytes) and erased from skills.
static bool player_remove_skill(uint8_t* p, int type) {
    void*** sb = reinterpret_cast<void***>(p + 0x87c);   // begin, end at +4
    const int n = static_cast<int>(sb[1] - sb[0]);
    for (int i = 0; i < n; i++) {
        uint8_t* sk = static_cast<uint8_t*>(sb[0][i]);
        if (!sk || sk[2] != type) continue;
        void*** cs = reinterpret_cast<void***>(p + 0x888);
        for (void** it = cs[0]; it && it < cs[1]; ++it) if (*it == sk) *it = nullptr;
        void*** qs = reinterpret_cast<void***>(p + 0x894);
        for (void** it = qs[0]; it && it < qs[1]; ++it)
            if (*it == sk) { memmove(it, it + 1, (qs[1] - (it + 1)) * sizeof(void*)); qs[1]--; break; }
        if (*reinterpret_cast<int*>(p + 0x8a0) >= i) *reinterpret_cast<int*>(p + 0x8a0) = 0;
        typedef void (__fastcall *skillDtor_t)(void* self, void* edx);
        typedef void (__cdecl *sizedDelete_t)(void* ptr, size_t size);
        reinterpret_cast<skillDtor_t>(g_base + 0x0038cf30)(sk, nullptr);
        reinterpret_cast<sizedDelete_t>(g_base + 0x004ccf94)(sk, 0x72c);
        memmove(sb[0] + i, sb[0] + i + 1, (n - i - 1) * sizeof(void*));
        sb[1]--;
        return true;
    }
    return false;
}
static void rule_strip_start_spells(void* player) {
    if (!g_ruleNoStartSpells || !player) return;
    uint8_t* p = static_cast<uint8_t*>(player);
    const int cls = *reinterpret_cast<int*>(p + 0x34c);
    int n = 0;
    if (cls == 2) { n += player_remove_skill(p, 11); n += player_remove_skill(p, 10); }
    if (player_has_bg(player, 29)) n += player_remove_skill(p, 18);
    if (player_has_bg(player, BG_DASHER)) n += player_remove_skill(p, SKILL_DASH);
    if (n) logmsg("[rules] no starting spells: took %d from player %p", n, player);
}
// No food: a pork chop isn't put in the bag, it is eaten as it is picked up (Inventory::pickUp, "pork chop
// pickup!"). With the rule on the pick-up is refused, so it stays on the ground. Inventory::pickUp(shared_ptr<Item>
// by value, noEffects, showAnim, slotX, slotY) -> bool, thiscall, ret 0x18.
typedef bool (__fastcall *invPickUp_t)(void* inv, void* edx, void* itemPtr, void* itemCtrl, int noEffects, int showAnim, int sx, int sy);
static invPickUp_t g_invPickUpTramp = nullptr;
static const void* g_porkRefused = nullptr;
static bool __fastcall det_invPickUp(void* inv, void* edx, void* itemPtr, void* itemCtrl, int noEffects, int showAnim, int sx, int sy) {
    const uint8_t* item = static_cast<const uint8_t*>(itemPtr);
    if (g_ruleNoFood && item && *reinterpret_cast<const int*>(item + 0x20c) == 217) {
        if (g_porkRefused != item) { g_porkRefused = item; logmsg("[rules] no food: pork chop %p left on the ground", item); }
        release_shared_block(itemCtrl);   // the by-value shared_ptr is ours to release
        return false;
    }
    const bool equip = sb_should_equip(inv, itemPtr);
    if (equip && itemCtrl) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(itemCtrl) + 4));   // ours, for the equip
    const bool ok = g_invPickUpTramp(inv, edx, itemPtr, itemCtrl, noEffects, showAnim, sx, sy);
    if (equip) {
        if (ok) sb_equip_after_pickup(inv, itemPtr, itemCtrl);
        else release_shared_block(itemCtrl);
    }
    return ok;
}
static void install_challenge_rules() {
    const uint8_t useAtPro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_useItemAtTramp = reinterpret_cast<useItemAt_t>(install_detour(0x0020b950, (void*)&det_useItemAt, 5, useAtPro, 5));
    g_invPickUpTramp = reinterpret_cast<invPickUp_t>(install_detour(0x00209cc0, (void*)&det_invPickUp, 5, useAtPro, 5));
    const uint8_t skillPro[] = {0x83,0xBF,0xFC,0x07,0x00,0x00,0x00, 0x0F,0x8E,0x2E,0x02,0x00,0x00};
    g_skillPtBack = g_base + 0x0031c55b; g_skillPtSkip = g_base + 0x0031c789;
    const bool sk = install_detour(0x0031c54e, (void*)&stub_skillPoint, 13, skillPro, 13) != nullptr;
    const uint8_t carryPro[] = {0x8B,0x8B,0x2C,0x02,0x00,0x00, 0x85,0xC9, 0x74,0x17};
    g_carryHeld = g_base + 0x002cd75d; g_carryTake = g_base + 0x002cd774; g_carryNext = g_base + 0x002cd763;
    const bool ca = install_detour(0x002cd753, (void*)&stub_carryPick, 10, carryPro, 10) != nullptr;
    const uint8_t fairyPro[] = {0x8B,0x86,0x54,0x77,0x00,0x00, 0x85,0xC0, 0x0F,0x84,0x0F,0x01,0x00,0x00};
    g_fairyBack = g_base + 0x002cd60c; g_fairySkip = g_base + 0x002cd71b;
    const bool fa = install_detour(0x002cd5fe, (void*)&stub_fairyPick, 14, fairyPro, 14) != nullptr;
    logmsg("[rules] hooks: useItemAt %s, pickUp %s, skill points %s, carry %s, fairy %s", g_useItemAtTramp ? "ok" : "FAILED",
           g_invPickUpTramp ? "ok" : "FAILED", sk ? "ok" : "FAILED", ca ? "ok" : "FAILED", fa ? "ok" : "FAILED");
}

// ---- New elites: Flame Tortoise and Mechanical Spider -----------------------------------------------------------
// The two enemies whose class has no champion version of its own (their vtable slot +0x98 is the do-nothing
// Monster::setChampion). They get one through their vtables: setChampion (+0x98), initializeStats (+0x80), step
// (+0x08) and draw (+0x1c). The champion level (+0x33c) already goes out with every enemy's net state and a client's
// copy gets setChampion from it, so a modded client sees the blue look too. Having one puts them in the game's own
// random elite pool (hard mode, see make_elite), where a setChampion that returns true counts as the level's elite.
// With new_elites off that one call is refused, as the stock class does. "All enemies are elite" and a client's copy
// of the host's elite still work then.
//   both      blue, 3x health
//   tortoise  1.5x damage, and its spinning fire also sweeps up and down
//   spider    waits a third as long between jumps, charges them twice as fast, jumps 1.6x as fast and climbs walls
//             twice as fast. Normal damage, which is already high
static const float NEW_ELITE_HEALTH = 3.0f, TORT_ELITE_DAMAGE = 1.5f, SPIDER_ELITE_JUMP = 1.6f;
static bool is_champion(const uint8_t* e) { return *reinterpret_cast<const int*>(e + 0x33c) != 0; }
static bool __fastcall new_elite_setChampion(uint8_t* self, void* edx, int level) {
    const bool randomPool = reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_base + 0x0028e757;   // addRandomEnemies
    if (randomPool) {
        if (!g_newElites) return false;
        logmsg("[elite] random pool: type %d is this level's elite", self[0x50]);
    }
    *reinterpret_cast<int*>(self + 0x33c) = level;
    reinterpret_cast<thisOnly_t>((*reinterpret_cast<void***>(self))[0x80 / 4])(self, edx);   // initializeStats
    return true;
}
static void new_elite_stats(uint8_t* self) {
    if (!is_champion(self)) return;
    *reinterpret_cast<float*>(self + 0x10c) *= NEW_ELITE_HEALTH;
    *reinterpret_cast<float*>(self + 0x110) *= NEW_ELITE_HEALTH;
}
static thisOnly_t g_tortStats = nullptr, g_spiderStats = nullptr;
static void __fastcall tort_initStats(uint8_t* self, void* edx) {
    g_tortStats(self, edx);
    new_elite_stats(self);
    int& dmg = *reinterpret_cast<int*>(self + 0x218);
    if (is_champion(self)) dmg = (int)((float)dmg * TORT_ELITE_DAMAGE);
}
static void __fastcall spider_initStats(uint8_t* self, void* edx) { g_spiderStats(self, edx); new_elite_stats(self); }

// Blue look: a recoloured copy of each sheet, made the first time it's drawn (like the small bomb's yellow one).
// `flame` is a second copy with only the fire left, for the tortoise's up and down flames.
struct BlueSheet { const void* src; bool ok, flameTried, flameOk; __declspec(align(8)) uint8_t tex[0x40], flame[0x40]; };
static BlueSheet g_blueSheets[24];
static int g_blueCount = 0;
static bool blue_copy(const void* src, void* out, bool flameOnly) {
    __declspec(align(8)) uint8_t img[0x20] = {};                    // sf::Image: Vector2u size, vector<Uint8>
    reinterpret_cast<texCopyToImage_t>(g_base + 0x004169e0)(src, nullptr, img);
    const unsigned w = *reinterpret_cast<unsigned*>(img), h = *reinterpret_cast<unsigned*>(img + 4);
    uint8_t* pb = *reinterpret_cast<uint8_t**>(img + 8);
    uint8_t* pe = *reinterpret_cast<uint8_t**>(img + 12);
    bool ok = false;
    if (w && h && pb && (size_t)(pe - pb) >= (size_t)w * h * 4) {
        uint8_t* px = pb;
        for (size_t i = 0; i < (size_t)w * h; ++i, px += 4) {
            if (!px[3]) continue;
            const int r = px[0], g = px[1], b = px[2];
            if (flameOnly && (r < 200 || b > 60)) { px[3] = 0; continue; }   // the fire is the only bright orange
            const int hi = max(r, max(g, b)), lo = min(r, min(g, b));
            px[0] = (uint8_t)min(255, (hi * 30 + lo * 25) / 100);
            px[1] = (uint8_t)min(255, (hi * 45 + lo * 35) / 100);
            px[2] = (uint8_t)min(255, (hi * 95 + lo * 5) / 100 + 4);
        }
        reinterpret_cast<sbTexCtor_t>(g_base + 0x00416730)(out, nullptr);
        if (reinterpret_cast<sbTexCreate_t>(g_base + 0x00416cd0)(out, nullptr, w, h)) {
            reinterpret_cast<sbTexUpdate_t>(g_base + 0x004179a0)(out, nullptr, pb);
            ok = true;
        }
    }
    reinterpret_cast<imageDtor_t>(g_base + 0x00417ec0)(img, nullptr);
    logmsg("[elite] blue copy of texture %p (%ux%u%s) %s", src, w, h, flameOnly ? ", flame" : "", ok ? "ready" : "FAILED");
    return ok;
}
// Swap a sprite over to its blue sheet. Returns the sheet, or null if it has none.
static BlueSheet* sprite_to_blue(uint8_t* spr) {
    reinterpret_cast<thisOnly_t>(g_base + 0x003b9f00)(spr, nullptr);   // Sprite::lazyLoadTexture
    void*& tex = *reinterpret_cast<void**>(spr + 0xfc);
    if (!tex) return nullptr;
    for (int i = 0; i < g_blueCount; ++i) {
        BlueSheet& s = g_blueSheets[i];
        if (tex == s.tex) return &s;
        if (tex == s.src) { if (!s.ok) return nullptr; tex = s.tex; return &s; }
    }
    if (g_blueCount >= (int)(sizeof(g_blueSheets) / sizeof(g_blueSheets[0]))) return nullptr;
    BlueSheet& s = g_blueSheets[g_blueCount++];
    s.src = tex;
    s.ok = blue_copy(tex, s.tex, false);
    if (!s.ok) return nullptr;
    tex = s.tex;
    return &s;
}
typedef void (__fastcall *entDraw_t)(uint8_t* self, void* edx, void* target);
static entDraw_t g_tortDraw = nullptr, g_spiderDraw = nullptr;
static void __fastcall tort_draw(uint8_t* self, void* edx, void* target) {
    uint8_t* spr = *reinterpret_cast<uint8_t**>(self + 0xe64);         // Tortoise::currSprite
    if (is_champion(self) && spr) {
        BlueSheet* s = sprite_to_blue(spr);
        if (s && spr == self + 0x814) {                                // sprSpinAttack: the fire is part of the picture
            if (!s->flameTried) { s->flameTried = true; s->flameOk = blue_copy(s->src, s->flame, true); }
            if (s->flameOk) {
                // The same frame's fire, a quarter turn around the shell's centre and behind it: right is down,
                // left is up, as the hitbox goes (tort_step). sf::Transformable: origin +4, position +0xc,
                // rotation +0x14, scale +0x18, "transform needs updating" +0x60 and +0xa4. The fire's own middle
                // is at row 27 of the picture, which is put on the shell's centre line.
                float* t = reinterpret_cast<float*>(spr);
                const float px = t[3], py = t[4], rot = t[5];
                const float cx = *reinterpret_cast<float*>(self + 0xac) + *reinterpret_cast<float*>(self + 0xc0) * 0.5f;
                const float cy = *reinterpret_cast<float*>(self + 0xb0) + *reinterpret_cast<float*>(self + 0xc4) * 0.5f;
                t[3] = cx + t[7] * (27.0f - t[2]);
                t[4] = cy + (px - cx);
                t[5] = 90.0f;
                spr[0x60] = spr[0xa4] = 1;
                *reinterpret_cast<void**>(spr + 0xfc) = s->flame;
                g_tortDraw(self, edx, target);
                *reinterpret_cast<void**>(spr + 0xfc) = s->tex;
                t[3] = px; t[4] = py; t[5] = rot;
                spr[0x60] = spr[0xa4] = 1;
            }
        }
    }
    g_tortDraw(self, edx, target);
}
static void __fastcall spider_draw(uint8_t* self, void* edx, void* target) {
    if (is_champion(self)) {
        if (uint8_t* spr = *reinterpret_cast<uint8_t**>(self + 0x1334)) sprite_to_blue(spr);   // currSprite
        const int st = *reinterpret_cast<int*>(self + 0x35c);
        if (st >= 9 && st <= 12) sprite_to_blue(self + 0x100c);                                // chargedOverlaySprite
    }
    g_spiderDraw(self, edx, target);
}

// Tortoise fire. The spin attack makes one flame hitbox (a SpellEntity, type 22, held at +0xe68) and swings it
// 23 px left and right of the shell's centre. The elite gets a second one that swings up and down in step with it.
// Only the game that owns the tortoise makes it, the others get it as a network copy. Players are hit by their own
// game's copy, which always has the stock 19x8 box, so the box isn't turned on its side: it swings 28.5 px instead,
// which gives it the same reach as the sideways one. Per thread, as the server's game runs on its own.
struct TortFlame { const uint8_t* tortoise; uint8_t* flame; void* ctrl; };
static thread_local TortFlame g_tortFlames[64];
static TortFlame* tort_flame_of(const uint8_t* tortoise) {
    for (auto& f : g_tortFlames) {
        if (!f.tortoise || f.tortoise != tortoise) continue;
        if (*reinterpret_cast<long*>(static_cast<uint8_t*>(f.ctrl) + 4) > 0) return &f;
        weak_release(f.ctrl);                                          // the flame is gone (level left)
        f = TortFlame{};
    }
    return nullptr;
}
static void tort_flame_make(uint8_t* self) {
    void* level = *reinterpret_cast<void**>(self + OFF_ENT_LEVEL2);
    TortFlame* slot = nullptr;
    for (auto& f : g_tortFlames) {
        if (f.tortoise && *reinterpret_cast<long*>(static_cast<uint8_t*>(f.ctrl) + 4) <= 0) { weak_release(f.ctrl); f = TortFlame{}; }
        if (!f.tortoise && !slot) slot = &f;
    }
    if (!level || !slot || !g_addEntityTramp) return;
    void* src[2] = { nullptr, nullptr };
    void* res[2] = { nullptr, nullptr };
    float x = *reinterpret_cast<float*>(self + 0xac) + *reinterpret_cast<float*>(self + 0xc0) * 0.5f - 9.5f;
    float y = *reinterpret_cast<float*>(self + 0xb0) + *reinterpret_cast<float*>(self + 0xc4) * 0.5f - 4.0f;
    int spellType = 22, faction = *reinterpret_cast<int*>(self + 0x158);
    uintptr_t fromUnit = g_base + 0x003ead70, makeSpell = g_base + 0x003061a0;   // (see thor_cast_bolt)
    __asm {
        lea   eax, src
        push  eax
        mov   ecx, self
        call  fromUnit
        lea   eax, y
        push  eax
        lea   eax, x
        push  eax
        lea   eax, faction
        push  eax
        lea   eax, spellType
        push  eax
        lea   edx, src
        lea   ecx, res
        call  makeSpell
        add   esp, 16
    }
    release_shared_block(src[1]);
    uint8_t* flame = static_cast<uint8_t*>(res[0]);
    if (!flame) { release_shared_block(res[1]); return; }
    g_addEntityTramp(level, res);
    const int dmg = *reinterpret_cast<int*>(self + 0x218);
    *reinterpret_cast<int*>(flame + 0x1fc) = dmg;                      // like the stock flame
    *reinterpret_cast<int*>(flame + 0x200) = dmg + 1;
    InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(res[1]) + 8));
    *slot = TortFlame{ self, flame, res[1] };
    release_shared_block(res[1]);
    logmsg("[elite] tortoise %p: up and down flame, damage %d-%d", self, dmg, dmg + 1);
}
typedef int (__fastcall *entStep_t)(uint8_t* self, void* edx);
static entStep_t g_tortStep = nullptr, g_spiderStep = nullptr;
static int __fastcall tort_step(uint8_t* self, void* edx) {
    if (!is_champion(self) || self[0xa2]) return g_tortStep(self, edx);
    // The stock flame is placed before the tortoise moves, so both use where it was.
    const float cx = *reinterpret_cast<float*>(self + 0xac) + *reinterpret_cast<float*>(self + 0xc0) * 0.5f;
    const float cy = *reinterpret_cast<float*>(self + 0xb0) + *reinterpret_cast<float*>(self + 0xc4) * 0.5f;
    const int r = g_tortStep(self, edx);
    const uint8_t* fire = *reinterpret_cast<uint8_t* const*>(self + 0xe68);
    TortFlame* f = tort_flame_of(self);
    if (!fire) {
        if (f) { f->flame[0x148] = 1; weak_release(f->ctrl); *f = TortFlame{}; }   // out with the stock one
        return r;
    }
    if (!f) { tort_flame_make(self); return r; }
    const float swing = *reinterpret_cast<const float*>(fire + 0xac) + *reinterpret_cast<const float*>(fire + 0xc0) * 0.5f - cx;
    *reinterpret_cast<float*>(f->flame + 0xac) = cx - *reinterpret_cast<float*>(f->flame + 0xc0) * 0.5f;
    *reinterpret_cast<float*>(f->flame + 0xb0) = cy - *reinterpret_cast<float*>(f->flame + 0xc4) * 0.5f + swing * (28.5f / 23.0f);
    return r;
}
// Spider: state +0x35c (9 / 10 / 11 charging a jump on a wall, the floor or the ceiling, 12 in the air), its timer
// +0x360 and the wait between jumps +0x1344. The step counts each down by one, the elite's wrapper takes off more.
static int __fastcall spider_step(uint8_t* self, void* edx) {
    if (!is_champion(self) || self[0xa2] || self[0x148]) return g_spiderStep(self, edx);
    int& state = *reinterpret_cast<int*>(self + 0x35c);
    int& timer = *reinterpret_cast<int*>(self + 0x360);
    int& wait  = *reinterpret_cast<int*>(self + 0x1344);
    if (!self[0x214] && !self[0x216]) {                                // not frozen or stunned
        if (wait > 2) wait -= 2;
        if (state >= 9 && state <= 11 && timer > 1) timer -= 1;
        // State 7 climbs a wall: 0.1 px a frame faster every frame, up to 1.9. The elite gets that step twice a frame,
        // so any height takes half the time. Not when there's a ceiling right above: the step does the last bit and
        // turns onto it itself.
        void* level = *reinterpret_cast<void**>(self + OFF_ENT_LEVEL2);
        if (state == 7 && level) {
            float& vy = *reinterpret_cast<float*>(self + 0xb8);
            float& y = *reinterpret_cast<float*>(self + 0xb0);
            const float x = *reinterpret_cast<float*>(self + 0xac), w = *reinterpret_cast<float*>(self + 0xc0);
            const float up = vy - 0.1f < -1.9f ? -1.9f : vy - 0.1f, top = y + up * 2.0f - 1.0f;
            if (up < 0.0f && !level_point_solid(level, x + 1.0f, top) && !level_point_solid(level, x + w - 1.0f, top)) {
                vy = up;
                y += up;
            }
        }
    }
    const int was = state;
    const int r = g_spiderStep(self, edx);
    if (state == 12 && was != 12) {
        *reinterpret_cast<float*>(self + 0xb4) *= SPIDER_ELITE_JUMP;
        float& vy = *reinterpret_cast<float*>(self + 0xb8);
        if (vy > 0.0f) vy *= SPIDER_ELITE_JUMP;                        // a dive at a player keeps its aim, a hop its height
    }
    return r;
}
static bool patch_vslot(const char* name, uintptr_t vtblRva, int slot, uintptr_t wasRva, void* fn, void** orig) {
    const uintptr_t was = g_base + wasRva, now = reinterpret_cast<uintptr_t>(fn);
    if (orig) *orig = reinterpret_cast<void*>(was);
    return patch_replace(name, vtblRva + slot, reinterpret_cast<const uint8_t*>(&was), reinterpret_cast<const uint8_t*>(&now), 4);
}
static void install_new_elites() {
    const uintptr_t TORT = 0x0071f718, SPID = 0x007195dc;
    bool t = patch_vslot("tortoise stats", TORT, 0x80, 0x003da860, (void*)&tort_initStats, (void**)&g_tortStats)
          && patch_vslot("tortoise step",  TORT, 0x08, 0x003dab80, (void*)&tort_step, (void**)&g_tortStep)
          && patch_vslot("tortoise draw",  TORT, 0x1c, 0x000de990, (void*)&tort_draw, (void**)&g_tortDraw)
          && patch_vslot("tortoise elite", TORT, 0x98, 0x0001e540, (void*)&new_elite_setChampion, nullptr);
    bool s = patch_vslot("spider stats", SPID, 0x80, 0x000b21c0, (void*)&spider_initStats, (void**)&g_spiderStats)
          && patch_vslot("spider step",  SPID, 0x08, 0x000b2230, (void*)&spider_step, (void**)&g_spiderStep)
          && patch_vslot("spider draw",  SPID, 0x1c, 0x000b5240, (void*)&spider_draw, (void**)&g_spiderDraw)
          && patch_vslot("spider elite", SPID, 0x98, 0x0001e540, (void*)&new_elite_setChampion, nullptr);
    logmsg("[elite] flame tortoise %s, mechanical spider %s", t ? "installed" : "FAILED", s ? "installed" : "FAILED");
}

static void install_difficulty() {
    const uint8_t push6[6] = {0xFF, 0xB7, 0xC0, 0x03, 0x00, 0x00};   // push dword ptr [edi+0x3c0]
    g_genFloorTramp = install_detour(0x001c3bd0, (void*)&det_genFloor, 6, push6, 6);
    const uint8_t lootPro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_spawnLootTramp = reinterpret_cast<spawnLoot_t>(install_detour(0x002b3a80, (void*)&det_spawnLoot, 5, lootPro, 5));
    g_addBossVA = g_base + 0x0028a770;
    bool ab = redirect_call(0x0028d99c, g_addBossVA, (void*)&det_addBoss);
    g_bossRewardTramp = install_detour(0x002594e0, (void*)&det_bossReward, 5, lootPro, 5);
    g_levelDtorTramp = reinterpret_cast<levelDtor_t>(install_detour(0x00247b70, (void*)&det_levelDtor, 5, lootPro, 5));
    logmsg("[stages] floor remap %s, bosses per act %s, elite loot %s, boss keys %s (stages %d, bosses %d, keys %d, all elite %d)",
           g_genFloorTramp ? "installed" : "FAILED", ab ? "installed" : "FAILED", g_spawnLootTramp ? "installed" : "FAILED",
           g_bossRewardTramp && g_levelDtorTramp ? "installed" : "FAILED",
           g_stagesPerAct, g_bossesPerAct, g_keysPerLevel, (int)g_allElite);
    install_new_elites();
}

// ---- Woodsman class (Player::PlayerClass 7) -------------------------------------------------------
// A real seventh class, picked in the character select right after the Houndmaster. It borrows the
// Houndmaster's look everywhere as a stand-in (picker title + icon frames, body sprites from
// classes/ranger/, portrait, palettes) and its starting stats, but nothing tied to the dog: the dog,
// the whistle and the pet trees all check for class == 4, so a Woodsman never gets them. It starts with
// the brown axe (the patched default case of setStartingItems) and the Axe tree (det_setStartingAffinities).
//   Why class 7 is safe: the class is saved as a byte and sent in 4 bits of the net state; the per-class
// win counters are keyed by class name ("Woodsman_victory_count"); every class switch in the game has a
// default; the game-over screen skips classes above 4; backgrounds just filter by class number.
// A game without the mod can't show or build class 7, so the net state sends a Woodsman as the Houndmaster
// with a marker bit only modded games read (WOODSMAN_STATE_BIT). Its features still need the mod everywhere.
static const uintptr_t RVA_MENU_RESET         = 0x0031ca90;   // PlayerMenu::reset(3 args), builds availableClasses
static const uintptr_t RVA_CLASS_NAME         = 0x002c7ee0;   // Player::getClassName(ret, class) (ecx, edx)
static const uintptr_t RVA_CLASS_GFX_PREFIX   = 0x002c7f70;   // Player::getClassGfxPathPrefix(ret, class, int) (ecx, edx, stack)
static const uintptr_t RVA_PORTRAIT_SPRITE    = 0x002c6990;   // Player::getNewInstanceOfPortraitSprite(class, int) (ecx, edx)
static const uintptr_t RVA_LOAD_CLASS_SPRITES = 0x002c8070;   // Player::loadClassSprites(class, int) thiscall
static const uintptr_t RVA_RANDOM_PALETTE     = 0x00309510;   // PlayerCustomizeMenu::randomPalette(idx, class) thiscall
static const uintptr_t RVA_SPRITE_SET_FRAME_VA_CALL1 = 0x00313152;  // drawCustomizeMenu: classIconsSprite.setFrame(class)
static const uintptr_t RVA_SPRITE_SET_FRAME_VA_CALL2 = 0x0031316c;  // drawCustomizeMenu: classTextSprite.setFrame(class)
static const size_t OFF_MENU_CLASSES   = 0x3398;              // PlayerMenu::availableClasses vector<PlayerClass>
static const size_t OFF_MENU_CLASS_SEL = 0x33c8;              // PlayerMenu selection counter (class = list[sel % n])
static const uintptr_t RVA_VEC_ENUM_EMPLACE = 0x00045fd0;     // vector<enum>::_Emplace_reallocate(where, &val)

// PlayerMenu::reset: after the stock list is built, insert the Woodsman right after the Houndmaster (or
// before Random if the Houndmaster is locked), keeping whatever class was selected selected.
static void menu_add_woodsman(int** vec) {   // after the Houndmaster, or before Random
    int* b0 = vec[0];
    const int n = (int)(vec[1] - b0);
    int pos = n;
    for (int i = 0; i < n; i++) if (b0[i] == CLASS_BEASTMASTER) { pos = i + 1; break; }
    if (pos == n) for (int i = 0; i < n; i++) if (b0[i] == 6) { pos = i; break; }   // before Random
    if (vec[1] != vec[2]) {
        memmove(b0 + pos + 1, b0 + pos, (n - pos) * sizeof(int));
        b0[pos] = CLASS_WOODSMAN;
        vec[1]++;
    } else {
        int val = CLASS_WOODSMAN;
        reinterpret_cast<vecEmplace_t>(g_base + RVA_VEC_ENUM_EMPLACE)(vec, nullptr, b0 + pos, &val);
    }
}
typedef void (__fastcall *menuReset_t)(void* self, void* edx, int a, int b, int c);
static menuReset_t g_menuResetTramp = nullptr;
// The class to keep is read from the list as it was BEFORE the stock reset: the stock one wraps the
// selection counter against its own list, which has no Woodsman, so reading after it turned a selected
// Woodsman (or any class past it) into the next one (Random) on every return to the lobby.
static const uintptr_t RVA_MENU_UPD_BACKGROUNDS = 0x0031ce80;   // PlayerMenu::updateClassBackgrounds (thiscall)
static const uintptr_t RVA_MENU_UPD_PALETTES    = 0x0031d030;   // PlayerMenu::updateClassPalettes (thiscall)
static void __fastcall det_menuReset(uint8_t* self, void*, int a, int b, int c) {
    int** vec = reinterpret_cast<int**>(self + OFF_MENU_CLASSES);   // begin, end, cap
    unsigned& sel = *reinterpret_cast<unsigned*>(self + OFF_MENU_CLASS_SEL);
    int prevClass = -1;
    if (vec[0] && vec[1] > vec[0]) prevClass = vec[0][sel % (unsigned)(vec[1] - vec[0])];
    g_menuResetTramp(self, nullptr, a, b, c);
    int* b0 = vec[0]; int* e0 = vec[1];
    if (!b0 || e0 <= b0) return;
    int n = (int)(e0 - b0);
    const int stockClass = b0[sel % (unsigned)n];   // what the stock reset just set the menu up for
    bool have = false;
    for (int i = 0; i < n; i++) if (b0[i] == CLASS_WOODSMAN) have = true;
    if (!have && !g_cfgVanilla && g_woodsmanOn) {   // an unmodded host has no Woodsman: the stock list
        menu_add_woodsman(vec);
        ++n;
    }
    int want = stockClass;
    for (int i = 0; i < n; i++) if (vec[0][i] == prevClass) { want = prevClass; break; }
    for (int i = 0; i < n; i++) if (vec[0][i] == want) { sel = (unsigned)i; break; }
    if (want != stockClass) {   // the stock reset set up the wrong class's backgrounds and palettes: redo, as left/right do
        reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_BACKGROUNDS)(self, nullptr);
        reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_PALETTES)(self, nullptr);
        logmsg("[woodsman] menu reset: kept class %d (stock picked %d)", want, stockClass);
    }
}
// The Woodsman or a new background was turned on or off while in the lobby: put each menu's class and background
// lists right at once (a new lobby's are built from the settings anyway). A menu on the Woodsman moves to the class before him.
static void menus_refresh_tick() {   // per frame: one bool test
    if (!g_menusStale) return;
    g_menusStale = false;
    uint8_t* ge = static_cast<uint8_t*>(g_ge);
    if (!ge || !*reinterpret_cast<void**>(ge + OFF_GE_LEVEL) || *reinterpret_cast<int*>(ge + OFF_FLOORINDEX) != 0) return;
    uint8_t* const* menus = reinterpret_cast<uint8_t* const*>(ge + BGP_OFF_GE_MENUS);   // vector<shared_ptr<PlayerMenu>>
    for (uint8_t* e = menus[0]; e && e + 8 <= menus[1]; e += 8) {
        uint8_t* m = *reinterpret_cast<uint8_t**>(e);
        if (!m) continue;
        int** vec = reinterpret_cast<int**>(m + OFF_MENU_CLASSES);
        unsigned& sel = *reinterpret_cast<unsigned*>(m + OFF_MENU_CLASS_SEL);
        if (!vec[0] || vec[1] <= vec[0]) continue;
        int n = (int)(vec[1] - vec[0]), at = -1;
        const int was = vec[0][sel % (unsigned)n];
        int cls = was;
        for (int i = 0; i < n; i++) if (vec[0][i] == CLASS_WOODSMAN) at = i;
        const bool want = g_woodsmanOn && !g_cfgVanilla;
        if (want && at < 0) menu_add_woodsman(vec);
        else if (!want && at >= 0 && n > 1) {
            if (cls == CLASS_WOODSMAN) cls = vec[0][at > 0 ? at - 1 : 1];
            memmove(vec[0] + at, vec[0] + at + 1, (n - at - 1) * sizeof(int));
            vec[1]--;
        }
        n = (int)(vec[1] - vec[0]);
        for (int i = 0; i < n; i++) if (vec[0][i] == cls) { sel = (unsigned)i; break; }
        reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_BACKGROUNDS)(m, nullptr);
        if (cls != was) reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_PALETTES)(m, nullptr);
    }
    logmsg("[woodsman] lobby lists brought up to date (Woodsman %s)", g_woodsmanOn ? "on" : "off");
}
// Picker icon + title. The game's sheets have one frame per stock class, so for the Woodsman the sprite is
// pointed at the mod's own texture (frame 0), and back at the game's sheet for any other class. If the
// mod's texture can't be made, the Houndmaster's frame stands in.
static uintptr_t g_spriteSetFrame = 0;
static void* g_classSheet[2];   // the game's class_icons / class_text texture, remembered when swapped out
static void __cdecl class_frame(uint8_t* spr, int which, int frame) {
    void* tex = (frame == CLASS_WOODSMAN) ? mod_texture(which ? MODTEX_CLASS_TITLE : MODTEX_CLASS_ICON)
                                          : g_modTex[which ? MODTEX_CLASS_TITLE : MODTEX_CLASS_ICON];
    void*& cur = *reinterpret_cast<void**>(spr + OFF_SPRITE_TEXTURE);
    if (frame == CLASS_WOODSMAN && tex) {
        if (cur != tex) { g_classSheet[which] = cur; sprite_show(spr, tex, 0); }
        return;
    }
    if (tex && cur == tex && g_classSheet[which]) { sprite_show(spr, g_classSheet[which], frame == CLASS_WOODSMAN ? 4 : frame); return; }
    reinterpret_cast<spriteSetFrame_t>(g_spriteSetFrame)(spr, nullptr, frame == CLASS_WOODSMAN ? 4 : frame);
}
__declspec(naked) static void stub_classIconFrame() {   // replaces `call Sprite::setFrame` (ecx = sprite, [esp+4] = frame)
    __asm {
        pushad
        push dword ptr [esp+36]
        push 0
        push ecx
        call class_frame
        add  esp, 12
        popad
        ret  4
    }
}
__declspec(naked) static void stub_classTextFrame() {
    __asm {
        pushad
        push dword ptr [esp+36]
        push 1
        push ecx
        call class_frame
        add  esp, 12
        popad
        ret  4
    }
}
// Player::getClassName: "Woodsman" for class 7 (the result string is built in place, like the stock one).
typedef void* (__fastcall *className_t)(void* ret, int cls);
static className_t g_classNameTramp = nullptr;
static void* __fastcall det_className(uint8_t* ret, int cls) {
    if (cls != CLASS_WOODSMAN) return g_classNameTramp(ret, cls);
    *reinterpret_cast<uint32_t*>(ret + 0x10) = 0;      // empty std::string: size 0, capacity 15
    *reinterpret_cast<uint32_t*>(ret + 0x14) = 15;
    ret[0] = 0;
    reinterpret_cast<strAssign_t>(g_base + RVA_STRING_ASSIGN)(ret, nullptr, "Woodsman", 8);
    return ret;
}
// The class number in edx / ecx / a stack slot -> the Houndmaster's, for functions that pick sprites.
static uintptr_t g_gfxPrefixTramp = 0, g_portraitTramp = 0, g_loadSpritesTramp = 0, g_randPaletteTramp = 0;
__declspec(naked) static void det_gfxPrefix() {      // edx = class
    __asm {
        cmp  edx, 7
        jne  go
        mov  edx, 4
    go: jmp  dword ptr [g_gfxPrefixTramp]
    }
}
__declspec(naked) static void det_portrait() {       // ecx = class
    __asm {
        cmp  ecx, 7
        jne  go
        mov  ecx, 4
    go: jmp  dword ptr [g_portraitTramp]
    }
}
__declspec(naked) static void det_loadSprites() {    // [esp+4] = class
    __asm {
        cmp  dword ptr [esp+4], 7
        jne  go
        mov  dword ptr [esp+4], 4
    go: jmp  dword ptr [g_loadSpritesTramp]
    }
}
__declspec(naked) static void det_randPalette() {    // [esp+8] = class
    __asm {
        cmp  dword ptr [esp+8], 7
        jne  go
        mov  dword ptr [esp+8], 4
    go: jmp  dword ptr [g_randPaletteTramp]
    }
}
// setStartingAttributes: `mov eax,[ecx+0x34c]; cmp eax,6; ja default` -> a Woodsman takes the
// Houndmaster's starting stats (that case only sets numbers; nothing pet-related).
static uintptr_t g_attrsResume = 0;
__declspec(naked) static void det_startAttrsClass() {
    __asm {
        mov  eax, dword ptr [ecx+0x34c]
        cmp  eax, 7
        jne  go
        mov  eax, 4
    go: cmp  eax, 6
        jmp  dword ptr [g_attrsResume]      // lands on the stock `ja default` (flags kept)
    }
}
// After the class switch (0x30ca2c, where every case lands; ecx = the player), a Woodsman's Vitality goes
// from the Houndmaster's 2 to 4: max HP is Vitality * 10 + 50, so he starts at 90 HP and each Vitality
// level still adds 10. The background tweaks run after this, as they do for every class. The same spot
// zeroes Player::affinityPoints; for testing, start_skill_points goes there instead (every class).
static const int WOODSMAN_BASE_VITALITY = 4;
static void* g_attrsJoinTramp = nullptr;
static uintptr_t g_attrsJoinResume = 0;   // 0x30ca39, past the 13 stolen bytes
__declspec(naked) static void det_startAttrsJoin() {
    __asm {
        cmp  dword ptr [ecx+0x34c], 7
        jne  go
        mov  eax, dword ptr [ecx+0x7704]          // the base stats (str, dex, vit, ...)
        mov  dword ptr [eax+8], 4               // WOODSMAN_BASE_VITALITY
    go: mov  eax, dword ptr [ebp+8]           // the stolen `mov eax,[ebp+8]; mov [eax+0x7fc],0`, but with
        push edx                               // start_skill_points instead of 0 (Player::affinityPoints)
        mov  edx, dword ptr [g_startSkillPoints]
        mov  dword ptr [eax+0x7fc], edx
        pop  edx
        jmp  dword ptr [g_attrsJoinResume]
    }
}
static void install_woodsman() {
    const uint8_t pro5[5]  = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    const uint8_t pro6[6]  = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
    const uint8_t name5[5] = {0x55, 0x8B, 0xEC, 0x51, 0x56};         // push ebp; mov ebp,esp; push ecx; push esi
    g_menuResetTramp   = reinterpret_cast<menuReset_t>(install_detour(RVA_MENU_RESET, (void*)&det_menuReset, 6, pro6, 6));
    g_classNameTramp   = reinterpret_cast<className_t>(install_detour(RVA_CLASS_NAME, (void*)&det_className, 5, name5, 5));
    g_gfxPrefixTramp   = (uintptr_t)install_detour(RVA_CLASS_GFX_PREFIX,   (void*)&det_gfxPrefix,   5, pro5, 5);
    g_portraitTramp    = (uintptr_t)install_detour(RVA_PORTRAIT_SPRITE,    (void*)&det_portrait,    5, pro5, 5);
    g_loadSpritesTramp = (uintptr_t)install_detour(RVA_LOAD_CLASS_SPRITES, (void*)&det_loadSprites, 5, pro5, 5);
    g_randPaletteTramp = (uintptr_t)install_detour(RVA_RANDOM_PALETTE,     (void*)&det_randPalette, 5, pro5, 5);
    g_spriteSetFrame = g_base + RVA_SPRITE_SET_FRAME;
    bool f1 = redirect_call(RVA_SPRITE_SET_FRAME_VA_CALL1, g_spriteSetFrame, (void*)&stub_classIconFrame);
    bool f2 = redirect_call(RVA_SPRITE_SET_FRAME_VA_CALL2, g_spriteSetFrame, (void*)&stub_classTextFrame);
    const uint8_t attrs[9] = {0x8B, 0x81, 0x4C, 0x03, 0x00, 0x00, 0x83, 0xF8, 0x06};   // mov eax,[ecx+0x34c]; cmp eax,6
    g_attrsResume = g_base + 0x0030c807;
    void* at = install_detour(0x0030c7fe, (void*)&det_startAttrsClass, 9, attrs, 9);
    const uint8_t join[13] = {0x8B, 0x45, 0x08, 0xC7, 0x80, 0xFC, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    g_attrsJoinResume = g_base + 0x0030ca39;
    g_attrsJoinTramp = install_detour(0x0030ca2c, (void*)&det_startAttrsJoin, 13, join, 13);
    logmsg("[woodsman] base vitality / start skill points (%d) hook %s", g_startSkillPoints, g_attrsJoinTramp ? "installed" : "FAILED");
    logmsg("[woodsman] hooks: picker=%d name=%d gfx=%d portrait=%d sprites=%d palette=%d frames=%d/%d stats=%d",
           g_menuResetTramp != 0, g_classNameTramp != 0, g_gfxPrefixTramp != 0, g_portraitTramp != 0,
           g_loadSpritesTramp != 0, g_randPaletteTramp != 0, f1, f2, at != 0);
}

// Random-class wands can be created by ANY class branch (knight/rogue/... whose weapon we swapped to a
// wand), not just the mage branch, so the mage byte-patch that zeroes charges doesn't reach them. When
// g_wandZeroCharges is on, zero the equipped weapon's charges here if a Random char ended up holding a
// wand. currWeaponItem is a shared_ptr<Item> at Player+0x76c0; wandCharges is Item+0x52c (max at +0x52d).
static void zero_random_wand_charges(void* player) {
    if (!g_wandZeroCharges || !player) return;
    if (*reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(player) + 0x350) == 0) return; // not a Random char
    // Inventory at Player+0x4a0; meleeWeapons = vector<shared_ptr<Item>> at Inventory+0x318 (8-byte elems).
    uint8_t* inv = reinterpret_cast<uint8_t*>(player) + 0x4a0;
    void** begin = *reinterpret_cast<void***>(inv + 0x318);   // meleeWeapons.begin
    void** end   = *reinterpret_cast<void***>(inv + 0x31c);   // meleeWeapons.end
    if (!begin || !end || end <= begin) return;
    int zeroed = 0;
    for (void** p = begin; p < end; p += 2) {                 // each shared_ptr<Item> = {ptr, ctrl}
        void* item = *p;
        if (!item) continue;
        int t = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(item) + 0x20c);   // itemType
        if (t > 67 && t < 77) {                                                      // WAND_BEGIN..WAND_END
            *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(item) + 0x52c) = 0;  // wandCharges = 0
            zeroed++;
        }
    }
    if (zeroed) logmsg("[randwpn] zeroed %d random-class wand(s) for player=%p", zeroed, player);
}
// The Woodsman's background: a pair of gloves with Explosion Master (as the game builds an attribute:
// operator new(0xd0), ItemAttribute(type) with xmm2 = 0, Item::addAttribute), put on.
__declspec(naked) static void* make_attribute(void* mem, int type) {
    __asm {
        push ebp
        mov  ebp, esp
        xorps xmm2, xmm2
        push dword ptr [ebp+0x0c]
        mov  ecx, dword ptr [ebp+0x08]
        mov  eax, g_base
        add  eax, 0x00235fb0          // ItemAttribute::ItemAttribute(type) (thiscall, ret 4)
        call eax
        pop  ebp
        ret
    }
}
static void give_explosion_gloves(void* player) {
    if (!player || !g_makeItemVA || !g_invPickUpVA || !g_addEntityTramp || !g_invEquipVA || !g_opnew) return;
    uint8_t* p = static_cast<uint8_t*>(player);
    void* level = *reinterpret_cast<void**>(p + OFF_ENT_LEVEL2);
    if (!level) return;
    float x = *reinterpret_cast<float*>(p + OFF_ENT_X2), y = *reinterpret_cast<float*>(p + OFF_ENT_Y2);
    int type = 187, count = 1;                                   // ITEMTYPE_GLOVES
    void* sp[2] = {nullptr, nullptr};
    make_item_shared(&sp, &level, &x, &y, &type, &count);
    if (!sp[0]) return;
    void* mem = g_opnew(0xd0);
    if (mem) {
        void* attr = make_attribute(mem, ATTRIBUTE_EXPLOSION_AFFINITY);
        typedef void (__thiscall *addAttr_t)(void* item, void* attr);
        reinterpret_cast<addAttr_t>(g_base + 0x002234c0)(sp[0], attr);   // Item::addAttribute
    }
    g_addEntityTramp(level, &sp);
    void* inv = p + OFF_PLAYER_INVENTORY;
    if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(sp[1]) + 4));
    inv_pickup_item(inv, sp[0], sp[1]);
    if (sp[1]) InterlockedIncrement(reinterpret_cast<long*>(static_cast<uint8_t*>(sp[1]) + 4));
    inv_equip_item(inv, sp[0], sp[1]);
    release_shared_block(sp[1]);
    logmsg("[woodsman] background: gave + equipped Explosion Master gloves to player=%p", player);
}
static void __cdecl det_setStartingItems(void* spPtr, void* spCtrl) {
    g_ruleInStartKit = true;                       // challenge rule: start with weapons unequipped (det_useItemAt)
    g_setStartItemsTramp(spPtr, spCtrl);           // run the normal class loadout first
    // (the Woodsman's axe comes from the stock default case, patched from the club in install_woodsman_axe_kit)
    const bool randomChar = spPtr && *(reinterpret_cast<uint8_t*>(spPtr) + 0x350) != 0;
    if (g_cursedBomb && spPtr && !g_ruleNoStartItems) give_cursed_bomb(spPtr);
    // Random char with the Archery tree: add a bow + 30 arrows (in addition to the matched weapon).
    if (g_randArcheryBow && randomChar && has_archery_affinity(spPtr))
        give_bow_and_arrows(spPtr);
    // 5 small bombs: the Woodsman, or a Random char whose Bomber tree matches its items (after the bow,
    // so a bow keeps the ranged slot).
    if (spPtr && (*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(spPtr) + 0x34c) == CLASS_WOODSMAN
                  || (randomChar && g_randWeaponMatch && has_affinity(spPtr, 27))))
        give_small_bombs(spPtr);
    if (spPtr && *reinterpret_cast<int*>(static_cast<uint8_t*>(spPtr) + 0x34c) == CLASS_WOODSMAN
        && player_has_bg(spPtr, BG_WOODSMAN))
        give_explosion_gloves(spPtr);
    zero_random_wand_charges(spPtr);
    g_ruleInStartKit = false;
    // Challenge rule: no starting items. Inventory::destroyAll (thiscall, as when a player leaves the lobby)
    // empties the pack and the hands once the class loadout is in. The debug kit and the cursed bomb still come.
    if (g_ruleNoStartItems && spPtr) {
        typedef void (__fastcall *destroyAll_t)(void* self, void* edx);
        reinterpret_cast<destroyAll_t>(g_base + 0x00211fb0)(static_cast<uint8_t*>(spPtr) + OFF_PLAYER_INVENTORY, nullptr);
        logmsg("[rules] no starting items: emptied player %p", spPtr);
        if (g_cursedBomb) give_cursed_bomb(spPtr);
    }
    give_debug_start_kit(spPtr);
    {   // the start kit's options that help (a cheat for this run's challenges)
        const unsigned kit = (g_startSkillPoints > 0 ? CHEAT_SKILL : 0) | (g_startRegens ? CHEAT_REGENS : 0)
                           | (g_startAllBooks ? CHEAT_BOOKS : 0) | (g_startWeaponCats ? CHEAT_WEAPONS : 0)
                           | (g_cursedBomb ? CHEAT_BOMBS : 0);
        if (kit) chal_kit_given(kit);
    }
    if (spPtr) {   // made with settings the challenges don't allow, in a way the character itself doesn't show
        unsigned odd = randomChar && (g_randWeaponMatch || g_randArcheryBow || g_randHealth || g_randomTreeCount != 4 || g_sayRollLobby || (g_chalUnmet[CS_VANILLA] & UNMET_LOCAL)) ? ODD_ANY : 0;
        for (int t = 26; randomChar && t <= 29; t++) if (has_affinity(spPtr, t)) odd |= ODD_VANILLA;   // the Woodsman's trees
        if (*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(spPtr) + 0x34c) == 2 && (g_wandSkillTree || g_randomWandWeapon)) odd = ODD_ANY;
        chal_note_build(spPtr, odd);
    }
}

// ---- win-path tracer (logging only; set DIAG_WIN 0 to remove) -----------
#if DIAG_WIN
static void* g_csTramp = nullptr;   // createSaveState
static void* g_ngTramp = nullptr;   // GameEngine::newGame
static void* g_geTramp = nullptr;   // Credits::stepGoodEnding
static void* g_crTramp = nullptr;   // Credits::step
static void* g_tlTramp = nullptr;   // GameEngine::transitionLevel
static void* g_siTramp = nullptr;   // GameEngine::stepIntermission
static void* g_lnTramp = nullptr;   // GameEngine::loadNextLevel
static bool  g_endingLogged = false;
static bool  g_creditsLogged = false;
static int   g_lastFloor = -999;

static void __cdecl wlog_createSave(void* gs, void* ge) {
    uint8_t ngp = ge ? *(reinterpret_cast<uint8_t*>(ge) + OFF_GE_NEWGAMEPLUS) : 0xFF;
    logmsg("[win] createSaveState gs=%p ge=%p ge.newGamePlus=%d", gs, ge, ngp);
}
static void __cdecl wlog_newGame(void* ge, void* ret) {
    g_fairyBlessCount = 0;   // fresh run: reset the stacked-fairy accumulator (replaces the old
                             // reset-on-empty-bonfire heuristic, which broke fairy stacking in MP)
    logmsg("[win] GameEngine::newGame ge=%p caller_rva=0x%x", ge, (unsigned)((uintptr_t)ret - g_base));
}
static void __cdecl wlog_goodEnding(void* ret) {
    if (g_endingLogged) return;            // once per win is enough
    g_endingLogged = true;
    logmsg("[win] *** GOOD ENDING reached *** caller_rva=0x%x loop=%d", (unsigned)((uintptr_t)ret - g_base), g_loop);
}
static void __cdecl wlog_credits(void* ret) {
    if (g_creditsLogged) return;
    g_creditsLogged = true;
    logmsg("[win] *** CREDITS::step reached *** caller_rva=0x%x loop=%d", (unsigned)((uintptr_t)ret - g_base), g_loop);
}
static void __cdecl wlog_transition(void* self, void* ret) {
    logmsg("[win] transitionLevel ge=%p caller_rva=0x%x", self, (unsigned)((uintptr_t)ret - g_base));
}
static void __cdecl wlog_intermission(void* ge) {
    if (!ge) return;
    int f = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(ge) + OFF_FLOORINDEX);
    if (f == g_lastFloor) return;                 // only log when the floor changes
    g_lastFloor = f;
    uint8_t ngp = *(reinterpret_cast<uint8_t*>(ge) + OFF_GE_NEWGAMEPLUS);
    logmsg("[win] stepIntermission floorIndex=%d newGamePlus=%d", f, ngp);
}

__declspec(naked) static void det_log_createSave() {
    __asm {
        mov  eax, [esp+4]            // GameEngine* arg
        pushad
        push eax                     // ge
        push ecx                     // this (GameSave)
        call wlog_createSave
        add  esp, 8
        popad
        jmp  dword ptr [g_csTramp]
    }
}
__declspec(naked) static void det_log_newGame() {
    __asm {
        mov  eax, [esp]              // return addr
        pushad
        push eax                     // ret
        push ecx                     // this (GameEngine)
        call wlog_newGame
        add  esp, 8
        popad
        jmp  dword ptr [g_ngTramp]
    }
}
__declspec(naked) static void det_log_goodEnding() {
    __asm {
        mov  eax, [esp]              // return addr
        pushad
        push eax
        call wlog_goodEnding
        add  esp, 4
        popad
        jmp  dword ptr [g_geTramp]
    }
}
__declspec(naked) static void det_log_credits() {
    __asm {
        mov  eax, [esp]
        pushad
        push eax
        call wlog_credits
        add  esp, 4
        popad
        jmp  dword ptr [g_crTramp]
    }
}
__declspec(naked) static void det_log_transition() {
    __asm {
        mov  eax, [esp]
        pushad
        push eax                     // ret
        push ecx                     // this (GameEngine)
        call wlog_transition
        add  esp, 8
        popad
        jmp  dword ptr [g_tlTramp]
    }
}
__declspec(naked) static void det_log_intermission() {
    __asm {
        pushad
        push ecx                     // this (GameEngine)
        call wlog_intermission
        add  esp, 4
        popad
        jmp  dword ptr [g_siTramp]
    }
}
static void __cdecl wlog_loadNext(void* ge, void* level, void* ret) {
    InterlockedIncrement(&g_levelEpoch);   // Party shadow swings from the old level are dropped (clone_tick)
    int f = ge ? *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(ge) + OFF_FLOORINDEX) : -1;
    logmsg("[win] loadNextLevel ge=%p floorIndex(before inc)=%d level=%p caller_rva=0x%x",
           ge, f, level, (unsigned)((uintptr_t)ret - g_base));
}
__declspec(naked) static void det_log_loadNext() {
    __asm {
        mov  eax, [esp]              // ret
        mov  edx, [esp+4]            // Level* arg
        pushad
        push eax                     // ret
        push edx                     // level
        push ecx                     // this (GameEngine)
        call wlog_loadNext
        add  esp, 0xc
        popad
        jmp  dword ptr [g_lnTramp]
    }
}
#endif

// ---- installer ----------------------------------------------------------
// Scripted test driver for development. It lives in the private dev repo (cloned into the
// gitignored _local/), so public builds compile these no-op stubs instead. `build2.bat release`
// defines VULTRA_NO_TEST_HARNESS to leave it out even where the file exists.
#if !defined(VULTRA_NO_TEST_HARNESS) && __has_include("../_local/harness/testharness.h")
#include "../_local/harness/testharness.h"
#else
static void test_frame(void*) {}
static void test_server_frame(void*) {}
static void test_harness_install() {}
#endif

#ifdef VULTRA_VANILLA_PROBE
// Dev probe build (build2.bat probe): no mod features, only logging. Player::stopBearStomp and NetEvent::step
// (each event once) are logged, to see where a stomp's screen shake and sound happen in the base game.
static bearStomp_t g_probeStompTramp = nullptr;
static void __fastcall probe_stopBearStomp(void* self, void* edx, int landed) {
    uint8_t* p = static_cast<uint8_t*>(self);
    logmsg("[probe] stopBearStomp p=%p landed=%d a2=%d stomp=%d host=%d", p, landed & 0xff, p[0xa2], p[0x990],
           GetTickCount() - g_lastServerStep < 500);
    g_probeStompTramp(self, edx, landed);
}
static void* g_probeEvTramp = nullptr;
static thread_local const void* g_probeEvSeen[64];
static thread_local int g_probeEvN = 0;
static void __cdecl probe_event_note(const uint8_t* e) {
    for (int i = 0; i < 64; i++) if (g_probeEvSeen[i] == e) return;
    g_probeEvSeen[g_probeEvN++ & 63] = e;
    logmsg("[probe] NetEvent %p type %d a2=%d target %d thread %lu", e, e[0x1f8], e[0xa2], e[0x221], GetCurrentThreadId());
}
__declspec(naked) static void probe_netEventStep() {
    __asm {
        pushad
        push ecx
        call probe_event_note
        add  esp, 4
        popad
        jmp  dword ptr [g_probeEvTramp]
    }
}
#endif
static bool install_hook() {
    char exePath[MAX_PATH]; GetModuleFileNameA(GetModuleHandleW(nullptr), exePath, MAX_PATH);
    const char* exeName = strrchr(exePath, '\\'); exeName = exeName ? exeName + 1 : exePath;
    if (_stricmp(exeName, "vagante.exe") != 0) { logmsg("[vultra] host '%s' != vagante.exe - inert", exeName); return false; }
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!g_base) return false;
    load_config();
    synced_file_delete();   // left by a game that closed while in a host's lobby
#ifdef VULTRA_VANILLA_PROBE
    {
        const uint8_t step_pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_stepTramp = reinterpret_cast<clientStep_t>(install_detour(RVA_CLIENT_STEP, (void*)&det_step, 5, step_pro, 5));
        if (g_stepTramp) test_harness_install();
        g_serverStepTramp = reinterpret_cast<serverStep_t>(install_detour(RVA_SERVER_STEP, (void*)&det_server_step, 5, step_pro, 5));
        const uint8_t pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_probeStompTramp = reinterpret_cast<bearStomp_t>(install_detour(0x00301220, (void*)&probe_stopBearStomp, 5, pro, 5));
        const uint8_t ev_pro[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};
        g_probeEvTramp = install_detour(0x000b68d0, (void*)&probe_netEventStep, 6, ev_pro, 6);
        logmsg("[probe] vanilla probe build: step %d server %d stomp %d event %d", g_stepTramp != nullptr,
               g_serverStepTramp != nullptr, g_probeStompTramp != nullptr, g_probeEvTramp != nullptr);
        return true;
    }
#endif
    // Redirect the spellbook-generation roll to our pool picker. We intentionally do NOT
    // hook setSkill's entry, so load/pickup re-apply a book's stored skill unchanged.
    g_realSetSkill = g_base + RVA_SET_SKILL;
    if (!redirect_call(RVA_GEN_SETSKILL_CALL, g_realSetSkill, reinterpret_cast<void*>(&thunk_genSetSkill))) {
        logmsg("[vultra] generation call-site redirect FAILED - abort"); return false;
    }
    // Sanitize the per-refresh skill re-derivation so widening can't misread non-widened books.
    if (!redirect_call(RVA_NAMEDESC_SETSKILL_CALL, g_realSetSkill, reinterpret_cast<void*>(&thunk_nameDescSetSkill)))
        logmsg("[vultra] setNameAndDescription sanitize redirect FAILED (non-fatal)");
    // Creation-only pool filter for shop/chest/boss spellbooks (they skip the floor roll loop).
    {
        const uint8_t gen_pro[] = {0x8B,0xC6,0x8B,0x4D,0xF4};   // mov eax,esi ; mov ecx,[ebp-0xc]
        g_genRandItemResume = g_base + 0x00243c50;
        void* g = install_detour(0x00243c4b, (void*)&det_genRandItem, 5, gen_pro, 5);
        logmsg("[vultra] shop/chest/boss spellbook filter %s", g ? "installed" : "FAILED");
    }
    apply_widening_if_needed();
#if DIAG
    {
        uint8_t* t = reinterpret_cast<uint8_t*>(g_base + RVA_SET_SKILL);
        static const uint8_t pro[STEAL] = {0x55,0x8B,0xEC,0x6A,0xFF};
        if (memcmp(t, pro, STEAL) == 0) {
            uint8_t* tr = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, STEAL+5, MEM_COMMIT|MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            memcpy(tr, t, STEAL); tr[STEAL] = 0xE9;
            *reinterpret_cast<int32_t*>(tr+STEAL+1) = static_cast<int32_t>((t+STEAL)-(tr+STEAL+5));
            g_ssTramp = reinterpret_cast<setSkill_t>(tr);
            patch_jmp(t, reinterpret_cast<void*>(&det_log_setSkill));
            logmsg("[vultra] DIAG setSkill logger installed");
        }
        const uint8_t drop_pro[] = {0x55,0x8B,0xEC,0x6A,0xFF};
        g_dropTramp = install_detour(0x00228c60, (void*)&det_log_drop, 5, drop_pro, 5);
        logmsg("[vultra] DIAG Item::drop logger %s", g_dropTramp ? "installed" : "FAILED");
    }
#endif
    // install_overlay();  // DISABLED: game's ImGui is LTCG-optimized (custom ABI) -> calling Begin crashes.

    // Wisp Curse background re-enable
    g_opnew = reinterpret_cast<opnew_t>(g_base + RVA_OP_NEW);
    g_opdel = reinterpret_cast<opdel_t>(g_base + RVA_OP_DELETE);
    const uint8_t bg_pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    g_origGetBg = install_detour(RVA_GET_AVAIL_BG, (void*)&det_getBg, 5, bg_pro, 5);
    logmsg("[vultra] wisp curse hook %s", g_origGetBg ? "installed" : "FAILED");
    {
        const uint8_t un_pro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};   // push ebx; mov ebx,esp; sub esp,8
        g_bgUpdateNameTramp = reinterpret_cast<bgUpdateName_t>(install_detour(0x000f9890, (void*)&det_bgUpdateName, 6, un_pro, 6));
        logmsg("[woodsman] background name hook %s", g_bgUpdateNameTramp ? "installed" : "FAILED");
        // PlayerMenu::updateClassBackgrounds locks every BG_SYNCHRONIZED (13) entry after the list is built
        // when PlayerMenu+0 is set (`mov byte [edx+ecx*2+1],0`, two copies). 13 is only in the list as the
        // Woodsman's background, so the locks are taken out.
        const uint8_t lockOld[5] = {0xC6, 0x44, 0x4A, 0x01, 0x00};
        const uint8_t lockNew[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};   // 5-byte nop
        const bool l1 = patch_replace("woodsman bg unlock 1", 0x0031cf36, lockOld, lockNew, 5);
        const bool l2 = patch_replace("woodsman bg unlock 2", 0x0031d016, lockOld, lockNew, 5);
        logmsg("[woodsman] background unlock %s", l1 && l2 ? "applied" : "FAILED");
    }
    install_backgrounds_plus();   // one check for every background test, several picks, the scrolling picker

    // Wisp Curse force-for-everyone: replace the per-floor flag-init store in loadNextLevel.
    {
        const uint8_t wisp_pro[] = {0xC6, 0x85, 0x73, 0xFF, 0xFF, 0xFF, 0x00};  // mov byte[ebp-0x8d],0
        g_wispResume = g_base + 0x001c3ae2;   // resume at the instruction AFTER the init store
        void* w = install_detour(RVA_WISP_INIT_FLAG, (void*)&det_wispForce, 7, wisp_pro, 7);
        logmsg("[vultra] wisp-force hook %s", w ? "installed" : "FAILED");
    }
    // Wisp Curse damage: replace the curse wisp's damage roll in Wisp::doCollision.
    {
        const uint8_t dmg_pro[] = {0x8B, 0xB7, 0x14, 0x05, 0x00, 0x00, 0x8B, 0x8F, 0x18, 0x05, 0x00, 0x00};
        g_wispDmgResume = g_base + RVA_WISP_DMG_ROLL + 12;
        void* w = install_detour(RVA_WISP_DMG_ROLL, (void*)&det_wispDamage, 12, dmg_pro, 12);
        logmsg("[vultra] wisp-damage hook %s (%d)", w ? "installed" : "FAILED", g_wispDamage);
    }
    // Wisp Curse light net sync (keyframed curse wisps, client-side path).
    {
        g_gameSinf = g_base + RVA_GAME_SINF;
        const uint8_t gs_pro[9] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x10};
        // push ebp; mov ebp,esp; push -1; push <SEH handler> (an absolute address, relocated at load, so
        // only the first 5 bytes are checked; the copied push stays correct in the trampoline)
        const uint8_t ss_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        const uint8_t ip_pro[7] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x56};
        g_wispGetStateTramp = reinterpret_cast<wispGetState_t>(install_detour(RVA_WISP_GET_STATE, (void*)&det_wispGetState, 9, gs_pro, 9));
        g_wispSetStateTramp = reinterpret_cast<wispSetState_t>(install_detour(RVA_WISP_SET_STATE, (void*)&det_wispSetState, 10, ss_pro, 5));
        g_wispInterpTramp   = reinterpret_cast<wispInterp_t>(install_detour(RVA_WISP_INTERPOLATE, (void*)&det_wispInterp, 7, ip_pro, 7));
        logmsg("[wisp] light net sync hooks %s/%s/%s", g_wispGetStateTramp ? "ok" : "FAILED",
               g_wispSetStateTramp ? "ok" : "FAILED", g_wispInterpTramp ? "ok" : "FAILED");
    }

    // Mage Rod<->Wand options (all live-toggleable). The weapon detour is installed unconditionally and
    // reads its flag live (writes ITEMTYPE_ROD when off, so it's vanilla); the skill-tree and zero-charge
    // byte patches are applied/reverted to match the current ini by sync_mage_patches(), which also runs
    // on every live reload. So changing them in the manager takes effect on the next mage, no restart.
    {
        const uint8_t mw_pro[] = {0xC7,0x45,0x94,0x4F,0x00,0x00,0x00};  // mov dword[ebp-0x6c], ITEMTYPE_ROD
        g_mageWandResume = g_base + 0x0030b3b8;                          // resume after the 7-byte mov
        void* m = install_detour(0x0030b3b1, (void*)&det_mageWand, 7, mw_pro, 7);  // trampoline unused; we skip the orig
        logmsg("[vultra] mage weapon-type hook %s", m ? "installed" : "FAILED");
        sync_mage_patches();   // apply skill-tree + zero-charge patches to match the startup ini values
        logmsg("[vultra] mage options synced (wand_tree=%d random_wand=%d zero_charges=%d)",
               g_wandSkillTree, g_randomWandWeapon, g_wandZeroCharges);
    }

    // Random-class weapon match: detour each concrete class's starting-weapon-type write (mage shares the
    // det_mageWand hook above). Installed unconditionally; pick_random_class_weapon returns the vanilla
    // weapon unless the player is a Random char AND g_randWeaponMatch is on, so this is transparent off.
    {
        const uint8_t kn_pro[] = {0xC7,0x85,0x7C,0xFF,0xFF,0xFF,0x31,0x00,0x00,0x00}; // mov [ebp-0x84],0x31
        const uint8_t rg_pro[] = {0xC7,0x85,0x74,0xFF,0xFF,0xFF,0x2D,0x00,0x00,0x00}; // mov [ebp-0x8c],0x2d
        const uint8_t dp_pro[] = {0xC7,0x45,0x94,0x55,0x00,0x00,0x00};                 // mov [ebp-0x6c],0x55
        const uint8_t bm_pro[] = {0xC7,0x45,0x94,0x37,0x00,0x00,0x00};                 // mov [ebp-0x6c],0x37
        g_knightWpnResume   = g_base + 0x0030acba;   // site 0x30acb0 + 10
        g_rogueWpnResume    = g_base + 0x0030afb7;   // site 0x30afad + 10
        g_deprivedWpnResume = g_base + 0x0030c14f;   // site 0x30c148 + 7
        g_beastWpnResume    = g_base + 0x0030c4c5;   // site 0x30c4be + 7
        void* k = install_detour(0x0030acb0, (void*)&det_knightWeapon,   10, kn_pro, 10);
        void* r = install_detour(0x0030afad, (void*)&det_rogueWeapon,    10, rg_pro, 10);
        void* d = install_detour(0x0030c148, (void*)&det_deprivedWeapon,  7, dp_pro, 7);
        void* b = install_detour(0x0030c4be, (void*)&det_beastWeapon,     7, bm_pro, 7);
        logmsg("[vultra] random-class weapon hooks: knight=%d rogue=%d deprived=%d beast=%d (match=%d)",
               k != 0, r != 0, d != 0, b != 0, (int)g_randWeaponMatch);
        // Set randomizedClass(+0x350) BEFORE the loadout is built so the weapon detours see it.
        g_initPlayerReal = g_base + 0x00309ac0;   // PlayerCustomizer::initializePlayer
        bool ir = redirect_call(0x00308a3f, g_base + 0x00309ac0, (void*)&det_initRandomized);
        logmsg("[vultra] random-flag pre-init hook %s", ir ? "installed" : "FAILED");
        // Deprived: force the (background-gated) weapon to be built for randomized chars.
        const uint8_t dg_pro[] = {0x0F,0x85,0x22,0xF5,0xFF,0xFF};   // jne 0x70b667
        g_deprivedGateResume = g_base + 0x0030c145;
        g_deprivedGateSkip   = g_base + 0x0030b667;
        void* dg = install_detour(0x0030c13f, (void*)&det_deprivedGate, 6, dg_pro, 6);
        logmsg("[vultra] deprived weapon-gate hook %s", dg ? "installed" : "FAILED");
        const uint8_t de_pro[] = {0x68,0xD0,0x00,0x00,0x00};        // push 0xd0
        g_depEnchKeep = g_base + 0x0030c1b7;
        g_depEnchSkip = g_base + 0x0030c236;
        void* de = install_detour(0x0030c1b2, (void*)&det_deprivedEnchants, 5, de_pro, 5);
        logmsg("[vultra] deprived enchant gate hook %s", de ? "installed" : "FAILED");
        // Randomized max HP: wrap Player::updateStats and pin maxHp to a per-player random 60..100 afterwards.
        const uint8_t us_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};   // push ebp; mov ebp,esp; push -1
        g_updateStatsTramp = reinterpret_cast<updateStats_t>(
            install_detour(0x002cb380, (void*)&det_updateStats, 5, us_pro, 5));
        logmsg("[vultra] random-health hook %s", g_updateStatsTramp ? "installed" : "FAILED");
    }

    // Multiplayer: keep the host accepting new joiners (as spectators) after the run has started.
    if (g_midgameSpectators) {
        g_specPathA1 = reinterpret_cast<void*>(g_base + 0x0036b3dd);   // overload1 assign-free-slot
        g_specPathA2 = reinterpret_cast<void*>(g_base + 0x0036bc52);   // overload2 assign-free-slot
        const uint8_t rej_pro[5] = {0x0F, 0x28, 0x05, 0x50, 0x0E};     // movaps xmm0,[0xb20e50] (both reject builders)
        uint8_t* r1 = reinterpret_cast<uint8_t*>(g_base + 0x0036b28a); // overload1 "That game has already started." builder
        uint8_t* r2 = reinterpret_cast<uint8_t*>(g_base + 0x0036b8e1); // overload2 same
        bool ok1 = (memcmp(r1, rej_pro, 5) == 0) && patch_jmp(r1, (void*)&stub_spec_ov1);
        bool ok2 = (memcmp(r2, rej_pro, 5) == 0) && patch_jmp(r2, (void*)&stub_spec_ov2);
        logmsg("[vultra] midgame-spectator join hook overload1=%s overload2=%s",
               ok1 ? "installed" : "FAILED/mismatch", ok2 ? "installed" : "FAILED/mismatch");
    }

    // Multiplayer: keep the lobby advertised as joinable so non-modded clients keep seeing JOIN mid-run.
    if (g_keepLobbyJoinable) {
        const uint8_t je1[2] = {0x74, 0x1F};   // je 0x76abc2 (gate on [Server+0x10e8])
        const uint8_t je2[2] = {0x74, 0x16};   // je 0x76abc2 (gate on [Server+0x10e9])
        const uint8_t nop2[2] = {0x90, 0x90};
        bool j1 = patch_replace("joinable-gate-1", 0x0036aba1, je1, nop2, 2);
        bool j2 = patch_replace("joinable-gate-2", 0x0036abaa, je2, nop2, 2);
        logmsg("[vultra] keep-lobby-joinable patch gate1=%s gate2=%s",
               j1 ? "ok" : "FAIL", j2 ? "ok" : "FAIL");
    }

    // Caged-fairy mode (Default/None/All): floor-gate hook + dedup-bypass hook in generateTreasure.
    {
        const uint8_t fairy_pro[] = {0x8B, 0x83, 0xA4, 0x00, 0x00, 0x00};  // mov eax,[ebx+0xa4]
        g_fairyResume = g_base + 0x002941f2;   // resume at cmp eax,1
        void* f = install_detour(RVA_FAIRY_FLOOR_LOAD, (void*)&det_fairyMode, 6, fairy_pro, 6);
        logmsg("[vultra] fairy-mode gate hook %s", f ? "installed" : "FAILED");

        const uint8_t dedup_pro[] = {0x0F, 0x85, 0x38, 0x03, 0x00, 0x00};  // jne 0x69457d
        g_fairyDedupFall = g_base + 0x00294245;   // continue -> spawn
        g_fairyDedupSkip = g_base + 0x0029457d;   // skip / no spawn
        void* d = install_detour(RVA_FAIRY_DEDUP_JNE, (void*)&det_fairyDedup, 6, dedup_pro, 6);
        logmsg("[vultra] fairy-dedup hook %s", d ? "installed" : "FAILED");

        // Stacking blessings: count every blessed fairy (mark) + drive the campfire bonus off it (bonfire).
        const uint8_t fbmark_pro[]  = {0xC6, 0x87, 0x3C, 0x03, 0x00, 0x00, 0x01};  // mov byte[edi+0x33c],1
        g_fairyBlessResume = g_base + 0x001b7836;
        void* fbm = install_detour(RVA_FAIRY_BLESS_MARK, (void*)&det_fairyBlessMark, 7, fbmark_pro, 7);
        const uint8_t bbload_pro[]  = {0x8B, 0x87, 0x3C, 0x05, 0x00, 0x00};        // mov eax,[edi+0x53c]
        g_bonfireBlessResume = g_base + 0x00100635;
        void* bbl = install_detour(RVA_BONFIRE_BLESS_LOAD, (void*)&det_bonfireBless, 6, bbload_pro, 6);
        // Configurable per-fairy heal amount (no-op at the default of 5).
        const uint8_t bheal_pro[]   = {0x80, 0xBE, 0x08, 0x08, 0x00, 0x00, 0x00};  // cmp byte[esi+0x808],0
        g_bonfireHealResume = g_base + 0x00100664;
        void* bhl = install_detour(RVA_BONFIRE_HEAL, (void*)&det_bonfireHeal, 7, bheal_pro, 7);
        logmsg("[vultra] fairy-bless-stack hooks mark=%s bonfire=%s heal=%s (stack=%d heal=%d)",
               fbm ? "ok" : "FAIL", bbl ? "ok" : "FAIL", bhl ? "ok" : "FAIL", g_fairyStack, g_fairyHeal);
    }

    // New Game Plus / looping: detour initGameState entry to force the flag when enabled.
    {
        const uint8_t igs_pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_igsTramp = reinterpret_cast<initGameState_t>(
            install_detour(RVA_INIT_GAMESTATE, (void*)&det_initGameState, 5, igs_pro, 5));
        logmsg("[vultra] new-game-plus hook %s (loop=%d)", g_igsTramp ? "installed" : "FAILED", g_loop);
        // Start-at-NG+ has NO dedicated hook: it's armed self-driven inside step_frame (see the
        // levelgen+0x50 check). Hooking newGame for it crashed, so that approach was dropped.
        logmsg("[vultra] difficulty (self-driven in step) start_difficulty=%d scaling_starts_at=%d harderBy=%.1f%%",
               g_startDifficulty, g_scalingStartsAt, g_harderByPct);
    }
    // Co-op portals: hook SpellEntity::enterPortal so a placed portal teleports whoever enters it,
    // not just the caster (rebuilds the un-synced entrance<->exit link from the replicated entities).
    // Installed unconditionally; gated live by g_portalCoop (ini [multiplayer] portal_coop).
    {
        const uint8_t ep_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};  // push ebp; mov ebp,esp; push -1
        g_enterPortalTramp = reinterpret_cast<enterPortal_t>(
            install_detour(RVA_ENTER_PORTAL, (void*)&det_enterPortal, 5, ep_pro, 5));
        logmsg("[vultra] coop-portal hook %s (portal_coop=%d)",
               g_enterPortalTramp ? "installed" : "FAILED", g_portalCoop);
        // Two-way portal: make both ends interactable (behaviour gated live by g_portalTwoWay).
        logmsg("[vultra] portal two-way hook %s (portal_two_way=%d)",
               install_portal_twoway() ? "installed" : "FAILED", g_portalTwoWay);
    }
    // Axe skill tree (AffinityType 26) and the axe-only versions of the club/dagger perks.
    install_axe_tree();
    install_thor_hammer_club(); // Thor's Hammer gets the club flag (Club tree applies)
    install_difficulty(); // stages per act, bosses per act (all elite rides on the addEntity hook)
    install_woodsman();   // the Woodsman class (class 7): picker entry, Houndmaster look, axe + Axe tree
    install_small_bomb(); // the Woodsman's small bomb (a flagged regular bomb)
    install_gentle_shrine_break();
    install_keep_enchants();
    install_charm_enchant();
    install_woodsman_axe_kit();
    install_bomber_tree(); // the Woodsman's Bomber tree (AffinityType 27); after install_axe_tree
    install_woods_trees(); // Brutalist (28) and Scavenger (29)
    install_clone();       // Party: the delayed shadow copy
    install_roll_chat();   // debug: say the Random roll in chat (forget menus as they are freed)
    install_challenges();  // the Challenges page in the pause menu
    install_challenge_tracking();   // the suicide mech hook (Special Drone Delivery)
    install_challenge_rules();      // the [challenges] restriction rules
    install_ascetic_ask();          // Ascetic: Yes / No before worn gear breaks the vow
    // Random character skill-tree count: rewrite the hardcoded 4 in randomizeAffinities.
    apply_random_tree_count();
    // Companion hooks so random_tree_count == 0 yields truly zero trees (not the class defaults):
    // mark the 0-tree placeholder after the roll, and strip markers when the character is built.
    // Lists without a marker pass through untouched.
    {
        const uint8_t pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};  // push ebp; mov ebp,esp; push -1
        g_randomizeAffTramp = reinterpret_cast<randomizeAff_t>(
            install_detour(RVA_RANDOMIZE_AFFINITIES, (void*)&det_randomizeAffinities, 5, pro, 5));
        logmsg("[vultra] randomize-affinities hook %s", g_randomizeAffTramp ? "installed" : "FAILED");
        g_populateAffTramp = reinterpret_cast<populateAff_t>(
            install_detour(RVA_POPULATE_AFFINITIES, (void*)&det_populateAffinities, 5, pro, 5));
        logmsg("[vultra] populate-affinities hook %s", g_populateAffTramp ? "installed" : "FAILED");
    }
    // Same-character loop: hook Client::step to capture the live GameEngine and (when the test
    // toggle is on) warp-restart on F11. The warp uses the devs' own debug primitive
    // (loadNextLevel regenerates the floor on the persistent party), so it keeps the character.
    g_clientLoadNextLevelVA = g_base + RVA_CLIENT_LOADNEXTLEVEL;
    g_setNewGamePlusVA      = g_base + RVA_SET_NEWGAMEPLUS;
    g_serverLoadNextLevelVA = g_base + RVA_SERVER_LOADNEXTLEVEL;
    {
        const uint8_t step_pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_stepTramp = reinterpret_cast<clientStep_t>(
            install_detour(RVA_CLIENT_STEP, (void*)&det_step, 5, step_pro, 5));
        logmsg("[vultra] loop step-hook %s (test_warp=%d, start_floor=%d)",
               g_stepTramp ? "installed" : "FAILED", g_loopTestWarp, g_loopStartFloor);
        if (g_stepTramp) test_harness_install();   // needs the step hook to drive the script
        // MP host: hook Server::step entry (liveness + F11 request).
        g_serverStepTramp = reinterpret_cast<serverStep_t>(
            install_detour(RVA_SERVER_STEP, (void*)&det_server_step, 5, step_pro, 5));
        logmsg("[vultra] MP server step-hook %s", g_serverStepTramp ? "installed" : "FAILED");
        // Host settings sync (event-driven): lobby join/leave on the client, lobby ready on the host,
        // plus a Steam listener for lobby-data changes.
        g_lobbyJoinedTramp = reinterpret_cast<thisArg2_t>(
            install_detour(RVA_CLIENT_LOBBY_JOINED, (void*)&det_lobbyJoined, 5, step_pro, 5));
        g_clientDisconnectTramp = reinterpret_cast<thisArg0_t>(
            install_detour(RVA_CLIENT_DISCONNECT, (void*)&det_clientDisconnect, 5, step_pro, 5));
        g_lobbyCreatedTramp = reinterpret_cast<thisArg2_t>(
            install_detour(RVA_SERVER_LOBBY_CREATED, (void*)&det_lobbyCreated, 5, step_pro, 5));
        g_updateLobbyTramp = reinterpret_cast<thisArg0_t>(
            install_detour(RVA_SERVER_UPDATE_LOBBY, (void*)&det_updateLobby, 5, step_pro, 5));
        logmsg("[sync] hooks: joined=%s disconnect=%s created=%s updateLobby=%s listener=%s",
               g_lobbyJoinedTramp ? "ok" : "FAILED", g_clientDisconnectTramp ? "ok" : "FAILED",
               g_lobbyCreatedTramp ? "ok" : "FAILED", g_updateLobbyTramp ? "ok" : "FAILED",
               register_lobby_listener() ? "ok" : "FAILED");
        // Chat commands: /lobby (host sends everyone back to the lobby).
        g_chatCmdTramp = reinterpret_cast<chatCmd_t>(
            install_detour(RVA_SERVER_CHAT_COMMAND, (void*)&det_chatCmd, 5, step_pro, 5));
        logmsg("[chat] /lobby command hook %s", g_chatCmdTramp ? "installed" : "FAILED");
        // Watch the game folder so an ini save (the manager's button) triggers the reload.
        HANDLE wt = CreateThread(nullptr, 0, ini_watch_thread, nullptr, 0, nullptr);
        if (wt) CloseHandle(wt);
        // MP host: catch the boss-win pre-broadcast (after GE::step, before sendGameState) so clients
        // never see gameComplete -> never roll the credits. Steal the 7-byte `cmp byte[ebx+0x10ef],0`.
        const uint8_t postge_pro[] = {0x80, 0xBB, 0xEF, 0x10, 0x00, 0x00, 0x00};
        g_serverPostTramp = install_detour(RVA_SERVER_POST_GESTEP, (void*)&det_server_postgestep, 7, postge_pro, 7);
        logmsg("[vultra] MP server pre-broadcast win-hook %s", g_serverPostTramp ? "installed" : "FAILED");
        // Starting loadout: hook PlayerCustomizer::setStartingItems to add a permanently-cursed bomb.
        g_makeItemVA  = g_base + 0x001a3760;   // make_shared<Item,Level*&,float&,float&,ItemType,int>
        g_invPickUpVA = g_base + 0x00209cc0;   // Inventory::pickUp(shared_ptr<Item>,int,int,int,int)
        g_invEquipVA  = g_base + 0x0020a9a0;   // Inventory::equipItem(shared_ptr<Item>)
        g_setStartWeaponVA = g_base + 0x0020a600;  // Inventory::setStartingWeapon(shared_ptr<Item>,int,int)
        const uint8_t ssi_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};  // push ebp; mov ebp,esp; push -1
        g_setStartItemsTramp = reinterpret_cast<setStartItems_t>(
            install_detour(0x0030ac30, (void*)&det_setStartingItems, 5, ssi_pro, 5));
        logmsg("[vultra] starting-loadout hook %s (cursed_bomb=%d)",
               g_setStartItemsTramp ? "installed" : "FAILED", g_cursedBomb);
        // Note: the cursed bomb is intentionally un-consumable (= unlimited bombs). Throwing it logs a
        // per-throw "could not dropDecrement rangeItem!" ERROR (the failed consume); that is acceptable
        // (it's per-throw, not per-frame), so we deliberately do NOT mute it.
        // Boss never wins: intercept Cutscene::trigger so the final-boss-defeat ending cutscene never
        // plays (it's the sole writer of endOfCampaign -> credits). Skips it + requests a loop instead.
        const uint8_t cut_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};  // push ebp; mov ebp,esp; push -1
        g_cutsceneTrigTramp = install_detour(RVA_CUTSCENE_TRIGGER, (void*)&det_cutscene_trigger, 5, cut_pro, 5);
        logmsg("[vultra] boss-defeat cutscene hook %s", g_cutsceneTrigTramp ? "installed" : "FAILED");
        // Escalating loops: hook Monster::setLevel just after it sets health/damage scale factors, so
        // we can multiply them by the per-cycle factor on the host. Gated at runtime by loop_scale_pct
        // + g_loopCount, so installing it unconditionally is harmless on a base (un-looped) run.
        const uint8_t sl_pro[9] = {0x8A, 0x45, 0xDB, 0x88, 0x86, 0x41, 0x03, 0x00, 0x00};  // mov al,[ebp-0x25]; mov [esi+0x341],al
        g_setLevelTramp = install_detour(RVA_MONSTER_SETLEVEL_TAIL, (void*)&det_setLevel, 9, sl_pro, 9);
        logmsg("[vultra] monster scaling hook %s (harderBy=%.1f%%, scalingFrom=%d)",
               g_setLevelTramp ? "installed" : "FAILED", g_harderByPct, g_scalingStartsAt);
        // More enemies: hook Level::addEntity and duplicate each regular enemy N times (host-side).
        g_spawnEntityAddr = g_base + 0x001a5220;
        g_setTetheredPos  = reinterpret_cast<setpos_t>(g_base + 0x001b01d0);
        const uint8_t ae_pro[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};  // push ebp; mov ebp,esp; push -1
        g_addEntityTramp = reinterpret_cast<addEntity_t>(
            install_detour(0x0024afc0, (void*)&det_addEntity, 5, ae_pro, 5));
        logmsg("[vultra] enemy-dup hook %s (spawn+%d%% from loop %d, cap %d%%)",
               g_addEntityTramp ? "installed" : "FAILED", g_spawnIncreasePct, g_spawnIncreaseStartsAt, g_spawnIncreaseMaxPct);
        // Spread: hook getSpawnWeight's return so monsters cost less spawn budget (more distinct spawns).
        const uint8_t sw_pro[5] = {0xF3, 0x0F, 0x10, 0x40, 0x14};  // movss xmm0,[eax+0x14]
        g_spawnWeightResume = g_base + 0x002b34d2;
        void* sw = install_detour(RVA_SPAWNWEIGHT_RET, (void*)&det_spawnWeight, 5, sw_pro, 5);
        logmsg("[vultra] enemy-spread hook %s (spread+%d%% from loop %d, cap %d%%)",
               sw ? "installed" : "FAILED", g_spawnSpreadPct, g_spawnSpreadStartsAt, g_spawnSpreadMaxPct);
    }
    // Player::hurt: logs the damage-skip guards (diagnostic) and drops Bomber 3 bomb hits on players.
    {
        const uint8_t hurt_pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_hurtTramp = install_detour(RVA_PLAYER_HURT, (void*)&det_hurt, 5, hurt_pro, 5);
        logmsg("[vultra] hurt diag hook %s", g_hurtTramp ? "installed" : "FAILED");
    }
    install_broken_tile_art();   // clear_broken_tile_art (gated at runtime, so live-toggleable)
    // The boss-win loop is handled inside the step hook (win_maybe_loop): it watches the ending
    // flag and warp-restarts instead of rolling credits. No call-site redirect needed.
    // Old auto-restart experiments (kept for reference, not installed): forcing the initGameState
    // branch only re-inits forever. The working path is the warp primitive above.
#if DIAG_WIN
    {
        const uint8_t pro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
        g_csTramp = install_detour(RVA_CREATE_SAVESTATE, (void*)&det_log_createSave, 5, pro, 5);
        g_ngTramp = install_detour(RVA_NEWGAME,          (void*)&det_log_newGame,    5, pro, 5);
        g_geTramp = install_detour(RVA_STEP_GOOD_ENDING, (void*)&det_log_goodEnding, 5, pro, 5);
        g_crTramp = install_detour(RVA_CREDITS_STEP,     (void*)&det_log_credits,    5, pro, 5);
        g_tlTramp = install_detour(RVA_TRANSITION_LEVEL, (void*)&det_log_transition, 5, pro, 5);
        g_siTramp = install_detour(RVA_STEP_INTERMISSION,(void*)&det_log_intermission,5, pro, 5);
        g_lnTramp = install_detour(RVA_LOADNEXTLEVEL,    (void*)&det_log_loadNext,   5, pro, 5);
        logmsg("[vultra] win-tracer: createSave=%d newGame=%d goodEnding=%d credits=%d transition=%d intermission=%d loadNext=%d",
               g_csTramp != nullptr, g_ngTramp != nullptr, g_geTramp != nullptr, g_crTramp != nullptr, g_tlTramp != nullptr, g_siTramp != nullptr, g_lnTramp != nullptr);
    }
#endif

    {
        char buf[256]; int n = 0;
        for (int i = 0; i < g_poolN && n < 240; i++) n += sprintf(buf + n, "%d ", g_pool[i]);
        logmsg("[vultra] installed; widening=%d pool(%d)=[ %s]; ini=%s", g_wideningApplied, g_poolN, buf, g_iniPath);
    }
    return true;
}

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(hMod); install_hook(); }
    return TRUE;
}
