using System.Globalization;
using System.Text.RegularExpressions;

namespace FastKeil.Core;

public sealed record PackRequest(string Vendor, string Name, string Version, string RawToken = "")
{
    public string Id => Vendor + "." + Name;
    public string Token => RawToken.Length > 0 ? RawToken : $"{Vendor}:{Name}:{Version}";
}

public sealed record DeviceRequest(string First, string Second, string RawToken = "")
{
    public string Query => Second.Length > 0 ? Second : First;
    public string Token => RawToken.Length > 0 ? RawToken : (Second.Length > 0 ? $"{First}:{Second}" : First);
}

public sealed record LaunchRequest
{
    public bool ForwardToOriginal { get; init; }
    public bool CheckUpdates { get; init; }
    public long[] CallerHwnds { get; init; } = [];
    public PackRequest[] InstallPacks { get; init; } = [];
    public DeviceRequest[] InstallDfps { get; init; } = [];
    public DeviceRequest[] QueryDfps { get; init; } = [];
    public DeviceRequest[] SelectDevices { get; init; } = [];
    public string[] LocalPacks { get; init; } = [];
    public string[] RawArgs { get; init; } = [];

    public bool HasAction => CheckUpdates || InstallPacks.Length > 0 || InstallDfps.Length > 0 ||
        QueryDfps.Length > 0 || SelectDevices.Length > 0 || LocalPacks.Length > 0;

    public static LaunchRequest Parse(string[] args)
    {
        if (args.Length == 0) return new();

        var hwnds = new List<long>();
        var installPacks = new List<PackRequest>();
        var installDfps = new List<DeviceRequest>();
        var queryDfps = new List<DeviceRequest>();
        var selectDevices = new List<DeviceRequest>();
        var localPacks = new List<string>();
        bool checkUpdates = false;
        bool forward = false;

        for (int i = 0; i < args.Length; i++)
        {
            string arg = args[i].Trim();
            if (arg.Length == 0) continue;

            string flag = arg;
            string? inlineValue = null;
            int eq = arg.IndexOf('=');
            if (arg.StartsWith("--", StringComparison.Ordinal) && eq > 2)
            {
                flag = arg[..eq];
                inlineValue = arg[(eq + 1)..];
            }

            string? TakeNext()
            {
                if (inlineValue != null) return inlineValue;
                if (i + 1 < args.Length) return args[++i];
                return null;
            }

            switch (flag.ToLowerInvariant())
            {
                case "-h":
                case "--help":
                    forward = true;
                    break;
                case "--check-updates":
                    checkUpdates = true;
                    break;
                case "--startinfo":
                case "--end-offline":
                    break;
                case "--caller-hwnd":
                    if (TakeNext() is { } rawHwnd && TryParseHwnd(rawHwnd, out long hwnd) && hwnd != 0)
                        hwnds.Add(hwnd);
                    break;
                case "--install-packs":
                    if (TakeNext() is { } packSpec)
                        installPacks.AddRange(ParsePackSpecs(packSpec));
                    break;
                case "--install-dfps":
                    if (TakeNext() is { } dfpSpec)
                        installDfps.AddRange(ParseDeviceSpecs(dfpSpec));
                    break;
                case "--query-dfps":
                    if (TakeNext() is { } querySpec)
                        queryDfps.AddRange(ParseDeviceSpecs(querySpec));
                    break;
                case "--select-device":
                    if (TakeNext() is { } devSpec)
                        selectDevices.AddRange(ParseDeviceSpecs(devSpec));
                    break;
                case "--cpackget":
                    if (i + 2 < args.Length && string.Equals(args[i + 1], "add", StringComparison.OrdinalIgnoreCase))
                    {
                        i += 2;
                        if (args[i].EndsWith(".pack", StringComparison.OrdinalIgnoreCase))
                            localPacks.Add(args[i]);
                        else
                            forward = true;
                    }
                    else
                    {
                        forward = true;
                    }
                    break;
                default:
                    if (arg.EndsWith(".pack", StringComparison.OrdinalIgnoreCase))
                        localPacks.Add(arg);
                    else if (!arg.StartsWith('-'))
                    {
                        // Ignore stray non-flag tokens only if another recognized flag was passed; otherwise keep native UI open.
                    }
                    break;
            }
        }

        return new LaunchRequest
        {
            ForwardToOriginal = forward,
            CheckUpdates = checkUpdates,
            CallerHwnds = hwnds.Distinct().ToArray(),
            InstallPacks = installPacks.DistinctBy(p => (p.Id.ToUpperInvariant(), p.Version)).ToArray(),
            InstallDfps = installDfps.ToArray(),
            QueryDfps = queryDfps.ToArray(),
            SelectDevices = selectDevices.ToArray(),
            LocalPacks = localPacks.Distinct(StringComparer.OrdinalIgnoreCase).ToArray(),
            RawArgs = args
        };
    }

    public static bool TryParseHwnd(string value, out long hwnd)
    {
        hwnd = 0;
        string s = value.Trim().Trim('"');
        if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
            return long.TryParse(s[2..], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out hwnd);
        return long.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out hwnd);
    }

    static string[] SplitTokens(string spec)
    {
        var matches = Regex.Matches(spec, @"\{([^{}]+)\}");
        if (matches.Count > 0)
            return matches.Select(m => m.Groups[1].Value.Trim()).Where(s => s.Length > 0).ToArray();
        return spec.Split([';', ',', '\r', '\n', ' '], StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
    }

    public static PackRequest[] ParsePackSpecs(string spec)
    {
        var result = new List<PackRequest>();
        foreach (string token in SplitTokens(spec))
        {
            if (TryParsePackToken(token, out var req)) result.Add(req);
        }
        return result.ToArray();
    }

    static bool TryParsePackToken(string token, out PackRequest request)
    {
        request = new("", "", "");
        string t = token.Trim();
        if (t.Length == 0) return false;

        // Formats observed from uVision & CMSIS:
        //   {Keil:STM32F1xx_DFP:2.4.1}
        //   {Keil:STM32F1xx_DFP:}
        //   {Keil::STM32F1xx_DFP} or Keil::STM32F1xx_DFP@2.4.1
        //   Keil.STM32F1xx_DFP or Keil.STM32F1xx_DFP.2.4.1
        if (t.Contains("::", StringComparison.Ordinal))
        {
            var two = t.Split("::", 2);
            string vendor = two[0].Trim();
            var nameVer = two[1].Split(['@', ':'], 2);
            string name = nameVer[0].Trim();
            string ver = nameVer.Length > 1 ? nameVer[1].Trim() : "";
            if (vendor.Length > 0 && name.Length > 0)
            {
                request = new(vendor, name, ver, t);
                return true;
            }
        }

        if (t.Contains(':'))
        {
            var parts = t.Split(':');
            if (parts.Length >= 2)
            {
                string vendor = parts[0].Trim();
                string name = parts[1].Trim();
                string ver = parts.Length >= 3 ? string.Join(":", parts.Skip(2)).Trim() : "";
                if (vendor.Length > 0 && name.Length > 0)
                {
                    request = new(vendor, name, ver, t);
                    return true;
                }
            }
        }

        var dot = t.Split('.', 3);
        if (dot.Length >= 2 && dot[0].Length > 0 && dot[1].Length > 0)
        {
            string ver = dot.Length == 3 && History.ValidVersion(dot[2]) ? dot[2] : "";
            request = new(dot[0].Trim(), dot[1].Trim(), ver, t);
            return true;
        }

        return false;
    }

    public static DeviceRequest[] ParseDeviceSpecs(string spec)
    {
        var result = new List<DeviceRequest>();
        foreach (string token in SplitTokens(spec))
        {
            var parts = token.Split(':', StringSplitOptions.TrimEntries)
                .Where(p => p.Length > 0 && !p.All(char.IsDigit))
                .ToArray();
            if (parts.Length == 0) continue;
            string first = parts[0];
            string second = parts.Length > 1 ? parts[^1] : "";
            result.Add(new(first, second, token));
        }
        return result.ToArray();
    }

    public static (string SearchTerm, Chip[] Chips, Package[] Packs) ResolveDevice(Snapshot state, DeviceRequest request)
    {
        var comparer = StringComparer.OrdinalIgnoreCase;
        bool MatchVendor(string chipVendor, string candidate) =>
            candidate.Length == 0 ||
            chipVendor.Contains(candidate, StringComparison.OrdinalIgnoreCase) ||
            candidate.Contains(chipVendor, StringComparison.OrdinalIgnoreCase);

        // Try both {Vendor:Device} and {Device:Vendor} orders against actual catalog.
        var candidates = request.Second.Length > 0
            ? new[] { (Device: request.Second, Vendor: request.First), (Device: request.First, Vendor: request.Second) }
            : new[] { (Device: request.First, Vendor: "") };

        foreach (var (device, vendor) in candidates)
        {
            if (device.Length == 0) continue;
            var exact = state.Devices.Where(d => string.Equals(d.Name, device, StringComparison.OrdinalIgnoreCase) &&
                MatchVendor(d.Vendor, vendor)).ToArray();
            if (exact.Length > 0)
            {
                var ids = exact.Select(d => d.Pack).ToHashSet(comparer);
                var packs = state.Packs.Where(p => ids.Contains(p.Entry.Id)).ToArray();
                return (device, exact, packs);
            }
        }

        foreach (var (device, vendor) in candidates)
        {
            if (device.Length == 0) continue;
            var found = state.Find(device, 0, CancellationToken.None);
            var filtered = found.Devices.Where(d => MatchVendor(d.Vendor, vendor)).ToArray();
            if (filtered.Length > 0)
            {
                var ids = filtered.Select(d => d.Pack).ToHashSet(comparer);
                var packs = state.Packs.Where(p => ids.Contains(p.Entry.Id)).ToArray();
                return (device, filtered, packs);
            }
        }

        string fallback = request.Second.Length > 0 ? request.Second : request.First;
        return (fallback, [], []);
    }

    public static (Package[] Resolved, PackRequest[] Missing) ResolvePacks(Snapshot state, IPackService service,
        PackRequest[] requests, CancellationToken ct)
    {
        var byId = state.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
        var resolved = new List<Package>();
        var missing = new List<PackRequest>();

        foreach (var req in requests)
        {
            ct.ThrowIfCancellationRequested();
            if (!byId.TryGetValue(req.Id, out var pack))
            {
                missing.Add(req);
                continue;
            }
            if (req.Version.Length > 0 && History.ValidVersion(req.Version) &&
                !string.Equals(req.Version, pack.Version, StringComparison.OrdinalIgnoreCase))
            {
                var releases = service.Versions(pack, ct);
                var exact = releases.FirstOrDefault(r => string.Equals(r.Version, req.Version, StringComparison.OrdinalIgnoreCase));
                if (exact != null && (exact.Downloadable || exact.Target.Current))
                {
                    resolved.Add(exact.Target);
                    continue;
                }
            }
            resolved.Add(pack);
        }

        return (resolved.DistinctBy(p => p.Entry.Archive, StringComparer.OrdinalIgnoreCase).ToArray(), missing.ToArray());
    }
}
