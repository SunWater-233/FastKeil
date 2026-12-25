using System.Diagnostics;
using System.Net;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace FastKeil.Core;

[JsonConverter(typeof(JsonStringEnumConverter))]
public enum ProxyMode { System, Direct, Custom }

public sealed record MirrorRule(string SourcePrefix, string MirrorPrefix)
{
    public bool IsValid =>
        TryNormalizePrefix(SourcePrefix, out _) &&
        TryNormalizePrefix(MirrorPrefix, out _);

    public static bool TryNormalizePrefix(string? value, out string normalized)
    {
        normalized = "";
        if (string.IsNullOrWhiteSpace(value)) return false;
        if (!Uri.TryCreate(value.Trim(), UriKind.Absolute, out var uri)) return false;
        if (uri.Scheme is not ("http" or "https")) return false;
        normalized = uri.AbsoluteUri.TrimEnd('/') + "/";
        return true;
    }
}

public sealed record NetworkSettings
{
    public const string DefaultIndexUrl = "https://www.keil.com/pack/index.pidx";
    public ProxyMode ProxyMode { get; init; } = ProxyMode.System;
    public string ProxyAddress { get; init; } = "";
    public string IndexUrl { get; init; } = DefaultIndexUrl;
    public MirrorRule[] Mirrors { get; init; } = [];
    public bool FallbackToOrigin { get; init; } = true;
    public int TimeoutSeconds { get; init; } = 30;

    public int EffectiveTimeoutSeconds => Math.Clamp(TimeoutSeconds, 5, 300);

    public static bool TryValidateProxy(string? address, out Uri? uri, out string error)
    {
        uri = null;
        error = "";
        if (string.IsNullOrWhiteSpace(address)) { error = "请输入代理地址，例如 http://127.0.0.1:7890 或 socks5://127.0.0.1:1080"; return false; }
        if (!Uri.TryCreate(address.Trim(), UriKind.Absolute, out var parsed) ||
            parsed.Scheme is not ("http" or "https" or "socks4" or "socks4a" or "socks5") ||
            string.IsNullOrWhiteSpace(parsed.Host))
        {
            error = "代理地址格式无效，支持 http://、https://、socks5://";
            return false;
        }
        uri = parsed;
        return true;
    }

    public static bool TryValidateIndexUrl(string? url, out Uri? uri, out string error)
    {
        uri = null;
        error = "";
        string raw = string.IsNullOrWhiteSpace(url) ? DefaultIndexUrl : url.Trim();
        if (!Uri.TryCreate(raw, UriKind.Absolute, out var parsed) || parsed.Scheme is not ("http" or "https"))
        {
            error = "主索引地址必须是有效的 http:// 或 https:// 链接";
            return false;
        }
        uri = parsed;
        return true;
    }

    public string? Validate()
    {
        if (ProxyMode == ProxyMode.Custom && !TryValidateProxy(ProxyAddress, out _, out var proxyErr))
            return proxyErr;
        if (!TryValidateIndexUrl(IndexUrl, out _, out var indexErr))
            return indexErr;
        foreach (var rule in Mirrors)
        {
            if (!rule.IsValid)
                return $"镜像规则无效：{rule.SourcePrefix} -> {rule.MirrorPrefix}";
        }
        return null;
    }

    public (Uri Uri, bool AllowHttp)[] ResolveIndexCandidates()
    {
        var list = new List<(Uri Uri, bool AllowHttp)>();
        var origin = new Uri(DefaultIndexUrl);
        string configured = string.IsNullOrWhiteSpace(IndexUrl) ? DefaultIndexUrl : IndexUrl.Trim();
        bool customIndex = !string.Equals(configured, DefaultIndexUrl, StringComparison.OrdinalIgnoreCase);

        if (customIndex && Uri.TryCreate(configured, UriKind.Absolute, out var customUri) &&
            customUri.Scheme is "http" or "https")
        {
            list.Add((customUri, customUri.Scheme == "http"));
            if (FallbackToOrigin) list.Add((origin, false));
            return list.DistinctBy(x => x.Uri.AbsoluteUri, StringComparer.OrdinalIgnoreCase).ToArray();
        }

        return ResolveCandidates(origin);
    }

    public (Uri Uri, bool AllowHttp)[] ResolveCandidates(Uri address)
    {
        Uri upgraded = address;
        if (upgraded.Scheme == "http")
            upgraded = new UriBuilder(upgraded) { Scheme = "https", Port = -1 }.Uri;
        if (upgraded.Scheme != "https")
            throw new InvalidDataException("仅允许 HTTPS 下载");

        var list = new List<(Uri Uri, bool AllowHttp)>();
        string originalUrl = upgraded.AbsoluteUri;
        string rawUrl = address.AbsoluteUri;

        var matched = Mirrors
            .Where(r => r.IsValid)
            .Select(r =>
            {
                MirrorRule.TryNormalizePrefix(r.SourcePrefix, out var src);
                MirrorRule.TryNormalizePrefix(r.MirrorPrefix, out var dst);
                return (Source: src, Mirror: dst);
            })
            .OrderByDescending(x => x.Source.Length)
            .FirstOrDefault(x =>
                originalUrl.StartsWith(x.Source, StringComparison.OrdinalIgnoreCase) ||
                rawUrl.StartsWith(x.Source, StringComparison.OrdinalIgnoreCase));

        if (!string.IsNullOrEmpty(matched.Mirror))
        {
            string baseStr = originalUrl.StartsWith(matched.Source, StringComparison.OrdinalIgnoreCase)
                ? originalUrl : rawUrl;
            string suffix = baseStr[matched.Source.Length..];
            if (Uri.TryCreate(matched.Mirror + suffix, UriKind.Absolute, out var mirrored))
                list.Add((mirrored, mirrored.Scheme == "http"));
        }

        if (list.Count == 0 || FallbackToOrigin)
            list.Add((upgraded, false));

        return list.DistinctBy(x => x.Uri.AbsoluteUri, StringComparer.OrdinalIgnoreCase).ToArray();
    }

    public void ApplyToProcess(ProcessStartInfo start)
    {
        if (ProxyMode == ProxyMode.Direct)
        {
            start.Environment["HTTP_PROXY"] = "";
            start.Environment["HTTPS_PROXY"] = "";
            start.Environment["NO_PROXY"] = "*";
        }
        else if (ProxyMode == ProxyMode.Custom && TryValidateProxy(ProxyAddress, out var uri, out _) && uri != null)
        {
            start.Environment["HTTP_PROXY"] = uri.AbsoluteUri;
            start.Environment["HTTPS_PROXY"] = uri.AbsoluteUri;
            start.Environment.Remove("NO_PROXY");
        }
    }
}

public sealed class DynamicWebProxy(Func<NetworkSettings> provider) : IWebProxy
{
    readonly ICredentials dynamicCredentials = new DynamicProxyCredentials(provider);
    ICredentials? customCredentials;
    public ICredentials? Credentials
    {
        get => customCredentials ?? dynamicCredentials;
        set => customCredentials = value;
    }

    public Uri? GetProxy(Uri destination)
    {
        var settings = provider();
        return settings.ProxyMode switch
        {
            ProxyMode.Direct => destination,
            ProxyMode.Custom when NetworkSettings.TryValidateProxy(settings.ProxyAddress, out var uri, out _) => uri,
            ProxyMode.System => WebRequest.DefaultWebProxy?.GetProxy(destination),
            _ => destination
        };
    }

    public bool IsBypassed(Uri host)
    {
        var settings = provider();
        return settings.ProxyMode switch
        {
            ProxyMode.Direct => true,
            ProxyMode.Custom => !NetworkSettings.TryValidateProxy(settings.ProxyAddress, out _, out _),
            ProxyMode.System => WebRequest.DefaultWebProxy?.IsBypassed(host) ?? true,
            _ => true
        };
    }

    sealed class DynamicProxyCredentials(Func<NetworkSettings> provider) : ICredentials
    {
        public NetworkCredential? GetCredential(Uri uri, string authType)
        {
            var settings = provider();
            if (settings.ProxyMode != ProxyMode.Custom ||
                !NetworkSettings.TryValidateProxy(settings.ProxyAddress, out var proxyUri, out _) ||
                proxyUri == null || string.IsNullOrEmpty(proxyUri.UserInfo))
                return null;
            string[] parts = proxyUri.UserInfo.Split(':', 2);
            return new NetworkCredential(
                Uri.UnescapeDataString(parts[0]),
                parts.Length > 1 ? Uri.UnescapeDataString(parts[1]) : "");
        }
    }
}

public sealed class SettingsStore
{
    static readonly JsonSerializerOptions JsonOptions = new()
    {
        WriteIndented = true,
        PropertyNameCaseInsensitive = true
    };

    readonly string path;
    NetworkSettings current;

    public SettingsStore(string path, NetworkSettings? initial = null)
    {
        this.path = path;
        current = initial ?? Load(path);
    }

    public NetworkSettings Current => Volatile.Read(ref current);

    public void Save(NetworkSettings settings)
    {
        if (settings.Validate() is { } err) throw new InvalidDataException(err);
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        string tmp = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(tmp, JsonSerializer.Serialize(settings, JsonOptions));
            File.Move(tmp, path, true);
            Volatile.Write(ref current, settings);
        }
        finally
        {
            if (File.Exists(tmp)) File.Delete(tmp);
        }
    }

    public static NetworkSettings Load(string path)
    {
        try
        {
            if (!File.Exists(path)) return new();
            var loaded = JsonSerializer.Deserialize<NetworkSettings>(File.ReadAllText(path), JsonOptions);
            if (loaded == null || loaded.Validate() != null) return new();
            return loaded;
        }
        catch (Exception ex) when (ex is IOException or JsonException or UnauthorizedAccessException)
        {
            return new();
        }
    }
}
