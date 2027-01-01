// ---- The Custom and Observer classes --------------------------------------------------------------------------
// Included in the middle of dllmain.cpp, right after dog_player.h. Both are at the end of the class list, in every lobby whose host has
// the mod ([player] custom_class and observer_class, cus_offered).
//   Custom (class 12) is a class of the menu only. Its picker has a page of its own (cus_draw): the base class, the stats (only with
// [player] custom_stats), the skill trees and the background. The character it makes is one of the base class, marked as a Random one (+0x350) as its skill trees are not the class's:
// that mark is what makes a client's game take the trees from its menu. While PlayerCustomizeMenu::menu runs, the menu's list entry is the
// base class (cus_pcm_menu), so the stock code does the rest. The stats are the base ones (cus_attrs), so what is gained later adds to
// them. Max HP is Vitality * 10 + 50. The background is picked in the game's own grid, with the base class's list (cus_list_class).
//   Co-op: the trees go to the host as a Random character's do. The base class and the stats ride behind them (CUS_MARK, bg_send_swap).
//   Observer (class 13) is a normal Player in the game's own noclip, that nothing can see, touch or hurt. While someone else plays, it has the
// "disconnected" flag, which the game leaves out of exits, deaths, targets and player counts. It can't use
// anything, exits and the lobby's cave included, even alone.
static const int CUS_STATS = 4, CUS_STAT_MAX = 10;            // STR DEX VIT INT, 0 to 10 each, as the game's own classes have
static const int CUS_STAT_AT[CUS_STATS] = { 0, STAT_DEX, STAT_VIT, STAT_INT };   // in Player::stats
static const int CUS_TREE_ROWS = 10;                          // trees shown at once
enum { CR_CLASS, CR_STATS, CR_TREES, CR_BG, CUS_ROWS };       // CR_STATS is left out without [player] custom_stats
enum { CUS_BUILD, CUS_GRID, CUS_TREES, CUS_STAT_PAGE };       // the pages. CUS_GRID: the game's own background grid
enum { CK_LEFT, CK_RIGHT, CK_UP, CK_DOWN, CK_OK, CK_BACK };
// What was picked is kept whole (want, stat, trees, bgs). What the host's settings allow of it now is worked out each time (cus_fit, cus_trees),
// so a lower limit only holds the rest back until it goes up again.
struct CusBuild {
    const uint8_t* menu; int cls, nTrees; int stat[CUS_STATS], trees[16]; int page, row, statRow, treeRow, treeTop; bool in; int text;   // in: the cursor is on our page
    int owner, want, nBgs; uint8_t bgs[256];                  // owner: whose saved one it is (place + 1, 0 not read yet). want: the class picked, cls: the one in use
    struct { const uint8_t* list; int n, max, cnt, sel; } fit;   // the background picker as cus_fit left it
};
static CusBuild g_cusBuild[16] = {};
static LONG g_cusBuildNext = 0;
static thread_local struct { bool on, edited; int stat[CUS_STATS]; const int* trees; int n; } t_cus = {};   // the character being made
struct CusPlayer { const void* p; int side; bool edited; int stat[CUS_STATS]; };
static CusPlayer g_cusPlayers[16] = {};
static LONG g_cusPlayersNext = 0;
static bool g_cusReady = false;
static uintptr_t g_cusInitReal = 0;

static bool cus_offered(int cls) { return g_cusReady && !g_cfgVanilla && (cls == CLASS_CUSTOM ? g_customOn : g_observerOn) && bg_server_ours(); }
static const int* cus_class_stats(int cls) {                  // as setStartingAttributes has them (and WOODSMAN_BASE_VITALITY)
    static const int k[8][CUS_STATS] = { { 3, 2, 5, 3 }, { 1, 4, 3, 3 }, { 0, 2, 1, 10 }, { 3, 4, 5, 4 }, { 3, 2, 2, 1 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 3, 2, WOODSMAN_BASE_VITALITY, 1 } };
    return k[cls & 7];
}
static void cus_reset_stats(CusBuild& b, int cls) { memcpy(b.stat, cus_class_stats(cls), sizeof(b.stat)); }
static bool cus_stats_edited(const CusBuild& b) { return g_customStats && memcmp(b.stat, cus_class_stats(b.cls), sizeof(b.stat)) != 0; }
static int cus_stat_fit(int v) { return v < 0 ? 0 : v > CUS_STAT_MAX ? CUS_STAT_MAX : v; }
static bool cus_base_ok(int cls) { return (cls >= 0 && cls <= 5) || cls == CLASS_WOODSMAN; }
static int cus_tree_max() { const int n = g_randomTreeCount; return n < 0 ? 0 : n > 16 ? 16 : n; }
static bool cus_tree_ok(int cls, int tree) { return tree < 22 || tree > 24 || cls == CLASS_BEASTMASTER; }   // the pet trees need the dog
static CusBuild& cus_for(const uint8_t* m) {
    for (CusBuild& b : g_cusBuild) if (b.menu == m) return b;
    CusBuild& b = g_cusBuild[(InterlockedIncrement(&g_cusBuildNext) - 1) & 15];
    b = {};
    cus_reset_stats(b, 0);
    b.menu = m;
    return b;
}
static bool cus_tree_known(int t) { for (const auto& k : RTREE_KEYS) if (k.type == t) return true; return false; }
static int cus_trees(const CusBuild& b, int* out) {           // the picked trees that are in use: as many as the setting allows
    const int most = cus_tree_max();
    int n = 0;
    for (int i = 0; i < b.nTrees && n < most; i++) if (cus_tree_ok(b.cls, b.trees[i])) out[n++] = b.trees[i];
    return n;
}
static bool cus_is(const void* p) {
    if (p) for (const CusPlayer& e : g_cusPlayers) if (e.p == p) return true;
    return false;
}
static bool cus_edited(const void* p) {
    if (p) for (const CusPlayer& e : g_cusPlayers) if (e.p == p) return e.edited;
    return false;
}
static void cus_menu_lists(uint8_t* m) {   // as left / right do
    reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_BACKGROUNDS)(m, nullptr);
    reinterpret_cast<void (__fastcall*)(void*, void*)>(g_base + RVA_MENU_UPD_PALETTES)(m, nullptr);
}
// The class whose skins and backgrounds a menu shows: the base class, and Random's (none) for an Observer.
static int __fastcall cus_list_class(const uint8_t* m) {
    const int cls = dog_menu_class(m);
    return cls == CLASS_CUSTOM ? cus_for(m).cls : cls == CLASS_OBSERVER ? 6 : cls < 0 ? 0 : cls;
}
static int cus_icon_class() { return g_bgDraw.menu ? cus_for(g_bgDraw.menu).cls : 0; }   // (inside drawCustomizeMenu)
static void cus_set_class(uint8_t* m, CusBuild& b, int cls) {
    b.cls = b.want = cls;
    cus_reset_stats(b, cls);
    b.fit.n = -1;
    int n = 0;
    for (int i = 0; i < b.nTrees; i++) if (cus_tree_ok(cls, b.trees[i])) b.trees[n++] = b.trees[i];
    b.nTrees = n;
    b.treeRow = b.treeTop = 0;
    cus_menu_lists(m);
}

// ---- The saved setup: vultra_challenges.ini [custom_class] p1..p4, "class str dex vit int|trees|backgrounds", written when Custom is picked ----
static int cus_owner(const uint8_t* m) {   // whose menu it is: the place on this PC + 1. Online every PC has one player. 0: not one of ours
    const int slot = dog_menu_slot(m);
    if (slot < 0) return 0;
    return g_dogClient[0x875] ? (slot == g_dogClient[OFF_CLIENT_MY_SLOT] ? 1 : 0) : slot + 1;
}
static void cus_load(CusBuild& b) {
    char path[MAX_PATH], key[8], v[1400];
    host_dir_file("vultra_challenges.ini", path);
    sprintf_s(key, "p%d", b.owner);
    GetPrivateProfileStringA("custom_class", key, "", v, sizeof(v), path);
    b.want = 0; cus_reset_stats(b, 0); b.nTrees = b.nBgs = 0; b.fit.n = -1;
    char* p = v;
    const int cls = (int)strtol(p, &p, 10);
    int stat[CUS_STATS], n = 0;
    while (*p == ' ' && n < CUS_STATS) stat[n++] = cus_stat_fit((int)strtol(p, &p, 10));
    if (*p != '|' || !cus_base_ok(cls)) return;               // none, or not one of ours
    b.want = cls;
    cus_reset_stats(b, cls);
    if (n == CUS_STATS) memcpy(b.stat, stat, sizeof(stat));
    for (int part = 0; part < 2 && *p == '|'; part++) {
        p++;
        while (*p >= '0' && *p <= '9') {
            const int t = (int)strtol(p, &p, 10);
            bool had = false;
            if (part == 0) {
                for (int i = 0; i < b.nTrees; i++) had |= b.trees[i] == t;
                if (!had && b.nTrees < 16 && cus_tree_known(t)) b.trees[b.nTrees++] = t;
            } else {
                for (int i = 0; i < b.nBgs; i++) had |= b.bgs[i] == t;
                if (!had && b.nBgs < 256 && t < 256) b.bgs[b.nBgs++] = (uint8_t)t;
            }
            if (*p == ',') p++;
        }
    }
    logmsg("[custom] saved setup of player %d: %s", b.owner, v);
}
static void cus_save(const CusBuild& b) {
    if (!b.owner) return;
    char path[MAX_PATH], key[8], v[1400], was[1400];
    int n = sprintf_s(v, "%d %d %d %d %d|", b.want, b.stat[0], b.stat[1], b.stat[2], b.stat[3]);
    for (int i = 0; i < b.nTrees; i++) n += sprintf_s(v + n, sizeof(v) - n, "%s%d", i ? "," : "", b.trees[i]);
    n += sprintf_s(v + n, sizeof(v) - n, "|");
    for (int i = 0; i < b.nBgs; i++) n += sprintf_s(v + n, sizeof(v) - n, "%s%d", i ? "," : "", b.bgs[i]);
    host_dir_file("vultra_challenges.ini", path);
    sprintf_s(key, "p%d", b.owner);
    GetPrivateProfileStringA("custom_class", key, "", was, sizeof(was), path);
    if (strcmp(v, was)) WritePrivateProfileStringA("custom_class", key, v, path);
}
static void cus_fit_seen(const uint8_t* m, CusBuild& b, const BgPick* st) {
    b.fit = { st->list, st->n, bg_max_picks(), st->cnt, *reinterpret_cast<const int*>(m + BGP_OFF_PM_SEL) };
}
// This game's menu with Custom picked: reads its saved setup the first time, and brings the menu in line with what the host's settings allow
// of it now. Runs each time the picker is drawn, as the settings (or the game, on a reset) can change under it: a few compares then.
static CusBuild& cus_fit(uint8_t* m) {
    CusBuild& b = cus_for(m);
    if (!g_customStats) {                                     // (it can be turned off while the picker is there)
        if (b.page == CUS_STAT_PAGE) b.page = CUS_BUILD;
        if (b.row == CR_STATS) b.row = CR_TREES;
    }
    const int owner = cus_owner(m);
    if (!owner) return b;
    if (b.owner != owner) { b.owner = owner; cus_load(b); }
    const int* const* v = reinterpret_cast<const int* const*>(m + OFF_MENU_CLASSES);
    int cls = 0;                                              // the picked class isn't offered here (the Woodsman is off): the Knight for now
    for (const int* c = v[0]; c && c < v[1]; c++) if (*c == b.want) cls = b.want;
    if (b.cls != cls) { b.cls = cls; b.treeRow = b.treeTop = 0; b.fit.n = -1; cus_menu_lists(m); }
    BgPick* st = bgpick_for(m);
    int& sel = *reinterpret_cast<int*>(m + BGP_OFF_PM_SEL);
    const int mx = bg_max_picks();
    if (b.fit.list == st->list && b.fit.n == st->n && b.fit.max == mx && b.fit.cnt == st->cnt && b.fit.sel == sel) return b;
    int k = 0;
    for (int i = 0; i < b.nBgs && (mx <= 0 || k < mx); i++)
        for (int j = 0; j < st->n; j++)
            if (st->list[j * 2] == b.bgs[i] && st->list[j * 2 + 1]) { st->sel[k] = j; st->type[k++] = b.bgs[i]; break; }
    st->cnt = k;
    sel = k ? st->sel[0] : -1;
    cus_fit_seen(m, b, st);
    return b;
}
static void cus_bg_picked(uint8_t* m) {   // after a press in the game's background grid
    if (!g_cusReady || !m || !bgp_on_grid(m) || dog_menu_class(m) != CLASS_CUSTOM) return;
    CusBuild& b = cus_for(m);
    if (b.page != CUS_GRID || !b.owner) return;
    const BgPick* st = bgpick_for(m);
    b.nBgs = st->cnt;
    memcpy(b.bgs, st->type, st->cnt);
    cus_fit_seen(m, b, st);
}
static void cus_step_class(uint8_t* m, CusBuild& b, int dir) {   // through the classes this menu offers
    const int* const* v = reinterpret_cast<const int* const*>(m + OFF_MENU_CLASSES);
    const int n = v[0] ? (int)(v[1] - v[0]) : 0;
    int at = -1;
    for (int i = 0; i < n; i++) if (v[0][i] == b.cls) at = i;
    for (int k = 1; k <= n; k++) {
        const int c = v[0][((at < 0 ? 0 : at) + dir * k + n * 2) % n];
        if (cus_base_ok(c)) { if (c != b.cls) cus_set_class(m, b, c); return; }
    }
}
static int cus_tree_list(const CusBuild& b, int* out) {
    int n = 0;
    for (const auto& t : RTREE_KEYS) if (cus_tree_ok(b.cls, t.type)) out[n++] = t.type;
    return n;
}
static void cus_toggle_tree(CusBuild& b, int t) {
    const int most = cus_tree_max();
    if (most < 1) return;
    int now[16]; b.nTrees = cus_trees(b, now);                // a change is made to what shows: any held back by a lower limit are dropped
    memcpy(b.trees, now, b.nTrees * sizeof(int));
    for (int i = 0; i < b.nTrees; i++) if (b.trees[i] == t) {
        for (int j = i + 1; j < b.nTrees; j++) b.trees[j - 1] = b.trees[j];
        b.nTrees--;
        return;
    }
    if (b.nTrees >= most) b.nTrees = most - 1;                // full: the newest pick gives way, as with backgrounds
    b.trees[b.nTrees++] = t;
}
// The cursor went down (or up and round) into the background grid while our page is over it: onto our page.
static void cus_normal(uint8_t* m) {
    int& y = *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY);
    if (dog_menu_class(m) != CLASS_CUSTOM) {
        for (CusBuild& b : g_cusBuild) if (b.menu == m) { b.in = false; b.page = CUS_BUILD; }
        return;
    }
    CusBuild& b = cus_fit(m);
    if (b.page == CUS_BUILD && !b.in && y >= BGP_TOP_ROW) { b.in = true; b.row = y == BGP_TOP_ROW ? CR_CLASS : CR_BG; y = BGP_TOP_ROW - 1; }
}
// A button in the class picker. True: it was for our page.
static bool cus_press(void* menu, int key) {
    uint8_t* m = static_cast<uint8_t*>(menu);
    if (!g_cusReady || !m || !m[BGP_OFF_PM_AREA] || !m[BGP_OFF_PM_EDIT] || dog_menu_class(m) != CLASS_CUSTOM) return false;
    cus_normal(m);
    CusBuild& b = cus_for(m);
    int& y = *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY);
    if (b.page == CUS_GRID) {                                 // the stock grid, until up from its first row, or back
        if (key != CK_BACK && !(key == CK_UP && y <= BGP_TOP_ROW && bgpick_for(m)->scroll == 0)) return false;
        b.page = CUS_BUILD; b.in = true; b.row = CR_BG; y = BGP_TOP_ROW - 1;
        return true;
    }
    if (!b.in) return false;
    if (b.page == CUS_TREES) {
        int list[32]; const int n = cus_tree_list(b, list);
        if (key == CK_UP && b.treeRow > 0) b.treeRow--;
        else if (key == CK_DOWN && b.treeRow < n - 1) b.treeRow++;
        else if (key == CK_OK) cus_toggle_tree(b, list[b.treeRow]);
        else if (key == CK_LEFT || key == CK_BACK) b.page = CUS_BUILD;
        if (b.treeRow < b.treeTop) b.treeTop = b.treeRow;
        if (b.treeRow >= b.treeTop + CUS_TREE_ROWS) b.treeTop = b.treeRow - CUS_TREE_ROWS + 1;
        return true;
    }
    if (b.page == CUS_STAT_PAGE) {
        int& s = b.stat[b.statRow];
        if (key == CK_OK || key == CK_BACK || (key == CK_UP && b.statRow == 0)) b.page = CUS_BUILD;
        else if (key == CK_UP) b.statRow--;
        else if (key == CK_DOWN) { if (b.statRow < CUS_STATS - 1) b.statRow++; }
        else s = (s + (key == CK_LEFT ? CUS_STAT_MAX : 1)) % (CUS_STAT_MAX + 1);   // round from 0 to 10 and back
        return true;
    }
    if (key == CK_BACK) { b.in = false; y = 0; return true; }
    const int skip = g_customStats ? -1 : CR_STATS;
    if (key == CK_UP) { if (b.row > 0) { if (--b.row == skip) b.row--; } else b.in = false; return true; }   // up to the skins
    if (key == CK_DOWN) { if (b.row < CUS_ROWS - 1 && ++b.row == skip) b.row++; return true; }
    const int dir = key == CK_LEFT ? -1 : 1;
    if (b.row == CR_CLASS) cus_step_class(m, b, dir);
    else if (dir > 0 && b.row == CR_STATS) { b.page = CUS_STAT_PAGE; b.statRow = 0; }
    else if (dir > 0 && b.row == CR_TREES) b.page = CUS_TREES;
    else if (dir > 0) { b.page = CUS_GRID; b.in = false; y = BGP_TOP_ROW; *reinterpret_cast<int*>(m + BGP_OFF_PM_CURY - 4) = 0; }
    return true;
}
// The picker is closing with Custom picked: its trees go where Random's rolled ones are, which is what gets sent and built.
static void cus_closing(uint8_t* m) {
    if (!g_cusReady || !m[BGP_OFF_PM_AREA] || !m[OFF_MENU_CHOOSING] || dog_menu_class(m) != CLASS_CUSTOM || dog_menu_slot(m) < 0) return;
    const CusBuild& b = cus_fit(m);
    cus_save(b);
    int list[17]; int n = cus_trees(b, list);
    if (!cus_tree_max()) list[n++] = AFFINITY_NO_TREES;                 // random_tree_count 0: no trees, as for Random
    int** v = reinterpret_cast<int**>(m + BGP_OFF_PM_TREES);
    if (v[2] - v[0] < n) {
        int* nb = g_opnew && g_opdel ? static_cast<int*>(g_opnew(16 * sizeof(int))) : nullptr;
        if (!nb) return;
        if (v[0]) g_opdel(v[0]);
        v[0] = nb; v[2] = nb + 16;
    }
    if (n) memcpy(v[0], list, n * sizeof(int));
    v[1] = v[0] + n;
    logmsg("[custom] picked: class %d, stats %d %d %d %d%s, %d of %d trees, %d of %d backgrounds", b.cls, b.stat[0], b.stat[1], b.stat[2], b.stat[3], cus_stats_edited(b) ? "" : " (the class's own are used)", n, b.nTrees, bgpick_for(m)->cnt, b.nBgs);
}
static int cus_send(const uint8_t* m, int* out) {   // what rides behind the trees
    if (!cus_offered(CLASS_CUSTOM) || dog_menu_class(m) != CLASS_CUSTOM) return 0;
    const CusBuild& b = cus_for(m);
    out[0] = CUS_MARK; out[1] = b.cls;
    memcpy(out + 2, b.stat, sizeof(b.stat));
    return CUS_SENT;
}
static void cus_recv(const uint8_t* menu, const int* sent) {   // (server thread) before the menu gets the rest
    const int cls = sent[1] & 0xff;
    if (!cus_base_ok(cls) || (cls == CLASS_WOODSMAN && !g_woodsmanOn)) return;
    CusBuild& b = cus_for(menu);
    for (int i = 0; i < CUS_STATS; i++) b.stat[i] = cus_stat_fit(sent[2 + i] & 0xff);
    if (b.cls == cls) return;
    b.cls = cls;
    if (dog_menu_class(menu) == CLASS_CUSTOM) cus_menu_lists(const_cast<uint8_t*>(menu));
}

// ---- Making the character ----
static void cus_prune(const uint8_t* ge, int side) {          // characters that are gone: their memory can be another's next
    for (CusPlayer& e : g_cusPlayers) {
        bool live = !e.p || e.side != side;
        for (int s = 0; s < 4 && !live; s++) live = dog_player_at(ge, s) == e.p;
        if (!live) e.p = nullptr;
    }
}
static void cus_making(const CusBuild& b, const int* trees, int n) {   // the next character made is of this build
    t_cus = { true, cus_stats_edited(b), {}, trees, n };
    memcpy(t_cus.stat, b.stat, sizeof(b.stat));
}
static void cus_pcm_menu(uint8_t* ge, void* edx, int slot, int side) {   // PlayerCustomizeMenu::menu (det_pcmMenu)
    uint8_t* m = slot >= 0 && slot < 4 ? dog_menu_at(ge, slot) : nullptr;
    cus_prune(ge, side);
    if (!m || !g_cusReady || dog_menu_class(m) != CLASS_CUSTOM) { g_dogPcmTramp(ge, edx, slot); return; }
    const CusBuild& b = cus_for(m);
    int* const* v = reinterpret_cast<int* const*>(m + OFF_MENU_CLASSES);
    int* const at = v[0] + *reinterpret_cast<const unsigned*>(m + OFF_MENU_CLASS_SEL) % (unsigned)(v[1] - v[0]);
    const int* const* trees = reinterpret_cast<const int* const*>(m + BGP_OFF_PM_TREES);
    cus_making(b, trees[0], (int)(trees[1] - trees[0]));
    *at = b.cls;
    g_dogPcmTramp(ge, edx, slot);
    *at = CLASS_CUSTOM;
    t_cus.on = false;
}
// PlayerCustomizer::initializePlayer(shared_ptr<Player>, _, vector<AffinityType>, bool), before it runs. a: its stack arguments.
static void __cdecl cus_init(void** a, int client) {
    uint8_t* p = static_cast<uint8_t*>(a[0]);
    t_cusTrees = false;
    if (!p || !g_cusReady) return;
    if (client) {                                             // co-op: this game's own copy of the character the host made
        const uint8_t* c = g_dogClient;
        if (c) cus_prune(c + OFF_CLIENT_GE, 0);
        const uint8_t* m = c && p[0x350] && p[BGP_OFF_PLR_SLOT] == c[OFF_CLIENT_MY_SLOT] ? dog_menu_at(c + OFF_CLIENT_GE, c[OFF_CLIENT_MY_SLOT]) : nullptr;
        if (!m || dog_menu_class(m) != CLASS_CUSTOM || cus_for(m).cls != dog_at<int>(p, 0x34c)) return;
        cus_making(cus_for(m), nullptr, 0);                   // (the game took the trees from the menu already)
    }
    if (!t_cus.on) return;
    p[0x350] = 1;
    t_cusTrees = client ? a[3] != a[4] : t_cus.n > 0;         // picked trees: a Woodsman's own stay out (det_setStartingAffinities)
    if (t_cus.trees && t_cus.n > 0 && a[3] == a[4] && g_opnew && !a[3]) {
        int* nb = static_cast<int*>(g_opnew(t_cus.n * sizeof(int)));   // the callee frees it
        if (nb) { memcpy(nb, t_cus.trees, t_cus.n * sizeof(int)); a[3] = nb; a[4] = a[5] = nb + t_cus.n; }
    }
    const int side = client || p[0xa2] ? 0 : g_dogClient && g_dogClient[OFF_CLIENT_GE + OFF_GE_NETWORKED] ? 1 : 0;
    CusPlayer* at = &g_cusPlayers[(InterlockedIncrement(&g_cusPlayersNext) - 1) & 15];
    for (CusPlayer& e : g_cusPlayers) if (!at->p) break; else if (!e.p) at = &e;
    *at = { p, side, t_cus.edited };
    memcpy(at->stat, t_cus.stat, sizeof(at->stat));
    t_cus.on = false;
    logmsg("[custom] making player %p: class %d, %s stats, %d trees", p, dog_at<int>(p, 0x34c), at->edited ? "its own" : "the class's", t_cus.n);
}
__declspec(naked) static void det_cusInit() {
    __asm {
        pushad
        lea  eax, [esp+36]
        push 0
        push eax
        call cus_init
        add  esp, 8
        popad
        jmp  dword ptr [g_cusInitReal]
    }
}
__declspec(naked) static void det_cusInitClient() {
    __asm {
        pushad
        lea  eax, [esp+36]
        push 1
        push eax
        call cus_init
        add  esp, 8
        popad
        jmp  dword ptr [g_cusInitReal]
    }
}
// setStartingAttributes, after the class's own numbers and before the background's (det_startAttrsJoin). It can run again for a character.
static void __cdecl cus_attrs(uint8_t* p) {
    int* stats = dog_at<int*>(p, OFF_PLR_STATS);
    if (p && stats) for (const CusPlayer& e : g_cusPlayers) if (e.p == p) {
        if (e.edited) for (int i = 0; i < CUS_STATS; i++) stats[CUS_STAT_AT[i]] = e.stat[i];
        return;
    }
}

// ---- The picker's page ----
static const char* cus_class_name(int cls) {
    static const char* const k[8] = { "Knight", "Rogue", "Mage", "Wildling", "Houndmaster", "Skeleton", "", "Woodsman" };
    return cls >= 0 && cls < 8 ? k[cls] : "";
}
static void cus_text(DogText& d, const char* s, bool gold, void* target, float x, float y, int align) {   // align: 0 left, 1 middle, 2 right
    ChalText& t = dog_text(d, s, 0, 0, 0);
    const uint8_t want[3] = { uint8_t(gold ? 255 : 200), uint8_t(gold ? 220 : 195), uint8_t(gold ? 110 : 180) };
    if (memcmp(t.rgb, want, 3)) { memcpy(t.rgb, want, 3); t.alpha = -1; }
    chal_text_draw(t, target, x - (align == 1 ? t.w * 0.5f : align == 2 ? t.w : 0.f), y, 1.f);
}
struct CusTexts { DogText title, head, label[4], value[4],   // (the rows, or the stats)
    tree[32], note[8]; };
static CusTexts g_cusText[4];                                 // for each player's menu, so that nothing is built again each frame
static bool cus_covers(const uint8_t* m) { return dog_menu_class(m) == CLASS_CUSTOM && cus_for(m).page != CUS_GRID; }
// The panel below the page has room for one text: the picked background's (the game draws it) while the cursor is on that row, else ours.
static bool cus_shows_background(const uint8_t* m) {
    const CusBuild& b = cus_for(m);
    return b.page == CUS_BUILD && b.in && b.row == CR_BG && m[BGP_OFF_PM_EDIT] && bgpick_for(m)->cnt > 0;
}
// What the game's text there is for: 0 its own grid, 1 nothing, else a background. It is built again only when this changes.
static void cus_text_now(uint8_t* m, int what) {
    for (CusBuild& b : g_cusBuild) if (b.menu == m && b.text != what) { b.text = what; m[BGP_OFF_PM_NEWTEXT] = 1; }
}
// A help line that starts with the button the menu's player has for an action: the key's name, or the game's picture of the controller's
// button. `word` is for when there is neither, as in another player's menu online (this PC doesn't have their binds).
static const int CUS_ATTACK = 5, CUS_RANGED = 6;              // Input::Actions, as PAD_MELEE and PAD_RANGE
static uint8_t* cus_controls(const uint8_t* m, int& ctrl) {
    if (!g_mbInput || !cus_owner(m)) return nullptr;
    ctrl = g_dogClient[0x875] ? 0 : m[0x3c];                  // (see mb_ctrl_of)
    uint8_t* cs = mb_scheme(g_mbInput, ctrl);
    return cs && cs[OFF_CS_ON] ? cs : nullptr;
}
static bool cus_on_pad(const uint8_t* m) { int c; const uint8_t* cs = cus_controls(m, c); return cs && cs[OFF_CS_JOYSTICK]; }
static const char* cus_key_name(int key) {                    // Input::getKeyName, asked once for each key
    static char name[101][16];
    if (key < 0 || key >= 101) return "";
    if (!name[key][0]) {
        MsvcString s = {}; s.cap = 15;
        reinterpret_cast<void* (__fastcall*)(MsvcString*, int)>(g_base + 0x00201860)(&s, key);
        strncpy_s(name[key], msvc_str(&s), _TRUNCATE);
        reinterpret_cast<void (__thiscall*)(void*)>(g_base + RVA_STR_DTOR)(&s);
    }
    return name[key];
}
static void cus_help(DogText& d, const uint8_t* m, int act, const char* word, const char* what, void* target, float x, float y, float w) {
    int ctrl = 0;
    uint8_t* cs = cus_controls(m, ctrl);
    char s[96];
    if (cs && cs[OFF_CS_JOYSTICK]) {
        if (uint8_t* sp = reinterpret_cast<uint8_t* (__thiscall*)(void*, unsigned, int, bool)>(g_base + 0x00202580)(g_mbInput, ctrl, act, false)) {   // Input::getControllerButtonSprite
            mb_sprite_draw(target, sp, x + 8.f, y + 5.f, 255);
            snprintf(s, sizeof(s), ": %s", what);
            cus_text(d, s, false, target, x + 19.f, y, 0);
            return;
        }
    } else if (cs) {
        const char* key = cus_key_name((*reinterpret_cast<const ActBind* const*>(cs + OFF_CS_KEYS))[act].key);
        if (*key) word = key;
    }
    snprintf(s, sizeof(s), "%s: %s", word, what);
    ChalText& t = dog_text(d, s, 0, 0, 0);
    if (t.w > w + 0.5f) chal_text_scale(t, w / t.w);          // a long key name. Only after it was built: then it fits
    cus_text(d, s, false, target, x, y, 0);
}
static void cus_draw(uint8_t* m, float x, float y, void* target) {   // after drawCustomizeMenu
    if (!target || m[BGP_OFF_PM_HIDE] || !m[BGP_OFF_PM_AREA]) return;
    const int cls = dog_menu_class(m);
    if (cls != CLASS_CUSTOM && cls != CLASS_OBSERVER) return;
    const int slot = dog_menu_slot(m);
    if (slot < 0 || !chal_texts_ready()) return;
    CusTexts& T = g_cusText[slot];
    const float gx = std::floor(x + 9.f), gy = std::floor(y + 122.f), W = BGP_COLS * BGP_CELL + 2.f, H = BGP_ROWS * BGP_CELL;
    const float ny = gy + H + 14.f, mid = gx + W * 0.5f;      // the panel below the grid
    if (cls == CLASS_OBSERVER) {
        const float next = ny + (cus_on_pad(m) ? 18.f : 12.f);   // the pictures are taller than the text
        cus_help(T.note[0], m, CUS_ATTACK, "Attack", "follow a player", target, gx, ny, W);
        cus_help(T.note[1], m, CUS_RANGED, "Ranged", "cycle followed", target, gx, next, W);
        cus_text(T.note[2], " player", false, target, gx, next + 12.f, 0);
        cus_text(T.note[3], "Move: fly freely", false, target, gx, next + 24.f, 0);
        return;
    }
    const CusBuild& b = cus_for(m);
    if (b.page == CUS_GRID) return;
    const bool cursor = b.in && m[BGP_OFF_PM_EDIT];
    char s[96];
    int trees[16]; const int nTrees = cus_trees(b, trees);
    chal_rect(target, gx - 1.f, gy - 13.f, W + 2.f, 11.f, 62, 70, 70, 255);
    chal_rect(target, gx - 1.f, gy - 1.f, W + 2.f, H + 1.f, 34, 34, 36, 255);
    if (b.page == CUS_TREES) {
        snprintf(s, sizeof(s), "SKILL TREES %d/%d", nTrees, cus_tree_max());
        cus_text(T.head, s, false, target, mid, gy - 13.f, 1);
        int list[32]; const int n = cus_tree_list(b, list);
        for (int i = 0; i < CUS_TREE_ROWS && b.treeTop + i < n; i++) {
            const int t = list[b.treeTop + i];
            bool on = false;
            for (int k = 0; k < nTrees; k++) on |= trees[k] == t;
            const float ry = gy + i * 12.f;
            if (cursor && b.treeTop + i == b.treeRow) chal_rect(target, gx, ry, W - 5.f, 12.f, 80, 74, 58, 255);
            chal_rect(target, gx + 3.f, ry + 3.f, 6.f, 6.f, 130, 125, 110, 255);
            chal_rect(target, gx + 4.f, ry + 4.f, 4.f, 4.f, on ? 255 : 34, on ? 220 : 34, on ? 110 : 36, 255);
            cus_text(T.tree[t], affinity_name(t), on, target, gx + 13.f, ry + 1.f, 0);
        }
        const float th = H * CUS_TREE_ROWS / n;
        chal_rect(target, gx + W - 3.f, gy, 2.f, H, 60, 60, 60, 255);
        chal_rect(target, gx + W - 3.f, gy + (H - th) * b.treeTop / (n - CUS_TREE_ROWS), 2.f, th, 220, 220, 220, 255);
        cus_help(T.note[0], m, CUS_ATTACK, "Attack", "pick or drop", target, gx, ny, W);
        cus_help(T.note[1], m, CUS_RANGED, "Ranged", "back", target, gx, ny + (cus_on_pad(m) ? 18.f : 12.f), W);
        return;
    }
    if (b.page == CUS_STAT_PAGE) {
        static const char* const name[CUS_STATS] = { "Strength", "Dexterity", "Vitality", "Intelligence" };
        cus_text(T.head, "STATS", false, target, mid, gy - 13.f, 1);
        for (int i = 0; i < CUS_STATS; i++) {
            const bool on = cursor && b.statRow == i;
            const float ry = gy + 4.f + i * 28.f;
            if (on) chal_rect(target, gx, ry, W, 25.f, 80, 74, 58, 255);
            if (CUS_STAT_AT[i] == STAT_VIT) snprintf(s, sizeof(s), "%s (%d health)", name[i], b.stat[i] * 10 + 50);
            else strcpy_s(s, name[i]);
            cus_text(T.label[i], s, false, target, gx + 3.f, ry + 1.f, 0);
            snprintf(s, sizeof(s), "< %d >", b.stat[i]);
            cus_text(T.value[i], s, on, target, gx + W - 3.f, ry + 12.f, 2);
        }
        cus_text(T.note[0], "Left / Right: change", false, target, gx, ny, 0);
        cus_help(T.note[1], m, CUS_RANGED, "Ranged", "back", target, gx, ny + (cus_on_pad(m) ? 16.f : 12.f), W);
        return;
    }
    cus_text(T.head, "BUILD", false, target, mid, gy - 13.f, 1);
    static const char* const label[CUS_ROWS] = { "Class", "Stats", "Trees", "Background" };
    const BgPick* bg = bgpick_for(m);
    for (int i = 0, line = 0; i < CUS_ROWS; i++) {
        if (i == CR_STATS && !g_customStats) continue;
        const bool on = cursor && b.row == i;
        const float ry = gy + 4.f + line++ * 28.f;
        if (on) chal_rect(target, gx, ry, W, 25.f, 80, 74, 58, 255);
        if (i == CR_CLASS) snprintf(s, sizeof(s), "< %s >", cus_class_name(b.cls));
        else if (i == CR_STATS) strcpy_s(s, cus_stats_edited(b) ? "Changed >" : "The class's own >");
        else if (i == CR_TREES) { if (nTrees) snprintf(s, sizeof(s), "%d/%d >", nTrees, cus_tree_max()); else snprintf(s, sizeof(s), "%s >", cus_tree_max() ? "The class's own" : "None"); }
        else if (bg->cnt > 1) snprintf(s, sizeof(s), "%d picked >", bg->cnt);
        else snprintf(s, sizeof(s), "%s >", bg->cnt == 1 ? background_name(bg->type[0]) : "None");
        cus_text(T.label[i], label[i], false, target, gx + 3.f, ry + 1.f, 0);
        cus_text(T.value[i], s, on, target, gx + W - 3.f, ry + 12.f, 2);
    }
    if (cus_shows_background(m)) return;
    for (int i = 0; i < nTrees && i < 7; i++) {             // the picked trees, below
        if (i == 6 && nTrees > 7) { snprintf(s, sizeof(s), "and %d more", nTrees - 6); cus_text(T.note[2], s, false, target, gx, ny + i * 12.f, 0); }
        else cus_text(T.tree[trees[i]], affinity_name(trees[i]), true, target, gx, ny + i * 12.f, 0);
    }
}
static void cus_draw_title(uint8_t* m, void* target) {        // after PlayerMenu::drawMenu. The title sprite is blank for both (class_frame)
    if (!m[BGP_OFF_PM_AREA] || !m[OFF_MENU_CHOOSING] || !target) return;
    const int cls = dog_menu_class(m);
    if (cls != CLASS_CUSTOM && cls != CLASS_OBSERVER) return;
    const int slot = dog_menu_slot(m);
    if (slot < 0 || !chal_texts_ready()) return;
    DogText& d = g_cusText[slot].title;
    const char* s = cls == CLASS_CUSTOM ? "Custom" : "Observer";
    if (d.font != g_chalFont || strcmp(d.s, s)) { d.font = g_chalFont; strcpy_s(d.s, s); chal_text_build(d.t, s, cls == CLASS_CUSTOM ? 16 : 8, 235, 225, 200); }
    float x, y; dog_title_at(m, x, y);
    chal_text_draw(d.t, target, x - d.t.w * 0.5f, y - d.t.h * 0.5f, 1.f);
}

// ---- Observer ----
static volatile bool g_obsAny[2] = {};                        // an observer is in that game
static volatile bool* obs_any() { return g_obsAny; }
static int  g_obsFollow[4] = { -2, -2, -2, -2 };              // this game's: the slot that is followed, -1 flying free, -2 whoever plays next
static bool obs_lobby(const uint8_t* ge) { return ge[OFF_GE_LOBBY] && *reinterpret_cast<const int*>(ge + OFF_FLOORINDEX) == 0; }
static bool obs_is(const uint8_t* p) { return p && *reinterpret_cast<const int*>(p + 0x34c) == CLASS_OBSERVER; }
static bool obs_playing(const uint8_t* p) { return p && !obs_is(p) && !p[0x36c]; }
static int obs_next(const uint8_t* ge, int from, int dir) {
    for (int k = 1; k <= 4; k++) { const int s = (from + dir * k + 8) & 3; if (obs_playing(dog_player_at(ge, s))) return s; }
    return -2;
}
static void obs_tick(uint8_t* ge, int side) {   // each step of a game, before it. Without an observer: a look at each player's class
    if (!ge) return;
    uint8_t* obs[4]; int n = 0, playing = 0;
    const uint8_t* level = *reinterpret_cast<const uint8_t* const*>(ge + OFF_GE_LEVEL);
    if (level) for (int s = 0; s < 4; s++) {
        uint8_t* p = dog_player_at(ge, s);
        if (obs_is(p)) obs[n++] = p; else if (obs_playing(p)) playing++;
    }
    if (!n) {
        if (g_obsAny[side]) { g_obsAny[side] = false; if (!side) for (int& f : g_obsFollow) f = -2; }
        return;
    }
    const bool lobby = obs_lobby(ge);
    static bool wasLobby = false;                             // (this game's)
    if (!side) {
        if (wasLobby && !lobby) for (int& f : g_obsFollow) f = -2;   // a run starts: follow someone, wherever it flew in the lobby
        wasLobby = lobby;
    }
    g_obsAny[side] = true;
    for (int i = 0; i < n; i++) {
        uint8_t* p = obs[i];
        const int slot = p[BGP_OFF_PLR_SLOT] & 3;
        const bool moving = dog_moving_on(p) || (lobby && p[0x7e8]);   // (+0x7e8: hopping out of the caravan. Until it lands the menu button does nothing)
        const bool own = !side && dog_own(slot);
        p[0x8a5] = 1;                                         // debugInvisible: not drawn, monsters don't see it
        p[0x8a4] = !moving;                                   // cheatNoclip
        p[0x36c] = playing && !lobby;                         // disconnected: nobody waits for it, and it isn't counted
        dog_at<int>(p, 0x7fc) = 0;
        dog_at<float>(p, 0x10c) = dog_at<float>(p, 0x110);
        if (!own || moving) continue;
        float* at = reinterpret_cast<float*>(p + 0xac);       // x, y, dx, dy, prevDy, w, h
        int& follow = g_obsFollow[slot];
        if (follow == -2 && playing) follow = obs_next(ge, slot, 1);
        if (follow >= 0 && !obs_playing(dog_player_at(ge, follow))) follow = obs_next(ge, follow, 1);
        if (follow >= 0) {
            const float* t = reinterpret_cast<const float*>(dog_player_at(ge, follow) + 0xac);
            at[0] = t[0] + (t[5] - at[5]) * 0.5f;
            at[1] = t[1] + t[6] - at[6];
            at[2] = at[3] = dog_at<float>(p, 0x8ac) = dog_at<float>(p, 0x8b0) = 0.f;
        }
        const float w = *reinterpret_cast<const int*>(level + OFF_LEVEL_W) * 16.f - at[5], h = *reinterpret_cast<const int*>(level + OFF_LEVEL_H) * 16.f - at[6];
        if (w > 0.f && h > 0.f) {                             // not out of the level
            at[0] = at[0] < 0.f ? 0.f : at[0] > w ? w : at[0];
            at[1] = at[1] < 0.f ? 0.f : at[1] > h ? h : at[1];
        }
    }
}
// GameEngine::handlePlayerInput for an observer. True: handled.
static bool obs_handle_input(void* self, void* edx, void* in, int idx, int ctrl) {
    uint8_t* ge = static_cast<uint8_t*>(self);
    const int side = ge == static_cast<uint8_t*>(g_ge) ? 0 : 1;
    if (!g_obsAny[side] || !in || ctrl < 0) return false;
    uint8_t* p = dog_player_at(ge, idx);
    if (!obs_is(p)) return false;
    uint8_t* cs = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(in) + 0xd8);
    if (!cs || cs + (ctrl + 1) * CS_SIZE > *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(in) + 0xdc)) return false;
    cs += ctrl * CS_SIZE;
    uint32_t* acts = *reinterpret_cast<uint32_t**>(cs + OFF_CS_ACTS); uint32_t* prev = *reinterpret_cast<uint32_t**>(cs + OFF_CS_PREV);
    if (!acts || !prev) return false;
    const bool lobby = obs_lobby(ge);
    const uint32_t a = *acts, b = *prev, hit = a & ~b, dirs = PAD_LEFT | PAD_RIGHT | PAD_UP | PAD_DOWN;
    uint32_t off = PAD_MELEE | PAD_RANGE | PAD_SKILL | PAD_SWAP | PAD_JUMP | PAD_INTERACT;
    if (!lobby && !p[0x800]) off |= 1u << 10;                 // the bag (after the game is over the same button turns the page)
    if (side) off |= dirs;                                    // its own game moves it
    else {
        int& follow = g_obsFollow[idx & 3];
        if (a & dirs) follow = -1;
        else if (hit & (PAD_MELEE | PAD_RANGE)) follow = obs_next(ge, follow >= 0 ? follow : idx, hit & PAD_MELEE ? 1 : -1);
    }
    *acts &= ~off; *prev &= ~off;
    handle_player_input(self, edx, in, idx, ctrl);
    *acts = a; *prev = b;
    return true;
}
// It has no body: nothing it touches meets it (det_dogPair), exits and the lobby's cave included.
static bool obs_skips(const uint8_t* e) { return e[0x50] == 0 && obs_is(e); }
static bool g_obsHud = false;                                 // obs_hud is drawing one
static bool obs_no_tabs(const uint8_t* m) {                   // no bag, skill and stat pages of its own
    const uint8_t* p = g_obsAny[0] ? menu_player(m) : nullptr;
    return obs_is(p) && (g_obsHud || !p[0x800]);
}
// PlayerMenu::drawHud for an observer: a dead player's. 0/0, the skull that the dead float about as (its own sprite, unused
// otherwise) for the portrait or avatar, no gear and no status effects. False: not an observer's.
static bool obs_hud(void* self, void* edx, void* target, void (__fastcall *draw)(void*, void*, void*)) {
    uint8_t* m = static_cast<uint8_t*>(self);
    uint8_t* p = g_obsAny[0] ? menu_player(m) : nullptr;
    if (!obs_is(p)) return false;
    static const size_t SPRITE = 0x194;
    uint8_t* face = p + 0x7524; uint8_t* skull = p + 0x4f38;
    static uint8_t was[SPRITE];
    memcpy(was, face, SPRITE); memcpy(face, skull, SPRITE);
    face[0xa8] = 0;                                           // not flipped
    dog_at<float>(face, 0x12c) = -14.f; dog_at<float>(face, 0x130) = -17.f;   // into the middle of the portrait's place
    const float hp = dog_at<float>(p, 0x10c), most = dog_at<float>(p, 0x110);
    void* const avatar = dog_at<void*>(m, 0x54);
    const uint8_t over = p[0x800];
    const int page = dog_at<int>(m, 0x3350);
    dog_at<float>(p, 0x10c) = dog_at<float>(p, 0x110) = 0.f;
    dog_at<void*>(m, 0x54) = nullptr;
    if (!over) { g_obsHud = true; p[0x800] = 1; dog_at<int>(m, 0x3350) = 2; }   // as after the game is over: no gear or effects (page 2: nor the stats)
    draw(self, edx, target);
    if (!over) { g_obsHud = false; p[0x800] = 0; dog_at<int>(m, 0x3350) = page; }
    dog_at<void*>(m, 0x54) = avatar;
    dog_at<float>(p, 0x10c) = hp; dog_at<float>(p, 0x110) = most;
    dog_at<float>(face, 0x12c) = dog_at<float>(skull, 0x12c); dog_at<float>(face, 0x130) = dog_at<float>(skull, 0x130);
    face[0xa8] = skull[0xa8];
    memcpy(skull, face, SPRITE); memcpy(face, was, SPRITE);   // (the draw may have loaded its texture)
    return true;
}
// Client::step's camera goes a tenth of the way to its own player each step. An observer's goes to the watched player itself, as the
// game's own does for someone who joined without a character (its body gets there a step late, and the camera would trail that).
static uint8_t* __cdecl obs_camera(uint8_t* client) {
    uint8_t* own = *reinterpret_cast<uint8_t**>(client + 0x2554);
    if (!g_obsAny[0] || !obs_is(own)) return own;
    const int follow = g_obsFollow[own[BGP_OFF_PLR_SLOT] & 3];
    uint8_t* t = follow >= 0 ? dog_player_at(client + OFF_CLIENT_GE, follow) : nullptr;
    return t ? t : own;
}
__declspec(naked) static void stub_obsCamera() {   // over `mov eax, [edi+2554h]`. edi = the Client
    __asm {
        push ecx
        push edx
        push edi
        call obs_camera
        add  esp, 4
        pop  edx
        pop  ecx
        ret
    }
}
// It has no light of its own, on any game: Player::updateLevelVisiblity is what lights and explores the tiles around a player,
// for the others' players too, so what an observer sees is what the players it watches have found.
static dogVoid_t g_obsLightTramp = nullptr;
static void __fastcall det_obsLight(void* self, void* edx) {
    uint8_t* p = static_cast<uint8_t*>(self);
    if (obs_is(p) && !(g_ge && obs_lobby(static_cast<const uint8_t*>(g_ge)))) { p[0x7f7] = 0; return; }
    g_obsLightTramp(self, edx);
}
// GameEngine::loadNextLevel counted the players for the new floor (LevelGenerator::difficultyPlayers), which sets the
// enemies' health and damage: without the observers.
static int __cdecl obs_difficulty(const uint8_t* ge, int players) {
    int n = 0;
    for (int s = 0; s < 4; s++) if (obs_is(dog_player_at(ge, s))) n++;
    if (!n) return players;
    const int left = players - n < 1 ? 1 : players - n;
    logmsg("[custom] this floor's enemies are for %d players, not %d", left, players);
    return left;
}
__declspec(naked) static void stub_obsDifficulty() {   // over `mov esi, [ebp-94h]`. edi = the GameEngine
    __asm {
        mov  esi, dword ptr [ebp-0x94]
        pushad
        push esi
        push edi
        call obs_difficulty
        add  esp, 8
        mov  dword ptr [esp+4], eax    // esi, as popad takes it
        popad
        ret
    }
}
// The level's player list without the observers, for as long as this lives. Every loop over it skips an empty slot.
struct ObsAway {
    uint8_t** at[4]; uint8_t* was[4]; int n = 0;
    explicit ObsAway(const uint8_t* level) {
        uint8_t** const* v = level && (g_obsAny[0] || g_obsAny[1]) ? *reinterpret_cast<uint8_t** const* const*>(level + 0x17c) : nullptr;
        if (v) for (uint8_t** it = v[0]; it < v[1] && n < 4; it += 2)
            if (obs_is(*it) && (*it)[0x36c]) { at[n] = it; was[n++] = *it; *it = nullptr; }
    }
    ~ObsAway() { while (n--) *at[n] = was[n]; }
};
static const uint8_t* obs_level(const void* e) { return *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(e) + 0x1a0); }
// Those that look at every player without asking whether it is really there: the dark closing in away from the players, floating
// tiles, shops, the worm's grab, the Evil Mage's targets and the Behemoth's clap.
static dogVoid_t g_obsDarkTramp = nullptr, g_obsTileTramp = nullptr, g_obsShopTramp = nullptr, g_obsWormTramp = nullptr, g_obsMageTramp = nullptr, g_obsClapTramp = nullptr;
static void __fastcall det_obsDark(void* self, void* edx) { ObsAway a(static_cast<const uint8_t*>(self)); g_obsDarkTramp(self, edx); }
static void __fastcall det_obsTile(void* self, void* edx) { ObsAway a(obs_level(self)); g_obsTileTramp(self, edx); }
static void __fastcall det_obsShop(void* self, void* edx) { ObsAway a(obs_level(self)); g_obsShopTramp(self, edx); }
static void __fastcall det_obsWorm(void* self, void* edx) { ObsAway a(obs_level(self)); g_obsWormTramp(self, edx); }
static void __fastcall det_obsMage(void* self, void* edx) { ObsAway a(obs_level(self)); g_obsMageTramp(self, edx); }
static void __fastcall det_obsClap(void* self, void* edx) { ObsAway a(obs_level(self)); g_obsClapTramp(self, edx); }
// Level::numActivePlayersToSide(shared_ptr<Entity> const& door, bool): how many players are in a boss's room, for its door to
// fall. It goes through the level's entities and leaves out who watches as a wraith (+0x802, or +0x36f for another game's player).
typedef int (__fastcall *obsSide_t)(void* self, void* edx, void* door, int right);
static obsSide_t g_obsSideTramp = nullptr;
static int __fastcall det_obsSide(void* self, void* edx, void* door, int right) {
    uint8_t* p[4]; uint8_t was[4][2]; int n = 0;
    uint8_t** const* v = g_obsAny[0] || g_obsAny[1] ? *reinterpret_cast<uint8_t** const* const*>(static_cast<uint8_t*>(self) + 0x17c) : nullptr;
    if (v) for (uint8_t** it = v[0]; it < v[1] && n < 4; it += 2) if (obs_is(*it) && (*it)[0x36c]) {
        p[n] = *it; was[n][0] = p[n][0x802]; was[n][1] = p[n][0x36f];
        p[n][0x802] = p[n][0x36f] = 1; n++;
    }
    const int r = g_obsSideTramp(self, edx, door, right);
    while (n--) { p[n][0x802] = was[n][0]; p[n][0x36f] = was[n][1]; }
    return r;
}
static bool install_observer() {
    const uint8_t seh[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};                 // push ebp; mov ebp,esp; push -1
    const uint8_t ebx6[6] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};          // push ebx; mov ebx,esp; sub esp,8
    const uint8_t side[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};          // push ebp; mov ebp,esp; and esp,-8
    const uint8_t light[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x34};         // push ebp; mov ebp,esp; sub esp,34h
    const uint8_t count[6] = {0x8B, 0xB5, 0x6C, 0xFF, 0xFF, 0xFF};         // mov esi,[ebp-94h]
    int ok = 0;
    ok += (g_obsLightTramp = reinterpret_cast<dogVoid_t>(install_detour(0x00300b00, (void*)&det_obsLight, 6, light, 6))) != nullptr;   // Player::updateLevelVisiblity
    ok += !memcmp(reinterpret_cast<const void*>(g_base + 0x001c2901), count, 6) && bg_call_over(0x001c2901, 6, (void*)&stub_obsDifficulty);
    ok += (g_obsDarkTramp = reinterpret_cast<dogVoid_t>(install_detour(0x002510a0, (void*)&det_obsDark, 5, seh, 5))) != nullptr;       // Level::updateMapUnexploration
    ok += (g_obsTileTramp = reinterpret_cast<dogVoid_t>(install_detour(0x000d1e40, (void*)&det_obsTile, 6, ebx6, 6))) != nullptr;      // Platform::stepFloatingTile
    ok += (g_obsShopTramp = reinterpret_cast<dogVoid_t>(install_detour(0x00373000, (void*)&det_obsShop, 5, seh, 5))) != nullptr;       // Shop::step
    ok += (g_obsWormTramp = reinterpret_cast<dogVoid_t>(install_detour(0x00139240, (void*)&det_obsWorm, 6, ebx6, 6))) != nullptr;      // BossWorm::tryGrabPlayers
    ok += (g_obsMageTramp = reinterpret_cast<dogVoid_t>(install_detour(0x00112de0, (void*)&det_obsMage, 5, seh, 5))) != nullptr;       // BossEvilMage::runAI
    ok += (g_obsClapTramp = reinterpret_cast<dogVoid_t>(install_detour(0x00020c50, (void*)&det_obsClap, 5, seh, 5))) != nullptr;       // BossBehemoth::checkHandClapAttackDamage
    ok += (g_obsSideTramp = reinterpret_cast<obsSide_t>(install_detour(0x0025f160, (void*)&det_obsSide, 6, side, 6))) != nullptr;
    const uint8_t own[6] = {0x8B, 0x87, 0x54, 0x25, 0x00, 0x00};           // mov eax,[edi+2554h]
    for (uintptr_t at : { 0x00160dca, 0x00160f20 })                        // Client::step: the shop the player is in, and where the camera goes
        ok += !memcmp(reinterpret_cast<const void*>(g_base + at), own, 6) && bg_call_over(at, 6, (void*)&stub_obsCamera);
    logmsg("[custom] Observer out of the game's way: %d of 11", ok);
    return ok == 11;
}
static void obs_draw(void* target, uint8_t* client) {   // at the top of the screen: who is watched
    if (!g_obsAny[0] || !target || !client || vm_paused(client) || !chal_texts_ready()) return;
    static DogText text[4];
    const uint8_t* ge = client + OFF_CLIENT_GE;
    uint8_t wasView[0xa8];   // sf::View: put back at the end
    memcpy(wasView, static_cast<const uint8_t*>(target) + 0xb0, sizeof(wasView));
    reinterpret_cast<rtSetView_t>(g_base + RVA_RT_SETVIEW)(target, client + OFF_CLIENT_GUI_VIEW);
    const float* view = reinterpret_cast<const float*>(static_cast<const uint8_t*>(target) + 0xb0);   // centre, size
    int row = 0;
    for (int s = 0; s < 4; s++) {
        const uint8_t* p = dog_player_at(ge, s);
        if (!obs_is(p) || !dog_own(s) || p[0x800]) continue;
        char line[96];
        if (g_obsFollow[s] >= 0) { char name[40]; dog_name(ge, g_obsFollow[s], name, sizeof(name)); snprintf(line, sizeof(line), "Watching %s", name); }
        else strcpy_s(line, "Observing");
        ChalText& t = dog_text(text[s], line, 235, 225, 200);
        chal_text_draw(t, target, view[0] - t.w * 0.5f, view[1] - view[3] * 0.5f + 8.f + 12.f * row++, 1.f);
    }
    reinterpret_cast<rtSetView_t>(g_base + RVA_RT_SETVIEW)(target, wasView);
}

static void install_custom_class() {
    g_cusInitReal = g_base + 0x00309ac0;                      // PlayerCustomizer::initializePlayer
    bool ok = redirect_call(0x00309a95, g_cusInitReal, (void*)&det_cusInit);                // getNewPlayer's
    ok = redirect_call(0x001573ed, g_cusInitReal, (void*)&det_cusInitClient) && ok;         // Client::createNewNetworkedEntity's
    // The picker's `call PlayerMenu::getPlayerClass` for the skins (drawing, stepping, picking) and the background list.
    int calls = 0;
    static const uintptr_t kCalls[8] = { 0x003136a6, 0x003139c4, 0x0031b015, 0x0031cec7, 0x0031cfa7, 0x0031d0c3, 0x0031d37b, 0x0031df7b };
    for (uintptr_t at : kCalls) calls += redirect_call(at, g_base + 0x0031e430, (void*)&cus_list_class) ? 1 : 0;
    const bool away = install_observer();
    g_cusReady = ok && away && calls == 8 && g_dogReady && g_bgSetOptionsVA && g_bgDrawTramp;
    logmsg("[custom] Custom and Observer: make %d, lists %d of 8, %s", ok, calls, g_cusReady ? "ready" : "OFF");
}
