using System.Xml;
using System.Xml.Linq;
using System.Text.Json.Serialization;

namespace FastKeil.Core;

public record BoardRef(string Vendor, string Name, string Revision)
{
    [JsonIgnore] public string Key => Vendor + "::" + Name;
}
public record BoardSpec(BoardRef Board, string Description, string[] Chips);
public record ExampleSpec(string Name, string Description, string Folder, string Project, string Format, BoardRef[] Boards)
{
    [JsonIgnore] public bool IsKeil => IsProject(Project);
    public static bool IsProject(string path) => Path.GetExtension(path).ToLowerInvariant() is ".uvprojx" or ".uvproj" or ".uvmpw";
}
public record ExampleItem(Package Pack, string Version, bool Installed, ExampleSpec Spec)
{
    // Some vendors reuse a single workspace path for several distinct board targets.
    public string Id { get; } = Pack.Entry.Id + "@" + Version + "/" + Spec.Folder + "/" + Spec.Project
        + "\u001f" + Spec.Name + "\u001f" + string.Join("\u001f", Spec.Boards.Select(b => b.Key + "@" + b.Revision));
    public string Source => Pack.Entry.Id + "  " + Version;
    public string BoardNames => Spec.Boards.Length == 0 ? "通用示例" : string.Join("、", Spec.Boards.Select(b => b.Name));
    public string State => Installed ? "已安装" : "需安装";
    public string Search => $"{Spec.Name} {Spec.Description} {Spec.Folder} {Spec.Project} {Source}";
    public override string ToString() => Spec.Name;
}

public record BoardGroup(string Key, string Vendor, string Name, string Description, string[] Devices,
    string[] Packages, ExampleItem[] Examples)
{
    public string Caption => Devices.Length == 0 ? Description : string.Join(" · ", Devices.Take(4));
}
public record BoardResults(BoardGroup[] Boards, ExampleItem[] Examples);
public sealed record BoardCatalog(BoardGroup[] Boards, ExampleItem[] Examples)
{
    static readonly StringComparer IgnoreCase = StringComparer.OrdinalIgnoreCase;
    public static BoardSpec[] ReadBoards(XElement root) =>
        root.Element("boards")?.Elements("board").Select(b => new BoardSpec(Reference(b),
            b.Element("description")?.Value.Trim() ?? "",
            b.Elements().Where(e => e.Name == "mountedDevice" || e.Name == "compatibleDevice")
                .Select(e => Attr(e, "Dname")).Where(s => s != "").Distinct().ToArray())).ToArray() ?? [];

    static string Attr(XElement e, string key) => ((string?)e.Attribute(key) ?? "").Trim();
    static BoardRef Reference(XElement b) => new(Attr(b, "vendor"), Attr(b, "name"), Attr(b, "revision"));

    public static ExampleSpec[] ReadExamples(XElement root)
    {
        var result = new List<ExampleSpec>();
        foreach (var example in root.Element("examples")?.Elements("example") ?? [])
        {
            var environments = example.Element("project")?.Elements("environment").Where(e => Attr(e, "load") != "").ToArray() ?? [];
            var boards = example.Elements("board").Select(Reference).ToArray();
            var projects = environments.Where(e => ExampleSpec.IsProject(Attr(e, "load"))).ToArray();
            if (projects.Length == 0) projects = environments.OrderByDescending(e => Attr(e, "name") == "csolution").Take(1).ToArray();
            foreach (var env in projects)
            {
                string load = Attr(env, "load");
                string format = ExampleSpec.IsProject(load) ? (load.EndsWith(".uvmpw", StringComparison.OrdinalIgnoreCase) ? "工作区" : "µVision") :
                    Attr(env, "name") == "csolution" ? "CMSIS" : Attr(env, "name");
                result.Add(new(Attr(example, "name"), example.Element("description")?.Value.Trim() ?? "",
                    Attr(example, "folder"), Path.Combine(Attr(env, "folder"), load), format, boards));
            }
        }
        return result.ToArray();
    }

    public static BoardCatalog Build(Package[] packages, string root, Action<string> warn, CancellationToken token)
    {
        var specs = new List<(BoardSpec Spec, string Pack)>();
        var demos = new List<ExampleItem>();
        foreach (var pack in packages)
        {
            token.ThrowIfCancellationRequested();
            void Add(Descriptor data, string version, bool installed)
            {
                specs.AddRange(data.Boards.Select(b => (b, pack.Entry.Id)));
                demos.AddRange(data.Examples.Select(e => new ExampleItem(pack, version, installed, e)));
            }
            foreach (string version in pack.Local)
            {
                try
                {
                    var target = pack with { Entry = pack.Entry with { Version = version } };
                    using var file = File.OpenRead(Path.Combine(History.InstalledPath(root, target), pack.Entry.Id + ".pdsc"));
                    Add(Parse.Pdsc(file, pack.Entry), version, true);
                }
                catch (Exception ex) when (ex is IOException or InvalidDataException or UnauthorizedAccessException or XmlException)
                { warn(pack.Entry.Id + " " + version + " · " + ex.Message); }
            }
            if (pack.Data is { } data && !pack.Local.Contains(data.Version)) Add(data, data.Version, false);
        }
        // An example can reference a board defined in a different pack, or have no board at all.
        var grouped = specs.ToLookup(x => x.Spec.Board.Key, IgnoreCase);
        var links = demos.SelectMany(x => x.Spec.Boards.Select(b => (Board: b, Item: x))).ToLookup(x => x.Board.Key, IgnoreCase);
        var all = specs.Select(x => x.Spec.Board).Concat(demos.SelectMany(x => x.Spec.Boards))
            .DistinctBy(b => b.Key, IgnoreCase).OrderBy(b => b.Key, IgnoreCase);
        var boards = new List<BoardGroup>();
        foreach (var b in all)
        {
            var definitions = grouped[b.Key];
            var examples = links[b.Key].Select(l => l.Item).DistinctBy(x => x.Id).ToArray();
            var devices = definitions.SelectMany(x => x.Spec.Chips).Distinct(IgnoreCase).ToArray();
            var ids = definitions.Select(x => x.Pack).Concat(examples.Select(x => x.Pack.Entry.Id)).Distinct(IgnoreCase).ToArray();
            string description = definitions.Select(x => x.Spec.Description).FirstOrDefault(s => s != "") ?? "";
            var revisions = definitions.Select(x => x.Spec.Board.Revision).Where(s => s != "").Distinct().ToArray();
            if (revisions.Length > 0) description += "  ·  " + string.Join(", ", revisions);
            boards.Add(new(b.Key, b.Vendor, b.Name, description, devices, ids, examples));
        }
        return new(boards.ToArray(), demos.OrderByDescending(x => x.Installed).ThenByDescending(x => x.Spec.IsKeil)
            .ThenBy(x => x.Spec.Name, IgnoreCase).ToArray());
    }

    public BoardResults Filter(string text, int filter, CancellationToken ct)
    {
        var q = text.Trim();
        bool Match(string value) => value.Contains(q, StringComparison.OrdinalIgnoreCase);
        bool Allowed(ExampleItem item) => filter switch { 1 => item.Installed, 2 => item.Pack.Upgradable, _ => true };
        var boards = new List<BoardGroup>();
        var shown = new HashSet<string>();
        foreach (var board in Boards)
        {
            ct.ThrowIfCancellationRequested();
            bool boardMatch = q.Length == 0 || Match(board.Key) || Match(board.Description) || board.Devices.Any(Match);
            var examples = board.Examples.Where(x => Allowed(x) && (boardMatch || Match(x.Search))).ToArray();
            if (examples.Length == 0 && (filter != 0 || !boardMatch && !board.Packages.Any(Match))) continue;
            boards.Add(board with { Examples = examples });
            foreach (var e in examples) shown.Add(e.Id);
        }
        return new(boards.ToArray(), Examples.Where(x => Allowed(x) && (shown.Contains(x.Id) ||
            x.Spec.Boards.Length == 0 && (q.Length == 0 || Match(x.Search)))).ToArray());
    }
}
