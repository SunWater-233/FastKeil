using System.IO.Compression;

namespace FastKeil.Core;

public enum InstallChoice { Skip, PackageOnly, IncludeDependencies }

public sealed record PackLicense(string Package, string Text, string[] Dependencies)
{
    public static PackLicense Read(Stream archive, Entry entry)
    {
        using var zip = new ZipArchive(archive, ZipArchiveMode.Read, leaveOpen: true);
        using var stream = (zip.GetEntry(entry.Id + ".pdsc") ??
            throw new InvalidDataException("安装包缺少描述文件")).Open();
        var xml = Parse.Root(stream, "package");
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        void Add(string? value)
        {
            if (!string.IsNullOrWhiteSpace(value))
                names.Add(value.Trim().Replace('\\', '/').TrimStart('.', '/'));
        }
        Add(xml.Element("license")?.Value);
        foreach (var set in xml.Element("licenseSets")?.Elements("licenseSet") ?? [])
            if ((string?)set.Attribute("gating") is not ("false" or "0"))
                foreach (var license in set.Elements("license")) Add((string?)license.Attribute("name"));

        var texts = new List<string>();
        long remaining = 4 * 1024 * 1024;
        foreach (string name in names)
        {
            var part = zip.GetEntry(name) ?? zip.Entries.FirstOrDefault(e =>
                string.Equals(e.FullName, name, StringComparison.OrdinalIgnoreCase));
            if (part == null && names.Any(n => n.StartsWith(name.TrimEnd('/') + "/", StringComparison.OrdinalIgnoreCase)))
                continue;
            if (part == null || part.Length == 0 || part.Length > remaining)
                throw new InvalidDataException($"无法读取包内许可 {name}，未安装。请用原版安装器检查。");
            remaining -= part.Length;
            using var reader = new StreamReader(part.Open());
            string text = reader.ReadToEnd().Trim();
            if (text.Length == 0 || text.Contains('\0'))
                throw new InvalidDataException($"许可 {name} 不是可显示的文本，请用原版安装器检查。");
            texts.Add(name + "\n\n" + text);
        }
        var deps = xml.Element("requirements")?.Element("packages")?.Elements("package")
            .Select(p => $"{p.Attribute("vendor")?.Value}::{p.Attribute("name")?.Value}  {p.Attribute("version")?.Value}".Trim())
            .ToArray() ?? [];
        return new(entry.Id + "  " + entry.Version, string.Join("\n\n────────────────\n\n", texts), deps);
    }
}
