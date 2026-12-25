using System.Collections.ObjectModel;
using System.Windows;
using FastKeil.Core;

namespace FastKeil;

public partial class SettingsWindow : Window
{
    readonly SettingsStore store;
    readonly ObservableCollection<MirrorRule> mirrors = [];

    public SettingsWindow(SettingsStore store)
    {
        this.store = store;
        InitializeComponent();
        MirrorsGrid.ItemsSource = mirrors;
        LoadFrom(store.Current);
    }

    void LoadFrom(NetworkSettings s)
    {
        ProxySystem.IsChecked = s.ProxyMode == ProxyMode.System;
        ProxyDirect.IsChecked = s.ProxyMode == ProxyMode.Direct;
        ProxyCustom.IsChecked = s.ProxyMode == ProxyMode.Custom;
        ProxyAddress.Text = s.ProxyAddress;
        IndexUrl.Text = string.IsNullOrWhiteSpace(s.IndexUrl) ? NetworkSettings.DefaultIndexUrl : s.IndexUrl;
        TimeoutSeconds.Text = s.EffectiveTimeoutSeconds.ToString();
        FallbackToOrigin.IsChecked = s.FallbackToOrigin;
        mirrors.Clear();
        foreach (var rule in s.Mirrors) mirrors.Add(rule);
        ProxyChanged(this, new RoutedEventArgs());
        ErrorText.Text = "";
    }

    void ProxyChanged(object sender, RoutedEventArgs e)
    {
        if (ProxyAddress == null) return;
        ProxyAddress.IsEnabled = ProxyCustom.IsChecked == true;
    }

    void AddMirror(object sender, RoutedEventArgs e)
    {
        ErrorText.Text = "";
        var rule = new MirrorRule(SourcePrefix.Text.Trim(), MirrorPrefix.Text.Trim());
        if (!rule.IsValid)
        {
            ErrorText.Text = "请输入有效的 http:// 或 https:// 原地址前缀与镜像地址前缀。";
            return;
        }
        MirrorRule.TryNormalizePrefix(rule.SourcePrefix, out var src);
        MirrorRule.TryNormalizePrefix(rule.MirrorPrefix, out var dst);
        var normalized = new MirrorRule(src, dst);
        for (int i = mirrors.Count - 1; i >= 0; i--)
        {
            if (string.Equals(mirrors[i].SourcePrefix, normalized.SourcePrefix, StringComparison.OrdinalIgnoreCase))
                mirrors.RemoveAt(i);
        }
        mirrors.Add(normalized);
        SourcePrefix.Clear();
        MirrorPrefix.Clear();
    }

    void RemoveMirror(object sender, RoutedEventArgs e)
    {
        if (MirrorsGrid.SelectedItem is MirrorRule rule) mirrors.Remove(rule);
    }

    void ResetDefaults(object sender, RoutedEventArgs e) => LoadFrom(new NetworkSettings());

    void Save(object sender, RoutedEventArgs e)
    {
        ErrorText.Text = "";
        if (!int.TryParse(TimeoutSeconds.Text.Trim(), out int timeout) || timeout < 5 || timeout > 300)
        {
            ErrorText.Text = "超时时间请填写 5 到 300 之间的整数秒。";
            return;
        }
        var mode = ProxyDirect.IsChecked == true ? ProxyMode.Direct :
            ProxyCustom.IsChecked == true ? ProxyMode.Custom : ProxyMode.System;
        var next = new NetworkSettings
        {
            ProxyMode = mode,
            ProxyAddress = ProxyAddress.Text.Trim(),
            IndexUrl = string.IsNullOrWhiteSpace(IndexUrl.Text) ? NetworkSettings.DefaultIndexUrl : IndexUrl.Text.Trim(),
            Mirrors = mirrors.ToArray(),
            FallbackToOrigin = FallbackToOrigin.IsChecked == true,
            TimeoutSeconds = timeout
        };
        if (next.Validate() is { } err)
        {
            ErrorText.Text = err;
            return;
        }
        try
        {
            store.Save(next);
            DialogResult = true;
        }
        catch (Exception ex)
        {
            ErrorText.Text = ex.Message;
        }
    }
}
