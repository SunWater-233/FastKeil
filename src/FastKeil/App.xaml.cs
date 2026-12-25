using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Windows;
using System.Windows.Input;
using FastKeil.Core;

namespace FastKeil;

public partial class App : Application
{
    readonly Mutex single = new(false, @"Local\FastKeil.PackManager");
    readonly CancellationTokenSource ipcCts = new();
    HttpClient? client;

    protected override async void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        try
        {
            string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            string home = Path.Combine(local, "FastKeil");
            string uv = File.Exists(Path.Combine(AppContext.BaseDirectory, "UV4.exe")) ?
                AppContext.BaseDirectory : Path.Combine(local, "Keil_v5", "UV4");
            string original = Path.Combine(uv, "PackInstaller.Original.exe");
            if (!File.Exists(original) && !string.Equals(Environment.ProcessPath, Path.Combine(uv, "PackInstaller.exe"),
                StringComparison.OrdinalIgnoreCase)) original = Path.Combine(uv, "PackInstaller.exe");

            KeilBridge.LogLaunch(home, e.Args);
            var request = LaunchRequest.Parse(e.Args);

            if (Keyboard.Modifiers.HasFlag(ModifierKeys.Shift) || request.ForwardToOriginal)
            {
                var start = new ProcessStartInfo(original);
                foreach (var arg in e.Args) start.ArgumentList.Add(arg);
                using var p = Process.Start(start)!;
                await p.WaitForExitAsync();
                Shutdown(p.ExitCode);
                return;
            }

            bool acquired;
            try { acquired = single.WaitOne(0); } catch (AbandonedMutexException) { acquired = true; }
            if (!acquired)
            {
                if (KeilBridge.TryForwardToRunningInstance(request))
                {
                    Shutdown(0);
                    return;
                }
                MessageBox.Show("FastKeil 已在运行，请切换到现有窗口。");
                Shutdown();
                return;
            }

            var folder = Path.Combine(home, "Downloads");
            var root = File.ReadLines(Path.Combine(uv, "..", "TOOLS.INI"))
                .First(x => x.StartsWith("RTEPATH=", StringComparison.OrdinalIgnoreCase)).Substring(8).Trim().Trim('"');
            var cli = Path.GetFullPath(Path.Combine(uv, "..", "ARM", "cmsis-toolbox", "bin", "cpackget.exe"));
            var settings = new SettingsStore(Path.Combine(home, "settings.json"));
            var handler = new SocketsHttpHandler
            {
                Proxy = new DynamicWebProxy(() => settings.Current),
                UseProxy = true,
                AutomaticDecompression = DecompressionMethods.All,
                PooledConnectionLifetime = TimeSpan.FromMinutes(2)
            };
            client = new HttpClient(handler) { Timeout = Timeout.InfiniteTimeSpan };
            client.DefaultRequestHeaders.UserAgent.ParseAdd("FastKeil/1.0");
            var service = new Transfers(
                new Catalog(root, Path.Combine(home, "catalog-v3.json")),
                root, folder, cli, client, LicenseWindow.Confirm, () => settings.Current);
            var window = new MainWindow(service, original, folder, root, Path.Combine(uv, "UV4.exe"), settings, request);
            MainWindow = window;
            _ = KeilBridge.StartPipeServer(req => Dispatcher.BeginInvoke(() => window.EnqueueLaunchRequest(req)), ipcCts.Token);
            window.Show();
        }
        catch (Exception ex) { MessageBox.Show(ex.Message, "FastKeil"); Shutdown(1); }
    }

    protected override void OnExit(ExitEventArgs e)
    {
        ipcCts.Cancel();
        ipcCts.Dispose();
        client?.Dispose();
        base.OnExit(e);
    }
}
