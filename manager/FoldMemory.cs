namespace VUltra;

/// <summary>
/// Remembers which option sections are folded closed, by title, in VUltraManager.folded.txt next to the
/// manager exe (one title a line). A missing or unwritable file just means everything starts open.
/// </summary>
static class FoldMemory
{
    static readonly string FilePath = Path.Combine(AppContext.BaseDirectory, "VUltraManager.folded.txt");
    static HashSet<string>? _folded;

    static HashSet<string> Folded
    {
        get
        {
            if (_folded != null) return _folded;
            _folded = new HashSet<string>(StringComparer.Ordinal);
            try
            {
                if (File.Exists(FilePath))
                    foreach (var line in File.ReadAllLines(FilePath))
                        if (line.Trim().Length > 0) _folded.Add(line.Trim());
            }
            catch { }
            return _folded;
        }
    }

    /// <summary>Folds the section if it was folded last time, and saves it whenever the user toggles it.</summary>
    public static void Track(CollapsibleSection s)
    {
        if (Folded.Contains(s.Title)) s.Expanded = false;
        s.Toggled += (_, _) =>
        {
            if (s.Expanded) Folded.Remove(s.Title); else Folded.Add(s.Title);
            try { File.WriteAllLines(FilePath, Folded.OrderBy(t => t, StringComparer.Ordinal)); } catch { }
        };
    }
}
