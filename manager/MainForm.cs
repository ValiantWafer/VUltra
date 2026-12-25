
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
    readonly ToolTip _tip = new() { AutoPopDelay = 12000, InitialDelay = 300 };
    TextBox _pathBox = null!;
    Label _notice = null!;              // above the buttons: what the last thing done here came to
    Button _btnInstall = null!, _btnUninstall = null!;
    bool _loading;                      // true while the ini's values are put into the check boxes (not a click to save)
    // The settings here are the ones Vagante only reads as it starts. Every other one is in the in-game menu.
    // A click saves at once.
    CheckBox _midgameSpecCheck = null!;     // allow new joiners as spectators mid-game
    CheckBox _lobbyJoinableCheck = null!;   // keep the lobby advertised as joinable mid-game
    const string InstalledText = "Mod installed. The mod settings can be found on the top left of the screen, in the main menu or lobby. Use the small button to show or hide them.";
    DateTime _iniStamp;                 // vultramod.ini's write time when the UI last matched it
    FileSystemWatcher? _iniWatch;       // vultramod.ini in the game folder
    readonly System.Windows.Forms.Timer _iniDebounce = new() { Interval = 300 };   // after a change to it

    const int RowWidth = 450;           // every row is this wide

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
        ClientSize = new Size(RowWidth + 36, 300);
        FormBorderStyle = FormBorderStyle.Sizable;
        MaximizeBox = true;
        MinimumSize = SizeFromClientSize(ClientSize);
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

    // After DPI scaling the window can be taller (or wider) than a small screen. Shrink it to the monitor's
    // work area and re-center; the settings scroll.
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

    void BuildUi()
    {
        var root = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, RowCount = 4, BackColor = Bg };
        root.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, RowWidth + 36));   // a wider window leaves the rest empty
        root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 68));   // path
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100));   // settings
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));       // notice, as high as its text
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 64));   // footer

        // ---- game path row ----
        var pathPanel = new Panel { Dock = DockStyle.Fill };
        var lblGame = new Label { Text = "Game folder:", AutoSize = true, ForeColor = Muted, Location = new Point(18, 6) };
        _pathBox = new TextBox { ReadOnly = true, BackColor = Panel, ForeColor = Fg, BorderStyle = BorderStyle.FixedSingle,
            Location = new Point(18, 27), Width = 310 };
        var browse = MakeButton("Browse…", 338, 23, 130, secondary: true);
        browse.Click += (_, _) => Browse();
        pathPanel.Controls.AddRange(new Control[] { lblGame, _pathBox, browse });
        root.Controls.Add(pathPanel, 0, 0);

        // ---- settings ----
        var body = new Panel { Dock = DockStyle.Fill, AutoScroll = true, BackColor = Bg };
        body.Controls.Add(new Label { Text = "MULTIPLAYER", AutoSize = true, ForeColor = Accent2,
            Font = new Font("Segoe UI Semibold", 9f), Location = new Point(18, 6) });
        CheckBox Check(string key, int y)
        {
            var cb = new CheckBox { Text = IniDocs.Title(key), AutoSize = true, ForeColor = Fg,
                Location = new Point(22, y), FlatStyle = FlatStyle.Flat };
            Tip(cb, IniDocs.Desc(key));
            body.Controls.Add(cb);
            return cb;
        }
        _midgameSpecCheck = Check("allow_midgame_spectators", 34);
        _lobbyJoinableCheck = Check("keep_lobby_joinable", 64);
        root.Controls.Add(body, 0, 1);

        // ---- notice ----
        _notice = new Label {
            AutoSize = true, Dock = DockStyle.Fill, TextAlign = ContentAlignment.MiddleCenter,
            Font = new Font("Segoe UI Semibold", 9f), Padding = new Padding(8, 6, 8, 6), Margin = new Padding(21, 6, 15, 0) };   // level with the buttons
        root.Controls.Add(_notice, 0, 2);

        // ---- footer ----
        var footer = new Panel { Dock = DockStyle.Fill };
        _btnInstall   = MakeButton("Install", 18, 12, 170);
        _btnUninstall = MakeButton("Uninstall", 198, 12, 130, secondary: true);
        var openFolder = MakeButton("Open folder", 338, 12, 130, secondary: true);
        _btnInstall.Click   += (_, _) => DoInstall();
        _btnUninstall.Click += (_, _) => DoUninstall();
        openFolder.Click    += (_, _) => { if (_inst != null) try { System.Diagnostics.Process.Start("explorer.exe", _inst.GameDir); } catch { } };
        footer.Controls.AddRange(new Control[] { _btnInstall, _btnUninstall, openFolder });
        root.Controls.Add(footer, 0, 3);

        Controls.Add(root);
        StyleChecks(this);         // visible check boxes on the dark background
        foreach (var cb in new[] { _midgameSpecCheck, _lobbyJoinableCheck }) cb.CheckedChanged += (_, _) => SaveSettings();
    }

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
        else { _pathBox.Text = "(not found - click Browse…)"; Notify("Couldn't auto-detect Vagante. Use Browse to point at the game folder.", Warn); RefreshButtons(); }
    }

    void SetGame(string dir)
    {
        _inst = new ModInstaller(dir);
        _pathBox.Text = dir;
        WatchIni(dir);
        LoadFromIni();
    }

    // The game saves to vultramod.ini too. A change starts a short wait (the game can write a file one key at a time), then ApplyIniChange.
    void WatchIni(string dir)
    {
        _iniWatch?.Dispose();
        _iniWatch = null;
        try
        {
            _iniWatch = new FileSystemWatcher(dir, "vultramod.ini") {
                NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite, SynchronizingObject = this };
            FileSystemEventHandler h = (_, _) => { _iniDebounce.Stop(); _iniDebounce.Start(); };
            _iniWatch.Created += h; _iniWatch.Changed += h; _iniWatch.Deleted += h;
            _iniWatch.Renamed += (_, _) => { _iniDebounce.Stop(); _iniDebounce.Start(); };
            _iniWatch.EnableRaisingEvents = true;
        }
        catch { _iniWatch = null; }
        if (_iniDebounce.Tag == null)
        {
            _iniDebounce.Tag = true;
            _iniDebounce.Tick += (_, _) => { _iniDebounce.Stop(); ApplyIniChange(); };
        }
    }

    // The game changed vultramod.ini: show what it has now. A file the game is still writing can't be read yet: try again shortly.
    void ApplyIniChange()
    {
        if (_inst == null || _inst.IniStamp == _iniStamp) return;
        try { ReadSettings(); }
        catch (IOException) { _iniDebounce.Start(); }
    }

    // Puts the ini's values into the check boxes.
    void ReadSettings()
    {
        _loading = true;
        try
        {
            _iniStamp = _inst!.IniStamp;
            _midgameSpecCheck.Checked = _inst.ReadBool("allow_midgame_spectators");
            _lobbyJoinableCheck.Checked = _inst.ReadBool("keep_lobby_joinable");
        }
        catch { _iniStamp = default; throw; }
        finally { _loading = false; }
    }

    void LoadFromIni()
    {
        if (_inst == null) return;
        ReadSettings();
        RefreshButtons();
        Notify(_inst.IsInstalled ? "Mod is installed." : "Mod not installed yet. Click Install.", _inst.IsInstalled ? Ok : Muted);
    }

    void Browse()
    {
        using var d = new FolderBrowserDialog { Description = "Select the Vagante game folder (contains vagante.exe)" };
        if (d.SelectedPath == "" && _inst != null) d.SelectedPath = _inst.GameDir;
        if (d.ShowDialog() != DialogResult.OK) return;
        if (!File.Exists(Path.Combine(d.SelectedPath, "vagante.exe"))) { Notify("That folder has no vagante.exe.", Warn); return; }
        SetGame(d.SelectedPath);
    }

    void DoInstall()
    {
        if (_inst == null) return;
        if (ModInstaller.IsGameRunning) { Notify("Close Vagante first, then Install.", Warn); return; }
        try
        {
            _inst.Install(Values());
            Notify(InstalledText, Ok);
            _iniStamp = _inst.IniStamp;
        }
        catch (Exception ex) { Notify("Install failed: " + ex.Message, Warn); }
        RefreshButtons();
    }

    // A check box was clicked: save it at once. Vagante only reads these two as it starts.
    void SaveSettings()
    {
        if (_loading || _inst == null) return;
        if (!_inst.IsInstalled) { Notify("Mod not installed yet. Click Install to apply this.", Muted); return; }
        try
        {
            _inst.WriteIni(Values());
            _iniStamp = _inst.IniStamp;
            Notify(ModInstaller.IsGameRunning ? "Saved. Restart Vagante for this to apply." : "Saved. Applies the next time Vagante starts.",
                      ModInstaller.IsGameRunning ? Warn : Ok);
        }
        catch (Exception ex)
        {
            try { ReadSettings(); } catch (IOException) { }   // back to what is saved
            Notify("Couldn't save: " + ex.Message, Warn);
        }
    }

    void DoUninstall()
    {
        if (_inst == null) return;
        if (ModInstaller.IsGameRunning) { Notify("Close Vagante first, then Uninstall.", Warn); return; }
        try { _inst.Uninstall(); Notify("Uninstalled - original game restored.", Ok); }
        catch (Exception ex) { Notify("Uninstall failed: " + ex.Message, Warn); }
        RefreshButtons();
    }

    void RefreshButtons()
    {
        bool has = _inst != null;
        _btnInstall.Enabled = has;
        _btnUninstall.Enabled = has && _inst!.IsInstalled;
    }

    void Notify(string msg, Color c)   // c: Ok, Warn, or Muted for the rest
    {
        _notice.Text = msg;
        _notice.ForeColor = c == Ok ? Color.FromArgb(0xD8, 0xF5, 0xE4) : c == Warn ? Color.FromArgb(0xFF, 0xEC, 0xC8) : Fg;
        _notice.BackColor = c == Ok ? Color.FromArgb(0x1F, 0x5C, 0x3D) : c == Warn ? Color.FromArgb(0x6E, 0x4A, 0x14) : Panel;
    }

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

    // The settings shown here, by ini key.
    Dictionary<string, string> Values() => new(StringComparer.OrdinalIgnoreCase)
    {
        ["allow_midgame_spectators"] = _midgameSpecCheck.Checked ? "1" : "0",
        ["keep_lobby_joinable"]      = _lobbyJoinableCheck.Checked ? "1" : "0",
    };
}
