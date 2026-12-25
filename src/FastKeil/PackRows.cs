using FastKeil.Core;
using System.ComponentModel;

namespace FastKeil;

// Both depths share a single virtualized scroll surface, including very long histories.
public abstract class PackLine(Package pack)
{
    public bool IsChild => this is VersionRow;
    public Package Pack { get; } = pack;
}

public sealed class PackRow(Package pack, IPackService service) : PackLine(pack), INotifyPropertyChanged
{
    public event PropertyChangedEventHandler? PropertyChanged;
    bool expanded;
    Task<ReleaseInfo[]>? request;
    public bool Expanded
    {
        get => expanded;
        set { expanded = value; PropertyChanged?.Invoke(this, new(nameof(Expanded))); }
    }
    public string Installed => Pack.Local.Length == 0 ? "—" : Pack.Installed;
    public Task<ReleaseInfo[]> Load(CancellationToken ct)
    {
        if (request == null || request.IsFaulted || request.IsCanceled)
            request = Task.Run(() => service.Versions(Pack, ct), ct);
        return request;
    }
}

public sealed class VersionRow(PackRow parent, ReleaseInfo release) : PackLine(parent.Pack)
{
    public PackRow Parent { get; } = parent;
    public ReleaseInfo Release { get; } = release;
    public bool Installed => Release.Target.Current;
    public bool IsUpdate => Release.Latest && Pack.Upgradable;
    public string Action => Installed ? "卸载" : IsUpdate ? "更新" : "安装";
    public bool CanAct => Installed || Release.Downloadable;
    public string Status => Installed ? "已安装" : Release.Cached ? "已缓存" : Release.Downloadable ? "未安装" : "不可用";
    public string Tip => Action + "  " + Pack.Entry.Id + "  " + Release.Version;
}
