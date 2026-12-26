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
    var folder = Path.Combine(root, ".Download");
    new FileInfo(catalog.IndexPath).IsReadOnly = true;
    var service = new Transfers(catalog, root, "unused", http);
    var log = new Recorder();
    handler.Respond = name => Encoding.UTF8.GetBytes(name == "index.pidx" ? Index(5, "2.0.0") :
        name == "Test.Pack0.pdsc" ? "<html>blocked</html>" : Pdsc(name.Split('.')[1], "2.0.0"));
    await service.Refresh(before, 2, log, default);
    var after = catalog.Load(default);
    Check(new FileInfo(catalog.IndexPath).IsReadOnly, "update shared read-only index and retain attribute");
    Check(handler.Peak == 2 && after.Parsed == 4 && after.Packs.Length == 5, "bounded concurrent metadata downloads");
    Check(log.Items.Count(j => j.Failed) == 1 && File.ReadAllText(old) == Pdsc("Pack0", "1.0.0"), "bad response isolated and original preserved");
    var failedPdsc = log.Items.Single(j => j.Failed);
    Check(failedPdsc.CanRetry && failedPdsc.Retry?.Kind == RetryKind.RefreshPdsc && failedPdsc.Retry.Entry?.Id == "Test.Pack0", "failed PDSC carries granular retry target");
    handler.Calls.Clear();
    handler.Respond = name => Encoding.UTF8.GetBytes(name == "index.pidx" ? Index(5, "2.0.0") : Pdsc(name.Split('.')[1], "2.0.0"));
    var retryLog = new Recorder();
    await service.Retry([failedPdsc.Retry!], after, 2, retryLog, default);
    var complete = catalog.Load(default);
    Check(handler.Calls.Count == 1 && handler.Calls.Single() == "Test.Pack0.pdsc" && complete.Parsed == 1 &&
        retryLog.Items.Any(j => j.Name == "Test.Pack0" && j.State == "已同步"), "single failed PDSC retried without refetching index");
    handler.Calls.Clear();
    await service.Refresh(complete, 2, log, default);
    Check(handler.Calls.Count == 1, "no unchanged PDSC refetch");
    // Proxy, mirror rules, and settings persistence tests
    var settingsPath = Path.Combine(root, "settings.json");
    var store = new SettingsStore(settingsPath);
    var customSettings = new NetworkSettings
    {
        ProxyMode = ProxyMode.Custom,
        ProxyAddress = "socks5://alice:s3cr3t@127.0.0.1:1080",
        IndexUrl = "https://mirror.test/pack/index.pidx",
        Mirrors = [new("https://example.test", "https://mirror.test/packs")],
        FallbackToOrigin = true,
        TimeoutSeconds = 45
    };
    store.Save(customSettings);
    var reloaded = SettingsStore.Load(settingsPath);
    Check(reloaded.ProxyMode == ProxyMode.Custom && reloaded.ProxyAddress == customSettings.ProxyAddress &&
        reloaded.Mirrors.Length == 1 && reloaded.EffectiveTimeoutSeconds == 45, "settings persistence round-trip");
    var dynProxy = new DynamicWebProxy(() => store.Current);
    var targetUri = new Uri("https://www.keil.com/pack/index.pidx");
    var cred = dynProxy.Credentials?.GetCredential(targetUri, "Basic");
    Check(!dynProxy.IsBypassed(targetUri) && dynProxy.GetProxy(targetUri)?.Scheme == "socks5" &&
        cred?.UserName == "alice" && cred?.Password == "s3cr3t", "dynamic proxy and credentials");
    store.Save(customSettings with { ProxyMode = ProxyMode.Direct });
    Check(dynProxy.IsBypassed(targetUri), "direct proxy mode bypasses proxy");
    Check(new NetworkSettings { ProxyMode = ProxyMode.Custom, ProxyAddress = "not-a-uri" }.Validate() != null, "invalid proxy rejected");
    // Mirror routing and automatic fallback to origin
    var mirrorUris = new ConcurrentQueue<string>();
    var mirrorSettings = new NetworkSettings
    {
        Mirrors = [new("https://example.test/", "https://mirror.test/cdn/")],
        FallbackToOrigin = true
    };
    var mirroredService = new Transfers(catalog, Path.Combine(root, "mirror-test"), "unused", http, null, () => mirrorSettings);
    handler.RespondUri = uri =>
    {
        mirrorUris.Enqueue(uri.AbsoluteUri);
        if (uri.Host == "mirror.test") throw new HttpRequestException("mirror down");
        return Zip("Pack0", "2.0.0");
    };
    var mirrorLog = new Recorder();
    await mirroredService.Fetch([complete.Packs[0]], 1, false, mirrorLog, default);
    Check(mirrorUris.ToArray().SequenceEqual(["https://mirror.test/cdn/Test.Pack0.2.0.0.pack", "https://example.test/Test.Pack0.2.0.0.pack"]) &&
        mirrorLog.Items.Any(j => j.State == "已下载"), "mirror failure falls back to origin");
    mirrorUris.Clear();
    mirrorSettings = mirrorSettings with { FallbackToOrigin = false };
    var noFallbackLog = new Recorder();
    await mirroredService.Fetch([complete.Packs[1]], 1, false, noFallbackLog, default);
    var failedDownload = noFallbackLog.Items.Single(j => j.Failed);
    Check(mirrorUris.Count == 1 && mirrorUris.Single().StartsWith("https://mirror.test/cdn/") &&
        failedDownload.CanRetry && failedDownload.Retry?.Kind == RetryKind.DownloadPack, "mirror without fallback reports retryable download failure");
    handler.RespondUri = uri => Zip("Pack1", "2.0.0");
    var retryDlLog = new Recorder();
    await mirroredService.Retry([failedDownload.Retry!], complete, 1, retryDlLog, default);
    Check(retryDlLog.Items.Any(j => j.Name == "Test.Pack1.2.0.0.pack" && j.State == "已下载"), "single failed download retried cleanly");
    handler.RespondUri = null;
    // Local .pack verification tests (including renamed file & path traversal rejection)
    var renamedPack = Path.Combine(root, "downloaded_copy (1).pack");
    File.WriteAllBytes(renamedPack, Zip("Pack0", "2.0.0"));
    var verifiedLocal = Transfers.VerifyLocalPack(renamedPack);
    Check(verifiedLocal.Id == "Test.Pack0" && verifiedLocal.Version == "2.0.0", "verify renamed local .pack");
    var badZip = Path.Combine(root, "traversal.pack");
    using (var badStream = File.Create(badZip))
    using (var z = new ZipArchive(badStream, ZipArchiveMode.Create))
    {
        using var w = new StreamWriter(z.CreateEntry("../evil.txt").Open());
        w.Write("x");
    }
    try { Transfers.VerifyLocalPack(badZip); throw new Exception("traversal accepted"); }
    catch (InvalidDataException) { Check(true, "reject local .pack with path traversal"); }
    // Keil UV4 command-line launch argument parsing & resolution tests
    var uvInstall = LaunchRequest.Parse(["--caller-hwnd", "0x001A0B2C", "--install-packs", "{Test:Pack0:2.0.0}{Test:Pack1:}"]);
    Check(!uvInstall.ForwardToOriginal && uvInstall.CallerHwnds.SequenceEqual([0x001A0B2C]) &&
        uvInstall.InstallPacks.Length == 2 &&
        uvInstall.InstallPacks[0] == new PackRequest("Test", "Pack0", "2.0.0", "Test:Pack0:2.0.0") &&
        uvInstall.InstallPacks[1] == new PackRequest("Test", "Pack1", "", "Test:Pack1:"), "parse UV4 --caller-hwnd and --install-packs");
    var uvQuery = LaunchRequest.Parse(["--caller-hwnd", "4528264", "--query-dfps", "{STM32F103C8:STMicroelectronics}"]);
    Check(!uvQuery.ForwardToOriginal && uvQuery.CallerHwnds.SequenceEqual([4528264]) &&
        uvQuery.QueryDfps.Length == 1 && uvQuery.QueryDfps[0].Token == "STM32F103C8:STMicroelectronics", "parse real UV4 --query-dfps args");
    // Keil shared-memory ring buffer protocol binary layout tests
    byte[] shm = new byte[KeilSharedMemory.TotalSize];
    System.Buffers.Binary.BinaryPrimitives.WriteUInt32LittleEndian(shm.AsSpan(0x0C, 4), KeilSharedMemory.DefaultCapacity);
    KeilSharedMemory.SetBusy(shm, true, 0x123456);
    Check(System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(0x04, 4)) == 0x123456 &&
        (System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(0x08, 4)) & 1) == 1, "shared memory busy flag and hwnd");
    Check(KeilSharedMemory.TryEnqueue(shm, KeilExtReqType.QueryDfp, true, "STM32F103C8:STMicroelectronics", "Keil::STM32F1xx_DFP@2.4.1"), "enqueue QueryDfp entry");
    int e0 = KeilSharedMemory.HeaderSize;
    string reqId = Encoding.UTF8.GetString(shm.AsSpan(e0 + 0x08, 256)).TrimEnd('\0');
    string payload = Encoding.UTF8.GetString(shm.AsSpan(e0 + 0x208, 256)).TrimEnd('\0');
    Check(System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(0x10, 4)) == 1 &&
        System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(0x14, 4)) == 1 &&
        System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(e0, 4)) == (uint)KeilExtReqType.QueryDfp &&
        System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(e0 + 0x04, 4)) == 0 &&
        reqId == "STM32F103C8:STMicroelectronics" && payload == "Keil::STM32F1xx_DFP@2.4.1", "shared memory entry binary offsets match UV4");
    KeilSharedMemory.SetBusy(shm, false, 0);
    Check((System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(shm.AsSpan(0x08, 4)) & 1) == 0, "shared memory clears busy flag");
    var (resolvedPacks, missingPacks) = LaunchRequest.ResolvePacks(complete, service,
        [new("Test", "Pack0", "2.0.0"), new("Unknown", "NoSuchPack", "1.0.0")], default);
    Check(resolvedPacks.Length == 1 && resolvedPacks[0].Entry.Id == "Test.Pack0" &&
        missingPacks.Length == 1 && missingPacks[0].Id == "Unknown.NoSuchPack", "resolve requested packs and detect missing");
    var uvSelect = LaunchRequest.Parse(["--select-device", "{Vendor:1:TEST1234}"]);
    var (term1, chips1, packs1) = LaunchRequest.ResolveDevice(complete, uvSelect.SelectDevices[0]);
    var uvSelectRev = LaunchRequest.Parse(["--select-device", "{TEST1234:Vendor:1}"]);
    var (term2, chips2, packs2) = LaunchRequest.ResolveDevice(complete, uvSelectRev.SelectDevices[0]);
    Check(!uvSelect.ForwardToOriginal && term1 == "TEST1234" && chips1.Length == 5 && packs1.Length == 5 &&
        term2 == "TEST1234" && chips2.Length == 5 && packs2.Length == 5, "parse and resolve UV4 --select-device in either field order");
    var helpReq = LaunchRequest.Parse(["--help"]);
    Check(helpReq.ForwardToOriginal, "--help forwards to original PackInstaller");
    var localArgReq = LaunchRequest.Parse([renamedPack]);
    Check(!localArgReq.ForwardToOriginal && localArgReq.LocalPacks.SequenceEqual([renamedPack]), "positional .pack arg handled natively");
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
    var cachedTarget = list[1].Target;
    var sharedPack = Path.Combine(folder, cachedTarget.Entry.Archive);
    var sharedPdsc = Path.ChangeExtension(sharedPack, "pdsc");
    Check(File.ReadAllText(sharedPdsc) == Pdsc("Pack0", "1.0.0") && File.ReadAllText(old) == releases,
        "versioned shared descriptor matches download, newest .Web descriptor intact");
    var preview = CachedArchive.Inspect(root, cachedTarget)!;
    Check(preview.FullName == sharedPack && preview.Size > 0, "single Keil cache preview");
    File.Delete(sharedPdsc);
    handler.Calls.Clear();
    await service.Fetch([cachedTarget], 1, false, log, default);
    Check(handler.Calls.IsEmpty && File.Exists(sharedPdsc), "reuse original pack and restore missing PDSC offline");
    File.WriteAllText(old, Pdsc("Pack0", "2.0.0"));
    Check(service.Versions(complete.Packs[0], default).Any(r => r.Version == "1.0.0" && r.Cached &&
        r.Metadata.Contains(sharedPack)), "show shared versions absent from current release list");
    File.WriteAllText(old, releases);
    if (OperatingSystem.IsWindows())
    {
        using var locked = File.OpenRead(sharedPack);
        try { preview.Delete(); throw new Exception("deleted locked file"); }
        catch (IOException) { Check(File.Exists(sharedPack), "locked cache deletion reports failure"); }
    }
    File.AppendAllText(sharedPack, "changed");
    try { preview.Delete(); throw new Exception("deleted changed file"); }
    catch (IOException) { Check(File.Exists(sharedPack), "reject changed cache after preview"); }
    new FileInfo(sharedPack).IsReadOnly = true;
    CachedArchive.Inspect(root, cachedTarget)!.Delete();
    var refreshed = service.Versions(complete.Packs[0], default);
    Check(!refreshed[1].Cached && refreshed[1].Downloadable && refreshed[0].Cached &&
        File.Exists(sharedPdsc) && File.Exists(renamedPack), "only exact archive removed, other version, metadata and original retained");
    try
    {
        CachedArchive.Inspect(root, cachedTarget with { Entry = cachedTarget.Entry with { Vendor = "../Test" } });
        throw new Exception("accepted unsafe archive");
    }
    catch (InvalidDataException) { Check(true, "reject unsafe cache paths"); }
    await service.Fetch([cachedTarget], 1, false, log, default);
    Check(File.Exists(sharedPack), "download again after cache deletion");
    var different = Path.Combine(root, "different.pack");
    File.WriteAllBytes(different, Zip("Pack0", "1.0.0", true));
    var clash = new Recorder();
    var originalBytes = File.ReadAllBytes(sharedPack);
    await service.InstallLocal([different], clash, default);
    Check(clash.Items.Last().Failed && clash.Items.Last().Note.Contains("内容不同") &&
        originalBytes.SequenceEqual(File.ReadAllBytes(sharedPack)), "local import cannot silently replace a different shared build");
    if (args.Contains("--cli"))
    {
        string cli = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Keil_v5", "ARM", "cmsis-toolbox", "bin", "cpackget.exe");
        Directory.CreateDirectory(Path.Combine(root, ".Local"));
        Directory.CreateDirectory(Path.Combine(root, ".Download"));
        File.WriteAllText(Path.Combine(catalog.Web, "update.cfg"), $"Date={DateTime.Now:dd-MM-yyyy}\nAuto=false\n");
        var real = new Transfers(catalog, root, cli, http);
        var report = new Recorder();
        async Task Add(Package item)
        {
            await real.Fetch([item], 1, true, report, default);
            Console.WriteLine(report.Items.Last());
            Check(report.Items.Last().State == "已安装", "cpackget add " + item.Version);
        }
        await Add(list[1].Target);
        Check(originalBytes.SequenceEqual(File.ReadAllBytes(sharedPack)) && File.Exists(sharedPdsc),
            "cpackget installs directly from shared archive without truncation");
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
        CachedArchive.Inspect(root, both)!.Delete();
        var installedRelease = real.Versions(real.Read(default).Packs[0], default).Single(x => x.Version == "2.0.0");
        Check(installedRelease.Target.Current && !installedRelease.Cached, "deleting shared archive preserves installed package");
        await real.Remove(history.Single(x => x.Version == "2.0.0").Target, report, default);
        Check(real.Read(default).Packs[0].Local.Length == 0, "last version removed");
        var licensed = complete.Packs[1];
        File.WriteAllBytes(Path.Combine(folder, licensed.Entry.Archive), Zip("Pack1", "2.0.0", true));
        var answer = InstallChoice.Skip;
        var confirmations = 0;
        var interactive = new Transfers(catalog, root, cli, http, (review, ct) =>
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
        // Local .pack drag-and-drop install + retry test (non-indexed custom vendor pack with renamed filename)
        var customDrop = Path.Combine(root, "custom_local (1).pack");
        File.WriteAllText(customDrop, "not-a-zip");
        var localLog = new Recorder();
        await interactive.InstallLocal([customDrop], localLog, default);
        var failedLocal = localLog.Items.Single(j => j.Failed);
        Check(failedLocal.CanRetry && failedLocal.Retry?.Kind == RetryKind.InstallLocalPack, "corrupt local .pack reports retryable failure");
        using (var customStream = File.Create(customDrop))
        using (var z = new ZipArchive(customStream, ZipArchiveMode.Create))
        {
            using (var lic = new StreamWriter(z.CreateEntry("LICENSE").Open())) lic.Write("Local custom license");
            using (var pw = new StreamWriter(z.CreateEntry("CustomVendor.DropPack.pdsc").Open()))
                pw.Write("""
                    <package><vendor>CustomVendor</vendor><name>DropPack</name><description>Local dropped package</description><url>https://example.test/</url>
                    <license>LICENSE</license><releases><release version="1.2.3"/></releases>
                    <devices><family Dvendor="CustomVendor:1" Dfamily="C"><processor Dcore="M33"/><device Dname="CUSTOM100"/></family></devices></package>
                    """);
        }
        var localConfirm = 0;
        var localInteractive = new Transfers(catalog, root, cli, http, (review, ct) =>
        {
            if (review.Text.Contains("Local custom license")) localConfirm++;
            return Task.FromResult(InstallChoice.PackageOnly);
        });
        var localRetryLog = new Recorder();
        await localInteractive.Retry([failedLocal.Retry!], real.Read(default), 1, localRetryLog, default);
        var afterDrop = real.Read(default);
        var droppedPack = afterDrop.Packs.SingleOrDefault(p => p.Entry.Id == "CustomVendor.DropPack");
        Check(localConfirm == 1 && localRetryLog.Items.Any(j => j.State == "已安装") &&
            droppedPack != null && droppedPack.Local.SequenceEqual(["1.2.3"]) &&
            droppedPack.Data?.Summary == "Local dropped package" &&
            afterDrop.Devices.Any(d => d.Name == "CUSTOM100"), "local .pack installed via retry and parsed by catalog");
        await localInteractive.Remove(droppedPack! with { Entry = droppedPack!.Entry with { Version = "1.2.3" } }, report, default);
        Check(!report.Items.Last().Failed, "remove local dropped pack fixture");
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
        var versions = new Transfers(local, pk, "unused", http).Versions(state.Packs.Single(p => p.Entry.Id == "Keil.STM32F1xx_DFP"), default);
        Check(versions.Length >= 13 && versions.Any(x => x.Version == "2.4.0" && x.Notes.Contains("Library")), "real history and release notes");
        foreach (string q in new[] { "STM32F103C8T6", "GD32F407VET6", "STM32F407VGT6" })
        {
            var match = state.Find(q, 0, default);
            Check(match.Packs.Length > 0 && match.Devices.Length > 0, q + " " + match.Devices[0].Name + " " + match.Packs[0].Entry.Id);
        }
        if (args.Contains("--online"))
        {
            using var client = new HttpClient();
            var live = new Transfers(local, root, "unused", client);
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
    foreach (var directory in temp.EnumerateDirectories("*", SearchOption.AllDirectories))
        if (directory.Attributes.HasFlag(FileAttributes.ReadOnly)) directory.Attributes &= ~FileAttributes.ReadOnly;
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
    public Func<Uri, byte[]>? RespondUri;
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
            byte[] data = RespondUri != null ? RespondUri(request.RequestUri!) : Respond(name);
            return new() { Content = new ByteArrayContent(data) };
        }
        finally { lock (Calls) running--; }
    }
}
