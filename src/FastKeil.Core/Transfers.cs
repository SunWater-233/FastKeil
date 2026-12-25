using System.Diagnostics;
using System.IO.Compression;

namespace FastKeil.Core;

public record Job(string Name, string State, string Note = "", bool Failed = false);
public interface IPackService
{
    Snapshot Read(CancellationToken token);
    ReleaseInfo[] Versions(Package pack, CancellationToken token);
    Task Remove(Package target, IProgress<Job> progress, CancellationToken token);
    Task Refresh(Snapshot old, int workers, IProgress<Job> progress, CancellationToken token);
    Task Fetch(Package[] items, int workers, bool install, IProgress<Job> progress, CancellationToken token);
}

public sealed class Transfers(Catalog catalog, string root, string folder, string cli, HttpClient http,
    Func<PackLicense, CancellationToken, Task<InstallChoice>>? confirm = null) : IPackService
{
    public Snapshot Read(CancellationToken token) => catalog.Load(token);
    public ReleaseInfo[] Versions(Package pack, CancellationToken token) =>
        History.Read(pack, root, folder, catalog.FileFor(pack.Entry), token);

    public async Task Remove(Package target, IProgress<Job> progress, CancellationToken token)
    {
        string key = $"{target.Vendor}::{target.Name}@{target.Version}";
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
            progress.Report(new(key, "已卸载", "已保留下载缓存"));
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            progress.Report(new(key, "卸载失败", ex.Message, true));
        }
    }
    public async Task Refresh(Snapshot old, int workers, IProgress<Job> progress, CancellationToken token)
    {
        const string key = "index.pidx";
        progress.Report(new(key, "正在检查"));
        Entry[] entries = [];
        await Download(new("https://www.keil.com/pack/index.pidx"), catalog.IndexPath, 8 << 20, path =>
        {
            using var file = File.OpenRead(path);
            entries = Parse.Index(file);
        }, null, token);
        var existing = old.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
        var pending = entries.Where(e => !existing.TryGetValue(e.Id, out var p) || p.Data?.Version != e.Version ||
            p.Entry.Url != e.Url || !File.Exists(catalog.FileFor(e))).ToArray();
        progress.Report(new(key, "已检查", $"共 {entries.Length} 个包，需同步 {pending.Length} 份描述文件"));
        await Batch(pending, workers, progress, token, async (e, ct) =>
        {
            var url = new Uri(new Uri(e.Url.TrimEnd('/') + "/"), e.Id + ".pdsc");
            await Download(url, catalog.FileFor(e), 32 << 20, path =>
            {
                using var f = File.OpenRead(path);
                if (Parse.Pdsc(f, e).Version != e.Version) throw new InvalidDataException("描述版本与索引不一致");
            }, null, ct);
            progress.Report(new(e.Id, "已同步", e.Version));
        }, x => x.Id);
    }

    public async Task Fetch(Package[] items, int workers, bool install, IProgress<Job> progress, CancellationToken token)
    {
        Directory.CreateDirectory(folder);
        var ready = new System.Collections.Concurrent.ConcurrentDictionary<string, string>();
        await Batch(items, workers, progress, token, async (p, ct) =>
        {
            string name = p.Entry.Archive;
            History.InstalledPath(root, p);
            var file = Path.Combine(folder, name);
            foreach (var cached in new[] { file, Path.Combine(root, ".Download", name) })
            {
                if (!File.Exists(cached)) continue;
                try
                {
                    VerifyPack(cached, p.Entry);
                    if (cached != file)
                    {
                        string tmp = file + "." + Guid.NewGuid().ToString("N") + ".tmp";
                        try
                        {
                            await using (var input = File.OpenRead(cached))
                            await using (var output = File.Create(tmp))
                                await input.CopyToAsync(output, ct);
                            File.Move(tmp, file, true);
                        }
                        finally { if (File.Exists(tmp)) File.Delete(tmp); }
                    }
                    ready[name] = file;
                    progress.Report(new(name, "已缓存", file));
                    return;
                }
                catch (Exception ex) when (ex is InvalidDataException or IOException or System.Xml.XmlException) { }
            }
            await Download(p.Source(), file, 2L << 30, path => VerifyPack(path, p.Entry),
                note => progress.Report(new(name, "下载中", note)), ct);
            ready[name] = file;
            progress.Report(new(name, "已下载", file));
        }, x => x.Entry.Archive);
        if (!install) return;
        // Never interrupt cpackget while it is modifying the shared repository.
        foreach (var item in items)
        {
            token.ThrowIfCancellationRequested();
            string name = item.Entry.Archive;
            if (!ready.TryGetValue(name, out string? file)) continue;
            try
            {
                // Keep the reviewed archive read-only until the installer exits.
                using var archive = File.OpenRead(file);
                var license = PackLicense.Read(archive, item.Entry);
                var choice = InstallChoice.PackageOnly;
                if (license.Text.Length > 0 || license.Dependencies.Length > 0)
                {
                    if (confirm == null) throw new InvalidOperationException("尚未确认软件包许可或依赖。");
                    progress.Report(new(name, "等待确认", "请在 FastKeil 中查看许可和依赖"));
                    choice = await confirm(license, token);
                    if (choice == InstallChoice.Skip)
                    {
                        progress.Report(new(name, "已跳过", "未安装，保留下载文件"));
                        continue;
                    }
                }
                token.ThrowIfCancellationRequested();
                progress.Report(new(name, "安装中", "正在解压软件包"));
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
                using var process = Process.Start(start) ?? throw new IOException("无法启动 cpackget");
                process.StandardInput.Close();
                var stdout = process.StandardOutput.ReadToEndAsync();
                var stderr = process.StandardError.ReadToEndAsync();
                await process.WaitForExitAsync();
                string output = (await stderr + "\n" + await stdout).Trim();
                if (process.ExitCode != 0) throw new IOException($"cpackget 退出码 {process.ExitCode}  {output}");
                if (!File.Exists(Path.Combine(root, item.Vendor, item.Name, item.Version, item.Entry.Id + ".pdsc")))
                    throw new IOException("未检测到目标版本，请在原版中检查安装结果");
                progress.Report(new(name, "已安装", item.Version));
            }
            catch (Exception ex) when (ex is not OperationCanceledException) { progress.Report(new(name, "安装失败", ex.Message, true)); }
        }
    }

    static async Task Batch<T>(T[] items, int workers, IProgress<Job> progress, CancellationToken token,
        Func<T, CancellationToken, Task> run, Func<T, string> key)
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
                progress.Report(new(key(item), "失败", ex is OperationCanceledException ? "下载超时" : ex.Message, true));
            }
        });
    }

    static void VerifyPack(string file, Entry entry)
    {
        using var zip = ZipFile.OpenRead(file);
        foreach (var part in zip.Entries)
        {
            string path = part.FullName.Replace('\\', '/');
            if (path.StartsWith('/') || path.Contains(':') || path.Split('/').Contains(".."))
                throw new InvalidDataException("软件包内含异常路径");
        }
        var pdsc = zip.GetEntry(entry.Id + ".pdsc") ?? throw new InvalidDataException("软件包缺少匹配的 PDSC");
        using var stream = pdsc.Open();
        if (Parse.Pdsc(stream, entry).Version != entry.Version) throw new InvalidDataException("软件包版本不一致");
    }

    async Task Download(Uri address, string target, long limit, Action<string> validate, Action<string>? report, CancellationToken ct)
    {
        if (address.Scheme == "http") address = new UriBuilder(address) { Scheme = "https", Port = -1 }.Uri;
        if (address.Scheme != "https") throw new InvalidDataException("仅允许 HTTPS 下载");
        string temp = target + "." + Guid.NewGuid().ToString("N") + ".tmp";
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(TimeSpan.FromSeconds(30));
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
                    timeout.CancelAfter(TimeSpan.FromSeconds(30));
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
            File.Move(temp, target, true);
        }
        finally { if (File.Exists(temp)) File.Delete(temp); }
    }
}
