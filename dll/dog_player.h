// ---- Dog player ([player] dog_player): another player is the Houndmaster's dog ------------------------------
// Included in the middle of dllmain.cpp, after the Woodsman class.
// Turned off for now (g_dogOn is false): nobody is offered a dog. The Custom and Observer classes use the hooks and helpers here, so it all
// stays in. To bring it back: read g_dogOn from [player] dog_player in load_config, and put back its checkbox (VM_ITEMS), its rows in
// CHAL_NEEDS and CHAL_SET_NEEDS, and its entry in vultramod.ini.
// Classes 8 to 11 are "the dog of the player in slot 0 to 3" (dog_master). They are in the other players' class lists while that
// player is a Houndmaster without a dog player. Picking one makes no character yet: PlayerCustomizeMenu::menu is held on the game that
// decides (offline this one, in co-op the host's server) until the Houndmaster answers Yes or No.
//   The dog itself stays the game's own PetDog, so its health, level, skills, being carried, revived and whistled at are the stock ones.
// Its player is a normal Player that nothing can see, hurt or touch (the "body"). It gives the dog the movement of a player: the PetDog
// is put on the body every step, and its own walking and fighting are left out. While the dog can't move by itself (dead, getting up,
// carried, thrown, lunging, just teleported) it is the other way round: DogLink::follow is set and the body is put on the dog.
//   Co-op: the host's server decides follow and sends it in the dog's state (DOG_STATE_FOLLOW), because every game moves its own player.
// The question and its answer go through the chat as "/vudog ..." lines that no game shows (det_srvChat).
static const uintptr_t RVA_DOG_FOLLOW_OWNER = 0x000ca440, RVA_DOG_SET_STATE = 0x000ca2b0, RVA_DOG_DO_LUNGE = 0x000ca050,
    RVA_DOG_STEP_COMBAT = 0x000cb8a0, RVA_DOG_STEP_GUARD = 0x000cbdd0;
static const size_t OFF_DOG_LUNGE_ON = 0x1d7c, OFF_DOG_LUNGE_TRIPLE = 0x1d7d, OFF_DOG_BLINK = 0x1d83, OFF_DOG_ATTACK_SPEED = 0x1cc8, OFF_DOG_CRIT = 0x1ccc,
    OFF_DOG_BITE = 0x1e10, OFF_DOG_LUNGE = 0x1e18, OFF_DOG_WHISTLED = 0x1e40, OFF_DOG_TELEPORTED = 0x1e44, OFF_DOG_LEFT = 0x1e45,
    OFF_DOG_LUNGES = 0x1e4c, OFF_DOG_WINDUP = 0x1e50, OFF_DOG_REVIVING = 0x1e64, OFF_DOG_STATE = 0x1e6c, OFF_DOG_BITE_CD = 0x1eb8,
    OFF_DOG_LUNGE_CD = 0x1ebc, OFF_DOG_BARK_CD = 0x1ecc, OFF_WPN_SWINGING = 0x269;   // PetDog, and Weapon::swinging
static const size_t OFF_STATE_DOG_FLAGS2 = 0x1c;             // EntityState: the dog's lunge weapon frame. Sent as 32 bits, only the low byte is read
static const uint32_t DOG_STATE_FOLLOW = 0x10000;
static const char DOG_CHAT[] = "/vudog ";
static const int DOG_HOLD = 60;                              // steps the body gets to arrive at the dog, at most
static const int DOG_BARK_FRAMES = 30;

struct DogLink { uint8_t *body, *dog, *master; bool on, follow; int hold, bark; };   // on: a player plays this dog
static DogLink g_dogLink[2][4] = {};                         // [this game's, the server's][the Houndmaster's slot], for this step
static volatile bool g_dogAny[2] = {};                       // a player is a dog there
struct DogAsk { int master, answer; };                       // master: slot + 1, 0 nothing asked. answer: 1 yes, 2 no
static DogAsk g_dogPend[2][4] = {};                          // [as above][the dog player's slot]: picks that wait for an answer
static int  g_dogUi[4] = {};                                 // the same for this game's screen (slot + 1)
static bool g_dogNetFollow[4] = {};                          // co-op: what the host said last about that Houndmaster's dog
static bool g_dogVoid[4] = {};                               // this game's body fell out of the level
static uint8_t* g_dogClient = nullptr;

typedef void (__fastcall *dogVoid_t)(void* self, void* edx);
typedef void (__fastcall *dogInt_t)(void* self, void* edx, int arg);
static dogVoid_t g_dogSpriteTramp = nullptr, g_dogStepDeathTramp = nullptr;
static dogInt_t  g_dogPcmTramp = nullptr;
static void cus_pcm_menu(uint8_t* ge, void* edx, int slot, int side);   // (custom_class.h)
static volatile bool* obs_any();
static bool obs_is(const uint8_t* p);
static bool obs_skips(const uint8_t* e);
static bool obs_hud(void* self, void* edx, void* target, void (__fastcall *draw)(void*, void*, void*));
template <class T> static T& dog_at(void* p, size_t off) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + off); }

static uint8_t* dog_player_at(const uint8_t* ge, int slot) {
    uint8_t* const* b = *reinterpret_cast<uint8_t* const* const*>(ge + OFF_GE_PLAYERS_BEGIN);
    uint8_t* const* e = *reinterpret_cast<uint8_t* const* const*>(ge + OFF_GE_PLAYERS_END);
    return b && slot >= 0 && b + slot * 2 < e ? b[slot * 2] : nullptr;
}
static uint8_t* dog_menu_at(const uint8_t* ge, int slot) {
    uint8_t* const* menus = reinterpret_cast<uint8_t* const*>(ge + BGP_OFF_GE_MENUS);
    return menus[0] && slot >= 0 && menus[0] + (slot + 1) * 8 <= menus[1] ? *reinterpret_cast<uint8_t**>(menus[0] + slot * 8) : nullptr;
}
static int dog_menu_class(const uint8_t* m) {
    const int* const* v = reinterpret_cast<const int* const*>(m + OFF_MENU_CLASSES);
    return v[0] && v[1] > v[0] ? v[0][*reinterpret_cast<const unsigned*>(m + OFF_MENU_CLASS_SEL) % (unsigned)(v[1] - v[0])] : -1;
}
static bool dog_offered() { return g_dogReady && g_dogOn && !g_cfgVanilla; }
static bool dog_is_master(const uint8_t* ge, int slot) {
    const uint8_t* p = dog_player_at(ge, slot);
    return p && *reinterpret_cast<const int*>(p + 0x34c) == CLASS_BEASTMASTER && !p[0x36c];
}
static unsigned dog_choices(const uint8_t* ge, int slot) {   // whose dog that player can pick: a bit for each Houndmaster
    unsigned out = 0;
    if (!dog_offered()) return 0;
    for (int s = 0; s < 4; s++) {
        if (s == slot || !dog_is_master(ge, s)) continue;
        bool taken = false;
        for (int o = 0; o < 4; o++) {
            const uint8_t* p = o != slot ? dog_player_at(ge, o) : nullptr;
            if (p && *reinterpret_cast<const int*>(p + 0x34c) == CLASS_DOG + s) taken = true;
        }
        if (!taken) out |= 1u << s;
    }
    return out;
}
static void dog_name(const uint8_t* ge, int slot, char* out, size_t cap) {   // online the player's name, which their menu has too
    const uint8_t* m = dog_menu_at(ge, slot);
    const MsvcString* s = m ? reinterpret_cast<const MsvcString*>(m + 8) : nullptr;
    if (ge[OFF_GE_NETWORKED] && s && s->size > 0 && s->size < 200) _snprintf_s(out, cap, _TRUNCATE, "%.*s", (int)(s->size > 24 ? 24 : s->size), msvc_str(s));
    else _snprintf_s(out, cap, _TRUNCATE, "Player %d", slot + 1);
}
static bool dog_own(int slot) {   // that slot's player is on this PC
    const uint8_t* client = g_dogClient;
    return client && (!client[OFF_CLIENT_GE + OFF_GE_NETWORKED] || client[OFF_CLIENT_MY_SLOT] == slot);
}
static void dog_unpick(uint8_t* m) {
    if (!m) return;
    m[OFF_MENU_CHOOSING] = m[OFF_MENU_CHOSEN] = 0;
    *reinterpret_cast<float*>(m + OFF_MENU_PRESS_START) = 0.f;
}

// ---- The question ----
// The server writes a line to everyone, as Server::onReceiveChatMessage does with a command's reply.
static void dog_broadcast(uint8_t* server, const char* text) {
    struct GameMsg { int a, b; uint8_t *begin, *end, *cap; void* data; int size; uint8_t f1c, p1[3]; int pos, max, n28; uint8_t f2c, p2[3]; int n30; };
    static_assert(sizeof(GameMsg) == 0x34, "Message");
    static uint8_t buf[0x4000];   // (server thread only)
    typedef void (__thiscall *writeBits_t)(void* msg, int value, int bits, int);
    typedef void (__thiscall *transmit_t)(void* chan, void* msg, int, int, int);
    const writeBits_t writeBits = reinterpret_cast<writeBits_t>(g_base + 0x002af5e0);
    uint8_t* const* clients = *reinterpret_cast<uint8_t* const* const*>(server + OFF_SERVER_CLIENTDATA);
    uint8_t* const* end = *reinterpret_cast<uint8_t* const* const*>(server + OFF_SERVER_CLIENTDATA + 4);
    for (int i = 0; clients && i < 4 && clients + i < end; i++) {
        if (!clients[i] || !clients[i][1]) continue;
        memset(buf, 0, sizeof(buf));
        GameMsg m = { -1, -1, buf, buf + sizeof(buf), buf + sizeof(buf), nullptr, 0, 0, {}, 0x40, 0x20000, 0, 1, {}, 0 };
        writeBits(&m, 0x18, 8, 0);
        writeBits(&m, -1, 32, 0);   // from the server, not a player
        const int n = (int)strlen(text);
        writeBits(&m, n, 11, 0);
        for (int k = 0; k < n; k++) writeBits(&m, text[k], 8, 0);
        reinterpret_cast<transmit_t>(g_base + 0x002b6570)(clients[i] + 0x20, &m, 0, *reinterpret_cast<int*>(server + 0xcc8), *reinterpret_cast<int*>(server + 0xccc));
        if (m.data && g_opdel) g_opdel(m.data);
    }
    logmsg("[dog] said to everyone: %s", text);
}
// What happened to a pick: "ask" (waiting now), "no", "end" (answered with yes, or taken back). In every game, for its screen.
static void dog_ui(const char* what, int slot, int master) {
    if (slot < 0 || slot > 3 || !g_dogClient) return;
    uint8_t* ge = g_dogClient + OFF_CLIENT_GE;
    if (!strcmp(what, "ask")) { g_dogUi[slot] = master + 1; return; }
    g_dogUi[slot] = 0;
    if (!strcmp(what, "no") && dog_own(slot) && !dog_player_at(ge, slot)) {
        uint8_t* m = dog_menu_at(ge, slot);
        if (m && is_dog_class(dog_menu_class(m))) dog_unpick(m);
    }
}
static void dog_tell(uint8_t* ge, int side, const char* what, int slot, int master) {
    if (!side) { dog_ui(what, slot, master); return; }
    char line[48];
    snprintf(line, sizeof(line), "%s%s %d %d", DOG_CHAT, what, slot, master);
    dog_broadcast(ge - OFF_SERVER_GE, line);
}
// PlayerCustomizeMenu::menu: the menu button was pressed in the lobby, which makes the picked character or takes it away.
static void __fastcall det_pcmMenu(void* self, void* edx, int slot) {
    uint8_t* ge = static_cast<uint8_t*>(self);
    const int side = ge == static_cast<uint8_t*>(g_ge) ? 0 : 1;
    if (!ge[0] && !ge[0x1f8] && slot >= 0 && slot < 4) {
        const uint8_t* m = dog_menu_at(ge, slot);
        if (m && m[OFF_MENU_CHOSEN] && !m[OFF_MENU_CHOOSING] && is_dog_class(dog_menu_class(m)) && !dog_player_at(ge, slot)) {
            const int master = dog_menu_class(m) & 3;
            if (g_dogPend[side][slot].master != master + 1) {
                g_dogPend[side][slot] = { master + 1, 0 };
                logmsg("[dog] slot %d asks to be the dog of slot %d", slot, master);
                dog_tell(ge, side, "ask", slot, master);
            }
            return;
        }
    }
    cus_pcm_menu(ge, edx, slot, side);
}
// Client::onReceiveServerChatMessage: our lines are read here and never shown.
typedef void (__fastcall *srvChat_t)(void* self, void* edx, uint8_t* msg);
static srvChat_t g_dogSrvChatTramp = nullptr;
static void __fastcall det_srvChat(void* self, void* edx, uint8_t* msg) {
    const int pos = *reinterpret_cast<int*>(msg + 0x20);
    const int from = reinterpret_cast<int (__thiscall*)(void*, int, int)>(g_base + 0x002af840)(msg, 32, 0);
    MsvcString s = {}; s.cap = 15;
    reinterpret_cast<void* (__thiscall*)(void*, void*)>(g_base + 0x002afa10)(msg, &s);
    const bool ours = from < 0 && s.size >= sizeof(DOG_CHAT) - 1 && !memcmp(msvc_str(&s), DOG_CHAT, sizeof(DOG_CHAT) - 1);
    if (ours) {
        char what[8] = {}; int slot = -1, master = -1;
        sscanf_s(msvc_str(&s) + sizeof(DOG_CHAT) - 1, "%7s %d %d", what, (unsigned)sizeof(what), &slot, &master);
        if (strcmp(what, "ok")) dog_ui(what, slot, master);
    }
    reinterpret_cast<void (__thiscall*)(void*)>(g_base + 0x0000b070)(&s);   // ~string
    if (ours) return;
    *reinterpret_cast<int*>(msg + 0x20) = pos;
    g_dogSrvChatTramp(self, edx, msg);
}
// The host's server got "/vudog yes|no <slot>" from the player in `from` (det_chatCmd).
static bool dog_chat_cmd(int from, const char* args, MsvcString* reply) {
    char what[8] = {}; int slot = -1;
    sscanf_s(args, "%7s %d", what, (unsigned)sizeof(what), &slot);
    if (slot >= 0 && slot < 4 && g_dogPend[1][slot].master == from + 1) g_dogPend[1][slot].answer = strcmp(what, "yes") ? 2 : 1;
    chat_reply(reply, "/vudog ok");   // only the sender gets it, and doesn't show it
    return false;
}
static void dog_answer(int slot, bool yes) {   // the Houndmaster on this PC
    const int master = g_dogUi[slot] - 1;
    g_dogUi[slot] = 0;
    logmsg("[dog] slot %d says %s to slot %d", master, yes ? "yes" : "no", slot);
    if (!g_dogClient[OFF_CLIENT_GE + OFF_GE_NETWORKED]) { g_dogPend[0][slot].answer = yes ? 1 : 2; return; }
    char line[32];
    snprintf(line, sizeof(line), "%s%s %d", DOG_CHAT, yes ? "yes" : "no", slot);
    say_in_chat(line);
}

// ---- The lobby, each step (nothing to do in a run) ----
static int g_dogSeen[2] = { -1, -1 };   // the players' classes the lists were last made for
static void dog_lists_stale() { g_dogSeen[0] = g_dogSeen[1] = -1; }
static void dog_lobby(uint8_t* ge, int side) {
    if (!chars_lobby(ge)) {
        for (int d = 0; d < 4; d++) { g_dogPend[side][d] = {}; if (!side) g_dogUi[d] = 0; }
        g_dogSeen[side] = -1;
        return;
    }
    const bool decides = side || !ge[OFF_GE_NETWORKED];
    if (decides) for (int d = 0; d < 4; d++) {
        const uint8_t* p = dog_player_at(ge, d);
        const int cls = p ? *reinterpret_cast<const int*>(p + 0x34c) : -1;
        if (is_dog_class(cls) && (!dog_offered() || !dog_is_master(ge, cls & 3))) {   // the Houndmaster picked something else or left
            logmsg("[dog] slot %d has no Houndmaster any more: back to picking", d);
            chars_clear(ge, d);
            p = dog_player_at(ge, d);
        }
        DogAsk& q = g_dogPend[side][d];
        if (!q.master) continue;
        const int master = q.master - 1;
        uint8_t* m = dog_menu_at(ge, d);
        const bool still = m && !p && m[OFF_MENU_CHOSEN] && !m[OFF_MENU_CHOOSING] && dog_menu_class(m) == CLASS_DOG + master;
        if (!still) { q = {}; dog_tell(ge, side, "end", d, master); }
        else if (q.answer == 2 || !(dog_choices(ge, d) >> master & 1)) { q = {}; dog_unpick(m); dog_tell(ge, side, "no", d, master); }
        else if (q.answer == 1) {
            q = {};
            g_dogPcmTramp(ge, nullptr, d);
            logmsg("[dog] slot %d is the dog of slot %d now", d, master);
            dog_tell(ge, side, "end", d, master);
        }
    }
    int seen = (dog_offered() ? 1 : 0) | (cus_offered(CLASS_CUSTOM) ? 2 : 0) | (cus_offered(CLASS_OBSERVER) ? 4 : 0);
    for (int s = 0; s < 4; s++) {
        const uint8_t* p = dog_player_at(ge, s);
        const int cls = p ? *reinterpret_cast<const int*>(p + 0x34c) : -1;
        seen = seen << 4 | (dog_is_master(ge, s) ? 1 : is_dog_class(cls) ? cls : 0);
    }
    if (seen != g_dogSeen[side]) { g_dogSeen[side] = seen; menus_refresh(ge, side ? "the server's" : "this game's"); }
}

// ---- The dog and its player ----
static bool dog_carried(const uint8_t* d) { const uint8_t* c = *reinterpret_cast<const uint8_t* const*>(d + 0x22c); return c && *reinterpret_cast<const int*>(c + 4) > 0; }
static bool dog_swinging(uint8_t* d, size_t weapon) { const uint8_t* w = dog_at<uint8_t*>(d, weapon); return w && w[OFF_WPN_SWINGING]; }
static bool dog_busy(uint8_t* d) {   // moves by itself or can't move
    return d[0x148] || dog_at<int>(d, OFF_DOG_REVIVING) > 0 || dog_carried(d) || dog_at<int>(d, OFF_DOG_STATE) == 2
        || dog_at<int>(d, OFF_DOG_WINDUP) > 0 || dog_swinging(d, OFF_DOG_LUNGE);
}
static DogLink* dog_link_of(const void* dog) {
    for (int side = 0; side < 2; side++)
        if (g_dogAny[side]) for (DogLink& l : g_dogLink[side]) if (l.on && l.dog == dog) return &l;
    return nullptr;
}
static void dog_put(uint8_t* what, const uint8_t* on) {   // `what` where `on` stands: middle over middle, feet on the same height
    float* a = reinterpret_cast<float*>(what + 0xac); const float* b = reinterpret_cast<const float*>(on + 0xac);   // x, y, dx, dy, prevDy, w, h
    a[0] = b[0] + (b[5] - a[5]) * 0.5f;
    a[1] = b[1] + b[6] - a[6];
}
static bool dog_moving_on(const uint8_t* p) { return p[0x7f1] || p[0x7f4] || p[0x78c0]; }   // coming in, going out, teleporter: the game moves the player
static void dog_body_tick(uint8_t* ge, int side, DogLink& l) {
    uint8_t* b = l.body;
    b[0x8a5] = 1;                                                        // debugInvisible: not drawn, monsters don't see it
    dog_at<int>(b, 0x7fc) = 0;                                           // affinityPoints: the Houndmaster has the pet's skills
    if (dog_at<float>(b, 0x10c) != dog_at<float>(b, 0x110)) dog_at<float>(b, 0x10c) = dog_at<float>(b, 0x110);
    if (!l.on) return;
    const bool decides = side || !ge[OFF_GE_NETWORKED];
    const int master = dog_at<int>(b, 0x34c) & 3, slot = dog_at<uint8_t>(b, BGP_OFF_PLR_SLOT) & 3;
    if (!decides) l.follow = g_dogNetFollow[master];
    else if (dog_busy(l.dog)) { l.follow = true; l.hold = DOG_HOLD; }
    else if (l.follow) {
        const float* p = reinterpret_cast<const float*>(b + 0xac); const float* d = reinterpret_cast<const float*>(l.dog + 0xac);
        const bool there = std::fabs(p[0] + p[5] * 0.5f - d[0] - d[5] * 0.5f) <= 16.f && std::fabs(p[1] + p[6] - d[1] - d[6]) <= 16.f;
        if (--l.hold <= 0 || dog_moving_on(b) || (there && l.hold < DOG_HOLD - 1)) l.follow = false;
    }
    if (side || !dog_own(slot) || dog_moving_on(b)) return;
    if (g_dogVoid[slot]) {                                               // as the stock dog: back to the Houndmaster
        g_dogVoid[slot] = false;
        dog_put(b, l.master);
        dog_at<float>(b, 0xb4) = dog_at<float>(b, 0xb8) = 0.f;
    } else if (l.follow) {
        dog_put(b, l.dog);
        dog_at<float>(b, 0xb4) = dog_at<float>(b, 0xb8) = 0.f;
    }
}
static void dog_tick(uint8_t* ge, int side) {   // each step of a game, before it. In a run without a dog player: a look at each player's class
    if (!ge) return;
    if (!side) g_dogClient = ge - OFF_CLIENT_GE;
    dog_lobby(ge, side);
    uint8_t* body[4] = {}; bool any = false;
    if (*reinterpret_cast<void**>(ge + OFF_GE_LEVEL)) for (int s = 0; s < 4; s++) {
        uint8_t* p = dog_player_at(ge, s);
        if (p && is_dog_class(dog_at<int>(p, 0x34c))) { body[dog_at<int>(p, 0x34c) & 3] = p; any = true; }
    }
    if (!any) {
        if (g_dogAny[side]) { g_dogAny[side] = false; for (DogLink& l : g_dogLink[side]) l = {}; }
        return;
    }
    for (int s = 0; s < 4; s++) {
        DogLink& l = g_dogLink[side][s];
        if (!body[s]) { l = {}; continue; }
        uint8_t* master = dog_player_at(ge, s);
        uint8_t* dog = master && dog_at<int>(master, 0x34c) == CLASS_BEASTMASTER ? dog_at<uint8_t*>(master, OFF_PLR_DOG) : nullptr;
        if (dog != l.dog || body[s] != l.body) { l = {}; logmsg("[dog] %s game: slot %d's dog %p is played by %p", side ? "the server's" : "this", s, dog, body[s]); }
        l.body = body[s]; l.dog = dog; l.master = master;
        l.on = dog && !body[s][0x36c] && !body[s][0x808];                // a player who left: the dog is on its own again
        dog_body_tick(ge, side, l);
    }
    g_dogAny[side] = true;
}
// PetDog::updateSprite, which both PetDog::step and PetDog::interpolate end with: the dog goes where its player is.
static void __fastcall det_dogSprite(void* self, void* edx) {
    DogLink* l = g_dogAny[0] || g_dogAny[1] ? dog_link_of(self) : nullptr;
    if (!l || l->follow || dog_at<void*>(self, 0x1a0) != dog_at<void*>(l->body, 0x1a0)) { g_dogSpriteTramp(self, edx); return; }
    uint8_t* d = static_cast<uint8_t*>(self); const uint8_t* b = l->body;
    dog_put(d, b);
    dog_at<float>(d, 0xb4) = *reinterpret_cast<const float*>(b + 0xb4);
    dog_at<float>(d, 0xb8) = *reinterpret_cast<const float*>(b + 0xb8);
    d[0x139] = b[0x139];
    d[OFF_DOG_LEFT] = b[0x225];
    const uint8_t water = d[0x162];
    if (b[0x780c]) d[0x162] = 1;                                          // on a ladder: the swimming look, which turns along the way it goes
    g_dogSpriteTramp(self, edx);
    d[0x162] = water;
}
// PetDog::getEntityState / setEntityState: `follow` rides along.
static void* g_dogGetStateTramp = nullptr;
static void* __fastcall det_dogGetState(void* self, void* edx) {
    uint8_t* st = static_cast<uint8_t*>(reinterpret_cast<void* (__fastcall*)(void*, void*)>(g_dogGetStateTramp)(self, edx));
    uint32_t& f = *reinterpret_cast<uint32_t*>(st + OFF_STATE_DOG_FLAGS2);
    f &= 0xff;
    const DogLink* l = g_dogAny[1] ? dog_link_of(self) : nullptr;
    if (l && l->follow) f |= DOG_STATE_FOLLOW;
    return st;
}
static dogInt_t g_dogSetStateTramp = nullptr;
static void __fastcall det_dogSetState(void* self, void* edx, int state) {
    const uint8_t* st = reinterpret_cast<const uint8_t*>(state);
    if (st) g_dogNetFollow[st[OFF_STATE_OWNER] & 3] = (*reinterpret_cast<const uint32_t*>(st + OFF_STATE_DOG_FLAGS2) & DOG_STATE_FOLLOW) != 0;
    g_dogSetStateTramp(self, edx, state);
}

// ---- What the dog does by itself, in PetDog::step (the game that decides) ----
static void dog_set_state(uint8_t* d, int state) { reinterpret_cast<dogInt_t>(g_base + RVA_DOG_SET_STATE)(d, nullptr, state); }
static void dog_cooldowns(uint8_t* d) {   // stepCombat's
    for (size_t off : { OFF_DOG_BITE_CD, OFF_DOG_LUNGE_CD }) if (dog_at<int>(d, off) > 0) dog_at<int>(d, off)--;
}
static void dog_lunge(uint8_t* d) {   // the wind-up is over: at the enemy ahead, or straight ahead
    alignas(8) uint8_t ahead[0x100] = {};                                // doLunge reads only x, y, w and h of its target
    const bool left = d[OFF_DOG_LEFT] != 0;
    const float cx = dog_at<float>(d, 0xac) + dog_at<float>(d, 0xc0) * 0.5f;
    dog_at<float>(ahead, 0xac) = cx + (left ? -100.f : 100.f);
    dog_at<float>(ahead, 0xb0) = dog_at<float>(d, 0xb0) + dog_at<float>(d, 0xc4) * 0.5f;
    uint8_t* t = dog_at<uint8_t*>(d, 0x31c);
    if (t && !t[0x148]) {
        const float tx = dog_at<float>(t, 0xac) + dog_at<float>(t, 0xc0) * 0.5f - cx;
        const float ty = dog_at<float>(t, 0xb0) + dog_at<float>(t, 0xc4) * 0.5f - dog_at<float>(ahead, 0xb0);
        if ((left ? -tx : tx) > std::fabs(ty)) memcpy(ahead + 0xac, t + 0xac, 0x1c);   // more ahead than above or below
    }
    void* sp[2] = { ahead, nullptr };
    dog_at<int>(d, OFF_DOG_LUNGES) = d[OFF_DOG_LUNGE_TRIPLE] ? 3 : 1;
    reinterpret_cast<dogInt_t>(g_base + RVA_DOG_DO_LUNGE)(d, nullptr, reinterpret_cast<int>(sp));
    logmsg("[dog] lunges %s at %.2f, %.2f", left ? "left" : "right", dog_at<float>(d, 0xb4), dog_at<float>(d, 0xb8));
}
static void __fastcall det_dogFollowOwner(void* self, void* edx) {   // state 0
    DogLink* l = dog_link_of(self);
    const dogVoid_t stock = reinterpret_cast<dogVoid_t>(g_base + RVA_DOG_FOLLOW_OWNER);
    if (!l) { stock(self, edx); return; }
    uint8_t* d = static_cast<uint8_t*>(self);
    dog_cooldowns(d);
    float& dx = dog_at<float>(d, 0xb4);
    int& windup = dog_at<int>(d, OFF_DOG_WINDUP);
    if (windup > 0) {
        dx *= 0.8f;
        if (--windup == 0) dog_lunge(d);
        return;
    }
    if (dog_swinging(d, OFF_DOG_LUNGE)) return;
    if (dog_at<int>(d, OFF_DOG_WHISTLED) > 0 && !d[OFF_DOG_TELEPORTED] && !dog_carried(d)) {   // the stock teleport, without the walking there
        float was[4]; memcpy(was, d + 0xac, sizeof(was));                // x, y, dx, dy
        const uint8_t left = d[OFF_DOG_LEFT], blink = d[OFF_DOG_BLINK];
        d[OFF_DOG_BLINK] = 1;                                            // the skill that has it teleport at once, instead of when it can't walk there
        stock(self, edx);
        d[OFF_DOG_BLINK] = blink;
        if (d[OFF_DOG_TELEPORTED]) {
            l->follow = true; l->hold = DOG_HOLD;
            dog_at<float>(d, 0xb4) = dog_at<float>(d, 0xb8) = 0.f;
            logmsg("[dog] whistled back to the Houndmaster");
        } else { memcpy(d + 0xac, was, sizeof(was)); d[OFF_DOG_LEFT] = left; }
        return;
    }
    if (l->follow && d[0x139]) dx *= 0.8f;                               // waiting for the player to arrive
}
static void __fastcall det_dogStepCombat(void* self, void* edx) {   // state 1: only as its player came
    if (!dog_link_of(self)) { reinterpret_cast<dogVoid_t>(g_base + RVA_DOG_STEP_COMBAT)(self, edx); return; }
    dog_at<int>(self, OFF_DOG_WINDUP) = 0;
    dog_set_state(static_cast<uint8_t*>(self), 0);
}
static void __fastcall det_dogToCombat(void* self, void* edx, int state) {   // an enemy is near
    if (!dog_link_of(self)) reinterpret_cast<dogInt_t>(g_base + RVA_DOG_SET_STATE)(self, edx, state);
}
static void __fastcall det_dogStepGuard(void* self, void* edx) {   // state 3 (told to wait, or our bark), or carried
    DogLink* l = dog_link_of(self);
    const dogVoid_t stock = reinterpret_cast<dogVoid_t>(g_base + RVA_DOG_STEP_GUARD);
    uint8_t* d = static_cast<uint8_t*>(self);
    if (!l || dog_carried(d)) { stock(self, edx); return; }
    dog_cooldowns(d);
    if (l->bark > 0) {   // the stock bark goes off with an enemy near: here at the dog itself
        void*& target = dog_at<void*>(d, 0x31c); void* const was = target;
        const float dx = dog_at<float>(d, 0xb4); const uint8_t left = d[OFF_DOG_LEFT];
        target = d;
        d[0x139] = 1;                                                    // landedDown, which it asks for
        stock(self, edx);
        target = was; dog_at<float>(d, 0xb4) = dx; d[OFF_DOG_LEFT] = left;
        if (dog_at<int>(d, OFF_DOG_BARK_CD) > 0 && --l->bark > 0) return;
    }
    l->bark = 0;
    dog_set_state(d, 0);                                                 // a player isn't told to wait
}
__declspec(naked) static void dog_start_swing(void* weapon, int damage, int crit, int faction) {
    __asm {
        push ebp
        mov  ebp, esp
        xorps xmm2, xmm2
        push dword ptr [ebp+0x14]
        push dword ptr [ebp+0x10]
        push dword ptr [ebp+0x0c]
        mov  ecx, dword ptr [ebp+0x08]
        mov  eax, g_base
        add  eax, 0x003f25f0          // Weapon::startSwing(damage, crit, faction), xmm2 = 0
        call eax
        pop  ebp
        ret
    }
}
static void dog_press(DogLink& l, unsigned hit) {   // the buttons its player just pressed (the game that decides)
    uint8_t* d = l.dog;
    if (l.follow || dog_busy(d) || dog_swinging(d, OFF_DOG_BITE)) return;
    if (hit & PAD_RANGE && d[OFF_DOG_LUNGE_ON] && !dog_at<int>(d, OFF_DOG_LUNGE_CD)) {
        const int n = (int)(40.f * dog_at<float>(d, OFF_DOG_ATTACK_SPEED));
        if (dog_at<int>(d, OFF_DOG_STATE)) dog_set_state(d, 0);
        dog_at<int>(d, OFF_DOG_WINDUP) = n > 1 ? n : 1;
        l.follow = true; l.hold = DOG_HOLD; l.bark = 0;
    } else if (hit & PAD_MELEE && !dog_at<int>(d, OFF_DOG_BITE_CD)) {
        uint8_t* w = dog_at<uint8_t*>(d, OFF_DOG_BITE);
        if (!w) return;
        const bool crit = rand() / (RAND_MAX + 1.f) < dog_at<float>(d, OFF_DOG_CRIT);
        dog_start_swing(w, dog_at<int>(d, 0x218) * (crit ? 2 : 1), crit, dog_at<int>(d, 0x158));
        dog_at<float>(w, 0x208) = 1.f - dog_at<float>(d, OFF_DOG_ATTACK_SPEED);
        dog_at<int>(d, OFF_DOG_BITE_CD) = 60;
    } else if (hit & PAD_SKILL && !dog_at<int>(d, OFF_DOG_BARK_CD)) {
        l.bark = DOG_BARK_FRAMES;
        dog_set_state(d, 3);
    }
}
// GameEngine::handlePlayerInput for a dog's player: the attack buttons are the dog's, and there is no bag. True: handled.
static bool dog_handle_input(void* self, void* edx, void* in, int idx, int ctrl) {
    uint8_t* ge = static_cast<uint8_t*>(self);
    const int side = ge == static_cast<uint8_t*>(g_ge) ? 0 : 1;
    if (!g_dogAny[side] || !in || ctrl < 0) return false;
    uint8_t* p = dog_player_at(ge, idx);
    if (!p || !is_dog_class(dog_at<int>(p, 0x34c))) return false;
    uint8_t* cs = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(in) + 0xd8);
    if (!cs || cs + (ctrl + 1) * CS_SIZE > *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(in) + 0xdc)) return false;
    cs += ctrl * CS_SIZE;
    uint32_t* acts = *reinterpret_cast<uint32_t**>(cs + OFF_CS_ACTS); uint32_t* prev = *reinterpret_cast<uint32_t**>(cs + OFF_CS_PREV);
    if (!acts || !prev) return false;
    DogLink& l = g_dogLink[side][dog_at<int>(p, 0x34c) & 3];
    const bool lobby = ge[OFF_GE_LOBBY] && *reinterpret_cast<const int*>(ge + OFF_FLOORINDEX) == 0;
    const uint32_t a = *acts, b = *prev, hit = a & ~b;
    uint32_t off = PAD_MELEE | PAD_RANGE | PAD_SKILL | PAD_SWAP;
    if (!lobby && !p[0x800]) off |= 1u << 10;                            // the bag (after the game is over the same button turns the page)
    if (l.on && l.follow) off |= PAD_LEFT | PAD_RIGHT | PAD_UP | PAD_DOWN | PAD_JUMP | PAD_INTERACT;
    if (l.on && l.body == p && (side || !ge[OFF_GE_NETWORKED]) && !dog_moving_on(p)) dog_press(l, hit);
    *acts &= ~off; *prev &= ~off;
    handle_player_input(self, edx, in, idx, ctrl);
    *acts = a; *prev = b;
    return true;
}
// Player::hurt: nothing hurts the body. Falling out of the level (999999) takes it back to the Houndmaster.
static bool dog_spared(const void* p, const uint8_t* meta) {
    if (obs_is(static_cast<const uint8_t*>(p))) return true;             // nor an observer
    if (!is_dog_class(*reinterpret_cast<const int*>(static_cast<const uint8_t*>(p) + 0x34c))) return false;
    if (meta && *reinterpret_cast<const int*>(meta) >= 999999)
        for (const DogLink& l : g_dogLink[0]) if (l.body == p) g_dogVoid[static_cast<const uint8_t*>(p)[BGP_OFF_PLR_SLOT] & 3] = true;
    return true;
}
// The test every pair of touching things goes through (EntityHandler::handleAllCollisions): the body only meets what stands in
// its way (doors, boxes, platforms), the level's exits and the teleporters. No items, chests, shrines, enemies or other players.
typedef bool (__fastcall *dogPair_t)(void* self, void* edx, uint8_t* const* a, uint8_t* const* b);
static dogPair_t g_dogPairTramp = nullptr;
static bool dog_is_body(const uint8_t* e) { return e[0x50] == 0 && is_dog_class(*reinterpret_cast<const int*>(e + 0x34c)); }
static bool dog_body_meets(const uint8_t* e) {
    const uint8_t type = e[0x50];
    return type == 120 || type == 107 || (e[0x140] && !e[0x161] && type != 89);   // exit, teleporter, or solid and neither a creature nor an item
}
static bool __fastcall det_dogPair(void* self, void* edx, uint8_t* const* a, uint8_t* const* b) {
    if ((obs_any()[0] || obs_any()[1]) && a[0] && b[0] && (obs_skips(a[0]) || obs_skips(b[0]))) return false;
    if ((g_dogAny[0] || g_dogAny[1]) && a[0] && b[0]) {
        if (dog_is_body(a[0]) && !dog_body_meets(b[0])) return false;
        if (dog_is_body(b[0]) && !dog_body_meets(a[0])) return false;
    }
    return g_dogPairTramp(self, edx, a, b);
}
// GameEngine::stepDeath (is everyone dead?): the body is dead while the dog is. It never turns into a skeleton: the dog is helped up.
static void __fastcall det_dogStepDeath(void* self, void* edx) {
    const int side = self == g_ge ? 0 : 1;
    if (!g_dogAny[side]) { g_dogStepDeathTramp(self, edx); return; }
    uint8_t was[4][2] = {};
    DogLink* L = g_dogLink[side];
    for (int s = 0; s < 4; s++) if (L[s].on) {
        uint8_t* b = L[s].body;
        was[s][0] = b[0x148]; was[s][1] = b[0x36f];
        b[0x148] = b[0x36f] = L[s].dog[0x148];
        dog_at<int>(b, 0x818) = 0;                                       // deadTimer
    }
    g_dogStepDeathTramp(self, edx);
    for (int s = 0; s < 4; s++) if (L[s].on) { L[s].body[0x148] = was[s][0]; L[s].body[0x36f] = was[s][1]; }
}
// The dog's own face for its player's portrait: the head of its sitting sprite (classes/pet/<coat>/sitting.png, 32x32 a frame), cut to the
// 14x14 that the game's portraits fill of their 24x24. face: the portrait, whose corners and texture are put back after the draw.
static void* dog_sitting(uint8_t* dog) {                      // that sprite's texture
    uint8_t* sit = dog + 0xe64;
    if (!dog_at<void*>(sit, OFF_SPRITE_TEXTURE)) reinterpret_cast<dogVoid_t>(g_base + 0x003b9f00)(sit, nullptr);   // Sprite::lazyLoadTexture
    return dog_at<void*>(sit, OFF_SPRITE_TEXTURE);
}
static bool dog_face(uint8_t* face, uint8_t* dog) {
    static const int TOP[4] = { 13, 16, 14, 14 }, LEFT = 15, SIZE = 14;   // where the head begins in each coat's first frame
    uint8_t* sit = dog + 0xe64;
    void* tex = dog_sitting(dog);
    if (!tex) return false;
    const char* path = dog_at<unsigned>(sit, 0x170) > 15 ? dog_at<const char*>(sit, 0x15c) : reinterpret_cast<const char*>(sit + 0x15c);   // std::string
    const char* coat = dog_at<unsigned>(sit, 0x16c) ? strstr(path, "pet/") : nullptr;
    const int top = coat && coat[4] >= '1' && coat[4] <= '4' ? TOP[coat[4] - '1'] : TOP[0];
    for (int i = 0; i < 4; i++) {                             // sf::Vertex: position, color, texture place. Top left, bottom left, top right, bottom right
        float* at = reinterpret_cast<float*>(face + 0xac + i * 0x14);
        const float dx = i & 2 ? (float)SIZE : 0.f, dy = i & 1 ? (float)SIZE : 0.f;
        at[0] = 4.f + dx; at[1] = 3.f + dy;
        at[3] = LEFT + dx; at[4] = top + dy;
    }
    dog_at<void*>(face, OFF_SPRITE_TEXTURE) = tex;
    return true;
}
// PlayerMenu::drawHud: the dog's health and face on its player's HUD (the face in place of a Steam avatar too, as an observer's skull).
typedef void (__fastcall *dogHud_t)(void* self, void* edx, void* target);
static dogHud_t g_dogHudTramp = nullptr;
static void __fastcall det_dogHud(void* self, void* edx, void* target) {
    if (obs_hud(self, edx, target, g_dogHudTramp)) return;
    uint8_t* p = g_dogAny[0] ? menu_player(static_cast<const uint8_t*>(self)) : nullptr;
    const DogLink* l = nullptr;
    if (p) for (const DogLink& e : g_dogLink[0]) if (e.on && e.body == p) l = &e;
    if (!l) { g_dogHudTramp(self, edx, target); return; }
    const float hp = dog_at<float>(p, 0x10c), most = dog_at<float>(p, 0x110);
    dog_at<float>(p, 0x10c) = l->dog[0x148] ? 0.f : dog_at<float>(l->dog, 0x10c);
    dog_at<float>(p, 0x110) = dog_at<float>(l->dog, 0x110);
    uint8_t* const face = p + 0x7524;
    void*& avatar = dog_at<void*>(self, 0x54); void* const avatarWas = avatar;
    uint8_t was[OFF_SPRITE_TEXTURE + 4 - 0xac]; memcpy(was, face + 0xac, sizeof(was));   // its corners, up to and with its texture
    const bool mine = dog_face(face, l->dog);
    if (mine) avatar = nullptr;
    g_dogHudTramp(self, edx, target);
    if (mine) { avatar = avatarWas; memcpy(face + 0xac, was, sizeof(was)); }
    dog_at<float>(p, 0x10c) = hp; dog_at<float>(p, 0x110) = most;
}

// ---- On screen: the class's name, "Waiting for ...", and the Houndmaster's question ----
struct DogText { ChalText t; char s[96]; void* font; };
static DogText g_dogTitle[4], g_dogWait[4], g_dogQuestion, g_dogYes[2], g_dogNo[2];
static ChalText& dog_text(DogText& d, const char* s, uint8_t r, uint8_t g, uint8_t b) {
    if (d.font != g_chalFont || strcmp(d.s, s)) { d.font = g_chalFont; strncpy_s(d.s, s, _TRUNCATE); chal_text_build(d.t, s, 8, r, g, b); }
    return d.t;
}
static void dog_title_at(const uint8_t* m, float& x, float& y) {   // the middle of the picker's title sprite, as it was last placed
    const float* t = reinterpret_cast<const float*>(m + 0x2180);        // sf::Transformable: origin +4, position +0xc, scale +0x18
    x = t[3] + (*reinterpret_cast<const int*>(m + 0x2180 + 0x110) * 0.5f - t[1]) * t[6];
    y = t[4] + (*reinterpret_cast<const int*>(m + 0x2180 + 0x114) * 0.5f - t[2]) * t[7];
}
static int dog_menu_slot(const uint8_t* m) {
    if (g_dogClient) for (int s = 0; s < 4; s++) if (dog_menu_at(g_dogClient + OFF_CLIENT_GE, s) == m) return s;
    return -1;
}
static void dog_draw_menu(uint8_t* m, void* target) {   // after PlayerMenu::drawMenu. The title sprite is blank for a dog (class_frame)
    if (!m[BGP_OFF_PM_AREA] || !m[OFF_MENU_CHOOSING] || !target) return;
    const int cls = dog_menu_class(m), slot = is_dog_class(cls) ? dog_menu_slot(m) : -1;
    if (slot < 0 || !chal_texts_ready()) return;
    char name[40], s[96]; dog_name(g_dogClient + OFF_CLIENT_GE, cls & 3, name, sizeof(name));
    snprintf(s, sizeof(s), "%s's Dog", name);
    ChalText& t = dog_text(g_dogTitle[slot], s, 235, 225, 200);
    float x, y; dog_title_at(m, x, y);
    chal_text_draw(t, target, x - t.w * 0.5f, y - t.h * 0.5f, 1.f);
}
// The picker with a dog picked: the Houndmaster's own dog sits where the class's four skins are for the others, as its coat goes with the
// Houndmaster's skin. drawCustomizeMenu's loop over the skins is jumped over (det_dogSkins).
static bool dog_picking(const uint8_t* m) { return is_dog_class(dog_menu_class(m)); }
static void dog_draw_skin(const uint8_t* m, float x, float y, void* target) {   // after drawCustomizeMenu
    if (!target || !g_dogClient || m[BGP_OFF_PM_HIDE] || !m[BGP_OFF_PM_AREA]) return;
    uint8_t* master = dog_player_at(g_dogClient + OFF_CLIENT_GE, dog_menu_class(m) & 3);
    uint8_t* dog = master && dog_at<int>(master, 0x34c) == CLASS_BEASTMASTER ? dog_at<uint8_t*>(master, OFF_PLR_DOG) : nullptr;
    void* tex = dog ? dog_sitting(dog) : nullptr;
    if (!tex) return;
    const int frame = GetTickCount() / 120 % 8;               // sitting.png: 8 frames of 32x32, three to a row
    const float S = 32.f, u = frame % 3 * S, v = frame / 3 * S, left = std::floor(x + 53.f), top = std::floor(y + 68.f);   // feet where the skins' are
    struct Vtx { float x, y; uint32_t color; float u, v; } q[4];   // sf::Vertex
    for (int i = 0; i < 4; i++) { const float dx = i & 2 ? S : 0.f, dy = i & 1 ? S : 0.f; q[i] = { left + dx, top + dy, ~0u, u + dx, v + dy }; }
    alignas(16) uint8_t states[0x60];
    memcpy(states, reinterpret_cast<const void*>(g_base + RVA_RENDERSTATES_DEF), sizeof(states));
    *reinterpret_cast<void**>(states + 0x58) = tex;
    reinterpret_cast<rtDrawVerts_t>(g_base + BGP_RVA_RT_DRAW_VERTS)(target, q, 4, 4, states);
}
static uintptr_t g_dogSkinsLoop = 0, g_dogSkinsPast = 0;
__declspec(naked) static void det_dogSkins() {   // over `movss [ebp-26Ch], xmm0`, right before the loop. The loop needs every register as it is
    __asm {
        movss dword ptr [ebp-0x26c], xmm0
        cmp  byte ptr [g_dogNoSkins], 0
        jne  past
        jmp  dword ptr [g_dogSkinsLoop]
    past: jmp dword ptr [g_dogSkinsPast]
    }
}
static int g_dogPopup = -1, g_dogPopupSel = -1;   // the asking player's slot, and what is picked: 0 Yes, 1 No, -1 nothing yet
static unsigned g_dogKeyWas = 0, g_dogKeyWait[4] = {};
static int dog_popup() {   // a question for a Houndmaster on this PC: who asks, or -1
    if (!g_dogClient) return -1;
    for (int d = 0; d < 4; d++) if (g_dogUi[d] && dog_own(g_dogUi[d] - 1)) return d;
    return -1;
}
static void dog_draw(void* target, uint8_t* client) {   // over the HUD
    if (!(g_dogUi[0] | g_dogUi[1] | g_dogUi[2] | g_dogUi[3]) || !target || !client || !chal_texts_ready()) return;
    const uint8_t* ge = client + OFF_CLIENT_GE;
    uint8_t wasView[0xa8];   // sf::View: put back at the end
    memcpy(wasView, static_cast<const uint8_t*>(target) + 0xb0, sizeof(wasView));
    const rtSetView_t setView = reinterpret_cast<rtSetView_t>(g_base + RVA_RT_SETVIEW);
    setView(target, client + OFF_CLIENT_GUI_VIEW);
    const float* view = reinterpret_cast<const float*>(static_cast<const uint8_t*>(target) + 0xb0);   // centre, size
    char name[40], s[96];
    for (int d = 0; d < 4; d++) {
        const uint8_t* m = g_dogUi[d] && dog_own(d) ? dog_menu_at(ge, d) : nullptr;
        if (!m) continue;
        dog_name(ge, g_dogUi[d] - 1, name, sizeof(name));
        snprintf(s, sizeof(s), "Waiting for %s", name);
        ChalText& t = dog_text(g_dogWait[d], s, 235, 225, 200);
        float x, y; dog_title_at(m, x, y);
        chal_rect(target, std::floor(x - t.w * 0.5f) - 4.f, std::floor(y - 7.f), t.w + 8.f, 14.f, 20, 20, 30, 220);
        chal_text_draw(t, target, x - t.w * 0.5f, y - 5.f, 1.f);
    }
    const int d = dog_popup();
    if (d >= 0) {
        dog_name(ge, d, name, sizeof(name));
        snprintf(s, sizeof(s), "%s wants to be your dog.", name);
        ChalText& q = dog_text(g_dogQuestion, s, 235, 225, 200);
        dog_text(g_dogYes[0], "Yes", 140, 140, 140); dog_text(g_dogYes[1], "Yes", 255, 220, 110);
        dog_text(g_dogNo[0], "No", 140, 140, 140);   dog_text(g_dogNo[1], "No", 255, 220, 110);
        ChalText& yes = g_dogYes[g_dogPopupSel == 0].t; ChalText& no = g_dogNo[g_dogPopupSel == 1].t;
        const float PAD = 6.f, GAP = 16.f, H = 30.f, optW = yes.w + GAP + no.w;
        const float w = std::floor((q.w > optW ? q.w : optW) + PAD * 2.f), x = std::floor(view[0] - w * 0.5f), y = std::floor(view[1] - view[3] * 0.25f);
        chal_rect(target, x - 1.f, y - 1.f, w + 2.f, H + 2.f, 220, 180, 80, 255);
        chal_rect(target, x, y, w, H, 20, 20, 30, 240);
        chal_text_draw(q, target, x + (w - q.w) * 0.5f, y + 3.f, 1.f);
        const float ox = x + (w - optW) * 0.5f;
        chal_text_draw(yes, target, ox, y + 16.f, 1.f);
        chal_text_draw(no, target, ox + yes.w + GAP, y + 16.f, 1.f);
    }
    setView(target, wasView);
}
// The question's buttons, taken before the game sees them: left Yes, right No, then attack or jump. Nothing is picked at first, so
// a press meant for the game answers nothing.
static void dog_input(uint8_t* in) {   // each step, after the buttons are read
    const int d = dog_popup();
    if (d < 0) g_dogPopup = -1;
    if (d < 0 && !(g_dogKeyWait[0] | g_dogKeyWait[1] | g_dogKeyWait[2] | g_dogKeyWait[3])) return;
    const unsigned mine = PAD_LEFT | PAD_RIGHT | PAD_UP | PAD_DOWN | PAD_JUMP | PAD_MELEE | PAD_RANGE | PAD_SKILL;
    const int asked = d < 0 || vm_paused(g_dogClient) ? -1 : g_dogClient[OFF_CLIENT_GE + OFF_GE_NETWORKED] ? 0 : g_dogUi[d] - 1;   // online controller 0 is this player
    uint8_t* cs = *reinterpret_cast<uint8_t**>(in + 0xd8); uint8_t* const end = *reinterpret_cast<uint8_t**>(in + 0xdc);
    for (int c = 0; c < 4 && cs && cs < end; c++, cs += CS_SIZE) {
        uint32_t* const acts = *reinterpret_cast<uint32_t**>(cs + OFF_CS_ACTS);
        if (!acts) continue;
        const unsigned held = *acts & mine;
        if (c == asked) {
            if (g_dogPopup != d) { g_dogPopup = d; g_dogPopupSel = -1; g_dogKeyWas = ~0u; }
            const unsigned hit = held & ~g_dogKeyWas;
            g_dogKeyWas = held;
            g_dogKeyWait[c] = held;
            if (hit & PAD_LEFT) g_dogPopupSel = 0;
            if (hit & PAD_RIGHT) g_dogPopupSel = 1;
            if (hit & (PAD_JUMP | PAD_MELEE) && g_dogPopupSel >= 0) dog_answer(d, g_dogPopupSel == 0);
        } else g_dogKeyWait[c] &= held;
        *acts &= ~g_dogKeyWait[c];
    }
}
// Its player has no bag: the tabs along the bottom of the screen stay away until the game is over.
static bool dog_hides_tabs(uint8_t* m) {
    const uint8_t* p = g_dogAny[0] && !m[BGP_OFF_PM_AREA] ? menu_player(m) : nullptr;
    return p && is_dog_class(*reinterpret_cast<const int*>(p + 0x34c)) && !p[0x800];
}
// The menu button on a dog class that waits: takes the pick back (the game only does that once there is a character).
static bool dog_menu_toggle(uint8_t* m) {
    if (!m[BGP_OFF_PM_AREA] || m[OFF_MENU_CHOOSING] || !m[OFF_MENU_CHOSEN] || menu_player(m) || !is_dog_class(dog_menu_class(m))) return false;
    dog_unpick(m);
    return true;
}
static void install_dog_player() {
    const uint8_t pro5[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};         // push ebp; mov ebp,esp; push -1
    const uint8_t pro6[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp; mov ebp,esp; and esp,-8
    const uint8_t hudPro[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08}; // push ebx; mov ebx,esp; sub esp,8
    g_dogPcmTramp       = reinterpret_cast<dogInt_t>(install_detour(RVA_PCM_MENU, (void*)&det_pcmMenu, 5, pro5, 5));
    g_dogSrvChatTramp   = reinterpret_cast<srvChat_t>(install_detour(0x0014d850, (void*)&det_srvChat, 5, pro5, 5));          // Client::onReceiveServerChatMessage
    g_dogSpriteTramp    = reinterpret_cast<dogVoid_t>(install_detour(0x000cc110, (void*)&det_dogSprite, 6, pro6, 6));        // PetDog::updateSprite
    g_dogGetStateTramp  = install_detour(0x000c6720, (void*)&det_dogGetState, 6, pro6, 6);                                   // PetDog::getEntityState
    g_dogSetStateTramp  = reinterpret_cast<dogInt_t>(install_detour(0x000c6910, (void*)&det_dogSetState, 5, pro5, 5));       // PetDog::setEntityState
    g_dogPairTramp      = reinterpret_cast<dogPair_t>(install_detour(0x001b3ce0, (void*)&det_dogPair, 6, pro6, 6));
    g_dogStepDeathTramp = reinterpret_cast<dogVoid_t>(install_detour(0x001c7ae0, (void*)&det_dogStepDeath, 5, pro5, 5));     // GameEngine::stepDeath
    g_dogHudTramp       = reinterpret_cast<dogHud_t>(install_detour(0x0030e4a0, (void*)&det_dogHud, 6, hudPro, 6));          // PlayerMenu::drawHud
    const bool c1 = redirect_call(0x000c4f65, g_base + RVA_DOG_STEP_COMBAT, (void*)&det_dogStepCombat);                      // PetDog::step's calls
    const bool c2 = redirect_call(0x000c4f75, g_base + RVA_DOG_FOLLOW_OWNER, (void*)&det_dogFollowOwner);
    const bool c3 = redirect_call(0x000c4fa0, g_base + RVA_DOG_SET_STATE, (void*)&det_dogToCombat);
    const bool c4 = redirect_call(0x000c4fce, g_base + RVA_DOG_STEP_GUARD, (void*)&det_dogStepGuard);
    const uint8_t skins[8] = {0xF3, 0x0F, 0x11, 0x85, 0x94, 0xFD, 0xFF, 0xFF};   // movss [ebp-26Ch],xmm0
    g_dogSkinsLoop = g_base + 0x00313770; g_dogSkinsPast = g_base + 0x00313ce1;
    if (!install_detour(0x00313768, (void*)&det_dogSkins, 8, skins, 8)) logmsg("[dog] class menu: no dog in it, the Houndmaster's skins show");
    g_dogReady = g_dogPcmTramp && g_dogSrvChatTramp && g_dogSpriteTramp && g_dogGetStateTramp && g_dogSetStateTramp && g_dogPairTramp
        && g_dogStepDeathTramp && g_dogHudTramp && c1 && c2 && c3 && c4;
    logmsg("[dog] dog player hooks: pick=%d chat=%d sprite=%d state=%d/%d touch=%d death=%d hud=%d step=%d/%d/%d/%d", g_dogPcmTramp != 0, g_dogSrvChatTramp != 0,
           g_dogSpriteTramp != 0, g_dogGetStateTramp != 0, g_dogSetStateTramp != 0, g_dogPairTramp != 0, g_dogStepDeathTramp != 0, g_dogHudTramp != 0, c1, c2, c3, c4);
}
