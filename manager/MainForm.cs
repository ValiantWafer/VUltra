
namespace VUltra;

public class MainForm : Form
{
    // palette
    static readonly Color Bg      = Color.FromArgb(0x1E, 0x1E, 0x26);
    static readonly Color Panel   = Color.FromArgb(0x29, 0x29, 0x34);
    static readonly Color Accent  = Color.FromArgb(0x8B, 0x5C, 0xF6);
    static readonly Color Accent2 = Color.FromArgb(0xB9, 0x9A, 0xFF);
    static readonly Color Fg      = Color.FromArgb(0xEC, 0xEC, 0xF1);
    static readonly Color Muted   = Color.FromArgb(0x9A, 0x9A, 0xA8);
    static readonly Color Ok      = Color.FromArgb(0x5C, 0xD6, 0x8A);
    static readonly Color Warn    = Color.FromArgb(0xE0, 0x84, 0x3C);

    ModInstaller? _inst;
    readonly Dictionary<string, CheckBox> _checks = new();
    readonly ToolTip _tip = new() { AutoPopDelay = 12000, InitialDelay = 300 };
    TextBox _pathBox = null!;
    Label _status = null!;
    Label _dirtyLbl = null!;            // "unsaved changes" warning (shown when UI differs from the saved ini)
    Button _btnInstall = null!, _btnSave = null!, _btnUninstall = null!;
    bool _loading;                      // true while SetGame() pushes ini values into the UI (suppress dirty)
    string _savedSig = "";              // signature of the UI the last time it was loaded/saved to the ini
    CheckBox _wispCheck = null!;        // Wisp Curse selectable background (hidden for now; state preserved)
    CheckBox _loopCheck = null!;
    NumericUpDown _startDiffNum = null!;   // tier a fresh run begins at (1=normal, 2=first loop/NG+, ...)
    CheckBox _forceWispCheck = null!;   // force the Wisp Curse floor effect for everyone (host)
    NumericUpDown _wispDamageNum = null!;  // damage each curse wisp hit deals (host)
    NumericUpDown _wispDamagePerLoopNum = null!;  // flat wisp damage added per loop completed (host)
    ComboBox _fairyCombo = null!;       // caged-fairy mode: 0=Default, 1=None, 2=All levels
    CheckBox _fairyStackCheck = null!;  // stack campfire fairy blessings (+5 HP per fairy, not per biome)
    NumericUpDown _fairyHealNum = null!;// HP each fairy adds at the campfire (vanilla 5)
    CheckBox _mageWandTreeCheck = null!;   // mage: Wand skill tree instead of Rod
    CheckBox _mageRandomWandCheck = null!; // mage: random Wand weapon instead of Rod
    CheckBox _mageWandZeroCheck = null!;   // mage: starting wand begins at 0 charges
    CheckBox _mageKeepEnchCheck = null!;   // mage: Enchant self-buffs survive the campfire
    CheckBox _startPointsCheck = null!, _startRegensCheck = null!, _startBooksCheck = null!;  // Debug: start kit
    CheckBox _sayRollCheck = null!, _sayRollStartCheck = null!;   // Debug: say the Random roll in chat
    // Debug: start with one of each weapon in a category (ini key start_weapons_<category>).
    static readonly (string Cat, string Label)[] WeaponKitCats = {
        ("daggers", "Daggers"), ("swords", "Swords"), ("clubs", "Clubs && hammers"),
        ("axes", "Axes"), ("fists", "Fist weapons"), ("bows", "Bows + arrows"),
        ("wands", "Wands"), ("rods", "Rods"), ("special", "Special") };
    readonly Dictionary<string, CheckBox> _weaponKitChecks = new();
    // Looping carry-over toggles, by ini key ([loop] section).
    static readonly string[] LoopOptionKeys = { "loop_reset_shop", "loop_reset_shop_size", "loop_reset_shrines", "loop_keep_fairies", "loop_lose_gold" };
    readonly Dictionary<string, CheckBox> _loopOptChecks = new();
    // Challenge restriction rules, by ini key ([challenges] section), in display order.
    static readonly string[] ChallengeRuleKeys = {
        "no_equip_equipment", "no_equip_items", "weapons_start_unequipped", "no_starting_items",
        "no_potions", "no_spellbooks", "no_starting_spells", "no_scrolls", "no_skill_trees", "no_backgrounds", "no_bombs", "no_bows",
        "no_keys", "no_food", "no_carrying", "no_fairy_pickup", "bombs_only_damage" };
    readonly Dictionary<string, CheckBox> _challengeChecks = new();
    // Random's background pool, by ini key ([random_backgrounds] section), in display order.
    static readonly string[] RandomBgKeys = {
        "rbg_none", "rbg_strong", "rbg_experienced", "rbg_bookworm", "rbg_survivor", "rbg_illiterate",
        "rbg_raised_by_merchant", "rbg_wanted", "rbg_farsighted", "rbg_ascetic", "rbg_snake_eater", "rbg_nimble",
        "rbg_demolitionist", "rbg_deaths_acolyte", "rbg_heirloom", "rbg_crossbow", "rbg_armored",
        "rbg_will_of_the_elements", "rbg_flail_wielder", "rbg_potion_addict", "rbg_stoic", "rbg_tinkerer",
        "rbg_boomerang", "rbg_mimic_whisperer", "rbg_bloody_adherent", "rbg_disciple_of_the_smith",
        "rbg_disciple_of_the_scholar", "rbg_cursed_adherent", "rbg_acolyte_of_light", "rbg_acolyte_of_chaos",
        "rbg_faithless_heathen", "rbg_well_read", "rbg_dasher",
        "rbg_made_for_bloodshed", "rbg_more_experienced" };
    readonly Dictionary<string, CheckBox> _randomBgChecks = new();
    CheckBox _debugCheck = null!;       // dev tools: enables F11 warp + reveals the target dropdown
    Label _cheatBanner = null!;         // above the footer: shown while a debug cheat (warp or start kit) is ticked
    Label _syncBanner = null!;          // above the footer: shown while the game plays with a host's settings
    const string SyncBannerText = "Settings synced from host: these are the host's settings. Yours come back when you leave.";
    const string NoModBannerText = "Host does not have mod, all mod features are turned off except cosmetics";
    TableLayoutPanel _chalBanner = null!;   // above the footer: shown while the challenges' settings are in use
    bool _chalOn;                       // the banner's state: the player's own settings are put aside
    DateTime _iniStamp;                 // vultramod.ini's write time when the UI last matched it
    bool _synced;                       // the UI shows the host's settings (vultra_synced.ini), not the ini
    FileSystemWatcher? _syncWatch;      // the game folder's vultra_synced.ini
    readonly System.Windows.Forms.Timer _syncDebounce = new() { Interval = 300 };   // after a change to that file
    readonly System.Windows.Forms.Timer _syncGamePoll = new() { Interval = 2000 };  // while synced: the game closed?
    Label _warpLabel = null!;
    ComboBox _warpCombo = null!;        // F11 warp target floor (0..12)
    Action _layoutDebug = () => { };    // shows the warp row only while Debug is on, and moves the start kit up into it
    ComboBox _loopStartCombo = null!;   // where the loop restarts (0..12), separate from F11
    NumericUpDown _harderByNum = null!;     // extra monster HP/damage % per tier (float)
    NumericUpDown _scalingStartsNum = null!;// difficulty tier the extra scaling begins at
    NumericUpDown _spawnPctNum = null!;     // +% more enemies per loop
    NumericUpDown _spawnStartsNum = null!;  // loop number the DUPLICATE increase begins at
    NumericUpDown _spawnMaxNum = null!;     // cap on the escalated duplication (0 = no cap)
    NumericUpDown _spawnSpreadNum = null!;  // +% per loop: spread more distinct enemies across the level
    NumericUpDown _spawnSpreadStartsNum = null!; // loop number the SPREAD increase begins at
    NumericUpDown _spawnSpreadMaxNum = null!;    // cap on the escalated spread (0 = no cap)
    CheckBox _gentleShrineCheck = null!;         // breaking a Shackled / Scholar shrine costs 8 / 6 favor
    NumericUpDown _stagesNum = null!;            // Difficulty: floors per act (1-10, vanilla 3)
    CheckBox _allEliteCheck = null!;             // Difficulty: every enemy is its elite version
    CheckBox _newElitesCheck = null!;            // Difficulty: Flame Tortoise and Mechanical Spider join the random elites
    NumericUpDown _bossesNum = null!;            // Difficulty: bosses in each act's boss fight (1-10)
    NumericUpDown _keysNum = null!;              // Difficulty: treasure keys a boss level's bosses drop in all (0-10)
    CheckBox _cursedBombCheck = null!;           // each player spawns with a permanently-cursed bomb
    // The mod's own class and backgrounds, by ini key and section, in display order.
    static readonly (string Section, string Key)[] ModContentKeys = {
        ("player", "woodsman_class"), ("backgrounds", "bg_well_read"), ("backgrounds", "bg_dasher"),
        ("backgrounds", "bg_made_for_bloodshed"), ("backgrounds", "bg_more_experienced") };
    readonly Dictionary<string, CheckBox> _modContentChecks = new();
    CheckBox _fixThorCheck = null!;              // Thor's Hammer: club tree + lightning on every hit
    CheckBox _clearTileArtCheck = null!;         // Cosmetic: broken tiles take their back art with them
    CheckBox _uniqueBooksCheck = null!;          // Cosmetic: every spell gets its own book art
    CheckBox _randWeaponCheck = null!;           // Random class: start weapon = first weapon skill tree
    CheckBox _randNoTreeCheck = null!;           // Random class with no weapon tree: default weapon (off = fists)
    CheckBox _randArcheryCheck = null!;          // Random class with Archery tree: also get a bow + 30 arrows
    CheckBox _randHealthCheck = null!;           // Random class: randomized max HP (60-100)
    CheckBox _randWoodsmanCheck = null!;         // Random class: Woodsman trees can be rolled
    NumericUpDown _maxBgNum = null!;              // picks per character (0 = no limit, stock 1)
    NumericUpDown _randTreeCountNum = null!;      // Random class: how many skill trees to roll (0-16, stock 4)
    CheckBox _midgameSpecCheck = null!;          // Multiplayer: allow new joiners as spectators mid-game (startup)
    CheckBox _lobbyJoinableCheck = null!;        // Multiplayer: keep lobby advertised joinable mid-game (startup)
    CheckBox _hostSyncCheck = null!;             // Multiplayer: host publishes settings to the lobby / client uses the host's

    static object[] LevelNames() => new object[] {
        "Caves 1", "Caves 2", "Caves 3", "Forest 1", "Forest 2", "Forest 3",
        "Catacombs 1", "Catacombs 2", "Catacombs 3", "Rift 1", "Rift 2", "Rift 3", "Final Boss" };

    public MainForm()
    {
        Text = "V Ultra";
        BackColor = Bg; ForeColor = Fg;
        Font = new Font("Segoe UI", 9f);
        // DPI: every position and size in BuildUi is written in 96-DPI ("100%") units, and
        // ScaleLayout multiplies them by DeviceDpi/96 at the end of the constructor. At that point
        // DeviceDpi is the primary monitor's. If the window then opens on (or is dragged to) a monitor
        // with a different DPI, WinForms rescales from there (AutoScaleMode.Dpi), so it's right
        // everywhere. Fonts are in points, so they already render at the real DPI.
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(660, 840);
        FormBorderStyle = FormBorderStyle.Sizable;
        MaximizeBox = true;
        MinimumSize = new Size(520, 400);
        StartPosition = FormStartPosition.CenterScreen;
        BuildUi();
        Detect();
        ScaleLayout(DeviceDpi / 96f);
    }

    // Multiply the 96-DPI layout by f: the form's size limits, and every control's position, size
    // (auto-sized ones keep their measured size), margins, padding and fixed table rows/columns.
    void ScaleLayout(float f)
    {
        if (Math.Abs(f - 1f) < 0.01f) return;
        int R(float v) => (int)Math.Round(v * f);
        Size Sz(Size z) => new(R(z.Width), R(z.Height));
        Padding Pd(Padding p) => new(R(p.Left), R(p.Top), R(p.Right), R(p.Bottom));
        void Walk(Control parent)
        {
            if (parent is TableLayoutPanel t)
            {
                foreach (RowStyle rs in t.RowStyles) if (rs.SizeType == SizeType.Absolute) rs.Height = R(rs.Height);
                foreach (ColumnStyle cs in t.ColumnStyles) if (cs.SizeType == SizeType.Absolute) cs.Width = R(cs.Width);
            }
            foreach (Control c in parent.Controls)
            {
                if (c.Dock == DockStyle.None)          // docked controls are sized by their parent
                {
                    c.Location = new Point(R(c.Left), R(c.Top));
                    if (!c.AutoSize) c.Size = Sz(c.Size);
                    else if (c is TextBoxBase) c.Width = R(c.Width);   // auto-sizes its height only
                }
                c.Margin = Pd(c.Margin);
                c.Padding = Pd(c.Padding);
                if (c.MaximumSize != Size.Empty) c.MaximumSize = Sz(c.MaximumSize);
                Walk(c);
            }
        }
        var client = Sz(ClientSize);
        SuspendLayout();
        Walk(this);
        ResumeLayout(true);
        MinimumSize = Sz(MinimumSize);
        ClientSize = client;               // set last, after the children are scaled
    }

    // After DPI scaling the window can be taller (or wider) than the screen, e.g. 840 rows at 150%
    // is 1260 pixels. Shrink it to the monitor's work area and re-center; the sections scroll.
    protected override void OnLoad(EventArgs e)
    {
        base.OnLoad(e);
        var area = Screen.FromControl(this).WorkingArea;
        int w = Math.Min(Width, area.Width), h = Math.Min(Height, area.Height);
        if (w != Width || h != Height)
        {
            Size = new Size(w, h);
            Location = new Point(area.Left + (area.Width - w) / 2, area.Top + (area.Height - h) / 2);
        }
    }

    // Every option section lives in a CollapsibleSection so it can be folded away. They are stacked
    // in a single top-down FlowLayoutPanel, which re-flows the ones below whenever one is toggled.
    void BuildUi()
    {
        var root = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 1, RowCount = 6, BackColor = Bg };
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 68));   // path
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100));   // sections
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // debug cheats banner (no height while hidden)
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // host settings banner (no height while hidden)
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // challenge settings banner (no height while hidden)
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 140));  // footer

        // ---- game path row ----
        var pathPanel = new Panel { Dock = DockStyle.Fill };
        var lblGame = new Label { Text = "Game folder:", AutoSize = true, ForeColor = Muted, Location = new Point(18, 6) };
        _pathBox = new TextBox { ReadOnly = true, BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
            Location = new Point(18, 27), Width = 482 };
        var browse = MakeButton("Browse…", 510, 25, 120, secondary: true);
        browse.Click += (_, _) => Browse();
        pathPanel.Controls.AddRange(new Control[] { lblGame, _pathBox, browse });
        root.Controls.Add(pathPanel, 0, 0);

        // ---- collapsible sections host ----
        var flow = new FlowLayoutPanel {
            Dock = DockStyle.Fill, FlowDirection = FlowDirection.TopDown, WrapContents = false,
            AutoScroll = true, BackColor = Bg, Padding = new Padding(4, 4, 4, 4) };
        const int secW = 620;
        CollapsibleSection Section(string title)
        {
            var s = new CollapsibleSection(title, Accent2, secW);
            flow.Controls.Add(s);
            FoldMemory.Track(s);
            return s;
        }

        int x0 = 22, subX = x0 + 20;
        // Place an input control just past the rendered right edge of its label, so longer labels
        // never get shoved into. PreferredWidth is measured at the real DPI, but positions here are
        // 96-DPI units that ScaleLayout scales afterwards, so convert the measured width to 96-DPI units.
        int After(Label l, int gap = 14) => l.Location.X + l.PreferredWidth * 96 / DeviceDpi + gap;

        // ===== STANDARD SPELLBOOK SPELLS =====
        {
            var body = Section("STANDARD SPELLBOOK SPELLS").Body;
            var normals = Spells.All.Where(s => !s.Extra).ToArray();
            int y0 = 6, colW = 300, rh = 28, rows = (normals.Length + 1) / 2;
            for (int i = 0; i < normals.Length; i++)
                body.Controls.Add(MakeCheck(normals[i], x0 + (i / rows) * colW, y0 + (i % rows) * rh));
        }

        // ===== EXTRA SPELLS =====
        {
            var body = Section("EXTRA SPELLS (REQUIRES HOST AND CLIENT TO HAVE MOD)").Body;
            var extras = Spells.All.Where(s => s.Extra).ToArray();
            int y0 = 6, colW = 300, rh = 28;
            for (int i = 0; i < extras.Length; i++)
                body.Controls.Add(MakeCheck(extras[i], x0 + (i % 2) * colW, y0 + (i / 2) * rh));
        }

        // Wisp Curse selectable-background toggle is hidden for now. The checkbox is kept off-form so
        // its ini state ([backgrounds] wisp_curse) is preserved on Save/Install without being shown.
        _wispCheck = new CheckBox { Checked = false };

        // The sections below hold full-height dropdowns and spin boxes, not just short checkboxes,
        // so give their rows more vertical room than the compact spell grid used above.
        const int rowH = 36;

        // ===== LOOPING ===== (its own section: New Game Plus + all the per-loop scaling knobs)
        {
            var body = Section("LOOPING").Body;
            _loopCheck = new CheckBox {
                Text = IniDocs.Title("new_game_plus"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_loopCheck, IniDocs.Desc("new_game_plus"));
            body.Controls.Add(_loopCheck);

            // (1) Start New Game Plus (sub-options): where a run begins and where loops restart.
            int startDiffY = 6 + rowH + 6;
            var startDiffLbl = new Label { Text = IniDocs.Title("start_difficulty"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, startDiffY + 4) };
            string startDiffTip = IniDocs.Desc("start_difficulty");
            Tip(startDiffLbl, startDiffTip);
            body.Controls.Add(startDiffLbl);
            _startDiffNum = new NumericUpDown {
                Minimum = 1, Maximum = 100, Value = 2, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(startDiffLbl), startDiffY) };
            Tip(_startDiffNum, startDiffTip);
            body.Controls.Add(_startDiffNum);

            int loopStartY = startDiffY + rowH;
            var loopStartLbl = new Label { Text = IniDocs.Title("loop_start_floor"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, loopStartY + 4) };
            string loopStartTip = IniDocs.Desc("loop_start_floor");
            Tip(loopStartLbl, loopStartTip);
            body.Controls.Add(loopStartLbl);
            _loopStartCombo = new ComboBox {
                DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat,
                BackColor = Panel, ForeColor = Fg, Width = 160, Location = new Point(After(loopStartLbl), loopStartY) };
            _loopStartCombo.Items.AddRange(LevelNames());
            _loopStartCombo.SelectedIndex = 0;
            Tip(_loopStartCombo, loopStartTip);
            body.Controls.Add(_loopStartCombo);

            // What carries over into the next loop.
            int optY = loopStartY + rowH;
            foreach (var key in LoopOptionKeys)
            {
                var cb = new CheckBox { Text = IniDocs.Title(key).TrimEnd(':'), AutoSize = true, ForeColor = Fg,
                    Location = new Point(subX, optY), FlatStyle = FlatStyle.Flat };
                Tip(cb, IniDocs.Desc(key));
                body.Controls.Add(cb);
                _loopOptChecks[key] = cb;
                optY += rowH - 6;
            }

            // (2) SPREAD block: more DISTINCT spawns across the level.
            int spreadStartY = optY + 6;
            string spreadStartTip = IniDocs.Desc("spawn_spread_starts_at");
            var spreadStartLbl = new Label { Text = IniDocs.Title("spawn_spread_starts_at"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spreadStartY + 4) };
            Tip(spreadStartLbl, spreadStartTip);
            body.Controls.Add(spreadStartLbl);
            _spawnSpreadStartsNum = new NumericUpDown {
                Minimum = 1, Maximum = 100, Value = 3, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spreadStartLbl), spreadStartY) };
            Tip(_spawnSpreadStartsNum, spreadStartTip);
            body.Controls.Add(_spawnSpreadStartsNum);

            int spawnSpreadY = spreadStartY + rowH;
            string spreadTip = IniDocs.Desc("spawn_spread_pct");
            var spawnSpreadLbl = new Label { Text = IniDocs.Title("spawn_spread_pct"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spawnSpreadY + 4) };
            Tip(spawnSpreadLbl, spreadTip);
            body.Controls.Add(spawnSpreadLbl);
            _spawnSpreadNum = new NumericUpDown {
                Minimum = 0, Maximum = 10000, Value = 0, Increment = 50, Width = 84,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spawnSpreadLbl), spawnSpreadY) };
            Tip(_spawnSpreadNum, spreadTip);
            body.Controls.Add(_spawnSpreadNum);
            var spawnSpreadSuffix = new Label { Text = "% per loop", AutoSize = true, ForeColor = Fg,
                Location = new Point(_spawnSpreadNum.Right + 6, spawnSpreadY + 4) };
            Tip(spawnSpreadSuffix, spreadTip);
            body.Controls.Add(spawnSpreadSuffix);

            int spreadMaxY = spawnSpreadY + rowH;
            string spreadMaxTip = IniDocs.Desc("spawn_spread_max_pct");
            var spreadMaxLbl = new Label { Text = IniDocs.Title("spawn_spread_max_pct"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spreadMaxY + 4) };
            Tip(spreadMaxLbl, spreadMaxTip);
            body.Controls.Add(spreadMaxLbl);
            _spawnSpreadMaxNum = new NumericUpDown {
                Minimum = 0, Maximum = 100000, Value = 0, Increment = 100, Width = 84,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spreadMaxLbl), spreadMaxY) };
            Tip(_spawnSpreadMaxNum, spreadMaxTip);
            body.Controls.Add(_spawnSpreadMaxNum);
            var spreadMaxSuffix = new Label { Text = "% (0 = no cap)", AutoSize = true, ForeColor = Fg,
                Location = new Point(_spawnSpreadMaxNum.Right + 6, spreadMaxY + 4) };
            Tip(spreadMaxSuffix, spreadMaxTip);
            body.Controls.Add(spreadMaxSuffix);

            // (3) DUPLICATE block: stack copies on each enemy.
            int spawnStartY = spreadMaxY + rowH + 6;
            string dupStartTip = IniDocs.Desc("spawn_increase_starts_at");
            var spawnStartLbl = new Label { Text = IniDocs.Title("spawn_increase_starts_at"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spawnStartY + 4) };
            Tip(spawnStartLbl, dupStartTip);
            body.Controls.Add(spawnStartLbl);
            _spawnStartsNum = new NumericUpDown {
                Minimum = 1, Maximum = 100, Value = 3, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spawnStartLbl), spawnStartY) };
            Tip(_spawnStartsNum, dupStartTip);
            body.Controls.Add(_spawnStartsNum);

            int spawnPctY = spawnStartY + rowH;
            string dupTip = IniDocs.Desc("spawn_increase_pct");
            var spawnPctLbl = new Label { Text = IniDocs.Title("spawn_increase_pct"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spawnPctY + 4) };
            Tip(spawnPctLbl, dupTip);
            body.Controls.Add(spawnPctLbl);
            _spawnPctNum = new NumericUpDown {
                Minimum = 0, Maximum = 100000000, Value = 0, Increment = 25, Width = 104,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spawnPctLbl), spawnPctY) };
            Tip(_spawnPctNum, dupTip);
            body.Controls.Add(_spawnPctNum);
            var spawnPctSuffix = new Label { Text = "% per loop", AutoSize = true, ForeColor = Fg,
                Location = new Point(_spawnPctNum.Right + 6, spawnPctY + 4) };
            Tip(spawnPctSuffix, dupTip);
            body.Controls.Add(spawnPctSuffix);

            int spawnMaxY = spawnPctY + rowH;
            string spawnMaxTip = IniDocs.Desc("spawn_increase_max_pct");
            var spawnMaxLbl = new Label { Text = IniDocs.Title("spawn_increase_max_pct"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, spawnMaxY + 4) };
            Tip(spawnMaxLbl, spawnMaxTip);
            body.Controls.Add(spawnMaxLbl);
            _spawnMaxNum = new NumericUpDown {
                Minimum = 0, Maximum = 100000, Value = 0, Increment = 100, Width = 84,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(spawnMaxLbl), spawnMaxY) };
            Tip(_spawnMaxNum, spawnMaxTip);
            body.Controls.Add(_spawnMaxNum);
            var spawnMaxSuffix = new Label { Text = "% (0 = no cap)", AutoSize = true, ForeColor = Fg,
                Location = new Point(_spawnMaxNum.Right + 6, spawnMaxY + 4) };
            Tip(spawnMaxSuffix, spawnMaxTip);
            body.Controls.Add(spawnMaxSuffix);

            // (4) Extra enemy scaling block: beyond-NG+ monster HP/damage.
            int scaleStartY = spawnMaxY + rowH + 6;
            var scaleStartLbl = new Label { Text = IniDocs.Title("scaling_starts_at"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, scaleStartY + 4) };
            string scaleStartTip = IniDocs.Desc("scaling_starts_at");
            Tip(scaleStartLbl, scaleStartTip);
            body.Controls.Add(scaleStartLbl);
            _scalingStartsNum = new NumericUpDown {
                Minimum = 1, Maximum = 100, Value = 3, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(scaleStartLbl), scaleStartY) };
            Tip(_scalingStartsNum, scaleStartTip);
            body.Controls.Add(_scalingStartsNum);

            int harderY = scaleStartY + rowH;
            string harderTip = IniDocs.Desc("loop_scale_pct");
            var harderLbl = new Label { Text = IniDocs.Title("loop_scale_pct"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, harderY + 4) };
            Tip(harderLbl, harderTip);
            body.Controls.Add(harderLbl);
            _harderByNum = new NumericUpDown {
                Minimum = 0, Maximum = 1000, Value = 50, DecimalPlaces = 1, Increment = 5, Width = 72,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(harderLbl), harderY) };
            Tip(_harderByNum, harderTip);
            body.Controls.Add(_harderByNum);
            var harderPctLbl = new Label { Text = "% per tier", AutoSize = true, ForeColor = Fg,
                Location = new Point(_harderByNum.Right + 6, harderY + 4) };
            Tip(harderPctLbl, harderTip);
            body.Controls.Add(harderPctLbl);

            int wispLoopY = harderY + rowH;
            string wispLoopTip = IniDocs.Desc("wisp_damage_per_loop");
            var wispLoopLbl = new Label { Text = IniDocs.Title("wisp_damage_per_loop"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, wispLoopY + 4) };
            Tip(wispLoopLbl, wispLoopTip);
            body.Controls.Add(wispLoopLbl);
            _wispDamagePerLoopNum = new NumericUpDown {
                Minimum = 0, Maximum = 99999, Value = 20, Increment = 10, Width = 84,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(wispLoopLbl), wispLoopY) };
            Tip(_wispDamagePerLoopNum, wispLoopTip);
            body.Controls.Add(_wispDamagePerLoopNum);
            var wispLoopSuffix = new Label { Text = "per loop", AutoSize = true, ForeColor = Fg,
                Location = new Point(_wispDamagePerLoopNum.Right + 6, wispLoopY + 4) };
            Tip(wispLoopSuffix, wispLoopTip);
            body.Controls.Add(wispLoopSuffix);
        }

        // ===== DIFFICULTY ===== (Wisp Curse, fairies, shrines, act length, elites, bosses)
        {
            var body = Section("DIFFICULTY").Body;
            _forceWispCheck = new CheckBox {
                Text = IniDocs.Title("force_wisp_curse"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_forceWispCheck, IniDocs.Desc("force_wisp_curse"));
            body.Controls.Add(_forceWispCheck);

            int wispDmgY = 6 + rowH;
            string wispDmgTip = IniDocs.Desc("wisp_damage");
            var wispDmgLbl = new Label { Text = IniDocs.Title("wisp_damage"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, wispDmgY + 4) };
            Tip(wispDmgLbl, wispDmgTip);
            body.Controls.Add(wispDmgLbl);
            _wispDamageNum = new NumericUpDown {
                Minimum = 0, Maximum = 99999, Value = 5000, Increment = 100, Width = 84,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(wispDmgLbl), wispDmgY) };
            Tip(_wispDamageNum, wispDmgTip);
            body.Controls.Add(_wispDamageNum);

            int fairyY = wispDmgY + rowH + 4;
            var fairyLbl = new Label { Text = IniDocs.Title("fairy_mode"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, fairyY + 4) };
            string fairyTip = IniDocs.Desc("fairy_mode");
            Tip(fairyLbl, fairyTip);
            body.Controls.Add(fairyLbl);
            _fairyCombo = new ComboBox {
                DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat,
                BackColor = Panel, ForeColor = Fg, Width = 240, Location = new Point(After(fairyLbl), fairyY) };
            _fairyCombo.Items.AddRange(new object[] { "Default", "None", "All Levels", "One In First Biome (Classic)" });
            _fairyCombo.SelectedIndex = 0;
            Tip(_fairyCombo, fairyTip);
            body.Controls.Add(_fairyCombo);

            int fairyStackY = fairyY + rowH;
            _fairyStackCheck = new CheckBox {
                Text = IniDocs.Title("fairy_stack_blessing"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, fairyStackY), FlatStyle = FlatStyle.Flat };
            Tip(_fairyStackCheck, IniDocs.Desc("fairy_stack_blessing"));
            body.Controls.Add(_fairyStackCheck);

            int fairyHealY = fairyStackY + rowH;
            string fairyHealTip = IniDocs.Desc("fairy_heal");
            var fairyHealLbl = new Label { Text = IniDocs.Title("fairy_heal"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, fairyHealY + 4) };
            Tip(fairyHealLbl, fairyHealTip);
            body.Controls.Add(fairyHealLbl);
            _fairyHealNum = new NumericUpDown {
                Minimum = 0, Maximum = 1000, Value = 5, Width = 64,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(fairyHealLbl), fairyHealY) };
            Tip(_fairyHealNum, fairyHealTip);
            body.Controls.Add(_fairyHealNum);

            int gentleShrineY = fairyHealY + rowH;
            _gentleShrineCheck = new CheckBox {
                Text = IniDocs.Title("gentle_shrine_break"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, gentleShrineY), FlatStyle = FlatStyle.Flat };
            Tip(_gentleShrineCheck, IniDocs.Desc("gentle_shrine_break"));
            body.Controls.Add(_gentleShrineCheck);

            int stagesY = gentleShrineY + rowH;
            string stagesTip = IniDocs.Desc("stages_per_act");
            var stagesLbl = new Label { Text = IniDocs.Title("stages_per_act"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, stagesY + 4) };
            Tip(stagesLbl, stagesTip);
            body.Controls.Add(stagesLbl);
            _stagesNum = new NumericUpDown {
                Minimum = 1, Maximum = 10, Value = 3, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(stagesLbl), stagesY) };
            Tip(_stagesNum, stagesTip);
            body.Controls.Add(_stagesNum);

            int eliteY = stagesY + rowH;
            _allEliteCheck = new CheckBox {
                Text = IniDocs.Title("all_elite_enemies"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, eliteY), FlatStyle = FlatStyle.Flat };
            Tip(_allEliteCheck, IniDocs.Desc("all_elite_enemies"));
            body.Controls.Add(_allEliteCheck);

            int newElitesY = eliteY + rowH;
            _newElitesCheck = new CheckBox {
                Text = IniDocs.Title("new_elites"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, newElitesY), FlatStyle = FlatStyle.Flat };
            Tip(_newElitesCheck, IniDocs.Desc("new_elites"));
            body.Controls.Add(_newElitesCheck);

            int bossesY = newElitesY + rowH;
            string bossesTip = IniDocs.Desc("bosses_per_act");
            var bossesLbl = new Label { Text = IniDocs.Title("bosses_per_act"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, bossesY + 4) };
            Tip(bossesLbl, bossesTip);
            body.Controls.Add(bossesLbl);
            _bossesNum = new NumericUpDown {
                Minimum = 1, Maximum = 10, Value = 1, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(bossesLbl), bossesY) };
            Tip(_bossesNum, bossesTip);
            body.Controls.Add(_bossesNum);

            int keysY = bossesY + rowH;
            string keysTip = IniDocs.Desc("keys_per_level");
            var keysLbl = new Label { Text = IniDocs.Title("keys_per_level"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, keysY + 4) };
            Tip(keysLbl, keysTip);
            body.Controls.Add(keysLbl);
            _keysNum = new NumericUpDown {
                Minimum = 0, Maximum = 10, Value = 1, Width = 56,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(keysLbl), keysY) };
            Tip(_keysNum, keysTip);
            body.Controls.Add(_keysNum);
        }

        // ===== GAME MODE ===== (everything that is not looping or difficulty)
        {
            var body = Section("GAME MODE").Body;
            int cursedBombY = 6;
            _cursedBombCheck = new CheckBox {
                Text = IniDocs.Title("god_cursed_bomb"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, cursedBombY), FlatStyle = FlatStyle.Flat };
            Tip(_cursedBombCheck, IniDocs.Desc("god_cursed_bomb"));
            body.Controls.Add(_cursedBombCheck);

            int fixThorY = cursedBombY + rowH;
            _fixThorCheck = new CheckBox {
                Text = IniDocs.Title("fix_thor_hammer"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, fixThorY), FlatStyle = FlatStyle.Flat };
            Tip(_fixThorCheck, IniDocs.Desc("fix_thor_hammer"));
            body.Controls.Add(_fixThorCheck);

            int randWeaponY = fixThorY + rowH;
            _randWeaponCheck = new CheckBox {
                Text = IniDocs.Title("random_match_weapon"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, randWeaponY), FlatStyle = FlatStyle.Flat };
            Tip(_randWeaponCheck, IniDocs.Desc("random_match_weapon"));
            body.Controls.Add(_randWeaponCheck);

            int noTreeY = randWeaponY + rowH;
            _randNoTreeCheck = new CheckBox {
                Text = IniDocs.Title("random_no_tree_default"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, noTreeY), FlatStyle = FlatStyle.Flat };
            Tip(_randNoTreeCheck, IniDocs.Desc("random_no_tree_default"));
            body.Controls.Add(_randNoTreeCheck);

            int archeryY = noTreeY + rowH;
            _randArcheryCheck = new CheckBox {
                Text = IniDocs.Title("random_archery_bow"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, archeryY), FlatStyle = FlatStyle.Flat };
            Tip(_randArcheryCheck, IniDocs.Desc("random_archery_bow"));
            body.Controls.Add(_randArcheryCheck);

            int wandZeroY = archeryY + rowH;
            _mageWandZeroCheck = new CheckBox {
                Text = IniDocs.Title("wand_zero_charges"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, wandZeroY), FlatStyle = FlatStyle.Flat };
            Tip(_mageWandZeroCheck, IniDocs.Desc("wand_zero_charges"));
            body.Controls.Add(_mageWandZeroCheck);

            int randHealthY = wandZeroY + rowH;
            _randHealthCheck = new CheckBox {
                Text = IniDocs.Title("random_health"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, randHealthY), FlatStyle = FlatStyle.Flat };
            Tip(_randHealthCheck, IniDocs.Desc("random_health"));
            body.Controls.Add(_randHealthCheck);

            int randWoodsY = randHealthY + rowH;
            _randWoodsmanCheck = new CheckBox {
                Text = IniDocs.Title("random_woodsman_trees"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, randWoodsY), FlatStyle = FlatStyle.Flat };
            Tip(_randWoodsmanCheck, IniDocs.Desc("random_woodsman_trees"));
            body.Controls.Add(_randWoodsmanCheck);

            int randTreeY = randWoodsY + rowH;
            string randTreeTip = IniDocs.Desc("random_tree_count");
            var randTreeLbl = new Label { Text = IniDocs.Title("random_tree_count"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, randTreeY + 4) };
            Tip(randTreeLbl, randTreeTip);
            body.Controls.Add(randTreeLbl);
            _randTreeCountNum = new NumericUpDown {
                Minimum = 0, Maximum = 16, Value = 4, Width = 64,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(randTreeLbl), randTreeY) };
            Tip(_randTreeCountNum, randTreeTip);
            body.Controls.Add(_randTreeCountNum);

            int maxBgY = randTreeY + rowH;
            string maxBgTip = IniDocs.Desc("max_backgrounds");
            var maxBgLbl = new Label { Text = IniDocs.Title("max_backgrounds"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, maxBgY + 4) };
            Tip(maxBgLbl, maxBgTip);
            body.Controls.Add(maxBgLbl);
            _maxBgNum = new NumericUpDown {
                Minimum = 0, Maximum = 255, Value = 1, Width = 64,
                BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
                Location = new Point(After(maxBgLbl), maxBgY) };
            Tip(_maxBgNum, maxBgTip);
            body.Controls.Add(_maxBgNum);

            int modContentY = maxBgY + rowH;
            foreach (var (_, key) in ModContentKeys)
            {
                var cb = new CheckBox { Text = IniDocs.Title(key), AutoSize = true, ForeColor = Fg,
                    Location = new Point(x0, modContentY), FlatStyle = FlatStyle.Flat };
                Tip(cb, IniDocs.Desc(key));
                body.Controls.Add(cb);
                _modContentChecks[key] = cb;
                modContentY += rowH;
            }
        }

        // ===== RANDOM BACKGROUND POOL ===== (two columns, like the spell pool)
        {
            var body = Section("RANDOM BACKGROUND POOL  (LOCAL)").Body;
            var intro = new Label { Text = "Each player chooses which backgrounds their Random characters can roll.", AutoSize = true,
                ForeColor = Muted, Location = new Point(x0, 6) };
            body.Controls.Add(intro);
            int y0 = 32, colW = 300, rh = 28, rows = (RandomBgKeys.Length + 1) / 2;
            for (int i = 0; i < RandomBgKeys.Length; i++)
            {
                var key = RandomBgKeys[i];
                var cb = new CheckBox { Text = IniDocs.Title(key), AutoSize = true, ForeColor = Fg, FlatStyle = FlatStyle.Flat,
                    Location = new Point(x0 + (i / rows) * colW, y0 + (i % rows) * rh), Checked = true };
                Tip(cb, IniDocs.Desc(key));
                body.Controls.Add(cb);
                _randomBgChecks[key] = cb;
            }
        }

        // ===== MULTIPLAYER ===== (HOST ONLY, except host_settings_sync which both need). The portal fixes
        // (portal_coop, portal_two_way) are always on and deliberately have no checkboxes.
        {
            var body = Section("MULTIPLAYER").Body;
            _midgameSpecCheck = new CheckBox {
                Text = IniDocs.Title("allow_midgame_spectators"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_midgameSpecCheck, IniDocs.Desc("allow_midgame_spectators"));
            body.Controls.Add(_midgameSpecCheck);

            _lobbyJoinableCheck = new CheckBox {
                Text = IniDocs.Title("keep_lobby_joinable"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6 + rowH), FlatStyle = FlatStyle.Flat };
            Tip(_lobbyJoinableCheck, IniDocs.Desc("keep_lobby_joinable"));
            body.Controls.Add(_lobbyJoinableCheck);

            _hostSyncCheck = new CheckBox {
                Text = IniDocs.Title("host_settings_sync"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6 + rowH * 2), FlatStyle = FlatStyle.Flat };
            Tip(_hostSyncCheck, IniDocs.Desc("host_settings_sync"));
            body.Controls.Add(_hostSyncCheck);
        }

        // ===== COSMETIC ===== (only changes what you see, each player's own choice)
        {
            var body = Section("COSMETIC").Body;
            _clearTileArtCheck = new CheckBox {
                Text = IniDocs.Title("clear_broken_tile_art"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_clearTileArtCheck, IniDocs.Desc("clear_broken_tile_art"));
            body.Controls.Add(_clearTileArtCheck);
            _uniqueBooksCheck = new CheckBox {
                Text = IniDocs.Title("unique_spell_books"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6 + rowH), FlatStyle = FlatStyle.Flat };
            Tip(_uniqueBooksCheck, IniDocs.Desc("unique_spell_books"));
            body.Controls.Add(_uniqueBooksCheck);
        }

        // ===== MAGE =====
        {
            var body = Section("MAGE  (HOST OVERRIDES ALL MAGES)").Body;
            _mageWandTreeCheck = new CheckBox {
                Text = IniDocs.Title("wand_skill_tree"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_mageWandTreeCheck, IniDocs.Desc("wand_skill_tree"));
            body.Controls.Add(_mageWandTreeCheck);
            _mageRandomWandCheck = new CheckBox {
                Text = IniDocs.Title("random_wand_weapon"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6 + rowH), FlatStyle = FlatStyle.Flat };
            Tip(_mageRandomWandCheck, IniDocs.Desc("random_wand_weapon"));
            body.Controls.Add(_mageRandomWandCheck);
            _mageKeepEnchCheck = new CheckBox {
                Text = IniDocs.Title("keep_enchants_at_campfire"), AutoSize = true, ForeColor = Fg,
                Location = new Point(x0, 6 + rowH * 2), FlatStyle = FlatStyle.Flat };
            Tip(_mageKeepEnchCheck, IniDocs.Desc("keep_enchants_at_campfire"));
            body.Controls.Add(_mageKeepEnchCheck);
        }

        // ===== CHALLENGES ===== (restriction rules, two columns)
        {
            var body = Section("CHALLENGES").Body;
            var intro = new Label { Text = "Restriction rules for challenge runs. Mix and match.", AutoSize = true,
                ForeColor = Muted, Location = new Point(x0, 6) };
            body.Controls.Add(intro);
            int y0 = 32, colW = 300, rh = 28, rows = (ChallengeRuleKeys.Length + 1) / 2;
            for (int i = 0; i < ChallengeRuleKeys.Length; i++)
            {
                var key = ChallengeRuleKeys[i];
                var cb = new CheckBox { Text = IniDocs.Title(key), AutoSize = true, ForeColor = Fg, FlatStyle = FlatStyle.Flat,
                    Location = new Point(x0 + (i / rows) * colW, y0 + (i % rows) * rh) };
                Tip(cb, IniDocs.Desc(key));
                body.Controls.Add(cb);
                _challengeChecks[key] = cb;
            }
        }

        // ===== DEBUG ===== (F11 warp enable + target dropdown, dropdown hidden until Debug is on)
        {
            var body = Section("DEBUG").Body;
            _debugCheck = new CheckBox {
                Text = IniDocs.Title("test_warp"), AutoSize = true, ForeColor = Warn,
                Location = new Point(x0, 6), FlatStyle = FlatStyle.Flat };
            Tip(_debugCheck, IniDocs.Desc("test_warp"));
            body.Controls.Add(_debugCheck);

            int warpY = 6 + rowH + 4;
            _warpLabel = new Label { Text = IniDocs.Title("warp_floor"), AutoSize = true, ForeColor = Fg,
                Location = new Point(subX, warpY + 4), Visible = false };
            string warpTip = IniDocs.Desc("warp_floor");
            Tip(_warpLabel, warpTip);
            body.Controls.Add(_warpLabel);
            _warpCombo = new ComboBox {
                DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat,
                BackColor = Panel, ForeColor = Fg, Width = 160, Location = new Point(After(_warpLabel), warpY), Visible = false };
            _warpCombo.Items.AddRange(LevelNames());
            _warpCombo.SelectedIndex = 0;
            Tip(_warpCombo, warpTip);
            body.Controls.Add(_warpCombo);

            _debugCheck.CheckedChanged += (_, _) => _layoutDebug();

            // Start kit for testing: applies to each new character. Labels are set here (the ini key
            // start_skill_points is a number; the checkbox writes 20 or 0).
            int ky = warpY + rowH + 4;
            CheckBox Kit(string text, string key) {
                var cb = new CheckBox { Text = text, AutoSize = true, ForeColor = Warn,
                    Location = new Point(x0, ky), FlatStyle = FlatStyle.Flat };
                Tip(cb, IniDocs.Desc(key));
                body.Controls.Add(cb);
                ky += rowH;
                return cb;
            }
            _startPointsCheck  = Kit("Start with 20 skill points", "start_skill_points");
            _startRegensCheck  = Kit("Start with 999 regens", "start_regens");
            _startBooksCheck   = Kit("Start with 1 of each spellbook", "start_all_spellbooks");
            _sayRollCheck      = Kit(IniDocs.Title("say_random_roll"), "say_random_roll");
            _sayRollStartCheck = Kit(IniDocs.Title("say_random_roll_start"), "say_random_roll_start");
            var kitLbl = new Label { Text = "Start with 1 of each:", AutoSize = true, ForeColor = Warn,
                Location = new Point(x0, ky + 4) };
            body.Controls.Add(kitLbl);
            ky += rowH;
            for (int i = 0; i < WeaponKitCats.Length; i++)     // 2 columns
            {
                var (cat, label) = WeaponKitCats[i];
                var cb = new CheckBox { Text = label, AutoSize = true, ForeColor = Fg, FlatStyle = FlatStyle.Flat,
                    Location = new Point(subX + (i % 2) * 190, ky + (i / 2) * rowH) };
                Tip(cb, IniDocs.Desc("start_weapons_" + cat));
                body.Controls.Add(cb);
                _weaponKitChecks[cat] = cb;
            }

            // The warp row sits just under Debug, and the kit just under that row (or under Debug while the
            // row is hidden). Placed from the controls' current positions, not saved ones, because ScaleLayout
            // moves everything after this runs (saved positions would be unscaled and land under the warp row).
            var kit = new List<Control>();
            foreach (Control c in body.Controls)
                if (c != _debugCheck && c != _warpLabel && c != _warpCombo) kit.Add(c);
            _layoutDebug = () => {
                bool on = _debugCheck.Checked;
                _warpLabel.Visible = _warpCombo.Visible = on;
                int step = _startRegensCheck.Top - _startPointsCheck.Top;     // one row, as scaled now
                _warpCombo.Top = _debugCheck.Top + step;
                _warpLabel.Top = _warpCombo.Top + (_warpCombo.Height - _warpLabel.Height) / 2;
                int first = int.MaxValue;
                foreach (var c in kit) first = Math.Min(first, c.Top);
                int delta = (on ? _warpCombo.Top : _debugCheck.Top) + step - first;
                foreach (var c in kit) c.Top += delta;
            };
            _layoutDebug();
        }

        root.Controls.Add(flow, 0, 1);

        // ---- debug cheats banner ----
        // The F11 warp, the start kit and the lobby Random roll message disable challenges for the run (the game shows them, but doesn't
        // record them), so say so while any of them is ticked.
        _cheatBanner = new Label {
            Text = "Debug cheats enabled: challenges are disabled", AutoSize = true, Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleCenter, Font = new Font("Segoe UI Semibold", 9f),
            ForeColor = Color.FromArgb(0xFF, 0xD8, 0xD0), BackColor = Color.FromArgb(0x7A, 0x24, 0x20),
            Padding = new Padding(0, 6, 0, 6), Margin = new Padding(18, 6, 18, 0), Visible = false };
        root.Controls.Add(_cheatBanner, 0, 2);
        var cheatChecks = new List<CheckBox> { _debugCheck, _startPointsCheck, _startRegensCheck, _startBooksCheck, _cursedBombCheck, _sayRollCheck };
        cheatChecks.AddRange(_weaponKitChecks.Values);
        // The unlimited bombs are part of the Have a Blast challenge, so with only bombs doing damage they're no cheat.
        var bombsOnly = _challengeChecks["bombs_only_damage"];
        void UpdateCheatBanner() => _cheatBanner.Visible = cheatChecks.Exists(c => c.Checked && !(c == _cursedBombCheck && bombsOnly.Checked));
        bombsOnly.CheckedChanged += (_, _) => UpdateCheatBanner();
        foreach (var c in cheatChecks) c.CheckedChanged += (_, _) => UpdateCheatBanner();
        UpdateCheatBanner();

        // ---- host settings banner ----
        // While the game is in a modded host's lobby it plays with the host's settings, and the sections
        // show those (see ApplySyncState). Saving is off then, so the host's values never land in the ini.
        // In an unmodded host's lobby the same banner says the mod is off (see ShowSyncState).
        _syncBanner = new Label {
            Text = SyncBannerText,
            AutoSize = true, Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleCenter, Font = new Font("Segoe UI Semibold", 9f),
            ForeColor = Color.FromArgb(0xD8, 0xF5, 0xE4), BackColor = Color.FromArgb(0x1F, 0x5C, 0x3D),
            Padding = new Padding(0, 6, 0, 6), Margin = new Padding(18, 6, 18, 0), Visible = false };
        root.Controls.Add(_syncBanner, 0, 3);

        // ---- challenge settings banner ----
        // The game's Challenges page can put the player's settings aside and use the ones the challenges need.
        // Its "Return Your Settings" button is here too, and the X that deletes them and keeps the ones in use.
        _chalBanner = new TableLayoutPanel {
            AutoSize = true, Dock = DockStyle.Fill, ColumnCount = 3, RowCount = 1, BackColor = Color.FromArgb(0x1F, 0x5C, 0x3D),
            Padding = new Padding(10, 4, 10, 4), Margin = new Padding(18, 6, 18, 0), Visible = false };
        _chalBanner.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        _chalBanner.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        _chalBanner.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        _chalBanner.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        _chalBanner.Controls.Add(new Label {
            Text = "Challenge settings are on. Your own settings are saved.", AutoSize = true, Anchor = AnchorStyles.Left,
            Font = new Font("Segoe UI Semibold", 9f), ForeColor = Color.FromArgb(0xD8, 0xF5, 0xE4) }, 0, 0);
        var btnReturn = MakeButton("Return Your Settings", 0, 0, 170, secondary: true);
        btnReturn.Anchor = AnchorStyles.Right;
        btnReturn.Click += (_, _) => ReturnYourSettings();
        _chalBanner.Controls.Add(btnReturn, 1, 0);
        var btnKeep = MakeButton("X", 0, 0, 34, secondary: true);
        btnKeep.Anchor = AnchorStyles.Right;
        btnKeep.Click += (_, _) => KeepCurrentSettings();
        Tip(btnKeep, "Delete your saved settings and keep the ones in use now.");
        _chalBanner.Controls.Add(btnKeep, 2, 0);
        root.Controls.Add(_chalBanner, 0, 4);

        // ---- footer ----
        var footer = new Panel { Dock = DockStyle.Fill };
        _btnSave      = MakeButton("Update Settings", 18, 12, 170);
        _btnInstall   = MakeButton("Install", 198, 12, 150, secondary: true);
        _btnUninstall = MakeButton("Uninstall", 358, 12, 130, secondary: true);
        var openFolder = MakeButton("Open folder", 498, 12, 130, secondary: true);
        var btnReset  = MakeButton("Reset to Defaults", 18, 52, 190, secondary: true);
        _dirtyLbl = new Label { AutoSize = true, ForeColor = Warn, Visible = false,
            Font = new Font("Segoe UI Semibold", 9f), Location = new Point(222, 60) };
        _status = new Label { AutoSize = true, ForeColor = Muted, Location = new Point(20, 96), MaximumSize = new Size(620, 0) };
        _btnInstall.Click   += (_, _) => DoInstall();
        _btnSave.Click      += (_, _) => DoSave();
        _btnUninstall.Click += (_, _) => DoUninstall();
        btnReset.Click      += (_, _) => ResetToDefaults();
        openFolder.Click    += (_, _) => { if (_inst != null) try { System.Diagnostics.Process.Start("explorer.exe", _inst.GameDir); } catch { } };
        footer.Controls.AddRange(new Control[] { _btnInstall, _btnSave, _btnUninstall, openFolder, btnReset, _dirtyLbl, _status });
        root.Controls.Add(footer, 0, 5);

        Controls.Add(root);
        StyleChecks(this);         // visible check boxes on the dark background
        WireDirtyTracking(this);   // any input change flips the "unsaved changes" warning on
    }

    // Reset every control to the shipped default (the value written next to its key in the bundled
    // vultramod.ini, via IniDocs). Leaves the change "unsaved" so the user clicks Update/Install to apply.
    void ResetToDefaults()
    {
        _loading = true;   // suppress per-change dirty churn while we set everything
        foreach (var (k, cb) in _checks) cb.Checked = IniDocs.BoolValue(k, ((Spell)cb.Tag!).Default);
        _wispCheck.Checked = false;
        _loopCheck.Checked = IniDocs.BoolValue("new_game_plus");
        _startDiffNum.Value = ClampNum(IniDocs.IntValue("start_difficulty", 2), _startDiffNum);
        _loopStartCombo.SelectedIndex = Math.Clamp(IniDocs.IntValue("loop_start_floor", 0), 0, _loopStartCombo.Items.Count - 1);
        foreach (var (k, cb) in _loopOptChecks) cb.Checked = IniDocs.BoolValue(k);
        foreach (var (k, cb) in _challengeChecks) cb.Checked = IniDocs.BoolValue(k);
        foreach (var (k, cb) in _randomBgChecks) cb.Checked = IniDocs.BoolValue(k, true);
        foreach (var (k, cb) in _modContentChecks) cb.Checked = IniDocs.BoolValue(k, true);
        _spawnSpreadStartsNum.Value = ClampNum(IniDocs.IntValue("spawn_spread_starts_at", 3), _spawnSpreadStartsNum);
        _spawnSpreadNum.Value = ClampNum(IniDocs.IntValue("spawn_spread_pct", 0), _spawnSpreadNum);
        _spawnSpreadMaxNum.Value = ClampNum(IniDocs.IntValue("spawn_spread_max_pct", 0), _spawnSpreadMaxNum);
        _spawnStartsNum.Value = ClampNum(IniDocs.IntValue("spawn_increase_starts_at", 3), _spawnStartsNum);
        _spawnPctNum.Value = ClampNum(IniDocs.IntValue("spawn_increase_pct", 0), _spawnPctNum);
        _spawnMaxNum.Value = ClampNum(IniDocs.IntValue("spawn_increase_max_pct", 0), _spawnMaxNum);
        _scalingStartsNum.Value = ClampNum(IniDocs.IntValue("scaling_starts_at", 3), _scalingStartsNum);
        _harderByNum.Value = (decimal)Math.Clamp(IniDocs.DoubleValue("loop_scale_pct", 50), (double)_harderByNum.Minimum, (double)_harderByNum.Maximum);
        _forceWispCheck.Checked = IniDocs.BoolValue("force_wisp_curse");
        _wispDamageNum.Value = ClampNum(IniDocs.IntValue("wisp_damage", 5000), _wispDamageNum);
        _wispDamagePerLoopNum.Value = ClampNum(IniDocs.IntValue("wisp_damage_per_loop", 20), _wispDamagePerLoopNum);
        _fairyCombo.SelectedIndex = Math.Clamp(IniDocs.IntValue("fairy_mode", 0), 0, _fairyCombo.Items.Count - 1);
        _fairyStackCheck.Checked = IniDocs.BoolValue("fairy_stack_blessing");
        _fairyHealNum.Value = ClampNum(IniDocs.IntValue("fairy_heal", 5), _fairyHealNum);
        _cursedBombCheck.Checked = IniDocs.BoolValue("god_cursed_bomb");
        _fixThorCheck.Checked = IniDocs.BoolValue("fix_thor_hammer", true);
        _clearTileArtCheck.Checked = IniDocs.BoolValue("clear_broken_tile_art");
        _uniqueBooksCheck.Checked = IniDocs.BoolValue("unique_spell_books", true);
        _gentleShrineCheck.Checked = IniDocs.BoolValue("gentle_shrine_break");
        _stagesNum.Value = ClampNum(IniDocs.IntValue("stages_per_act", 3), _stagesNum);
        _allEliteCheck.Checked = IniDocs.BoolValue("all_elite_enemies");
        _newElitesCheck.Checked = IniDocs.BoolValue("new_elites");
        _bossesNum.Value = ClampNum(IniDocs.IntValue("bosses_per_act", 1), _bossesNum);
        _keysNum.Value = ClampNum(IniDocs.IntValue("keys_per_level", 1), _keysNum);
        _randWeaponCheck.Checked = IniDocs.BoolValue("random_match_weapon");
        _randNoTreeCheck.Checked = IniDocs.BoolValue("random_no_tree_default");
        _randArcheryCheck.Checked = IniDocs.BoolValue("random_archery_bow");
        _mageWandZeroCheck.Checked = IniDocs.BoolValue("wand_zero_charges");
        _randHealthCheck.Checked = IniDocs.BoolValue("random_health");
        _randWoodsmanCheck.Checked = IniDocs.BoolValue("random_woodsman_trees");
        _randTreeCountNum.Value = ClampNum(IniDocs.IntValue("random_tree_count", 4), _randTreeCountNum);
        _maxBgNum.Value = ClampNum(IniDocs.IntValue("max_backgrounds", 1), _maxBgNum);
        _midgameSpecCheck.Checked = IniDocs.BoolValue("allow_midgame_spectators");
        _lobbyJoinableCheck.Checked = IniDocs.BoolValue("keep_lobby_joinable");
        _hostSyncCheck.Checked = IniDocs.BoolValue("host_settings_sync", true);
        _mageWandTreeCheck.Checked = IniDocs.BoolValue("wand_skill_tree");
        _mageRandomWandCheck.Checked = IniDocs.BoolValue("random_wand_weapon");
        _mageKeepEnchCheck.Checked = IniDocs.BoolValue("keep_enchants_at_campfire");
        _debugCheck.Checked = IniDocs.BoolValue("test_warp");
        _startPointsCheck.Checked = IniDocs.IntValue("start_skill_points") > 0;
        _startRegensCheck.Checked = IniDocs.BoolValue("start_regens");
        _startBooksCheck.Checked = IniDocs.BoolValue("start_all_spellbooks");
        _sayRollCheck.Checked = IniDocs.BoolValue("say_random_roll");
        _sayRollStartCheck.Checked = IniDocs.BoolValue("say_random_roll_start");
        foreach (var (cat, cb) in _weaponKitChecks) cb.Checked = IniDocs.BoolValue("start_weapons_" + cat);
        _warpCombo.SelectedIndex = Math.Clamp(IniDocs.IntValue("warp_floor", 0), 0, _warpCombo.Items.Count - 1);
        _layoutDebug();
        _loading = false;
        UpdateDirty();
        SetStatus("Reset to defaults. Click Update Settings / Install to apply.", Muted);
    }

    static decimal ClampNum(int v, NumericUpDown n) => Math.Clamp(v, (int)n.Minimum, (int)n.Maximum);

    // Set a tooltip, word-wrapped with real line breaks so it shows as a tidy block instead of one
    // huge line. (Native tooltips position themselves correctly; owner-draw resizing does not.)
    void Tip(Control c, string text) => _tip.SetToolTip(c, Wrap(text, 56));
    static string Wrap(string text, int maxChars)
    {
        var sb = new System.Text.StringBuilder();
        int lineLen = 0;
        foreach (var word in text.Split(' '))
        {
            if (lineLen > 0 && lineLen + 1 + word.Length > maxChars) { sb.Append("\r\n"); lineLen = 0; }
            else if (lineLen > 0) { sb.Append(' '); lineLen++; }
            sb.Append(word);
            lineLen += word.Length;
        }
        return sb.ToString();
    }

    CheckBox MakeCheck(Spell sp, int x, int y)
    {
        var cb = new CheckBox {
            Text = IniDocs.Title(sp.Key), Tag = sp, AutoSize = true, ForeColor = Fg,
            Location = new Point(x, y), FlatStyle = FlatStyle.Flat, Checked = sp.Default };
        Tip(cb, IniDocs.Desc(sp.Key));
        _checks[sp.Key] = cb;
        return cb;
    }

    Button MakeButton(string t, int x, int y, int w, bool secondary = false)
    {
        var b = new Button {
            Text = t, Location = new Point(x, y), Size = new Size(w, 34),
            FlatStyle = FlatStyle.Flat, ForeColor = Color.White,
            BackColor = secondary ? Panel : Accent, Cursor = Cursors.Hand };
        b.FlatAppearance.BorderColor = secondary ? Color.FromArgb(0x44, 0x44, 0x52) : Accent;
        b.FlatAppearance.MouseOverBackColor = secondary ? Color.FromArgb(0x35, 0x35, 0x42) : Accent2;
        return b;
    }

    // ---- logic ----
    void Detect()
    {
        var dir = SteamLocator.FindVagante();
        if (dir != null) SetGame(dir);
        else { _pathBox.Text = "(not found - click Browse…)"; SetStatus("Couldn't auto-detect Vagante. Use Browse to point at the game folder.", Warn); RefreshButtons(); }
    }

    void SetGame(string dir)
    {
        _inst = new ModInstaller(dir);
        _pathBox.Text = dir;
        WatchSyncFile(dir);
        _synced = _inst.ReadFromSynced = _inst.HostSynced;
        _chalOn = _inst.ChallengeSettingsOn;
        LoadFromIni();
        ShowSyncState();
    }

    // The game writes vultra_synced.ini as it takes a host's settings and deletes it as it leaves the lobby.
    // vultra_your_settings.ini comes and goes with the challenges' settings (see ApplySyncState).
    // A change starts a short wait (the game writes the file one key at a time), then ApplySyncState.
    void WatchSyncFile(string dir)
    {
        _syncWatch?.Dispose();
        _syncWatch = null;
        try
        {
            _syncWatch = new FileSystemWatcher(dir) {
                NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite, SynchronizingObject = this };
            _syncWatch.Filters.Add("vultra_synced.ini");
            _syncWatch.Filters.Add("vultra_your_settings.ini");
            _syncWatch.Filters.Add("vultramod.ini");
            FileSystemEventHandler h = (_, _) => { _syncDebounce.Stop(); _syncDebounce.Start(); };
            _syncWatch.Created += h; _syncWatch.Changed += h; _syncWatch.Deleted += h;
            _syncWatch.Renamed += (_, _) => { _syncDebounce.Stop(); _syncDebounce.Start(); };
            _syncWatch.EnableRaisingEvents = true;
        }
        catch { _syncWatch = null; }
        if (_syncDebounce.Tag == null)
        {
            _syncDebounce.Tag = true;
            _syncDebounce.Tick += (_, _) => { _syncDebounce.Stop(); ApplySyncState(); };
            _syncGamePoll.Tick += (_, _) => { if (_inst != null && !ModInstaller.IsGameRunning) ApplySyncState(); };
        }
    }

    // Show the host's settings while they apply, and the ini's again once they don't. A file the game is still
    // writing can't be read yet: try again shortly.
    void ApplySyncState()
    {
        if (_inst == null) return;
        bool now = _inst.HostSynced;
        // The Challenges page changed vultramod.ini: it put the player's settings aside or back, or put right ones
        // that were changed since. Our own saves leave the stamp matching.
        bool chal = _inst.ChallengeSettingsOn;
        bool chalChanged = chal != _chalOn || (chal && _inst.IniStamp != _iniStamp);
        if (!now && !_synced && !chalChanged) return;
        _chalOn = chal;
        _synced = _inst.ReadFromSynced = now;
        try { LoadFromIni(); ShowSyncState(); }
        catch (IOException) { _loading = false; _syncDebounce.Start(); }
    }

    void ShowSyncState()
    {
        bool noMod = _synced && _inst!.HostWithoutMod;
        _syncBanner.Text = noMod ? NoModBannerText : SyncBannerText;
        _syncBanner.ForeColor = noMod ? Color.FromArgb(0xFF, 0xEC, 0xC8) : Color.FromArgb(0xD8, 0xF5, 0xE4);
        _syncBanner.BackColor = noMod ? Color.FromArgb(0x6E, 0x4A, 0x14) : Color.FromArgb(0x1F, 0x5C, 0x3D);
        _syncBanner.Visible = _synced;
        _chalBanner.Visible = _chalOn;
        _syncGamePoll.Enabled = _synced;
        RefreshButtons();
        if (noMod) SetStatus("The host doesn't have the mod. Your settings come back, and saving is on again, when you leave.", Ok);
        else if (_synced) SetStatus("Playing with the host's settings. Saving is off until you leave their lobby.", Ok);
    }

    void ReturnYourSettings()
    {
        if (_inst == null) return;
        try
        {
            if (_inst.ChallengeSettingsOn) _inst.ReturnYourSettings();   // not there: the game just did it
            _chalOn = false;
            LoadFromIni();
            ShowSyncState();
            if (!_synced) SetStatus("Your settings are back.", Ok);
        }
        catch (Exception ex) { _loading = false; SetStatus("Couldn't return your settings: " + ex.Message, Warn); }
    }

    void KeepCurrentSettings()
    {
        if (_inst == null) return;
        try
        {
            _inst.KeepCurrentSettings();
            _chalOn = false;
            ShowSyncState();
            if (!_synced) SetStatus("Your saved settings were deleted. The current ones are kept.", Ok);
        }
        catch (Exception ex) { SetStatus("Couldn't delete your saved settings: " + ex.Message, Warn); }
    }

    // Push the ini's values (or the host's, while synced) into the UI.
    void LoadFromIni()
    {
        if (_inst == null) return;
        _loading = true;
        var pool = _inst.ReadPool();
        foreach (var (k, cb) in _checks) cb.Checked = pool.TryGetValue(k, out var v) ? v : ((Spell)cb.Tag!).Default;
        // Wisp Curse selectable background is hidden and forced off; never restore it from the ini.
        _wispCheck.Checked = false;
        _loopCheck.Checked = _inst.ReadLoop();
        _startDiffNum.Value = Math.Clamp(_inst.ReadStartDifficulty(), (int)_startDiffNum.Minimum, (int)_startDiffNum.Maximum);
        _forceWispCheck.Checked = _inst.ReadForceWispCurse();
        _wispDamageNum.Value = ClampNum(_inst.ReadWispDamage(), _wispDamageNum);
        _wispDamagePerLoopNum.Value = ClampNum(_inst.ReadWispDamagePerLoop(), _wispDamagePerLoopNum);
        _fairyCombo.SelectedIndex = Math.Clamp(_inst.ReadFairyMode(), 0, _fairyCombo.Items.Count - 1);
        _fairyStackCheck.Checked = _inst.ReadFairyStack();
        _fairyHealNum.Value = Math.Clamp(_inst.ReadFairyHeal(), (int)_fairyHealNum.Minimum, (int)_fairyHealNum.Maximum);
        _mageWandTreeCheck.Checked = _inst.ReadMageWandTree();
        _mageRandomWandCheck.Checked = _inst.ReadMageRandomWand();
        _mageWandZeroCheck.Checked = _inst.ReadMageWandZero();
        _mageKeepEnchCheck.Checked = _inst.ReadMageKeepEnchants();
        _loopStartCombo.SelectedIndex = Math.Clamp(_inst.ReadLoopStartFloor(), 0, _loopStartCombo.Items.Count - 1);
        foreach (var (k, cb) in _loopOptChecks) cb.Checked = _inst.ReadLoopOption(k);
        foreach (var (k, cb) in _challengeChecks) cb.Checked = _inst.ReadBool("challenges", k);
        foreach (var (k, cb) in _randomBgChecks) cb.Checked = _inst.ReadBool("random_backgrounds", k);
        foreach (var (sec, k) in ModContentKeys) _modContentChecks[k].Checked = _inst.ReadBool(sec, k);
        _scalingStartsNum.Value = Math.Clamp(_inst.ReadScalingStartsAt(), (int)_scalingStartsNum.Minimum, (int)_scalingStartsNum.Maximum);
        _harderByNum.Value = (decimal)Math.Clamp(_inst.ReadHarderByPct(), (double)_harderByNum.Minimum, (double)_harderByNum.Maximum);
        _spawnStartsNum.Value = Math.Clamp(_inst.ReadSpawnIncreaseStartsAt(), (int)_spawnStartsNum.Minimum, (int)_spawnStartsNum.Maximum);
        _spawnPctNum.Value = Math.Clamp(_inst.ReadSpawnIncreasePct(), (int)_spawnPctNum.Minimum, (int)_spawnPctNum.Maximum);
        _spawnMaxNum.Value = Math.Clamp(_inst.ReadSpawnIncreaseMaxPct(), (int)_spawnMaxNum.Minimum, (int)_spawnMaxNum.Maximum);
        _spawnSpreadNum.Value = Math.Clamp(_inst.ReadSpawnSpreadPct(), (int)_spawnSpreadNum.Minimum, (int)_spawnSpreadNum.Maximum);
        _spawnSpreadStartsNum.Value = Math.Clamp(_inst.ReadSpawnSpreadStartsAt(), (int)_spawnSpreadStartsNum.Minimum, (int)_spawnSpreadStartsNum.Maximum);
        _spawnSpreadMaxNum.Value = Math.Clamp(_inst.ReadSpawnSpreadMaxPct(), (int)_spawnSpreadMaxNum.Minimum, (int)_spawnSpreadMaxNum.Maximum);
        _cursedBombCheck.Checked = _inst.ReadCursedBomb();
        _fixThorCheck.Checked = _inst.ReadFixThorHammer();
        _clearTileArtCheck.Checked = _inst.ReadBool("cosmetic", "clear_broken_tile_art");
        _uniqueBooksCheck.Checked = _inst.ReadBool("cosmetic", "unique_spell_books");
        _gentleShrineCheck.Checked = _inst.ReadGentleShrineBreak();
        _stagesNum.Value = ClampNum(_inst.ReadInt("difficulty", "stages_per_act", 3), _stagesNum);
        _allEliteCheck.Checked = _inst.ReadBool("difficulty", "all_elite_enemies");
        _newElitesCheck.Checked = _inst.ReadBool("difficulty", "new_elites");
        _bossesNum.Value = ClampNum(_inst.ReadInt("difficulty", "bosses_per_act", 1), _bossesNum);
        _keysNum.Value = ClampNum(_inst.ReadInt("difficulty", "keys_per_level", 1), _keysNum);
        _randWeaponCheck.Checked = _inst.ReadRandomMatchWeapon();
        _randNoTreeCheck.Checked = _inst.ReadRandomNoTreeDefault();
        _randArcheryCheck.Checked = _inst.ReadRandomArcheryBow();
        _randHealthCheck.Checked = _inst.ReadRandomHealth();
        _randWoodsmanCheck.Checked = _inst.ReadRandomWoodsmanTrees();
        _randTreeCountNum.Value = Math.Clamp(_inst.ReadRandomTreeCount(), (int)_randTreeCountNum.Minimum, (int)_randTreeCountNum.Maximum);
        _maxBgNum.Value = ClampNum(_inst.ReadInt("backgrounds", "max_backgrounds", 1), _maxBgNum);
        _midgameSpecCheck.Checked = _inst.ReadAllowMidgameSpectators();
        _lobbyJoinableCheck.Checked = _inst.ReadKeepLobbyJoinable();
        _hostSyncCheck.Checked = _inst.ReadHostSettingsSync();
        _debugCheck.Checked = _inst.ReadDebugWarp();
        _startPointsCheck.Checked = _inst.ReadStartSkillPoints();
        _startRegensCheck.Checked = _inst.ReadStartRegens();
        _startBooksCheck.Checked = _inst.ReadStartAllSpellbooks();
        _sayRollCheck.Checked = _inst.ReadBool("player", "say_random_roll");
        _sayRollStartCheck.Checked = _inst.ReadBool("player", "say_random_roll_start");
        foreach (var (cat, cb) in _weaponKitChecks) cb.Checked = _inst.ReadStartWeapons(cat);
        _warpCombo.SelectedIndex = Math.Clamp(_inst.ReadWarpFloor(), 0, _warpCombo.Items.Count - 1);
        _layoutDebug();
        RefreshButtons();
        SetStatus(_inst.IsInstalled ? "Mod is installed. Toggle spells, then click 'Updates Settings'."
                                    : "Mod not installed yet. Pick your spells and click Install / Update.",
                  _inst.IsInstalled ? Ok : Muted);
        _loading = false;
        MarkSaved();   // the UI now mirrors the ini -> no unsaved changes
    }

    void Browse()
    {
        using var d = new FolderBrowserDialog { Description = "Select the Vagante game folder (contains vagante.exe)" };
        if (d.SelectedPath == "" && _inst != null) d.SelectedPath = _inst.GameDir;
        if (d.ShowDialog() != DialogResult.OK) return;
        if (!File.Exists(Path.Combine(d.SelectedPath, "vagante.exe"))) { SetStatus("That folder has no vagante.exe.", Warn); return; }
        SetGame(d.SelectedPath);
    }

    Dictionary<string, bool> PoolFromUi() => _checks.ToDictionary(kv => kv.Key, kv => kv.Value.Checked);

    void DoInstall()
    {
        if (_inst == null) return;
        if (ModInstaller.IsGameRunning) { SetStatus("Close Vagante first, then Install.", Warn); return; }
        try { _inst.Install(PoolFromUi(), _wispCheck.Checked, _loopCheck.Checked, _forceWispCheck.Checked, _fairyCombo.SelectedIndex, _fairyStackCheck.Checked, (int)_fairyHealNum.Value, _debugCheck.Checked, _warpCombo.SelectedIndex, _loopStartCombo.SelectedIndex, (int)_startDiffNum.Value, _mageWandTreeCheck.Checked, _mageRandomWandCheck.Checked, _mageWandZeroCheck.Checked, (double)_harderByNum.Value, (int)_scalingStartsNum.Value, (int)_spawnPctNum.Value, (int)_spawnStartsNum.Value, (int)_spawnMaxNum.Value, (int)_spawnSpreadNum.Value, (int)_spawnSpreadStartsNum.Value, (int)_spawnSpreadMaxNum.Value, _cursedBombCheck.Checked, _randWeaponCheck.Checked, _randNoTreeCheck.Checked, _randArcheryCheck.Checked, _randHealthCheck.Checked, _randWoodsmanCheck.Checked, (int)_randTreeCountNum.Value, _midgameSpecCheck.Checked, _lobbyJoinableCheck.Checked, _hostSyncCheck.Checked, ExtraValues()); SetStatus("Installed. Launch Vagante - changes apply as new spellbooks generate.", Ok); MarkSaved(); }
        catch (Exception ex) { SetStatus("Install failed: " + ex.Message, Warn); }
        RefreshButtons();
    }

    void DoSave()
    {
        if (_inst == null) return;
        try
        {
            _inst.WriteIni(PoolFromUi(), _wispCheck.Checked, _loopCheck.Checked, _forceWispCheck.Checked, _fairyCombo.SelectedIndex, _fairyStackCheck.Checked, (int)_fairyHealNum.Value, _debugCheck.Checked, _warpCombo.SelectedIndex, _loopStartCombo.SelectedIndex, (int)_startDiffNum.Value, _mageWandTreeCheck.Checked, _mageRandomWandCheck.Checked, _mageWandZeroCheck.Checked, (double)_harderByNum.Value, (int)_scalingStartsNum.Value, (int)_spawnPctNum.Value, (int)_spawnStartsNum.Value, (int)_spawnMaxNum.Value, (int)_spawnSpreadNum.Value, (int)_spawnSpreadStartsNum.Value, (int)_spawnSpreadMaxNum.Value, _cursedBombCheck.Checked, _randWeaponCheck.Checked, _randNoTreeCheck.Checked, _randArcheryCheck.Checked, _randHealthCheck.Checked, _randWoodsmanCheck.Checked, (int)_randTreeCountNum.Value, _midgameSpecCheck.Checked, _lobbyJoinableCheck.Checked, _hostSyncCheck.Checked, ExtraValues());
            SetStatus(ModInstaller.IsGameRunning
                ? "Saved. Already-running game picks it up on the next room/level."
                : "Saved.", Ok);
            MarkSaved();
        }
        catch (Exception ex) { SetStatus("Save failed: " + ex.Message, Warn); }
    }

    void DoUninstall()
    {
        if (_inst == null) return;
        if (ModInstaller.IsGameRunning) { SetStatus("Close Vagante first, then Uninstall.", Warn); return; }
        try { _inst.Uninstall(); SetStatus("Uninstalled - original game restored.", Ok); }
        catch (Exception ex) { SetStatus("Uninstall failed: " + ex.Message, Warn); }
        RefreshButtons();
    }

    void RefreshButtons()
    {
        bool has = _inst != null;
        _btnInstall.Enabled = has && !_synced;
        _btnSave.Enabled = has && _inst!.IsInstalled && !_synced;
        _btnUninstall.Enabled = has && _inst!.IsInstalled;
    }

    void SetStatus(string msg, Color c) { _status.ForeColor = c; _status.Text = msg; }

    // Flat check boxes draw a small grey box that all but vanishes on the dark background, and they
    // ignore FlatAppearance colours for it. So every one gets its box painted over after the stock
    // paint: an accent outline, filled with the accent and a white tick when checked.
    static void StyleChecks(Control parent)
    {
        foreach (Control c in parent.Controls)
        {
            if (c is CheckBox cb && cb.FlatStyle == FlatStyle.Flat) cb.Paint += PaintCheckBox;
            if (c.HasChildren) StyleChecks(c);
        }
    }

    static void PaintCheckBox(object? sender, PaintEventArgs e)
    {
        if (sender is not CheckBox cb) return;
        float f = cb.DeviceDpi / 96f;
        int size = (int)Math.Round(14 * f);
        var box = new Rectangle(0, (cb.Height - size) / 2, size, size);
        var g = e.Graphics;
        g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.AntiAlias;
        using (var bg = new SolidBrush(cb.Checked ? Accent : Panel)) g.FillRectangle(bg, box);
        using (var pen = new Pen(cb.Enabled ? Accent2 : Muted, Math.Max(1f, 1.5f * f)))
            g.DrawRectangle(pen, box.X + 0.5f * f, box.Y + 0.5f * f, box.Width - 1.5f * f, box.Height - 1.5f * f);
        if (cb.Checked)
        {
            using var tick = new Pen(Color.White, Math.Max(1.5f, 2f * f));
            g.DrawLines(tick, new[] {
                new PointF(box.X + size * 0.22f, box.Y + size * 0.52f),
                new PointF(box.X + size * 0.42f, box.Y + size * 0.72f),
                new PointF(box.X + size * 0.78f, box.Y + size * 0.30f) });
        }
    }

    // ---- "unsaved changes" tracking ----
    // Recursively subscribe to every input control so any edit re-evaluates the dirty state.
    void WireDirtyTracking(Control parent)
    {
        foreach (Control c in parent.Controls)
        {
            switch (c)
            {
                case CheckBox cb:      cb.CheckedChanged      += (_, _) => OnUiChanged(); break;
                case NumericUpDown n:
                    n.ValueChanged += (_, _) => OnUiChanged();
                    n.MouseWheel   += (_, e) => ScrollInsteadOfSpin(n, e);
                    break;
                case ComboBox cmb:     cmb.SelectedIndexChanged += (_, _) => OnUiChanged(); break;
            }
            if (c.HasChildren) WireDirtyTracking(c);
        }
    }

    // The wheel never changes a number box. It scrolls the page under it instead,
    // so scrolling down the list doesn't edit whatever box passes under the cursor.
    static void ScrollInsteadOfSpin(NumericUpDown n, MouseEventArgs e)
    {
        if (e is HandledMouseEventArgs h) h.Handled = true;
        for (Control? p = n.Parent; p != null; p = p.Parent)
        {
            if (p is ScrollableControl sc && sc.AutoScroll && sc.VerticalScroll.Visible)
            {
                var pos = sc.AutoScrollPosition;   // negative offsets
                sc.AutoScrollPosition = new Point(-pos.X, Math.Max(0, -pos.Y - e.Delta));
                break;
            }
        }
    }

    void OnUiChanged() { if (!_loading) UpdateDirty(); }

    // A fingerprint of every setting that gets written to the ini, in WriteIni's argument order.
    string CurrentSignature()
    {
        var sb = new System.Text.StringBuilder();
        foreach (var sp in Spells.All)
            sb.Append(_checks.TryGetValue(sp.Key, out var cb) && cb.Checked ? '1' : '0');
        sb.Append('|').Append(_wispCheck.Checked ? 1 : 0)
          .Append('|').Append(_loopCheck.Checked ? 1 : 0)
          .Append('|').Append(_forceWispCheck.Checked ? 1 : 0)
          .Append('|').Append(_fairyCombo.SelectedIndex)
          .Append('|').Append(_fairyStackCheck.Checked ? 1 : 0)
          .Append('|').Append((int)_fairyHealNum.Value)
          .Append('|').Append(_debugCheck.Checked ? 1 : 0)
          .Append('|').Append(_warpCombo.SelectedIndex)
          .Append('|').Append(_loopStartCombo.SelectedIndex)
          .Append('|').Append((int)_startDiffNum.Value)
          .Append('|').Append(_mageWandTreeCheck.Checked ? 1 : 0)
          .Append('|').Append(_mageRandomWandCheck.Checked ? 1 : 0)
          .Append('|').Append(_mageWandZeroCheck.Checked ? 1 : 0)
          .Append('|').Append(((double)_harderByNum.Value).ToString(System.Globalization.CultureInfo.InvariantCulture))
          .Append('|').Append((int)_scalingStartsNum.Value)
          .Append('|').Append((int)_spawnPctNum.Value)
          .Append('|').Append((int)_spawnStartsNum.Value)
          .Append('|').Append((int)_spawnMaxNum.Value)
          .Append('|').Append((int)_spawnSpreadNum.Value)
          .Append('|').Append((int)_spawnSpreadStartsNum.Value)
          .Append('|').Append((int)_spawnSpreadMaxNum.Value)
          .Append('|').Append(_cursedBombCheck.Checked ? 1 : 0)
          .Append('|').Append(_randWeaponCheck.Checked ? 1 : 0)
          .Append('|').Append(_randNoTreeCheck.Checked ? 1 : 0)
          .Append('|').Append(_randArcheryCheck.Checked ? 1 : 0)
          .Append('|').Append(_randHealthCheck.Checked ? 1 : 0)
          .Append('|').Append(_randWoodsmanCheck.Checked ? 1 : 0)
          .Append('|').Append((int)_randTreeCountNum.Value)
          .Append('|').Append(_midgameSpecCheck.Checked ? 1 : 0)
          .Append('|').Append(_lobbyJoinableCheck.Checked ? 1 : 0)
          .Append('|').Append(_hostSyncCheck.Checked ? 1 : 0);
        foreach (var kv in ExtraValues()) sb.Append('|').Append(kv.Value);
        return sb.ToString();
    }

    // Settings written through WriteIni's extra map: the debug start kit and the loop carry-over toggles.
    Dictionary<string, string> ExtraValues()
    {
        var d = DebugKitValues();
        foreach (var (k, cb) in _loopOptChecks) d[k] = cb.Checked ? "1" : "0";
        foreach (var (k, cb) in _challengeChecks) d[k] = cb.Checked ? "1" : "0";
        foreach (var (k, cb) in _randomBgChecks) d[k] = cb.Checked ? "1" : "0";
        foreach (var (k, cb) in _modContentChecks) d[k] = cb.Checked ? "1" : "0";
        d["gentle_shrine_break"] = _gentleShrineCheck.Checked ? "1" : "0";
        d["stages_per_act"] = ((int)_stagesNum.Value).ToString();
        d["all_elite_enemies"] = _allEliteCheck.Checked ? "1" : "0";
        d["new_elites"] = _newElitesCheck.Checked ? "1" : "0";
        d["bosses_per_act"] = ((int)_bossesNum.Value).ToString();
        d["keys_per_level"] = ((int)_keysNum.Value).ToString();
        d["keep_enchants_at_campfire"] = _mageKeepEnchCheck.Checked ? "1" : "0";
        d["fix_thor_hammer"] = _fixThorCheck.Checked ? "1" : "0";
        d["clear_broken_tile_art"] = _clearTileArtCheck.Checked ? "1" : "0";
        d["unique_spell_books"] = _uniqueBooksCheck.Checked ? "1" : "0";
        d["wisp_damage"] = ((int)_wispDamageNum.Value).ToString();
        d["max_backgrounds"] = ((int)_maxBgNum.Value).ToString();
        d["wisp_damage_per_loop"] = ((int)_wispDamagePerLoopNum.Value).ToString();
        return d;
    }

    // Debug start kit, written to [player] alongside the rest.
    Dictionary<string, string> DebugKitValues()
    {
        var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase)
        {
            ["start_skill_points"]   = _startPointsCheck.Checked ? "20" : "0",
            ["start_regens"]         = _startRegensCheck.Checked ? "1" : "0",
            ["start_all_spellbooks"] = _startBooksCheck.Checked ? "1" : "0",
            ["say_random_roll"]       = _sayRollCheck.Checked ? "1" : "0",
            ["say_random_roll_start"] = _sayRollStartCheck.Checked ? "1" : "0",
        };
        foreach (var (cat, cb) in _weaponKitChecks) d["start_weapons_" + cat] = cb.Checked ? "1" : "0";
        return d;
    }

    // Records the current UI as the "saved" baseline (called after a load or a successful write).
    void MarkSaved() { _savedSig = CurrentSignature(); if (_inst != null) _iniStamp = _inst.IniStamp; UpdateDirty(); }

    void UpdateDirty()
    {
        bool dirty = _inst != null && CurrentSignature() != _savedSig;
        _dirtyLbl.Text = _inst != null && !_inst.IsInstalled
            ? "● Unsaved changes - click Install to apply them to Vagante."
            : "● Unsaved changes - click Update Settings to apply them to Vagante.";
        _dirtyLbl.Visible = dirty;
        // Highlight the button that actually writes the changes so it's obvious what to click.
        Button live = (_inst != null && _inst.IsInstalled) ? _btnSave : _btnInstall;
        foreach (var b in new[] { _btnSave, _btnInstall })
        {
            bool hot = dirty && b == live;
            b.BackColor = hot ? Warn : (b == _btnSave ? Accent : Panel);
            b.FlatAppearance.BorderColor = hot ? Warn : (b == _btnSave ? Accent : Color.FromArgb(0x44, 0x44, 0x52));
        }
    }
}
