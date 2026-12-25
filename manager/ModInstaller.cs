using System.Diagnostics;
using System.Reflection;

namespace VUltra;

/// <summary>Handles the proxy-DLL swap, backups, and the ini in the Vagante folder.</summary>
public class ModInstaller(string gameDir)
{
    public string GameDir { get; } = gameDir;
    string Proxy    => Path.Combine(GameDir, "openal32.dll");
    string Real     => Path.Combine(GameDir, "openal32_real.dll");
    string Orig     => Path.Combine(GameDir, "openal32.orig.dll");
    string Ini      => Path.Combine(GameDir, "vultramod.ini");
    /// <summary>When vultramod.ini was last written, to tell the game's changes from our own.</summary>
    public DateTime IniStamp => File.GetLastWriteTimeUtc(Ini);
    public bool IsInstalled => File.Exists(Real) && File.Exists(Orig);
    public static bool IsGameRunning => Process.GetProcessesByName("vagante").Length > 0;

    public void Install(IReadOnlyDictionary<string, string> values)
    {
        if (IsGameRunning) throw new InvalidOperationException("Close Vagante before installing.");
        if (!File.Exists(Proxy)) throw new FileNotFoundException("openal32.dll not found in the game folder.");

        if (!File.Exists(Orig)) File.Copy(Proxy, Orig);          // one-time pristine backup
        File.Copy(Orig, Real, overwrite: true);                  // forward target = real OpenAL
        WriteEmbeddedDll(Proxy);                                  // our proxy takes the slot
        WriteIni(values);
    }

    public void Uninstall()
    {
        if (IsGameRunning) throw new InvalidOperationException("Close Vagante before uninstalling.");
        if (File.Exists(Orig)) File.Copy(Orig, Proxy, overwrite: true);
        if (File.Exists(Real)) File.Delete(Real);
        // ini + backup kept so a re-install restores prior choices
    }

    static void WriteEmbeddedDll(string dest)
    {
        using var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("VUltra.dll")
                      ?? throw new InvalidOperationException("embedded DLL missing");
        using var f = File.Create(dest);
        s.CopyTo(f);
    }

    /// <summary>Every key=value in vultramod.ini, without the inline comments. Empty if there is no file yet.</summary>
    Dictionary<string, string> ReadAll()
    {
        var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (!File.Exists(Ini)) return d;
        foreach (var raw in File.ReadAllLines(Ini))
        {
            var line = raw.Trim();
            if (line.Length == 0 || line[0] is ';' or '[') continue;
            int eq = line.IndexOf('=');
            if (eq > 0) d.TryAdd(line[..eq].Trim(), StripComment(line[(eq + 1)..]));   // the first one counts, as in the game
        }
        return d;
    }

    /// <summary>Reads an on/off setting. The shipped default if the ini doesn't have it.</summary>
    public bool ReadBool(string key) => ReadAll().TryGetValue(key, out var v) ? v is "1" or "true" or "True" : IniDocs.BoolValue(key);

    /// <summary>Returns the ini value with any inline ";" comment stripped and trimmed.
    /// The template (and thus the written ini) puts trailing comments on spell lines, so a raw
    /// "1 ; Dash: ..." must be reduced to "1" before it is parsed.</summary>
    static string StripComment(string rhs)
    {
        int sc = rhs.IndexOf(';');
        return (sc >= 0 ? rhs[..sc] : rhs).Trim();
    }

    // Settings nothing in the mod's UI shows. They always go back to the shipped value.
    static readonly string[] Fixed = {
        "wisp_curse", "replace_bg", "portal_coop", "portal_two_way",
        "woodsman_axe_level", "woodsman_bomber_level", "woodsman_brutalist_level", "woodsman_scavenger_level" };

    /// <summary>Writes these settings and keeps every other one as the ini has it (the in-game menu saves those).
    /// The file's structure and comments come from the bundled template (see IniDocs), so an ini from an older
    /// version gets the new settings with their defaults.</summary>
    public void WriteIni(IReadOnlyDictionary<string, string> changed)
    {
        var values = ReadAll();
        foreach (var key in Fixed) values.Remove(key);
        foreach (var kv in changed) values[kv.Key] = kv.Value;
        File.WriteAllLines(Ini, ApplyValues(IniDocs.Template, values).ToArray());
    }

    /// <summary>
    /// Stamps key=value pairs onto the template text, leaving every comment, blank line, and
    /// inline spell comment untouched. Only the value between "=" and any trailing ";" changes.
    /// </summary>
    static IEnumerable<string> ApplyValues(string template, IReadOnlyDictionary<string, string> values)
    {
        foreach (var raw in template.Replace("\r\n", "\n").Split('\n'))
        {
            var line = raw.TrimEnd('\r');
            var trimmed = line.TrimStart();
            int eq = line.IndexOf('=');
            if (!trimmed.StartsWith(';') && eq > 0)
            {
                var key = line[..eq].Trim();
                if (values.TryGetValue(key, out var val))
                {
                    var rest = line[(eq + 1)..];
                    int sc = rest.IndexOf(';');
                    var comment = sc >= 0 ? "      " + rest[sc..].TrimEnd() : "";
                    yield return $"{line[..(eq + 1)]} {val}{comment}";
                    continue;
                }
            }
            yield return line;
        }
    }
}
