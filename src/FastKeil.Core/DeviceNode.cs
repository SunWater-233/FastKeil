namespace FastKeil.Core;

// One physical model may appear in several pack descriptions.
public sealed class DeviceNode
{
    public required string Name { get; init; }
    public required string Key { get; init; }
    public required string[] Packages { get; init; }
    public required int Level { get; init; }
    public DeviceNode[] Children { get; init; } = [];
    public string Core { get; init; } = "";
    public int Count { get; init; } = 1;
    public bool IsExpanded { get; set; }
    public bool IsSelected { get; set; }
    public string Badge => Level == 2 ? Core : Count.ToString("N0");
    public string Hint => Level == 2 ? Name + "   " + Core + "\n" + string.Join("\n", Packages) : $"{Name}   ·   {Count:N0} 个型号";

    public static DeviceNode[] Build(Chip[] devices, bool search, CancellationToken token)
    {
        var comparer = StringComparer.OrdinalIgnoreCase;
        static string Value(string value, string fallback) => string.IsNullOrWhiteSpace(value) ? fallback : value.Trim();
        string Group(Chip d, int level) => level switch
        {
            0 => Value(d.Vendor, "其他厂商"),
            1 => Value(d.Family, "其他系列"),
            _ => d.Name.Trim()
        };
        DeviceNode[] Branch(IEnumerable<Chip> rows, int level, string prefix)
        {
            return rows.GroupBy(d => Group(d, level), comparer).OrderBy(g => g.Key, comparer).Select(g =>
            {
                token.ThrowIfCancellationRequested();
                string key = prefix + "\u001f" + g.Key;
                DeviceNode[] children = level == 2 ? [] : Branch(g, level + 1, key);
                return new DeviceNode
                {
                    Name = g.Key,
                    Key = key,
                    Level = level,
                    Children = children,
                    Packages = g.Select(x => x.Pack).Distinct(comparer).ToArray(),
                    Count = level == 2 ? 1 : children.Sum(c => c.Count),
                    Core = level == 2 ? string.Join(" / ", g.Select(x => x.Core).Where(x => x.Length > 0).Distinct()) : "",
                    IsExpanded = search && (level == 0 && devices.Length <= 1500 || level == 1 && devices.Length <= 150)
                };
            }).ToArray();
        }
        return Branch(devices, 0, "");
    }
}
