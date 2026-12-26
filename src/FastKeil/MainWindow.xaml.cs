using System.Collections.Concurrent;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Threading;
using FastKeil.Core;
using Microsoft.Win32;

namespace FastKeil;

public partial class MainWindow : Window
{
    readonly IPackService service;
    readonly SettingsStore settings;
    readonly string original;
    Snapshot state = new([], [], 0, []);
    CancellationTokenSource? batch, query;
    CancellationTokenSource view = new();
    ObservableCollection<PackLine> lines = [];
    readonly HashSet<string> expanded = new();
    string sortBy = "";
    bool descending;
    Button? activeHeader;
    ReleaseInfo? activeVersion;
    int detailRequest;
    GridLength expandedDetailsHeight;
    public static readonly DependencyProperty ReadyProperty =
        DependencyProperty.Register(nameof(Ready), typeof(bool), typeof(MainWindow), new PropertyMetadata(false));
    public bool Ready { get => (bool)GetValue(ReadyProperty); private set => SetValue(ReadyProperty, value); }
    readonly Dictionary<string, string> chosen = new();
    bool binding;
    readonly ObservableCollection<Job> log = [];
    readonly Dictionary<string, int> positions = new();
    readonly DispatcherTimer timer = new() { Interval = TimeSpan.FromMilliseconds(120) };
    readonly Inbox inbox = new();
    readonly Queue<LaunchRequest> pendingRequests = new();
    bool initialized, processingRequests;
    int lastRunStatus;
    nint WindowHandle => new WindowInteropHelper(this).Handle;
    sealed class Inbox : IProgress<Job>
    {
        public readonly ConcurrentQueue<Job> Items = new();
        public void Report(Job value) => Items.Enqueue(value);
    }

    public MainWindow(IPackService service, string original, string packRoot, string uvExe,
        SettingsStore settings, LaunchRequest? initialRequest = null)
    {
        this.packRoot = packRoot;
        this.uvExe = uvExe;
        this.settings = settings;
        this.service = service; this.original = original;
        if (initialRequest is { HasAction: true }) pendingRequests.Enqueue(initialRequest);
        InitializeComponent();
        expandedDetailsHeight = DetailsRow.Height;
        DetailsToggle.Checked += (_, _) => SetDetailsExpanded(true);
        DetailsToggle.Unchecked += (_, _) => SetDetailsExpanded(false);
        SetDetailsExpanded(DetailsToggle.IsChecked == true);
        UpdateSettingsIndicator();
        Jobs.ItemsSource = log;
        timer.Tick += (_, _) => Flush();
        Search.TextChanged += (_, _) => Find();
        Filter.SelectedIndex = 0;
        Filter.SelectionChanged += (_, _) => Find();
        Packs.ItemsSource = lines;
        Chips.SelectedItemChanged += (_, _) => { if (!binding) ShowMatches(); };
        Packs.SelectionChanged += (_, _) => { if (!binding) Details(); };
        InitExamples();
        Loaded += async (_, _) =>
        {
            Search.Focus();
            await Run("正在读取本地索引", null);
            initialized = true;
            await DrainLaunchRequests();
        };
        Closing += (_, e) =>
        {
            if (batch != null) { e.Cancel = true; Cancel(this, new()); }
            else { query?.Cancel(); view.Cancel(); }
        };
        Details();
    }

    Results matches = new([], [], false);
    DeviceNode[] roots = [];
    async void Find(bool preserve = false)
    {
        Hint.Visibility = Search.Text.Length == 0 ? Visibility.Visible : Visibility.Hidden;
        query?.Cancel();
        using var source = query = new();
        var ct = source.Token;
        var data = state;
        int filter = Filter.SelectedIndex;
        string text = Search.Text;
        bool boards = BoardMode.IsChecked == true;
        bool demos = DemoMode.IsChecked == true;
        try
        {
            await Task.Delay(105, ct);
            if (boards || demos)
            {
                await FindBoards(data, text, filter, preserve, ct);
                if (boards) return;
            }
            var (r, tree) = await Task.Run(() =>
            {
                var result = data.Find(text, filter, ct);
                return (result, DeviceNode.Build(result.Devices, !string.IsNullOrWhiteSpace(text), ct));
            }, ct);
            ct.ThrowIfCancellationRequested();
            var chip = preserve ? Chips.SelectedItem as DeviceNode : null;
            string? id = preserve ? (Packs.SelectedItem as PackLine)?.Pack.Entry.Id : null;
            matches = r;
            ChipCount.Text = tree.Sum(n => n.Count).ToString("N0");
            MatchHint.Visibility = r.Suffix ? Visibility.Visible : Visibility.Collapsed;
            binding = true;
            if (preserve)
            {
                var open = roots.SelectMany(n => n.Children.Prepend(n)).Where(n => n.IsExpanded).Select(n => n.Key).ToHashSet();
                foreach (var n in tree.SelectMany(n => n.Children.Prepend(n))) n.IsExpanded = open.Contains(n.Key);
            }
            roots = tree;
            NoChips.Visibility = tree.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
            DeviceNode? keep = null;
            if (chip != null)
            {
                var branch = tree;
                for (int i = 0; i <= chip.Level; i++)
                {
                    var item = branch.FirstOrDefault(n => n.Key == chip.Key || chip.Key.StartsWith(n.Key + "\u001f", StringComparison.Ordinal));
                    if (item == null) break;
                    if (item.Key == chip.Key) { keep = item; break; }
                    item.IsExpanded = true;
                    branch = item.Children;
                }
                if (keep != null) keep.IsSelected = true;
            }
            Chips.ItemsSource = tree;
            binding = false;
            ShowMatches(id, keep);
        }
        catch (OperationCanceledException) { }
        finally { if (query == source) query = null; }
    }

    void SortPacks(object sender, RoutedEventArgs e)
    {
        if (sender is not Button button || button.Tag is not string field) return;
        descending = sortBy == field && !descending;
        if (activeHeader != null) activeHeader.Content = activeHeader.Tag;
        activeHeader = button;
        sortBy = field;
        button.Content = field + (descending ? "  ↓" : "  ↑");
        ShowMatches();
    }
    string SortValue(Package p) => sortBy switch
    {
        "包名" => p.Name,
        "厂商" => p.Vendor,
        "索引版本" => p.Version,
        "本地版本" => p.Installed,
        "状态" => p.Status,
        _ => p.Entry.Id
    };

    void ShowMatches(string? id = null, DeviceNode? keep = null)
    {
        view.Cancel(); view.Dispose(); view = new();
        var chip = keep ?? Chips.SelectedItem as DeviceNode;
        ResetChip.IsEnabled = chip != null;
        if (BoardMode.IsChecked == true) { ShowBoardSelection(); return; }
        ResetChip.ToolTip = "清除芯片树定位，保留搜索条件";
        if (DemoMode.IsChecked == true) { ShowExamples(chip); return; }
        var ids = chip?.Packages.ToHashSet();
        var items = ids == null ? matches.Packs : matches.Packs.Where(p => ids.Contains(p.Entry.Id)).ToArray();
        ShowPackages(items, chip?.Name, chip?.Hint, id);
    }
    void ShowPackages(Package[] items, string? name, string? hint, string? id)
    {
        if (sortBy.Length > 0) items = (descending ? items.OrderByDescending(SortValue, StringComparer.OrdinalIgnoreCase)
            : items.OrderBy(SortValue, StringComparer.OrdinalIgnoreCase)).ToArray();
        PackCount.Text = items.Length.ToString("N0");
        Scope.Text = name ?? "";
        Scope.ToolTip = hint;
        binding = true;
        var rows = items.Select(p => new PackRow(p, service)).ToArray();
        // Reset the collection once instead of notifying the view for each of ~2,000 packages.
        lines = new(rows);
        Packs.ItemsSource = lines;
        var first = rows.FirstOrDefault(x => x.Pack.Entry.Id == id) ?? rows.FirstOrDefault();
        Packs.SelectedItem = first;
        if (first != null) Packs.ScrollIntoView(first);
        NoPacks.Visibility = first == null ? Visibility.Visible : Visibility.Collapsed;
        binding = false;
        Details();
        foreach (var row in rows.Where(x => expanded.Contains(x.Pack.Entry.Id))) Expand(row);
        if (rows.Length == 1 && !rows[0].Expanded) Expand(rows[0], false);
    }

    void Collapse(PackRow row)
    {
        row.Expanded = false;
        expanded.Remove(row.Pack.Entry.Id);
        int pos = lines.IndexOf(row) + 1;
        binding = true;
        bool selected = Packs.SelectedItem is VersionRow v && v.Parent == row;
        while (pos < lines.Count && lines[pos] is VersionRow child && child.Parent == row)
            lines.RemoveAt(pos);
        if (selected) Packs.SelectedItem = row;
        binding = false;
        Details();
    }

    async void Expand(PackRow row, bool remember = true)
    {
        if (row.Expanded) return;
        row.Expanded = true;
        if (remember) expanded.Add(row.Pack.Entry.Id);
        var ct = view.Token;
        try
        {
            var versions = await row.Load(ct);
            if (ct.IsCancellationRequested || !row.Expanded) return;
            int pos = lines.IndexOf(row) + 1;
            if (pos == 0 || (pos < lines.Count && lines[pos] is VersionRow)) return;
            if (versions.Length == 0) { Collapse(row); Status.Text = "未找到可用的版本信息，请同步索引。"; return; }
            foreach (var item in versions) lines.Insert(pos++, new VersionRow(row, item));
        }
        catch (OperationCanceledException) { }
        catch (Exception ex) { if (!ct.IsCancellationRequested) { Collapse(row); Status.Text = ex.Message; } }
    }

    void Toggle(PackRow row)
    {
        Packs.SelectedItem = row;
        if (row.Expanded) Collapse(row); else Expand(row);
    }
    void ToggleRow(object sender, RoutedEventArgs e)
    {
        if (sender is FrameworkElement { DataContext: PackRow row }) Toggle(row);
    }
    void DoubleRow(object sender, MouseButtonEventArgs e)
    {
        if (sender is ListBoxItem { DataContext: PackRow row } && e.ChangedButton == MouseButton.Left) Toggle(row);
    }
    void PackKeys(object sender, KeyEventArgs e)
    {
        if (e.OriginalSource is Button) return;
        if (Packs.SelectedItem is PackRow row && e.Key is Key.Left or Key.Right or Key.Enter)
        {
            if (e.Key == Key.Left) Collapse(row);
            else if (e.Key == Key.Right) Expand(row);
            else Toggle(row);
            e.Handled = true;
        }
        else if (e.Key == Key.Left && Packs.SelectedItem is VersionRow child)
        {
            Packs.SelectedItem = child.Parent;
            Packs.ScrollIntoView(child.Parent);
            e.Handled = true;
        }
    }

    void ContentAreaSizeChanged(object sender, SizeChangedEventArgs e)
    {
        // The package grid can exceed its slot when the task log opens. Use the parent's available height.
        DetailsRow.MaxHeight = Math.Max(0, e.NewSize.Height - ListRow.MinHeight - DetailsSplitter.Height);
    }

    void SetDetailsExpanded(bool show)
    {
        if (!show) expandedDetailsHeight = DetailsRow.Height;
        Sections.Visibility = DetailsSplitter.Visibility = VisibleIf(show);
        DetailsRow.MinHeight = show ? 128 : 0;
        DetailsRow.Height = show ? expandedDetailsHeight : GridLength.Auto;
    }

    async void Details()
    {
        int request = ++detailRequest;
        activeVersion = null;
        var line = Packs.SelectedItem as PackLine;
        var p = line?.Pack;
        int n = Packs.SelectedItems.Count;
        Selection.Text = "";
        Detail.ToolTip = null;
        Detail.Text = n > 1 ? $"已选择 {n} 项" : p?.Entry.Id ?? "没有匹配的软件包";
        Summary.Text = Metadata.Text = Notes.Text = n > 1 ? "多选按软件包的索引版本处理。同一软件包只处理一次，卸载请使用对应版本行的按钮。" :
            p == null ? "试试更短的关键词，或清空筛选。" : "正在读取版本信息…";
        Actions();
        if (p == null || n != 1) return;
        var ct = view.Token;
        try
        {
            if (line is VersionRow v) activeVersion = v.Release;
            else if (line is PackRow row)
            {
                await Task.Delay(60, ct);
                if (request != detailRequest) return;
                var releases = await row.Load(ct);
                if (request != detailRequest || ct.IsCancellationRequested) return;
                activeVersion = releases.FirstOrDefault(x => x.Version == chosen.GetValueOrDefault(p.Entry.Id)) ?? releases.FirstOrDefault();
            }
            if (activeVersion is not { } r) { Summary.Text = Notes.Text = Metadata.Text = "没有可识别的版本，请同步索引。"; return; }
            chosen[p.Entry.Id] = r.Version;
            Detail.Text = r.Heading;
            Detail.ToolTip = r.Heading;
            Selection.Text = r.Target.Current ? "已安装" : r.Cached ? "已缓存" : "未安装";
            Notes.Text = r.Notes;
            Metadata.Text = r.Metadata;
            Summary.Text = $"{r.Description}\n\n厂商    {p.Vendor}     ·     索引版本    {(p.Version == "" ? "无" : p.Version)}     ·     本地版本    {(p.Local.Length == 0 ? "无" : p.Installed)}\n" +
                $"索引芯片记录    {p.Data?.Devices.Length ?? 0:N0}" + (p.Entry.Deprecated ? "     ·     厂商已标记弃用" : "");
            Notes.ScrollToHome(); Summary.ScrollToHome(); Metadata.ScrollToHome();
            Actions();

        }
        catch (OperationCanceledException) { }
        catch (Exception ex) { if (request == detailRequest) Notes.Text = Summary.Text = Metadata.Text = ex.Message; }
    }
    Package[] SelectionTargets() => Packs.SelectedItems.Cast<PackLine>().Select(x => x.Pack).DistinctBy(x => x.Entry.Id).ToArray();
    void Actions()
    {
        var items = SelectionTargets();
        bool multiple = Packs.SelectedItems.Count > 1;
        bool idle = batch == null;
        Download.IsEnabled = idle && items.Any(p => p.Version != "");
        Install.IsEnabled = idle && items.Any(p => p.CanInstall);
        Upgrade.IsEnabled = idle && items.Any(p => p.Upgradable);
        Bulk.Visibility = multiple ? Visibility.Visible : Visibility.Collapsed;
    }
    void SetControls()
    {
        bool idle = Ready = batch == null;
        Workers.IsEnabled = Original.IsEnabled = Sync.IsEnabled = ImportPack.IsEnabled = SettingsBtn.IsEnabled = idle;
        Stop.IsEnabled = !idle;
        Busy.Visibility = idle ? Visibility.Collapsed : Visibility.Visible;
        UpdateRetryControls();
        Actions();
    }
    void UpdateRetryControls()
    {
        int retryable = log.Count(x => x.CanRetry);
        RetryAll.Visibility = retryable > 0 ? Visibility.Visible : Visibility.Collapsed;
        RetryAll.IsEnabled = Ready && retryable > 0;
        if (retryable > 0) RetryAll.Content = $"重试失败项 ({retryable})";
    }
    void Flush()
    {
        if (inbox.Items.IsEmpty) return;
        while (inbox.Items.TryDequeue(out var entry))
        {
            if (positions.TryGetValue(entry.Name, out var i)) log[i] = entry;
            else { positions.Add(entry.Name, log.Count); log.Add(entry); }
        }
        QueueTitle.Text = $"任务记录   {log.Count}    ·    异常 {log.Count(x => x.Failed)}";
        UpdateRetryControls();
    }

    async Task Run(string title, Func<int, CancellationToken, Task>? work)
    {
        if (batch != null) return;
        using var active = batch = new();
        int workers = int.TryParse(Workers.Text, out int selected) ? selected : 6;
        SetControls();
        Status.Text = title;
        log.Clear(); positions.Clear();
        QueueTitle.Text = "任务记录";
        Queue.IsExpanded = work != null;
        timer.Start();
        string result = "就绪";
        try
        {
            if (work != null)
            {
                try
                {
                    await Task.Run(() => work(workers, active.Token), active.Token);
                    result = active.IsCancellationRequested ? "已取消" : "任务结束";
                }
                catch (OperationCanceledException) when (active.IsCancellationRequested)
                {
                    result = "已取消";
                }
                catch (Exception ex)
                {
                    result = "任务失败";
                    if (!inbox.Items.Any(x => x.Failed) && !log.Any(x => x.Failed))
                        inbox.Report(new(title, "失败", ex is OperationCanceledException ? "下载超时" : ex.Message, true));
                }
            }
            Status.Text = "正在刷新本地数据";
            state = await Task.Run(() => service.Read(work == null ? active.Token : CancellationToken.None));
            var byId = state.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
            foreach (var msg in state.Errors)
            {
                string id = msg.Split(' ')[0];
                RetryTarget? retry = byId.TryGetValue(id, out var broken) && broken.Version.Length > 0
                    ? new RetryTarget(RetryKind.RefreshPdsc, Entry: broken.Entry) : null;
                inbox.Report(new("本地 · " + id, "描述异常", msg, true, retry));
            }
            Totals.Text = $"{state.Devices.Length:N0} 条芯片记录     {state.Packs.Length:N0} 个包     {state.Packs.Count(x => x.Local.Length > 0)} 已安装     {state.Packs.Count(x => x.Upgradable)} 可更新";
            Find(true);
        }
        catch (OperationCanceledException) { result = "已取消"; }
        catch (Exception ex)
        {
            result = "读取失败";
            inbox.Report(new("本地索引", "失败", ex.Message, true));
            Queue.IsExpanded = true;
        }
        finally
        {
            timer.Stop(); Flush();
            for (int i = 0; i < log.Count; i++) if (log[i].State is "正在检查" or "下载中") log[i] = log[i] with { State = result };
            int errors = log.Count(x => x.Failed);
            int taskErrors = log.Count(x => x.Failed && !x.Name.StartsWith("本地 · ", StringComparison.Ordinal));
            lastRunStatus = result == "已取消" ? 1 : taskErrors > 0 || result is "任务失败" or "读取失败" ? 2 : 0;
            Status.Text = result + (errors > 0 ? $"   ·   {errors} 项异常，请查看任务记录" : "");
            batch = null; SetControls();
            if (initialized && pendingRequests.Count > 0 && !processingRequests)
                _ = Dispatcher.BeginInvoke(() => _ = DrainLaunchRequests());
        }
    }
    void Cancel(object sender, RoutedEventArgs e)
    {
        batch?.Cancel();
        Stop.IsEnabled = false;
        Status.Text = "正在取消，已开始的安装会等待 cpackget 安全退出";
    }
    async void Refresh(object sender, RoutedEventArgs e) =>
        await Run("同步增量索引", (workers, ct) => service.Refresh(state, workers, inbox, ct));
    async Task Fetch(bool install, bool update = false, ReleaseInfo? exact = null)
    {
        if (!Ready) return;
        var items = SelectionTargets();
        if (exact != null) items = [exact.Target];
        else if (!update && Packs.SelectedItems.Count == 1)
        {
            if (activeVersion is not ReleaseInfo r || !r.Downloadable) return;
            items = new[] { r.Target };
        }
        var selected = items.Where(x => update ? x.Upgradable : install ? x.CanInstall : x.Version != "").ToArray();
        if (selected.Length == 0) return;
        string question = update ? "更新以下软件包并保留已安装的旧版本？" : $"安装以下 {selected.Length} 个软件包？";
        if (install && MessageBox.Show(this, question + "\n" +
            string.Join("\n", selected.Take(8).Select(p => update ? $"{p.Entry.Id}   {p.Installed} → {p.Version}" : p.Entry.Archive)) + (selected.Length > 8 ? $"\n…共 {selected.Length} 项" : "") +
            "\n如有许可或依赖，FastKeil 将在安装前单独确认。", "FastKeil", MessageBoxButton.OKCancel) != MessageBoxResult.OK) return;
        foreach (var p in selected) chosen[p.Entry.Id] = p.Version;
        await Run($"正在处理 {selected.Length} 个软件包", (workers, ct) => service.Fetch(selected, workers, install, inbox, ct));
    }
    async void UpdateSelected(object sender, RoutedEventArgs e) => await Fetch(true, true);
    async void RowAction(object sender, RoutedEventArgs e)
    {
        if (!Ready || sender is not Button { DataContext: VersionRow row } button) return;
        Packs.SelectedItem = row;
        var r = row.Release;
        if (button.Tag as string == "cache") { await DeleteCache(r.Target); return; }
        if (button.Tag as string == "download") { await Fetch(false, false, r); return; }
        if (!r.Target.Current) { await Fetch(true, row.IsUpdate, r); return; }
        if (MessageBox.Show(this, $"仅卸载 {r.Target.Entry.Id}  {r.Version}？\n\n{r.Location}\n\n依赖该版本的工程可能无法构建。其他版本和下载缓存将保留。",
            "确认卸载", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No) != MessageBoxResult.Yes) return;
        await Run("正在卸载 " + r.Target.Entry.Id, (_, ct) => service.Remove(r.Target, inbox, ct));
    }
    async Task DeleteCache(Package target)
    {
        CachedArchive? file;
        try { file = await Task.Run(() => CachedArchive.Inspect(packRoot, target)); }
        catch (Exception ex)
        {
            MessageBox.Show(this, ex.Message, "无法读取缓存", MessageBoxButton.OK, MessageBoxImage.Warning);
            return;
        }
        if (!Ready || !IsVisible) return;
        if (file == null)
        {
            ShowMatches(target.Entry.Id);
            Status.Text = "缓存文件已不存在，已刷新版本列表";
            return;
        }
        var prompt = $"删除 {target.Entry.Id}  {target.Version} 与原版 Pack Installer 共用的下载缓存？\n\n" +
            $"{file.FullName}\n{file.Size / 1048576d:N2} MB\n\n" +
            "已安装的软件包和其他版本将保留。再次安装时需重新下载或导入。";
        if (MessageBox.Show(this, prompt, "确认删除缓存", MessageBoxButton.YesNo, MessageBoxImage.Warning,
            MessageBoxResult.No) != MessageBoxResult.Yes) return;
        await Run("正在删除下载缓存", (_, ct) =>
        {
            ct.ThrowIfCancellationRequested();
            try
            {
                file.Delete();
                inbox.Report(new(file.FullName, "缓存已删除", $"{file.Size / 1048576d:N2} MB"));
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                inbox.Report(new(file.FullName, "删除失败", ex.Message, true));
            }
            return Task.CompletedTask;
        });
    }
    async void DownloadSelected(object sender, RoutedEventArgs e) => await Fetch(false);
    async void InstallSelected(object sender, RoutedEventArgs e) => await Fetch(true);
    void Clear(object sender, RoutedEventArgs e) { Search.Clear(); Filter.SelectedIndex = 0; Unselect(sender, e); Search.Focus(); }
    void Unselect(object sender, RoutedEventArgs e)
    {
        if (BoardMode.IsChecked == true) { Find(); return; }
        binding = true;
        if (Chips.SelectedItem is DeviceNode node) node.IsSelected = false;
        Chips.ItemsSource = null;
        Chips.ItemsSource = roots;
        binding = false;
        ShowMatches();
    }
    void OpenDownloads(object sender, RoutedEventArgs e)
    {
        try
        {
            var folder = Directory.CreateDirectory(CachedArchive.Folder(packRoot));
            Process.Start(new ProcessStartInfo(folder.FullName) { UseShellExecute = true });
        }
        catch (Exception ex) { MessageBox.Show(this, ex.Message); }
    }
    void OpenOriginal(object sender, RoutedEventArgs e)
    {
        try { Process.Start(original); Close(); }
        catch (Exception ex) { MessageBox.Show(this, ex.Message); }
    }
    void OpenSettings(object sender, RoutedEventArgs e)
    {
        if (!Ready) return;
        var dialog = new SettingsWindow(settings) { Owner = this };
        if (dialog.ShowDialog() == true)
        {
            UpdateSettingsIndicator();
            Status.Text = "网络与镜像设置已保存";
        }
    }
    void UpdateSettingsIndicator()
    {
        var s = settings.Current;
        var tags = new List<string>();
        if (s.ProxyMode == ProxyMode.Direct) tags.Add("直连");
        else if (s.ProxyMode == ProxyMode.Custom) tags.Add("代理");
        bool hasMirror = s.Mirrors.Length > 0 || !string.Equals(s.IndexUrl, NetworkSettings.DefaultIndexUrl, StringComparison.OrdinalIgnoreCase);
        if (hasMirror) tags.Add("镜像");
        SettingsBtn.Content = tags.Count == 0 ? "设置" : "设置 · " + string.Join("/", tags);
        string proxyDesc = s.ProxyMode switch
        {
            ProxyMode.Direct => "直连（不使用代理）",
            ProxyMode.Custom => "自定义代理 " + s.ProxyAddress,
            _ => "跟随系统代理"
        };
        SettingsBtn.ToolTip = $"网络代理：{proxyDesc}\n主索引：{s.IndexUrl}\n镜像规则：{s.Mirrors.Length} 条";
    }
    async void ImportLocalPacks(object sender, RoutedEventArgs e)
    {
        if (!Ready) return;
        var dialog = new OpenFileDialog
        {
            Title = "选择要安装的本地 CMSIS Pack (.pack)",
            Filter = "CMSIS Pack (*.pack)|*.pack|所有文件 (*.*)|*.*",
            Multiselect = true
        };
        if (dialog.ShowDialog(this) != true) return;
        await InstallLocalFiles(dialog.FileNames);
    }
    static string[] ExtractPackFiles(IDataObject data)
    {
        if (!data.GetDataPresent(DataFormats.FileDrop)) return [];
        if (data.GetData(DataFormats.FileDrop) is not string[] raw) return [];
        return raw.Where(f => File.Exists(f) && f.EndsWith(".pack", StringComparison.OrdinalIgnoreCase)).ToArray();
    }
    void WindowDragOver(object sender, DragEventArgs e)
    {
        var files = Ready ? ExtractPackFiles(e.Data) : [];
        if (files.Length > 0)
        {
            e.Effects = DragDropEffects.Copy;
            DropHint.Text = files.Length == 1
                ? $"松开鼠标以导入并安装 {Path.GetFileName(files[0])}"
                : $"松开鼠标以导入并安装 {files.Length} 个本地 .pack 软件包";
            DropOverlay.Visibility = Visibility.Visible;
        }
        else
        {
            e.Effects = DragDropEffects.None;
            DropOverlay.Visibility = Visibility.Collapsed;
        }
        e.Handled = true;
    }
    void WindowDragLeave(object sender, DragEventArgs e)
    {
        var pos = e.GetPosition(this);
        if (pos.X <= 0 || pos.Y <= 0 || pos.X >= ActualWidth || pos.Y >= ActualHeight)
            DropOverlay.Visibility = Visibility.Collapsed;
    }
    async void WindowDrop(object sender, DragEventArgs e)
    {
        DropOverlay.Visibility = Visibility.Collapsed;
        if (!Ready) return;
        var files = ExtractPackFiles(e.Data);
        if (files.Length == 0) return;
        e.Handled = true;
        await InstallLocalFiles(files);
    }
    async Task InstallLocalFiles(string[] files)
    {
        var clean = files.Where(File.Exists).Distinct(StringComparer.OrdinalIgnoreCase).ToArray();
        if (clean.Length == 0) return;
        string preview = string.Join("\n", clean.Take(8).Select(Path.GetFileName)) +
            (clean.Length > 8 ? $"\n…共 {clean.Length} 个文件" : "");
        if (MessageBox.Show(this, $"导入并安装以下 {clean.Length} 个本地软件包？\n\n{preview}\n\n安装前将校验包内描述文件，并在必要时确认许可与依赖。",
            "导入本地 .pack", MessageBoxButton.OKCancel) != MessageBoxResult.OK) return;
        await Run($"正在安装 {clean.Length} 个本地软件包", (_, ct) => service.InstallLocal(clean, inbox, ct));
    }
    async void RetryFailed(object sender, RoutedEventArgs e)
    {
        if (!Ready) return;
        var targets = log.Where(x => x.CanRetry).Select(x => x.Retry!).ToArray();
        if (targets.Length == 0) return;
        await Run($"正在重试 {targets.Length} 个失败任务", (workers, ct) => service.Retry(targets, state, workers, inbox, ct));
    }
    async void RetryOne(object sender, RoutedEventArgs e)
    {
        if (!Ready || sender is not Button { DataContext: Job { CanRetry: true, Retry: { } target } job }) return;
        await Run("正在重试 " + job.Name, (workers, ct) => service.Retry([target], state, workers, inbox, ct));
    }
    void BringToFront()
    {
        if (WindowState == WindowState.Minimized) WindowState = WindowState.Normal;
        Activate();
        Topmost = true;
        Topmost = false;
        Focus();
    }
    public void EnqueueLaunchRequest(LaunchRequest request)
    {
        if (request.QueryDfps.Length == 0) BringToFront();
        if (request.HasAction) pendingRequests.Enqueue(request);
        if (initialized && batch == null && !processingRequests)
            _ = DrainLaunchRequests();
    }
    async Task DrainLaunchRequests()
    {
        if (processingRequests) return;
        processingRequests = true;
        try
        {
            while (pendingRequests.Count > 0 && batch == null)
            {
                var req = pendingRequests.Dequeue();
                await HandleLaunchRequest(req);
            }
        }
        finally
        {
            processingRequests = false;
        }
    }
    async Task HandleLaunchRequest(LaunchRequest req)
    {
        bool hasCallers = req.CallerHwnds.Length > 0;
        if (hasCallers) KeilBridge.SetCallerBusy(req.CallerHwnds, true, WindowHandle);

        if (req.QueryDfps.Length > 0)
        {
            DeviceMode.IsChecked = true;
            PackMode.IsChecked = true;
            Filter.SelectedIndex = 0;

            bool anyFound = false;
            bool synced = false;
            string firstSearch = "";
            foreach (var dev in req.QueryDfps)
            {
                var (term, _, packs) = LaunchRequest.ResolveDevice(state, dev);
                if (packs.Length == 0 && !synced)
                {
                    synced = true;
                    Status.Text = "本地索引未匹配到目标芯片，正在同步索引…";
                    await Run("同步增量索引以查找设备支持包", (workers, ct) => service.Refresh(state, workers, inbox, ct));
                    (term, _, packs) = LaunchRequest.ResolveDevice(state, dev);
                }
                if (firstSearch.Length == 0 && term.Length > 0) firstSearch = term;

                var ordered = packs.OrderBy(p => p.Entry.Deprecated).ThenBy(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase).ToArray();
                if (ordered.Length > 0)
                {
                    anyFound = true;
                    foreach (var p in ordered)
                        KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.QueryDfp, true, dev.Token, KeilSharedMemory.FormatPackResult(p));
                }
                else
                {
                    KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.QueryDfp, false, dev.Token, "");
                }
            }
            if (firstSearch.Length > 0) Search.Text = firstSearch;
            Status.Text = anyFound ? "已向 µVision 返回匹配的设备支持包信息" : "未在索引中找到匹配的设备支持包";
            if (hasCallers) KeilBridge.NotifyDone(req.CallerHwnds, anyFound ? 0 : 2);
            return;
        }

        BringToFront();
        if (req.LocalPacks.Length > 0)
        {
            await InstallLocalFiles(req.LocalPacks);
            if (hasCallers) KeilBridge.NotifyDone(req.CallerHwnds, lastRunStatus);
        }
        if (req.CheckUpdates)
        {
            await Run("同步增量索引", (workers, ct) => service.Refresh(state, workers, inbox, ct));
        }
        if (req.InstallPacks.Length > 0)
        {
            DeviceMode.IsChecked = true;
            PackMode.IsChecked = true;
            Filter.SelectedIndex = 0;

            var (resolved, missing) = await Task.Run(() => LaunchRequest.ResolvePacks(state, service, req.InstallPacks, CancellationToken.None));
            if (missing.Length > 0)
            {
                Status.Text = "本地索引中未找到请求的软件包，正在自动同步索引…";
                await Run("同步增量索引以查找缺失软件包", (workers, ct) => service.Refresh(state, workers, inbox, ct));
                (resolved, missing) = await Task.Run(() => LaunchRequest.ResolvePacks(state, service, req.InstallPacks, CancellationToken.None));
            }

            if (resolved.Length == 1) Search.Text = resolved[0].Entry.Id;
            else if (req.InstallPacks.Length == 1) Search.Text = req.InstallPacks[0].Id;

            int finalStatus = 0;
            var toInstall = resolved.Where(p => p.CanInstall).ToArray();
            if (toInstall.Length > 0)
            {
                string listText = string.Join("\n", toInstall.Take(8).Select(p => $"{p.Entry.Id}   {p.Version}")) +
                    (toInstall.Length > 8 ? $"\n…共 {toInstall.Length} 项" : "");
                string missingNote = missing.Length > 0
                    ? "\n\n以下软件包未在在线索引中找到：\n" + string.Join("\n", missing.Select(m => m.Id))
                    : "";
                if (MessageBox.Show(this, $"µVision 请求安装以下缺失的软件包：\n\n{listText}{missingNote}\n\n是否立即下载并安装？（如有许可或依赖将在安装前单独确认）",
                    "FastKeil · 安装缺失软件包", MessageBoxButton.OKCancel) == MessageBoxResult.OK)
                {
                    foreach (var p in toInstall) chosen[p.Entry.Id] = p.Version;
                    await Run($"正在安装 µVision 请求的 {toInstall.Length} 个软件包",
                        (workers, ct) => service.Fetch(toInstall, workers, true, inbox, ct));
                    finalStatus = lastRunStatus;
                }
                else
                {
                    Status.Text = "已取消自动安装，可在列表中手动选择版本安装";
                    finalStatus = 1;
                }
            }
            else if (missing.Length > 0)
            {
                string ids = string.Join("、", missing.Select(m => m.Id));
                Status.Text = "未在在线索引中找到请求的软件包：" + ids;
                MessageBox.Show(this, $"未能在线上索引中找到以下软件包：\n\n{string.Join("\n", missing.Select(m => m.Id))}\n\n如果这是私有或离线软件包，可直接将 .pack 文件拖入 FastKeil 窗口安装。",
                    "FastKeil", MessageBoxButton.OK, MessageBoxImage.Information);
                finalStatus = 2;
            }
            else
            {
                Status.Text = "µVision 请求的软件包均已安装";
            }

            if (hasCallers)
            {
                var latestById = state.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
                bool allOk = req.InstallPacks.Length > 0;
                foreach (var packReq in req.InstallPacks)
                {
                    bool ok = latestById.TryGetValue(packReq.Id, out var found) &&
                        (packReq.Version.Length > 0 && History.ValidVersion(packReq.Version)
                            ? found.Local.Contains(packReq.Version)
                            : found.Local.Length > 0);
                    if (!ok) allOk = false;
                    string payload = found != null
                        ? KeilSharedMemory.FormatPackResult(found with
                        {
                            Entry = found.Entry with
                            {
                                Version = packReq.Version.Length > 0 ? packReq.Version :
                                    (found.Local.FirstOrDefault() ?? found.Version)
                            }
                        })
                        : $"{packReq.Vendor}::{packReq.Name}";
                    KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.InstallPack, ok, packReq.Token, payload);
                }
                if (finalStatus != 1) finalStatus = allOk ? 0 : 2;
                KeilBridge.NotifyDone(req.CallerHwnds, finalStatus);
            }
            return;
        }
        if (req.InstallDfps.Length > 0)
        {
            DeviceMode.IsChecked = true;
            PackMode.IsChecked = true;
            Filter.SelectedIndex = 0;

            var matchedByReq = new List<(DeviceRequest Req, Package[] Packs)>();
            string firstSearch = "";
            foreach (var dev in req.InstallDfps)
            {
                var (term, _, packs) = LaunchRequest.ResolveDevice(state, dev);
                if (firstSearch.Length == 0 && term.Length > 0) firstSearch = term;
                matchedByReq.Add((dev, packs));
            }
            if (firstSearch.Length > 0) Search.Text = firstSearch;
            var toInstall = matchedByReq.SelectMany(x => x.Packs)
                .DistinctBy(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase)
                .Where(p => p.CanInstall).ToArray();
            int finalStatus = 0;
            if (toInstall.Length > 0)
            {
                string listText = string.Join("\n", toInstall.Take(8).Select(p => $"{p.Entry.Id}   {p.Version}"));
                if (MessageBox.Show(this, $"µVision 请求为目标芯片安装以下设备支持包 (DFP)：\n\n{listText}\n\n是否立即下载并安装？",
                    "FastKeil · 安装设备支持包", MessageBoxButton.OKCancel) == MessageBoxResult.OK)
                {
                    foreach (var p in toInstall) chosen[p.Entry.Id] = p.Version;
                    await Run($"正在安装 {toInstall.Length} 个设备支持包",
                        (workers, ct) => service.Fetch(toInstall, workers, true, inbox, ct));
                    finalStatus = lastRunStatus;
                }
                else
                {
                    finalStatus = 1;
                }
            }
            if (hasCallers)
            {
                var latestById = state.Packs.ToDictionary(p => p.Entry.Id, StringComparer.OrdinalIgnoreCase);
                bool allOk = matchedByReq.Count > 0;
                foreach (var (dev, packs) in matchedByReq)
                {
                    var installed = packs.Select(p => latestById.GetValueOrDefault(p.Entry.Id))
                        .Where(p => p is { Local.Length: > 0 }).ToArray();
                    if (installed.Length > 0)
                    {
                        foreach (var p in installed)
                            KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.InstallDfp, true, dev.Token, KeilSharedMemory.FormatPackResult(p!));
                    }
                    else
                    {
                        allOk = false;
                        KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.InstallDfp, false, dev.Token, "");
                    }
                }
                if (finalStatus != 1) finalStatus = allOk ? 0 : 2;
                KeilBridge.NotifyDone(req.CallerHwnds, finalStatus);
            }
            return;
        }
        var targetDevice = req.SelectDevices.FirstOrDefault();
        if (targetDevice != null)
        {
            DeviceMode.IsChecked = true;
            PackMode.IsChecked = true;
            Filter.SelectedIndex = 0;
            var (term, chips, _) = LaunchRequest.ResolveDevice(state, targetDevice);
            if (term.Length > 0)
            {
                Search.Text = term;
                Status.Text = "已定位到 µVision 请求的芯片：" + term;
            }
            if (hasCallers)
            {
                KeilBridge.SendEntryResult(req.CallerHwnds, KeilExtReqType.SelectDevice, chips.Length > 0, targetDevice.Token, "");
                KeilBridge.NotifyDone(req.CallerHwnds, chips.Length > 0 ? 0 : 2);
            }
            return;
        }
        if (hasCallers) KeilBridge.NotifyDone(req.CallerHwnds, 0);
    }
}
