using FastKeil.Core;
using System.IO.Compression;
using System.Text;
using System.Diagnostics;
using System.Collections.Concurrent;

static void Check(bool ok, string name)
{
    if (!ok) throw new Exception("FAIL: " + name);
    Console.WriteLine("PASS: " + name);
}
static string Pdsc(string name, string version) => $"""
<package><vendor>Test</vendor><name>{name}</name><url>https://example.test/</url>
<releases><release version="{version}"/></releases><devices><family Dvendor="Vendor:1" Dfamily="C">
<processor Dcore="M4"/><device Dname="TEST1234"><variant Dvariant="TEST1234Tx"/></device>
</family></devices></package>
""";
static string Index(int count, string version) => "<index><pindex>" + string.Concat(Enumerable.Range(0, count).Select(i =>
    $"<pdsc url='https://example.test/' vendor='Test' name='Pack{i}' version='{version}'/>")) + "</pindex></index>";
static byte[] Zip(string name, string version = "2.0.0", bool licensed = false)
{
    using var stream = new MemoryStream();
    using (var zip = new ZipArchive(stream, ZipArchiveMode.Create, true))
    {
        var xml = Pdsc(name, version);
        if (licensed)
        {
            using var license = new StreamWriter(zip.CreateEntry("LICENSE").Open());
            license.Write("FastKeil mock license");
            xml = xml.Replace("<releases>", "<license>LICENSE</license><licenseSets><licenseSet gating='true'><license name='LICENSE'/></licenseSet></licenseSets><releases>");
        }
        using var writer = new StreamWriter(zip.CreateEntry($"Test.{name}.pdsc").Open());
        writer.Write(xml);
    }
    return stream.ToArray();
}
var temp = Directory.CreateTempSubdirectory("FastKeil-");
try
{
    var root = temp.FullName;
    var branches = DeviceNode.Build([
        new("A1","Acme","MCU","M0","One.A"),
        new("A1","ACME","Mcu","M0","Two.A"),
        new("A2","Acme","MCU","M4","One.A"),
        new("A3","Acme","Other","M4","Three.B"),
        new("A1","Beta","MCU","M3","Four.B")
    ], true, default);
    Check(branches.Length == 2 && branches[0].Count == 3 && branches[0].Children.Length == 2 &&
        branches[0].Children[0].Children[0].Packages.SequenceEqual(["One.A", "Two.A"]) &&
        branches[0].Children[0].IsExpanded, "device hierarchy, duplicate models and multiple matching packs");
    Check(History.IsNewer("1.2.3", "1.2.3-rc.2") && History.IsNewer("1.2.3-rc.10", "1.2.3-rc.2") &&
        !History.IsNewer("1.2.3+build", "1.2.3") && !History.IsNewer("1.2.3", "1.3.0"), "release ordering");
    var catalog = new Catalog(root, Path.Combine(root, "cache.json"));
    Directory.CreateDirectory(catalog.Web);
    File.WriteAllText(catalog.IndexPath, Index(2, "1.0.0"));
    var old = Path.Combine(catalog.Web, "Test.Pack0.pdsc");
    File.WriteAllText(old, Pdsc("Pack0", "1.0.0"));
    var before = catalog.Load(default);
    var sampleXml = Pdsc("Pack0", "1.0.0").Replace("</package>", """
        <boards><board vendor="Test" name="Board1"><mountedDevice Dname="TEST1234"/></board></boards>
        <examples>
         <example name="Blink" folder="Examples/Blink"><board vendor="Test" name="Board1"/><project>
           <environment name="iar" load="demo.ewp"/><environment name="uv" folder="MDK" load="demo.uvprojx"/>
         </project></example>
         <example name="Blink" folder="Examples/Blink"><board vendor="Test" name="Board2"/><project>
           <environment name="uv" folder="MDK" load="demo.uvprojx"/>
         </project></example>
        </examples></package>
        """);
    var testPack = before.Packs[0];
    using var doc = new MemoryStream(Encoding.UTF8.GetBytes(sampleXml));
    var parsed = Parse.Pdsc(doc, testPack.Entry);
    var library = BoardCatalog.Build([testPack with { Data = parsed }], root, Console.WriteLine, default);
    var result = library.Filter("TEST1234", 0, default);
    Check(result.Examples.Length == 1 && result.Examples[0].BoardNames == "Board1" && result.Examples[0].Spec.IsKeil &&
        result.Examples[0].Spec.Project == Path.Combine("MDK", "demo.uvprojx") && library.Filter("", 1, default).Examples.Length == 0,
        "board filtering separates reused paths and prefers Keil");
    Check(before.Devices.Length == 2 && before.Devices[1].Core == "M4" && catalog.Load(default).Parsed == 0, "variants, inherited processor, warm cache");
    var handler = new Mock();
    using var http = new HttpClient(handler);
    var folder = Path.Combine(root, "downloads");
    var service = new Transfers(catalog, root, folder, "unused", http);
    var log = new Recorder();
    handler.Respond = name => Encoding.UTF8.GetBytes(name == "index.pidx" ? Index(5, "2.0.0") :
        name == "Test.Pack0.pdsc" ? "<html>blocked</html>" : Pdsc(name.Split('.')[1], "2.0.0"));
    await service.Refresh(before, 2, log, default);
    var after = catalog.Load(default);
    Check(handler.Peak == 2 && after.Parsed == 4 && after.Packs.Length == 5, "bounded concurrent metadata downloads");
    Check(log.Items.Count(j => j.Failed) == 1 && File.ReadAllText(old) == Pdsc("Pack0", "1.0.0"), "bad response isolated and original preserved");
    handler.Calls.Clear();
    handler.Respond = name => Encoding.UTF8.GetBytes(name == "index.pidx" ? Index(5, "2.0.0") : Pdsc(name.Split('.')[1], "2.0.0"));
    await service.Refresh(after, 2, log, default);
    var complete = catalog.Load(default);
    Check(handler.Calls.Count == 2 && complete.Parsed == 1, "retry only missing/stale metadata");
    handler.Calls.Clear();
    await service.Refresh(complete, 2, log, default);
    Check(handler.Calls.Count == 1, "no unchanged PDSC refetch");
    handler.Peak = 0;
    handler.Respond = name => Zip(name.Split('.')[1]);
    await service.Fetch(complete.Packs, 3, false, log, default);
    Check(handler.Peak == 3 && Directory.GetFiles(folder, "*.pack").Length == 5, "parallel validated pack downloads");
    handler.Calls.Clear();
    await service.Fetch(complete.Packs, 3, false, log, default);
    Check(handler.Calls.IsEmpty, "cache reuse");
    using var cancel = new CancellationTokenSource(10);
    try { await service.Refresh(complete, 2, log, cancel.Token); throw new Exception("expected cancellation"); }
    catch (OperationCanceledException) { }
    Check(!Directory.EnumerateFiles(root, "*.tmp", SearchOption.AllDirectories).Any(), "cancel leaves no partial files");
    handler.Respond = _ => Encoding.UTF8.GetBytes("<html/>");
    try { await service.Refresh(complete, 2, log, default); throw new Exception("expected invalid index"); }
    catch (InvalidDataException) { }
    Check(catalog.Load(default).Packs.Length == 5, "reject invalid index");
    var releases = Pdsc("Pack0", "2.0.0").Replace("</releases>",
        """<release version="1.0.0" date="2022-05-01" url="https://example.test/special.pack">Initial release</release></releases>""");
    File.WriteAllText(old, releases);
    var list = service.Versions(complete.Packs[0], default);
    Check(list.Length == 2 && list[0].Latest && list[1].Date == "2022-05-01" && list[1].Notes == "Initial release" &&
        list[1].Target.Source().AbsoluteUri == "https://example.test/special.pack", "version, notes and URL override");
    handler.Respond = _ => Zip("Pack0", "1.0.0");
    await service.Fetch([list[1].Target], 1, false, log, default);
    Check(File.Exists(Path.Combine(folder, "Test.Pack0.1.0.0.pack")), "historical version download");
    if (args.Contains("--cli"))
    {
        string cli = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Keil_v5", "ARM", "cmsis-toolbox", "bin", "cpackget.exe");
        Directory.CreateDirectory(Path.Combine(root, ".Local"));
        Directory.CreateDirectory(Path.Combine(root, ".Download"));
        File.WriteAllText(Path.Combine(catalog.Web, "update.cfg"), $"Date={DateTime.Now:dd-MM-yyyy}\nAuto=false\n");
        var real = new Transfers(catalog, root, folder, cli, http);
        var report = new Recorder();
        async Task Add(Package item)
        {
            await real.Fetch([item], 1, true, report, default);
            Console.WriteLine(report.Items.Last());
            Check(report.Items.Last().State == "已安装", "cpackget add " + item.Version);
        }
        await Add(list[1].Target);
        var first = real.Read(default).Packs[0];
        Check(first.Upgradable && first.Local.SequenceEqual(["1.0.0"]), "update available");
        await Add(first);
        var both = real.Read(default).Packs[0];
        Check(both.Current && both.Local.Length == 2 && !both.Upgradable, "update preserves prior version");
        var history = real.Versions(both, default);
        var prior = history.Single(x => x.Version == "1.0.0");
        await real.Remove(prior.Target, report, default);
        Console.WriteLine(report.Items.Last());
        Check(real.Read(default).Packs[0].Local.SequenceEqual(["2.0.0"]) &&
            File.Exists(Path.Combine(root, ".Download", "Test.Pack0.1.0.0.pack")), "exact uninstall retains latest version and cache");
        await real.Remove(list[1].Target, report, default);
        Check(report.Items.Last().Failed && real.Read(default).Packs[0].Current, "stale uninstall refused");
        await real.Remove(history.Single(x => x.Version == "2.0.0").Target, report, default);
        Check(real.Read(default).Packs[0].Local.Length == 0, "last version removed");
        var licensed = complete.Packs[1];
        File.WriteAllBytes(Path.Combine(folder, licensed.Entry.Archive), Zip("Pack1", "2.0.0", true));
        var answer = InstallChoice.Skip;
        var confirmations = 0;
        var interactive = new Transfers(catalog, root, folder, cli, http, (review, ct) =>
        {
            if (review.Text.Contains("FastKeil mock license") && review.Package == "Test.Pack1  2.0.0") confirmations++;
            return Task.FromResult(answer);
        });
        await interactive.Fetch([licensed], 1, true, report, default);
        Check(confirmations == 1 && report.Items.Last().State == "已跳过" && !real.Read(default).Packs[1].Current, "skip leaves licensed pack uninstalled");
        answer = InstallChoice.PackageOnly;
        await interactive.Fetch([licensed], 1, true, report, default);
        Console.WriteLine(report.Items.Last());
        Check(confirmations == 2 && report.Items.Last().State == "已安装" && real.Read(default).Packs[1].Current, "confirmed licensed pack installed without terminal");
        await interactive.Remove(real.Read(default).Packs[1], report, default);
        Check(!report.Items.Last().Failed, "remove licensed test fixture");
    }
    if (args.Contains("--local"))
    {
        string pk = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Arm", "Packs");
        var local = new Catalog(pk, Path.Combine(root, "local.json"));
        var sw = Stopwatch.StartNew();
        var state = local.Load(default);
        var available = state.Library.Filter("", 1, default);
        Console.WriteLine($"Boards: {state.Library.Boards.Length}, examples: {state.Library.Examples.Length}, installed: {available.Examples.Length}");
        var simulator = available.Boards.Single(b => b.Key == "Keil::uVision Simulator");
        Check(simulator.Examples.Any(x => x.Spec.Name.Contains("Blinky")) &&
            state.Library.Filter("Blinky", 1, default).Boards.Any(b => b.Key == simulator.Key), "cross-pack board and example lookup");
        string projects = Directory.CreateDirectory(Path.Combine(root, "示例 测试")).FullName;
        int workspaces = 0, keil = 0;
        foreach (var example in available.Examples)
        {
            var copy = await ExampleCopy.Create(pk, example, projects, default);
            if (!File.Exists(copy.Project) || new FileInfo(copy.Project).IsReadOnly) throw new Exception(example.Id);
            if (!example.Spec.IsKeil) continue;
            keil++;
            var command = copy.KeilCommand("UV4.exe");
            if (command.ArgumentList.Single() != copy.Project || command.WorkingDirectory != Path.GetDirectoryName(copy.Project))
                throw new Exception("incorrect Keil command");
            if (copy.Project.EndsWith(".uvmpw", StringComparison.OrdinalIgnoreCase))
            {
                var children = System.Xml.Linq.XDocument.Load(copy.Project).Descendants("PathAndName").ToArray();
                if (children.Length == 0 || children.Any(p => !File.Exists(Path.Combine(command.WorkingDirectory, p.Value))))
                    throw new Exception("broken workspace " + example.Id);
                workspaces++;
            }
        }
        Console.WriteLine($"Copied all {available.Examples.Length} examples; {keil} µVision targets, including {workspaces} workspaces");
        var blinky = simulator.Examples.First(x => x.Spec.Name.Contains("Blinky"));
        var firstCopy = await ExampleCopy.Create(pk, blinky, projects, default);
        File.WriteAllText(firstCopy.Project, "local changes");
        var secondCopy = await ExampleCopy.Create(pk, blinky, projects, default);
        Check(firstCopy.Folder != secondCopy.Folder && File.ReadAllText(firstCopy.Project) == "local changes", "never overwrite edited example");
        try
        {
            await ExampleCopy.Create(pk, blinky with { Spec = blinky.Spec with { Project = @"..\outside.uvprojx" } }, projects, default);
            throw new Exception("Unsafe entry accepted");
        }
        catch (InvalidDataException) { }
        try
        {
            await ExampleCopy.Create(pk, blinky, projects, new CancellationToken(true));
            throw new Exception("copy not canceled");
        }
        catch (OperationCanceledException) { }
        Check(!Directory.EnumerateDirectories(projects, ".FastKeil-*").Any(), "reject paths outside example and clean up cancellation");
        var tree = DeviceNode.Build(state.Devices, false, default);
        Console.WriteLine($"Tree: {tree.Length} vendors, {tree.Sum(n => n.Children.Length)} families, {tree.Sum(n => n.Count)} models");
        Check(tree.SelectMany(x => x.Children).SelectMany(x => x.Children).Sum(x => x.Packages.Length) ==
            state.Devices.Select(x => (x.Vendor.Trim().ToUpperInvariant(), x.Family.Trim().ToUpperInvariant(), x.Name.Trim().ToUpperInvariant(), x.Pack)).Distinct().Count(),
            "tree retains all model to package mappings");
        Console.WriteLine($"{state.Devices.Length} devices {state.Packs.Length} packs {sw.ElapsedMilliseconds}ms");
        sw.Restart();
        state = local.Load(default);
        Console.WriteLine($"warm {sw.ElapsedMilliseconds}ms");
        var versions = new Transfers(local, pk, folder, "unused", http).Versions(state.Packs.Single(p => p.Entry.Id == "Keil.STM32F1xx_DFP"), default);
        Check(versions.Length >= 13 && versions.Any(x => x.Version == "2.4.0" && x.Notes.Contains("Library")), "real history and release notes");
        foreach (string q in new[] { "STM32F103C8T6", "GD32F407VET6", "STM32F407VGT6" })
        {
            var match = state.Find(q, 0, default);
            Check(match.Packs.Length > 0 && match.Devices.Length > 0, q + " " + match.Devices[0].Name + " " + match.Packs[0].Entry.Id);
        }
        if (args.Contains("--online"))
        {
            using var client = new HttpClient();
            var live = new Transfers(local, pk, folder, "unused", client);
            var report = new Recorder();
            await live.Fetch(state.Packs.Where(p => p.Entry.Id == "ARM.Cortex_DFP").ToArray(), 2, false, report, default);
            foreach (var j in report.Items) Console.WriteLine(j);
            Check(report.Items.Any(j => j.State == "已下载"), "real Cortex_DFP download, temporary folder only");
        }
    }
}
finally
{
    foreach (var file in temp.EnumerateFiles("*", SearchOption.AllDirectories))
        if (file.IsReadOnly) file.IsReadOnly = false;
    temp.Delete(true);
}

sealed class Recorder : IProgress<Job>
{
    public readonly ConcurrentQueue<Job> Items = new();
    public void Report(Job job) => Items.Enqueue(job);
}
sealed class Mock : HttpMessageHandler
{
    public Func<string, byte[]> Respond = null!;
    public readonly ConcurrentQueue<string> Calls = new();
    int running;
    public int Peak;
    protected override async Task<HttpResponseMessage> SendAsync(HttpRequestMessage request, CancellationToken ct)
    {
        string name = request.RequestUri!.Segments.Last();
        Calls.Enqueue(name);
        lock (Calls) Peak = Math.Max(++running, Peak);
        try
        {
            await Task.Delay(80, ct);
            return new() { Content = new ByteArrayContent(Respond(name)) };
        }
        finally { lock (Calls) running--; }
    }
}
