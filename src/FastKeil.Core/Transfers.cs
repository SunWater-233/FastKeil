using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO.Compression;
using System.Security.Cryptography;

namespace FastKeil.Core;

public enum RetryKind { RefreshIndex, RefreshPdsc, DownloadPack, InstallPack, InstallLocalPack, RemovePack }

public sealed record RetryTarget(RetryKind Kind, Entry? Entry = null, Package? Package = null, string? LocalFile = null);

public record Job(string Name, string State, string Note = "", bool Failed = false, RetryTarget? Retry = null)
{
    public bool CanRetry => Failed && Retry != null;
}

public interface IPackService
{
    Snapshot Read(CancellationToken token);
    ReleaseInfo[] Versions(Package pack, CancellationToken token);
    Task Remove(Package target, IProgress<Job> progress, CancellationToken token);
    Task Refresh(Snapshot old, int workers, IProgress<Job> progress, CancellationToken token);
    Task Fetch(Package[] items, int workers, bool install, IProgress<Job> progress, CancellationToken token);
    Task InstallLocal(string[] files, IProgress<Job> progress, CancellationToken token);
    Task Retry(RetryTarget[] targets, Snapshot current, int workers, IProgress<Job> progress, CancellationToken token);
}

public sealed class Transfers(Catalog catalog, string root, string cli, HttpClient http,
    Func<PackLicense, CancellationToken, Task<InstallChoice>>? confirm = null,
    Func<NetworkSettings>? settings = null) : IPackService
{
    NetworkSettings CurrentSettings => settings?.Invoke() ?? new();

    public Snapshot Read(CancellationToken token) => catalog.Load(token);
    public ReleaseInfo[] Versions(Package pack, CancellationToken token) =>
        History.Read(pack, root, catalog.FileFor(pack.Entry), token);

    public async Task Remove(Package target, IProgress<Job> progress, CancellationToken token)
    {
        string key = $"{target.Vendor}::{target.Name}@{target.Version}";
        var retry = new RetryTarget(RetryKind.RemovePack, Package: target);
        try
        {
            var path = History.InstalledPath(root, target);
            var descriptor = Path.Combine(path, target.Entry.Id + ".pdsc");
            if (!target.Current || !File.Exists(descriptor))
                throw new InvalidOperationException("此版本未安装或已被移除");
            var start = new ProcessStartInfo(cli)
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                ArgumentList = { "rm", key, "-R", root },
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            token.ThrowIfCancellationRequested();
            progress.Report(new(key, "卸载中", path));
            using var process = Process.Start(start) ?? throw new IOException("无法启动 cpackget");
            var stdout = process.StandardOutput.ReadToEndAsync();
            var stderr = process.StandardError.ReadToEndAsync();
            await process.WaitForExitAsync();
            string output = (await stderr + "\n" + await stdout).Trim();
            if (process.ExitCode != 0 || File.Exists(descriptor))
                throw new IOException($"无法移除 {key}。cpackget 退出码 {process.ExitCode}  {output}");
            progress.Report(new(key, "已卸载", File.Exists(CachedArchive.PathFor(root, target.Entry))
                ? "已保留下载缓存" : "无下载缓存"));
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            progress.Report(new(key, "卸载失败", ex.Message, true, retry));
        }
    }

    public async Task Refresh(Snapshot old, int workers, IProgress<Job> progress, CancellationToken token)
    {
        const string key = "index.pidx";
        progress.Report(new(key, "正在检查"));
        Entry[] entries = [];
        try
        {
            var candidates = CurrentSettings.ResolveIndexCandidates();
            await DownloadCandidates(candidates, catalog.IndexPath, 8 << 20, path =>
            {
                using var file = File.OpenRead(path);
                entries = Parse.Index(file);
            }, null, token);
        }
        catch (Exception ex) when (ex is not OperationCanceledException || !token.IsCancellationRequested)
        {
            string message = ex is OperationCanceledException ? "下载超时" : ex.Message;
            progress.Report(new(key, "失败", message, true, new(RetryKind.RefreshIndex)));
            throw;
        }
        var existing = old.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
        var pending = entries.Where(e => !existing.TryGetValue(e.Id, out var p) || p.Data?.Version != e.Version ||
            p.Entry.Url != e.Url || !File.Exists(catalog.FileFor(e))).ToArray();
        progress.Report(new(key, "已检查", $"共 {entries.Length} 个包，需同步 {pending.Length} 份描述文件"));
        await RefreshPdscs(pending, workers, progress, token);
    }

    Task RefreshPdscs(Entry[] pending, int workers, IProgress<Job> progress, CancellationToken token) =>
        Batch(pending, workers, progress, token, async (e, ct) =>
        {
            var url = new Uri(new Uri(e.Url.TrimEnd('/') + "/"), e.Id + ".pdsc");
            await Download(url, catalog.FileFor(e), 32 << 20, path =>
            {
                using var f = File.OpenRead(path);
                if (Parse.Pdsc(f, e).Version != e.Version) throw new InvalidDataException("描述版本与索引不一致");
            }, null, ct);
            progress.Report(new(e.Id, "已同步", e.Version));
        }, x => x.Id, x => new RetryTarget(RetryKind.RefreshPdsc, Entry: x));

    public async Task Fetch(Package[] items, int workers, bool install, IProgress<Job> progress, CancellationToken token)
    {
        Directory.CreateDirectory(CachedArchive.Folder(root));
        var ready = new ConcurrentDictionary<string, string>();
        await Batch(items, workers, progress, token, async (p, ct) =>
        {
            string name = p.Entry.Archive;
            History.InstalledPath(root, p);
            var file = CachedArchive.PathFor(root, p.Entry);
            byte[]? descriptor = null;
            if (File.Exists(file))
            {
                try { descriptor = VerifyPack(file, p.Entry); }
                catch (Exception ex) when (ex is InvalidDataException or System.Xml.XmlException) { }
            }
            bool cached = descriptor != null;
            if (!cached)
                await Download(p.Source(), file, 2L << 30, path => descriptor = VerifyPack(path, p.Entry),
                    note => progress.Report(new(name, "下载中", note)), ct);
            await SaveDescriptor(file, descriptor!, ct);
            ready[name] = file;
            progress.Report(new(name, cached ? "已缓存" : "已下载", file));
        }, x => x.Entry.Archive, x => new RetryTarget(install ? RetryKind.InstallPack : RetryKind.DownloadPack, Package: x));
        if (!install) return;
        // Never interrupt cpackget while it is modifying the shared repository.
        foreach (var item in items)
        {
            token.ThrowIfCancellationRequested();
            string name = item.Entry.Archive;
            if (!ready.TryGetValue(name, out string? file)) continue;
            await InstallArchive(file, item.Entry, name, new(RetryKind.InstallPack, Package: item), progress, token);
        }
    }

    public async Task InstallLocal(string[] files, IProgress<Job> progress, CancellationToken token)
    {
        Directory.CreateDirectory(CachedArchive.Folder(root));
        var distinct = files.Where(f => !string.IsNullOrWhiteSpace(f))
            .Select(Path.GetFullPath)
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .ToArray();
        foreach (string source in distinct)
        {
            token.ThrowIfCancellationRequested();
            string label = Path.GetFileName(source);
            var retry = new RetryTarget(RetryKind.InstallLocalPack, LocalFile: source);
            try
            {
                progress.Report(new(label, "校验中", source));
                if (!File.Exists(source)) throw new FileNotFoundException("找不到本地软件包文件", source);
                var entry = VerifyLocalPack(source);
                History.InstalledPath(root, new Package(entry, null, []));
                string staged = CachedArchive.PathFor(root, entry);
                if (!string.Equals(source, Path.GetFullPath(staged), StringComparison.OrdinalIgnoreCase))
                    await ImportArchive(source, staged, entry, token);
                await SaveDescriptor(staged, VerifyPack(staged, entry), token);
                await InstallArchive(staged, entry, label, retry, progress, token);
            }
            catch (Exception ex) when (ex is not OperationCanceledException)
            {
                progress.Report(new(label, "安装失败", ex.Message, true, retry));
            }
        }
    }

    public async Task Retry(RetryTarget[] targets, Snapshot current, int workers, IProgress<Job> progress, CancellationToken token)
    {
        if (targets.Length == 0) return;
        if (targets.Any(t => t.Kind == RetryKind.RefreshIndex))
        {
            await Refresh(current, workers, progress, token);
        }
        else
        {
            var pdscs = targets.Where(t => t.Kind == RetryKind.RefreshPdsc && t.Entry != null)
                .Select(t => t.Entry!)
                .DistinctBy(e => e.Id, StringComparer.OrdinalIgnoreCase)
                .ToArray();
            if (pdscs.Length > 0) await RefreshPdscs(pdscs, workers, progress, token);
        }

        var downloads = targets.Where(t => t.Kind == RetryKind.DownloadPack && t.Package != null)
            .Select(t => t.Package!)
            .DistinctBy(p => p.Entry.Archive, StringComparer.OrdinalIgnoreCase)
            .ToArray();
        if (downloads.Length > 0) await Fetch(downloads, workers, false, progress, token);

        var installs = targets.Where(t => t.Kind == RetryKind.InstallPack && t.Package != null)
            .Select(t => t.Package!)
            .DistinctBy(p => p.Entry.Archive, StringComparer.OrdinalIgnoreCase)
            .ToArray();
        if (installs.Length > 0) await Fetch(installs, workers, true, progress, token);

        var locals = targets.Where(t => t.Kind == RetryKind.InstallLocalPack && !string.IsNullOrWhiteSpace(t.LocalFile))
            .Select(t => t.LocalFile!)
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .ToArray();
        if (locals.Length > 0) await InstallLocal(locals, progress, token);

        var removals = targets.Where(t => t.Kind == RetryKind.RemovePack && t.Package != null)
            .Select(t => t.Package!)
            .DistinctBy(p => p.Entry.Archive, StringComparer.OrdinalIgnoreCase)
            .ToArray();
        foreach (var target in removals)
        {
            token.ThrowIfCancellationRequested();
            await Remove(target, progress, token);
        }
    }

    async Task InstallArchive(string file, Entry entry, string displayName, RetryTarget retry,
        IProgress<Job> progress, CancellationToken token)
    {
        try
        {
            // Keep the reviewed archive read-only until the installer exits.
            using var archive = File.OpenRead(file);
            var license = PackLicense.Read(archive, entry);
            var choice = InstallChoice.PackageOnly;
            if (license.Text.Length > 0 || license.Dependencies.Length > 0)
            {
                if (confirm == null) throw new InvalidOperationException("尚未确认软件包许可或依赖。");
                progress.Report(new(displayName, "等待确认", "请在 FastKeil 中查看许可和依赖"));
                choice = await confirm(license, token);
                if (choice == InstallChoice.Skip)
                {
                    progress.Report(new(displayName, "已跳过", "未安装，保留下载文件"));
                    return;
                }
            }
            token.ThrowIfCancellationRequested();
            progress.Report(new(displayName, "安装中", "正在解压软件包"));
            var start = new ProcessStartInfo(cli)
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                ArgumentList = { "add", file, "-R", root, "-T", "120" }
            };
            if (choice == InstallChoice.PackageOnly) start.ArgumentList.Add("--no-dependencies");
            if (license.Text.Length > 0 || choice == InstallChoice.IncludeDependencies)
                start.ArgumentList.Add("--agree-embedded-license");
            CurrentSettings.ApplyToProcess(start);
            using var process = Process.Start(start) ?? throw new IOException("无法启动 cpackget");
            process.StandardInput.Close();
            var stdout = process.StandardOutput.ReadToEndAsync();
            var stderr = process.StandardError.ReadToEndAsync();
            await process.WaitForExitAsync();
            string output = (await stderr + "\n" + await stdout).Trim();
            if (process.ExitCode != 0) throw new IOException($"cpackget 退出码 {process.ExitCode}  {output}");
            if (!File.Exists(Path.Combine(root, entry.Vendor, entry.Name, entry.Version, entry.Id + ".pdsc")))
                throw new IOException("未检测到目标版本，请在原版中检查安装结果");
            progress.Report(new(displayName, "已安装", entry.Version));
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            progress.Report(new(displayName, "安装失败", ex.Message, true, retry));
        }
    }

    static async Task ImportArchive(string source, string destination, Entry entry, CancellationToken ct)
    {
        await using var input = File.OpenRead(source);
        if (File.Exists(destination))
        {
            await using var existing = File.OpenRead(destination);
            if (input.Length == existing.Length &&
                Enumerable.SequenceEqual(await SHA256.HashDataAsync(input, ct), await SHA256.HashDataAsync(existing, ct))) return;
            throw new IOException("Keil 共享缓存中已有同名同版本但内容不同的包。请核对后先删除该版本的缓存。");
        }
        string tmp = destination + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            await using (var output = File.Create(tmp))
                await input.CopyToAsync(output, ct);
            VerifyPack(tmp, entry);
            ct.ThrowIfCancellationRequested();
            File.Move(tmp, destination);
        }
        finally
        {
            if (File.Exists(tmp)) File.Delete(tmp);
        }
    }

    static async Task Batch<T>(T[] items, int workers, IProgress<Job> progress, CancellationToken token,
        Func<T, CancellationToken, Task> run, Func<T, string> key, Func<T, RetryTarget> retryFor)
    {
        await Parallel.ForEachAsync(items, new ParallelOptions
        {
            MaxDegreeOfParallelism = Math.Clamp(workers, 1, 12),
            CancellationToken = token
        }, async (item, ct) =>
        {
            ct.ThrowIfCancellationRequested();
            progress.Report(new(key(item), "下载中"));
            try { await run(item, ct); }
            catch (OperationCanceledException) when (ct.IsCancellationRequested) { throw; }
            catch (Exception ex)
            {
                progress.Report(new(key(item), "失败", ex is OperationCanceledException ? "下载超时" : ex.Message, true, retryFor(item)));
            }
        });
    }

    static void VerifyZipEntries(ZipArchive zip)
    {
        foreach (var part in zip.Entries)
        {
            string path = part.FullName.Replace('\\', '/');
            if (path.StartsWith('/') || path.Contains(':') || path.Split('/').Contains(".."))
                throw new InvalidDataException("软件包内含异常路径");
        }
    }

    static byte[] VerifyPack(string file, Entry entry)
    {
        using var zip = ZipFile.OpenRead(file);
        VerifyZipEntries(zip);
        var pdsc = zip.GetEntry(entry.Id + ".pdsc") ?? throw new InvalidDataException("软件包缺少匹配的 PDSC");
        if (pdsc.Length > 32 << 20) throw new InvalidDataException("描述文件过大");
        using var stream = pdsc.Open();
        byte[] bytes = new byte[pdsc.Length];
        stream.ReadExactly(bytes);
        using var input = new MemoryStream(bytes);
        if (Parse.Pdsc(input, entry).Version != entry.Version) throw new InvalidDataException("软件包版本不一致");
        return bytes;
    }

    // Keep the archive's versioned PDSC separate from the newest online descriptor in .Web.
    static async Task SaveDescriptor(string archive, byte[] bytes, CancellationToken ct)
    {
        string path = Path.ChangeExtension(archive, ".pdsc");
        var info = new FileInfo(path);
        if (info.Exists && info.Length == bytes.Length && (await File.ReadAllBytesAsync(path, ct)).SequenceEqual(bytes)) return;
        string tmp = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            await File.WriteAllBytesAsync(tmp, bytes, ct);
            ct.ThrowIfCancellationRequested();
            Publish(tmp, path);
        }
        finally { if (File.Exists(tmp)) File.Delete(tmp); }
    }

    static void Publish(string tmp, string target)
    {
        // cpackget may mark both .Web and .Download files read-only.
        var file = new FileInfo(target);
        bool readOnly = file.Exists && file.IsReadOnly;
        if (readOnly) file.IsReadOnly = false;
        try { File.Move(tmp, target, true); }
        finally { if (readOnly && File.Exists(target)) file.IsReadOnly = true; }
    }

    public static Entry VerifyLocalPack(string file)
    {
        using var zip = ZipFile.OpenRead(file);
        VerifyZipEntries(zip);
        var rootPdscs = zip.Entries
            .Where(e =>
            {
                string path = e.FullName.Replace('\\', '/');
                return !path.Contains('/') && path.EndsWith(".pdsc", StringComparison.OrdinalIgnoreCase);
            })
            .ToArray();
        if (rootPdscs.Length != 1)
            throw new InvalidDataException("本地软件包根目录必须包含且仅包含一个 .pdsc 文件");
        using var stream = rootPdscs[0].Open();
        var (entry, _) = Parse.LocalPdsc(stream);
        if (!string.Equals(rootPdscs[0].FullName, entry.Id + ".pdsc", StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException($"描述文件名与包标识不符：{rootPdscs[0].FullName}");
        return entry;
    }

    Task Download(Uri address, string target, long limit, Action<string> validate, Action<string>? report, CancellationToken ct) =>
        DownloadCandidates(CurrentSettings.ResolveCandidates(address), target, limit, validate, report, ct);

    async Task DownloadCandidates((Uri Uri, bool AllowHttp)[] candidates, string target, long limit,
        Action<string> validate, Action<string>? report, CancellationToken ct)
    {
        Exception? last = null;
        for (int i = 0; i < candidates.Length; i++)
        {
            var (uri, allowHttp) = candidates[i];
            try
            {
                await DownloadSingle(uri, allowHttp, target, limit, validate, report, ct);
                return;
            }
            catch (OperationCanceledException) when (ct.IsCancellationRequested)
            {
                throw;
            }
            catch (Exception ex)
            {
                last = ex;
                if (i + 1 < candidates.Length)
                    report?.Invoke("镜像失败，回退源站…");
            }
        }
        throw last ?? new IOException("没有可用的下载地址");
    }

    async Task DownloadSingle(Uri address, bool allowHttp, string target, long limit, Action<string> validate, Action<string>? report, CancellationToken ct)
    {
        if (!allowHttp && address.Scheme == "http") address = new UriBuilder(address) { Scheme = "https", Port = -1 }.Uri;
        if (address.Scheme != "https" && !(allowHttp && address.Scheme == "http"))
            throw new InvalidDataException("仅允许 HTTPS 下载");
        var timeoutSpan = TimeSpan.FromSeconds(CurrentSettings.EffectiveTimeoutSeconds);
        string temp = target + "." + Guid.NewGuid().ToString("N") + ".tmp";
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(timeoutSpan);
        var token = timeout.Token;
        try
        {
            using var response = await http.GetAsync(address, HttpCompletionOption.ResponseHeadersRead, token);
            response.EnsureSuccessStatusCode();
            long? total = response.Content.Headers.ContentLength;
            if (total > limit) throw new InvalidDataException("超出下载大小限制");
            await using (var output = File.Create(temp))
            await using (var input = await response.Content.ReadAsStreamAsync(token))
            {
                byte[] buffer = new byte[65536];
                var timer = Stopwatch.StartNew();
                long size = 0;
                while (true)
                {
                    timeout.CancelAfter(timeoutSpan);
                    int n = await input.ReadAsync(buffer, token);
                    if (n == 0) break;
                    size += n;
                    if (size > limit) throw new InvalidDataException("文件过大");
                    await output.WriteAsync(buffer.AsMemory(0, n), token);
                    if (report != null && timer.ElapsedMilliseconds > 200)
                    {
                        report($"{size / 1048576.0:F1} MB" + (total > 0 ? $" / {total / 1048576.0:F1} MB" : ""));
                        timer.Restart();
                    }
                }
                if (total.HasValue && total != size) throw new InvalidDataException("下载不完整");
            }
            token.ThrowIfCancellationRequested();
            validate(temp);
            token.ThrowIfCancellationRequested();
            Publish(temp, target);
        }
        finally { if (File.Exists(temp)) File.Delete(temp); }
    }
}
