using System.Diagnostics;
using System.IO;
using System.Windows;
using FastKeil.Core;
using Microsoft.Win32;

namespace FastKeil;

public sealed class BoardNode(string name, BoardGroup[] groups, bool leaf)
{
    public string Name { get; } = name;
    public BoardGroup[] Groups { get; } = groups;
    public bool Leaf { get; } = leaf;
    public string Key => Leaf ? Groups[0].Key : Name;
    public string Count => Leaf ? $"{Groups[0].Examples.Length} 示例" : Groups.Length.ToString();
    public string Hint => Leaf ? Groups[0].Key + "\n" + Groups[0].Caption : Name;
    public BoardNode[] Children { get; } = leaf ? [] : groups.Select(g => new BoardNode(g.Name, [g], true)).ToArray();
    public bool IsExpanded { get; set; }
    public bool IsSelected { get; set; }
}

public partial class MainWindow
{
    readonly string packRoot, uvExe;
    BoardResults boardResults = new([], []);
    BoardNode[] boardRoots = [];
    string? copyParent;
    readonly Dictionary<string, ExampleCopy> copies = [];
    static Visibility VisibleIf(bool enabled) => enabled ? Visibility.Visible : Visibility.Collapsed;

    void InitExamples()
    {
        BoardMode.Checked += (_, _) => SwitchBrowser(true);
        DeviceMode.Checked += (_, _) => SwitchBrowser(false);
        DemoMode.Checked += (_, _) => SwitchContent(true);
        PackMode.Checked += (_, _) => SwitchContent(false);
        Boards.SelectedItemChanged += (_, _) => { if (!binding && BoardMode.IsChecked == true) ShowMatches(); };
        Examples.SelectionChanged += (_, _) => ExampleDetails();
        ExampleDetails();
    }
    void SwitchBrowser(bool boards)
    {
        NoChips.Text = boards ? "没有匹配的开发板" : "没有匹配的芯片";
        Chips.Visibility = VisibleIf(!boards);
        Boards.Visibility = VisibleIf(boards);
        if (boards) DemoMode.IsChecked = true; else PackMode.IsChecked = true;
        Find();
    }
    void SwitchContent(bool examples)
    {
        PackagePanel.Visibility = VisibleIf(!examples);
        DemoPanel.Visibility = VisibleIf(examples);
        ModeHint.Text = examples ? "选中示例查看工程与复制选项" : "双击展开版本    ·    Ctrl / Shift 多选";
        Hint.Text = examples || BoardMode.IsChecked == true ? "搜索开发板、芯片、示例名称或软件包，例如 Blinky" :
            "搜索芯片型号、系列、内核、厂商或包名，例如 STM32F103C8T6";
        Find(true);
    }

    async Task FindBoards(Snapshot data, string text, int filter, bool preserve, CancellationToken token)
    {
        var result = await Task.Run(() => data.Library.Filter(text, filter, token), token);
        token.ThrowIfCancellationRequested();
        boardResults = result;
        if (BoardMode.IsChecked != true) return;
        var previous = preserve ? Boards.SelectedItem as BoardNode : null;
        var expanded = boardRoots.Where(n => n.IsExpanded).Select(n => n.Key).ToHashSet();
        boardRoots = result.Boards.GroupBy(g => g.Vendor, StringComparer.OrdinalIgnoreCase)
            .Select(g => new BoardNode(g.Key, g.ToArray(), false)
            {
                IsExpanded = preserve && expanded.Contains(g.Key) || result.Boards.Length <= 24 ||
                    text.Trim().Length > 0 && result.Boards.Length <= 120
            }).ToArray();
        var keep = boardRoots.SelectMany(n => n.Children.Prepend(n)).FirstOrDefault(n => n.Key == previous?.Key);
        if (keep != null) keep.IsSelected = true;
        binding = true;
        Boards.ItemsSource = boardRoots;
        binding = false;
        ChipCount.Text = result.Boards.Length.ToString("N0");
        MatchHint.Visibility = Visibility.Collapsed;
        NoChips.Visibility = VisibleIf(boardRoots.Length == 0);
        ShowBoardSelection(keep);
    }

    void ShowBoardSelection(BoardNode? selected = null)
    {
        ResetChip.ToolTip = "清除开发板定位，保留搜索条件";
        selected ??= Boards.SelectedItem as BoardNode;
        ResetChip.IsEnabled = selected != null;
        if (DemoMode.IsChecked == true) { ShowExamples(null, selected); return; }
        var ids = (selected?.Groups ?? boardResults.Boards).SelectMany(b => b.Packages).ToHashSet(StringComparer.OrdinalIgnoreCase);
        int filter = Filter.SelectedIndex;
        var packages = state.Packs.Where(p => ids.Contains(p.Entry.Id) && (filter == 0 ||
            filter == 1 && p.Local.Length > 0 || filter == 2 && p.Upgradable)).ToArray();
        ShowPackages(packages, selected?.Name, selected?.Hint, null);
    }

    void ShowExamples(DeviceNode? chip, BoardNode? selected = null)
    {
        var previous = (Examples.SelectedItem as ExampleItem)?.Id;
        var list = boardResults.Examples;
        var groups = selected?.Groups;
        if (chip != null)
        {
            var models = chip.Level == 2 ? new[] { chip } : chip.Level == 1 ? chip.Children : chip.Children.SelectMany(f => f.Children).ToArray();
            var names = models.Select(x => x.Name).ToHashSet(StringComparer.OrdinalIgnoreCase);
            groups = boardResults.Boards.Where(b => b.Devices.Any(names.Contains)).ToArray();
        }
        if (groups != null)
        {
            var ids = groups.SelectMany(x => x.Examples).Select(x => x.Id).ToHashSet();
            list = list.Where(e => ids.Contains(e.Id) || chip != null && e.Spec.Boards.Length == 0 &&
                chip.Packages.Contains(e.Pack.Entry.Id)).ToArray();
        }
        Scope.Text = selected?.Name ?? chip?.Name ?? "";
        Scope.ToolTip = selected?.Hint ?? chip?.Hint;
        PackCount.Text = list.Length.ToString("N0");
        BoardInfoBox.Visibility = VisibleIf(selected?.Leaf == true);
        if (selected?.Leaf == true)
        {
            var board = selected.Groups[0];
            BoardInfo.Text = board.Key + "     " + board.Caption;
            BoardInfo.ToolTip = board.Key + "\n" + board.Description + "\n" + string.Join(", ", board.Devices);
        }
        Examples.ItemsSource = list;
        Examples.SelectedItem = list.FirstOrDefault(e => e.Id == previous) ?? list.FirstOrDefault();
        if (Examples.SelectedItem != null) Examples.ScrollIntoView(Examples.SelectedItem);
        EmptyExamples.Visibility = VisibleIf(list.Length == 0);
        ExampleDetails();
    }

    void ExampleDetails()
    {
        var e = Examples.SelectedItem as ExampleItem;
        InstallDemo.Visibility = VisibleIf(e is { Installed: false });
        InstallDemo.IsEnabled = e != null && e.Pack.Version == e.Version;
        CopyOnly.Visibility = VisibleIf(e?.Installed == true);
        CopyOpen.Visibility = VisibleIf(e?.Installed == true && e.Spec.IsKeil);
        ShowCopy.Visibility = VisibleIf(e != null && copies.ContainsKey(e.Id));
        DemoTitle.Text = e?.Spec.Name ?? "选择示例工程";
        DemoDescription.Text = e?.Spec.Description ?? "可以选择其他开发板，或切换到软件包查看相关支持包。";
        DemoPath.Text = e == null ? "" : $"{e.BoardNames}    /    {e.Source}    /    {e.Spec.Folder}/{e.Spec.Project}";
        DemoHint.Text = e == null ? "" : !e.Installed ? (InstallDemo.IsEnabled ? "安装后可复制示例" : "请先同步索引") :
            !e.Spec.IsKeil ? "此格式可复制，不能直接在 µVision 打开。" : "复制到新的可写子目录";
        DemoTitle.ToolTip = DemoTitle.Text;
        DemoDescription.ToolTip = DemoDescription.Text;
        DemoPath.ToolTip = DemoPath.Text;
    }

    async void InstallExample(object sender, RoutedEventArgs e)
    {
        if (!Ready || Examples.SelectedItem is not ExampleItem { Installed: false } item || item.Pack.Version != item.Version) return;
        if (MessageBox.Show(this, $"安装 {item.Source} 以获取示例工程？", "FastKeil", MessageBoxButton.OKCancel) != MessageBoxResult.OK) return;
        await Run("安装示例所属软件包", (workers, ct) => service.Fetch([item.Pack], workers, true, inbox, ct));
    }

    async void CopyExample(object sender, RoutedEventArgs e)
    {
        if (!Ready || Examples.SelectedItem is not ExampleItem { Installed: true } item) return;
        bool open = sender == CopyOpen && item.Spec.IsKeil;
        var dialog = new OpenFolderDialog { Title = "选择工程保存位置，将自动新建子目录，不覆盖同名工程" };
        if (copyParent != null) dialog.InitialDirectory = copyParent;
        if (dialog.ShowDialog(this) != true) return;
        var parent = copyParent = dialog.FolderName;
        using var active = batch = new();
        SetControls();
        Status.Text = "正在复制 " + item.Spec.Name;
        try
        {
            var copy = await Task.Run(() => ExampleCopy.Create(packRoot, item, parent, active.Token));
            copies[item.Id] = copy;
            ExampleDetails();
            Status.Text = $"已复制 {copy.Files} 个文件至 {copy.Folder}";
            Status.ToolTip = Status.Text;
            if (open)
            {
                using var proc = Process.Start(copy.KeilCommand(uvExe)) ?? throw new IOException("无法启动 µVision");
            }
        }
        catch (OperationCanceledException) { Status.Text = "已取消复制"; }
        catch (Exception ex)
        {
            MessageBox.Show(this, Status.Text + "\n" + ex.Message, "FastKeil", MessageBoxButton.OK, MessageBoxImage.Warning);
            Status.Text = ex.Message;
        }
        finally { batch = null; SetControls(); }
    }

    void OpenCopy(object sender, RoutedEventArgs e)
    {
        if (Examples.SelectedItem is ExampleItem item && copies.TryGetValue(item.Id, out var copy))
        {
            try { Process.Start(new ProcessStartInfo(copy.Folder) { UseShellExecute = true }); }
            catch (Exception ex) { MessageBox.Show(this, ex.Message); }
        }
    }
}
