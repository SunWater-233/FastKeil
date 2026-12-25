using System.Windows;
using FastKeil.Core;

namespace FastKeil;

public partial class LicenseWindow : Window
{
    public LicenseWindow(PackLicense license)
    {
        InitializeComponent();
        DataContext = license;
        if (license.Dependencies.Length == 0) DependencyPanel.Visibility = Visibility.Collapsed;
        else Dependencies.Text = string.Join(Environment.NewLine, license.Dependencies);
        if (license.Text.Length == 0)
        {
            Body.Visibility = Visibility.Collapsed;
            Hint.Text = "此包声明了依赖，请选择本次安装范围。";
            Accept.Content = "安装";
            Height = MinHeight = 330;
        }
    }

    void Agree(object sender, RoutedEventArgs e) => DialogResult = true;

    public static Task<InstallChoice> Confirm(PackLicense license, CancellationToken ct) =>
        Application.Current.Dispatcher.InvokeAsync(() =>
        {
            ct.ThrowIfCancellationRequested();
            var dialog = new LicenseWindow(license) { Owner = Application.Current.MainWindow };
            if (dialog.ShowDialog() != true) return InstallChoice.Skip;
            return dialog.Include.IsChecked == true ? InstallChoice.IncludeDependencies : InstallChoice.PackageOnly;
        }, System.Windows.Threading.DispatcherPriority.Normal, ct).Task;
}
