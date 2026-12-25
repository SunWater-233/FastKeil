using System.IO;
using System.IO.MemoryMappedFiles;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using FastKeil.Core;

namespace FastKeil;

static class KeilBridge
{
    static readonly string PipeName = "FastKeil.PackManager.IPC." + Environment.UserName;
    static readonly uint ExtReqDoneMsg = RegisterWindowMessage("Keil_PackInstaller_ExtReqDoneNotify");

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint RegisterWindowMessage(string lpString);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool PostMessage(nint hWnd, uint msg, nint wParam, nint lParam);

    [DllImport("user32.dll", SetLastError = true)]
    static extern nint SendMessage(nint hWnd, uint msg, nint wParam, nint lParam);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool IsWindow(nint hWnd);

    static bool WithSharedMemory(long callerHwnd, Func<byte[], bool> mutate)
    {
        if (callerHwnd == 0) return false;
        var hwnd = new nint(callerHwnd);
        if (!IsWindow(hwnd)) return false;

        try
        {
            using var mmf = MemoryMappedFile.OpenExisting(KeilSharedMemory.MemoryName(callerHwnd), MemoryMappedFileRights.ReadWrite);
            using var accessor = mmf.CreateViewAccessor(0, KeilSharedMemory.TotalSize, MemoryMappedFileAccess.ReadWrite);
            using var mutex = new Mutex(false, KeilSharedMemory.MutexName(callerHwnd));
            bool locked = false;
            try
            {
                try { locked = mutex.WaitOne(3000); }
                catch (AbandonedMutexException) { locked = true; }
                if (!locked) return false;

                byte[] buffer = new byte[KeilSharedMemory.TotalSize];
                accessor.ReadArray(0, buffer, 0, buffer.Length);
                if (!mutate(buffer)) return false;
                accessor.WriteArray(0, buffer, 0, buffer.Length);
                accessor.Flush();
                return true;
            }
            finally
            {
                if (locked)
                {
                    try { mutex.ReleaseMutex(); } catch { }
                }
            }
        }
        catch
        {
            return false;
        }
    }

    public static void SetCallerBusy(IEnumerable<long> hwnds, bool busy, nint installerHwnd)
    {
        uint self = unchecked((uint)installerHwnd.ToInt64());
        foreach (long raw in hwnds.Distinct())
        {
            WithSharedMemory(raw, buf =>
            {
                KeilSharedMemory.SetBusy(buf, busy, self);
                return true;
            });
        }
    }

    public static void SendEntryResult(IEnumerable<long> hwnds, KeilExtReqType reqType, bool ok, string requestId, string resultPayload)
    {
        if (ExtReqDoneMsg == 0) return;
        foreach (long raw in hwnds.Distinct())
        {
            if (raw == 0) continue;
            var hwnd = new nint(raw);
            if (!IsWindow(hwnd)) continue;

            bool wrote = WithSharedMemory(raw, buf => KeilSharedMemory.TryEnqueue(buf, reqType, ok, requestId, resultPayload));
            if (!wrote)
            {
                // If the FIFO was full, synchronously nudge uVision to drain it, then retry once.
                SendMessage(hwnd, ExtReqDoneMsg, 0, 0);
                wrote = WithSharedMemory(raw, buf => KeilSharedMemory.TryEnqueue(buf, reqType, ok, requestId, resultPayload));
            }
            if (wrote)
                PostMessage(hwnd, ExtReqDoneMsg, 0, 0);
        }
    }

    public static void NotifyDone(IEnumerable<long> hwnds, int status)
    {
        if (ExtReqDoneMsg == 0) return;
        var list = hwnds.Distinct().ToArray();
        SetCallerBusy(list, false, 0);
        foreach (long raw in list)
        {
            if (raw == 0) continue;
            var hwnd = new nint(raw);
            if (IsWindow(hwnd))
                PostMessage(hwnd, ExtReqDoneMsg, new nint(1), new nint(status));
        }
    }

    public static bool TryForwardToRunningInstance(LaunchRequest request)
    {
        try
        {
            using var client = new NamedPipeClientStream(".", PipeName, PipeDirection.Out, PipeOptions.None);
            client.Connect(1500);
            string json = JsonSerializer.Serialize(request);
            using var writer = new StreamWriter(client, new UTF8Encoding(false), leaveOpen: true);
            writer.WriteLine(json);
            writer.Flush();
            return true;
        }
        catch
        {
            return false;
        }
    }

    public static Task StartPipeServer(Action<LaunchRequest> onRequest, CancellationToken ct) =>
        Task.Run(async () =>
        {
            while (!ct.IsCancellationRequested)
            {
                try
                {
                    await using var server = new NamedPipeServerStream(
                        PipeName,
                        PipeDirection.In,
                        4,
                        PipeTransmissionMode.Byte,
                        PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
                    await server.WaitForConnectionAsync(ct);
                    using var reader = new StreamReader(server, Encoding.UTF8);
                    string? line = await reader.ReadLineAsync(ct);
                    if (!string.IsNullOrWhiteSpace(line))
                    {
                        var req = JsonSerializer.Deserialize<LaunchRequest>(line);
                        if (req != null) onRequest(req);
                    }
                }
                catch (OperationCanceledException) when (ct.IsCancellationRequested)
                {
                    break;
                }
                catch
                {
                    try { await Task.Delay(200, ct); } catch (OperationCanceledException) { break; }
                }
            }
        }, ct);

    public static void LogLaunch(string home, string[] args)
    {
        if (args.Length == 0) return;
        try
        {
            Directory.CreateDirectory(home);
            string logPath = Path.Combine(home, "launch.log");
            if (File.Exists(logPath) && new FileInfo(logPath).Length > 64 * 1024)
                File.Delete(logPath);
            File.AppendAllText(logPath,
                $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss}] {string.Join(" | ", args)}{Environment.NewLine}");
        }
        catch { }
    }
}
