using System.Collections.Concurrent;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Xml;
using System.Xml.Linq;

namespace FastKeil.Core;

public record Chip(string Name, string Vendor, string Family, string Core, string Pack)
{
    public string Info => string.Join("  ·  ", new[] { Vendor, Family, Core }.Where(x => x.Length > 0));
}

public record Entry(string Vendor, string Name, string Version, string Url, bool Deprecated)
{
    public string Id => Vendor + "." + Name;
    public string Archive => Id + "." + Version + ".pack";
}

public record Descriptor(string Version, string Summary, string BaseUrl, string ReleaseUrl, Chip[] Devices)
{
    public BoardSpec[] Boards { get; init; } = [];
    public ExampleSpec[] Examples { get; init; } = [];
}

public record Package(Entry Entry, Descriptor? Data, string[] Local)
{
    public string Name => Entry.Name;
    public string Vendor => Entry.Vendor;
    public string Version => Entry.Version;
    public string Installed => string.Join(", ", Local);
    public bool Current => Local.Contains(Version);
    public bool CanInstall => Version.Length > 0 && !Current;
    public bool Upgradable => Local.Length > 0 && CanInstall && Local.All(x => History.IsNewer(Version, x));
    public string Status => Current ? "已安装" : Upgradable ? "可更新" : Local.Length > 0 ? "本地版本" :
        Entry.Deprecated ? "已弃用" : Data == null ? "缺少描述" : "未安装";
    public string Summary => Data?.Summary ?? "暂无有效描述，请更新索引。";
    public Uri Source()
    {
        string address = Data?.Version == Version && !string.IsNullOrWhiteSpace(Data.ReleaseUrl)
            ? Data.ReleaseUrl : "";
        string baseUrl = Data?.Version != Version || string.IsNullOrWhiteSpace(Data.BaseUrl) ? Entry.Url : Data.BaseUrl;
        if (address.Length == 0) address = Entry.Archive;
        return new Uri(new Uri(baseUrl.TrimEnd('/') + "/"), address);
    }
}

public record Results(Chip[] Devices, Package[] Packs, bool Suffix);
public record Snapshot(Package[] Packs, Chip[] Devices, int Parsed, string[] Errors)
{
    public BoardCatalog Library { get; init; } = new([], []);
    public Results Find(string query, int filter, CancellationToken ct)
    {
        string q = query.Trim();
        bool Has(string value) => value.Contains(q, StringComparison.OrdinalIgnoreCase);
        bool Include(Package p) => filter switch { 1 => p.Local.Length > 0, 2 => p.Upgradable, _ => true };
        var allowed = Packs.Where(Include).Select(x => x.Entry.Id).ToHashSet();
        var found = new List<Chip>();
        var partial = new List<Chip>();
        foreach (var d in Devices)
        {
            ct.ThrowIfCancellationRequested();
            if (!allowed.Contains(d.Pack)) continue;
            if (Has(d.Name) || Has(d.Vendor) || Has(d.Family) || Has(d.Core) || Has(d.Pack)) found.Add(d);
            else if (d.Name.Length >= 6 && q.Length - d.Name.Length is >= 0 and <= 4 &&
                    q.StartsWith(d.Name.TrimEnd('x'), StringComparison.OrdinalIgnoreCase)) partial.Add(d);
        }
        bool suffix = found.Count == 0 && partial.Count > 0;
        if (suffix)
        {
            int longest = partial.Max(y => y.Name.Length);
            found = partial.Where(x => x.Name.Length == longest).ToList();
        }
        var ids = found.Select(x => x.Pack).ToHashSet();
        var packs = Packs.Where(p => allowed.Contains(p.Entry.Id) &&
            (Has(p.Entry.Id) || ids.Contains(p.Entry.Id))).ToArray();
        return new(found.ToArray(), packs, suffix);
    }
}

public static class Parse
{
    internal static XElement Root(Stream input, string expected)
    {
        using var reader = XmlReader.Create(input, new XmlReaderSettings
        {
            DtdProcessing = DtdProcessing.Ignore,
            XmlResolver = null,
            MaxCharactersInDocument = 32 * 1024 * 1024
        });
        var root = XElement.Load(reader);
        if (root.Name.LocalName != expected) throw new InvalidDataException("文件不是有效的 " + expected);
        foreach (var el in root.DescendantsAndSelf()) el.Name = el.Name.LocalName;
        return root;
    }
    static string Value(XElement x, string attr) => (string?)x.Attribute(attr) ?? "";
    public static Entry[] Index(Stream input)
    {
        var root = Root(input, "index");
        var entries = new Dictionary<string, Entry>(StringComparer.OrdinalIgnoreCase);
        foreach (var el in root.Element("pindex")?.Elements("pdsc") ?? [])
        {
            var e = new Entry(Value(el, "vendor"), Value(el, "name"), Value(el, "version"), Value(el, "url"), el.Attribute("deprecated") != null);
            if (new[] { e.Vendor, e.Name, e.Version }.Any(s => !Regex.IsMatch(s, @"\A[\w][\w.+-]*\z")) ||
               !Uri.TryCreate(e.Url, UriKind.Absolute, out var uri) || uri.Scheme is not ("http" or "https"))
                throw new InvalidDataException("索引条目无效 " + e.Id);
            entries[e.Id] = e;
        }
        if (entries.Count == 0) throw new InvalidDataException("空索引");
        return entries.Values.ToArray();
    }

    public static Descriptor Pdsc(Stream input, Entry e)
    {
        var (parsed, descriptor) = ReadPdsc(input);
        if (!string.Equals(parsed.Id, e.Id, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("描述文件与包名不符 " + e.Id);
        return descriptor;
    }

    public static (Entry Entry, Descriptor Data) LocalPdsc(Stream input) => ReadPdsc(input);

    static (Entry Entry, Descriptor Data) ReadPdsc(Stream input)
    {
        var root = Root(input, "package");
        string Text(string tag) => root.Element(tag)?.Value.Trim() ?? "";
        string vendor = Text("vendor"), name = Text("name");
        if (new[] { vendor, name }.Any(s => !Regex.IsMatch(s, @"\A[\w][\w.+-]*\z")))
            throw new InvalidDataException("描述文件缺少有效的厂商或包名");
        var rel = root.Element("releases")?.Elements("release").FirstOrDefault();
        string version = rel == null ? "" : Value(rel, "version").Trim();
        if (!History.ValidVersion(version)) throw new InvalidDataException("缺少有效版本");
        string url = Text("url");
        var entry = new Entry(vendor, name, version, url, false);
        var devices = new List<Chip>();
        foreach (var el in root.Element("devices")?.Descendants().Where(x => x.Name == "device" || x.Name == "variant") ?? [])
        {
            string devName = Value(el, el.Name == "device" ? "Dname" : "Dvariant");
            if (devName.Length == 0) continue;
            string Inherit(string key) => el.AncestorsAndSelf().Select(x => Value(x, key)).FirstOrDefault(x => x != "") ?? "";
            var cores = el.AncestorsAndSelf().SelectMany(x => x.Elements("processor")).Select(x => Value(x, "Dcore"))
                         .Where(x => x != "").Distinct();
            devices.Add(new(devName, Inherit("Dvendor").Split(':')[0], Inherit("Dfamily"), string.Join(" / ", cores), entry.Id));
        }
        var data = new Descriptor(version, Text("description"), url, Value(rel!, "url"), devices.Distinct().ToArray())
        {
            Boards = BoardCatalog.ReadBoards(root),
            Examples = BoardCatalog.ReadExamples(root)
        };
        return (entry, data);
    }
}

public sealed class Catalog(string root, string cache)
{
    public string Web => Path.Combine(root, ".Web");
    public string IndexPath => Path.Combine(Web, "index.pidx");
    public string FileFor(Entry e) => Path.Combine(Web, e.Id + ".pdsc");
    public record Stamp(long Time, long Size, Descriptor Data);
    public Snapshot Load(CancellationToken ct)
    {
        Entry[] entries;
        using (var index = File.OpenRead(IndexPath)) entries = Parse.Index(index);
        var installed = new Dictionary<string, List<string>>(StringComparer.OrdinalIgnoreCase);
        foreach (var vendor in new DirectoryInfo(root).GetDirectories().Where(d => !d.Name.StartsWith('.')))
            foreach (var pack in vendor.GetDirectories())
            {
                string key = vendor.Name + "." + pack.Name;
                var versions = pack.GetDirectories().Where(d => File.Exists(Path.Combine(d.FullName, key + ".pdsc")))
                    .Select(d => d.Name).ToList();
                if (versions.Count > 0) installed[key] = versions;
            }
        var previous = new Dictionary<string, Stamp>();
        try
        {
            if (File.Exists(cache))
            {
                using var stream = File.OpenRead(cache);
                previous = JsonSerializer.Deserialize<Dictionary<string, Stamp>>(stream) ?? new();
            }
        }
        catch (Exception ex) when (ex is IOException or JsonException) { }
        var fresh = new ConcurrentDictionary<string, Stamp>();
        var errors = new ConcurrentQueue<string>();
        var packs = new ConcurrentBag<Package>();
        int parsed = 0;
        Parallel.ForEach(entries, new ParallelOptions { CancellationToken = ct, MaxDegreeOfParallelism = 4 }, e =>
        {
            Descriptor? data = null;
            var f = new FileInfo(FileFor(e));
            if (f.Exists) try
                {
                    if (!previous.TryGetValue(f.FullName, out var stamp) || stamp.Time != f.LastWriteTimeUtc.Ticks || stamp.Size != f.Length)
                    {
                        using var input = f.OpenRead();
                        stamp = new(f.LastWriteTimeUtc.Ticks, f.Length, Parse.Pdsc(input, e));
                        Interlocked.Increment(ref parsed);
                    }
                    fresh[f.FullName] = stamp;
                    data = stamp.Data;
                }
                catch (Exception ex) when (ex is IOException or InvalidDataException or XmlException or UnauthorizedAccessException)
                {
                    errors.Enqueue(e.Id + " · " + ex.Message);
                }
            packs.Add(new(e, data, installed.GetValueOrDefault(e.Id)?.ToArray() ?? []));
        });
        var known = entries.Select(e => e.Id).ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var (key, versions) in installed.Where(x => !known.Contains(x.Key)))
        {
            var split = key.Split('.', 2);
            var localEntry = new Entry(split[0], split[1], "", "", false);
            Descriptor? localData = null;
            string? newest = versions.OrderByDescending(v => v, Comparer<string>.Create((a, b) =>
                a == b ? 0 : History.IsNewer(a, b) ? 1 : History.IsNewer(b, a) ? -1 : StringComparer.OrdinalIgnoreCase.Compare(a, b)))
                .FirstOrDefault();
            if (newest != null && History.ValidVersion(newest))
            {
                try
                {
                    var pdscPath = Path.Combine(root, split[0], split[1], newest, key + ".pdsc");
                    if (File.Exists(pdscPath))
                    {
                        using var input = File.OpenRead(pdscPath);
                        localData = Parse.Pdsc(input, localEntry);
                    }
                }
                catch (Exception ex) when (ex is IOException or InvalidDataException or XmlException or UnauthorizedAccessException)
                {
                    errors.Enqueue(key + " · " + ex.Message);
                }
            }
            packs.Add(new(localEntry, localData, versions.ToArray()));
        }
        if (parsed > 0 || previous.Count != fresh.Count)
        {
            string tmp = cache + ".tmp";
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(cache)!);
                using (var output = File.Create(tmp)) JsonSerializer.Serialize(output, fresh);
                File.Move(tmp, cache, true);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { errors.Enqueue(ex.Message); }
        }
        var list = packs.OrderBy(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase).ToArray();
        var library = BoardCatalog.Build(list, root, errors.Enqueue, ct);
        return new(list, list.SelectMany(x => x.Data?.Devices ?? []).OrderBy(d => d.Name, StringComparer.OrdinalIgnoreCase).ToArray(),
            parsed, errors.ToArray())
        { Library = library };
    }
}
