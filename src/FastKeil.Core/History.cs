using System.Text.RegularExpressions;
using System.Xml;
using System.Xml.Linq;

namespace FastKeil.Core;

public sealed record ReleaseInfo(Package Target, string Date, string Notes, string Description,
    string Location, string Metadata, bool Latest, bool Cached, bool Downloadable)
{
    public string Version => Target.Version;
    public string Label => Version + (Latest ? "   ·   索引" : "") +
        (Target.Current ? "   ·   已安装" : Cached ? "   ·   已缓存" : "");
    public string Heading => Target.Entry.Id + "    " + Version + (Date.Length > 0 ? "    /    " + Date : "");
}

public static class History
{
    public static bool IsNewer(string candidate, string installed)
    {
        string[] a = candidate.Split('+')[0].Split('-', 2);
        string[] b = installed.Split('+')[0].Split('-', 2);
        if (!Version.TryParse(a[0], out var next) || !Version.TryParse(b[0], out var current)) return false;
        if (next != current) return next > current;
        if (a.Length != b.Length) return a.Length == 1;
        if (a.Length == 1) return false;
        var x = a[1].Split('.');
        var y = b[1].Split('.');
        for (int i = 0; i < Math.Min(x.Length, y.Length); i++)
        {
            if (x[i] == y[i]) continue;
            bool xn = int.TryParse(x[i], out int left), yn = int.TryParse(y[i], out int right);
            if (xn != yn) return yn;
            return xn ? left > right : string.CompareOrdinal(x[i], y[i]) > 0;
        }
        return x.Length > y.Length;
    }

    // Only pass unambiguous, version-qualified pack references to cpackget.
    public static bool ValidVersion(string version) =>
        Regex.IsMatch(version, @"\A[0-9]+(?:\.[0-9]+){1,3}(?:[-+][A-Za-z0-9_.+-]+)?\z");

    public static string InstalledPath(string root, Package pack)
    {
        if (!ValidVersion(pack.Version) || new[] { pack.Vendor, pack.Name }.Any(x =>
            !Regex.IsMatch(x, @"\A[\w][\w.+-]*\z")))
            throw new InvalidDataException("无效的软件包标识或版本");
        return Path.Combine(root, pack.Vendor, pack.Name, pack.Version);
    }

    static string Clean(string? s) => string.Join("\n", (s ?? "").Split('\n').Select(l => l.Trim())).Trim();
    static string Attr(XElement? e, string name) => (string?)e?.Attribute(name) ?? "";
    static string Text(XElement? e, string name) => Clean(e?.Element(name)?.Value);

    static XElement? Load(string file, Entry e)
    {
        try
        {
            if (!File.Exists(file)) return null;
            using var f = File.OpenRead(file);
            var xml = Parse.Root(f, "package");
            return string.Equals(Text(xml, "vendor") + "." + Text(xml, "name"), e.Id, StringComparison.OrdinalIgnoreCase)
                ? xml : null;
        }
        catch (Exception ex) when (ex is IOException or XmlException or InvalidDataException or UnauthorizedAccessException)
        { return null; }
    }

    public static ReleaseInfo[] Read(Package pack, string root, string web, CancellationToken ct)
    {
        var main = Load(web, pack.Entry);
        var local = new Dictionary<string, XElement>();
        foreach (string version in pack.Local.Where(ValidVersion))
        {
            ct.ThrowIfCancellationRequested();
            var path = Path.Combine(root, pack.Vendor, pack.Name, version, pack.Entry.Id + ".pdsc");
            if (Load(path, pack.Entry) is { } xml) local[version] = xml;
        }
        var releases = new Dictionary<string, XElement>();
        foreach (var doc in new[] { main }.Concat(local.Values))
        {
            foreach (var release in doc?.Element("releases")?.Elements("release") ?? [])
            {
                string version = Attr(release, "version");
                if (ValidVersion(version)) releases.TryAdd(version, release);
            }
        }
        // Older downloads can outlive a release being removed from the online PDSC.
        var folder = CachedArchive.Folder(root);
        string prefix = pack.Entry.Id + ".";
        var archives = Directory.Exists(folder) ? Directory.EnumerateFiles(folder, "*.pack")
            .Select(path => Path.GetFileNameWithoutExtension(path))
            .Where(name => name.StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
            .Select(name => name[prefix.Length..]) : [];
        var versions = new[] { pack.Version }.Concat(releases.Keys).Concat(pack.Local).Concat(archives).Where(ValidVersion).Distinct();
        var results = new List<ReleaseInfo>();
        foreach (string version in versions)
        {
            ct.ThrowIfCancellationRequested();
            var entry = pack.Entry with { Version = version };
            var archive = CachedArchive.PathFor(root, entry);
            bool cached = File.Exists(archive);
            var release = releases.GetValueOrDefault(version);
            var actual = local.GetValueOrDefault(version);
            if (actual == null && cached && Load(Path.ChangeExtension(archive, ".pdsc"), entry) is { } saved &&
                saved.Element("releases")?.Element("release") is { } first && Attr(first, "version") == version)
            {
                actual = saved;
                release ??= first;
            }
            var source = release?.Parent?.Parent;
            var doc = actual ?? source ?? main;
            string baseUrl = Text(source, "url");
            string custom = Attr(release, "url").Trim();
            var meta = new Descriptor(version, Text(doc, "description"), baseUrl, custom, []);
            var target = new Package(entry, meta, pack.Local);
            string location = target.Current ? InstalledPath(root, target) : "";
            string url = "";
            if (pack.Version.Length > 0 && (release != null || version == pack.Version))
            {
                try { url = target.Source().AbsoluteUri; }
                catch (UriFormatException) { }
            }
            var dependencies = doc?.Element("requirements")?.Element("packages")?.Elements("package")
                .Select(p => $"{Attr(p, "vendor")}::{Attr(p, "name")}  {Attr(p, "version")}".Trim()).ToArray() ?? [];
            var licenses = doc?.Element("licenseSets")?.Descendants("license")
                .Select(x => Attr(x, "title") is { Length: > 0 } title ? title : Attr(x, "name"))
                .Where(x => x.Length > 0).Distinct().ToArray() ?? [];
            var fields = new List<string>();
            if (location != "") fields.Add("安装位置    " + location);
            if (cached) fields.Add("Keil 共享缓存    " + archive);
            if (url != "") fields.Add("下载地址    " + url);
            if (Text(doc, "repository") is { Length: > 0 } repo) fields.Add("源码仓库    " + repo);
            if (Attr(release, "tag") is { Length: > 0 } tag) fields.Add("版本标签    " + tag);
            string license = licenses.Length > 0 ? string.Join("、", licenses) : Text(doc, "license");
            if (license != "") fields.Add("许可    " + license);
            fields.Add("声明依赖    " + (dependencies.Length == 0 ? "未列出" : string.Join("\n                  ", dependencies)));
            if (actual == null && doc != null)
                fields.Add("许可和依赖来自软件包描述文件，历史版本以实际归档为准。");
            string notes = Clean(release?.Value);
            results.Add(new(target, Attr(release, "date"), notes.Length > 0 ? notes : "此版本未提供发布说明。",
                meta.Summary.Length > 0 ? meta.Summary : pack.Summary, location, string.Join("\n", fields),
                version == pack.Version, cached, url.Length > 0 || cached));
        }
        return results.ToArray();
    }
}
