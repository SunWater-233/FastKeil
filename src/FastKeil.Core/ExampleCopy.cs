using System.Diagnostics;

namespace FastKeil.Core;

public record ExampleCopy(string Folder, string Project, int Files)
{
    static bool Within(string parent, string path)
    {
        var relative = Path.GetRelativePath(parent, path);
        return !Path.IsPathRooted(relative) && relative != ".." &&
               !relative.StartsWith(".." + Path.DirectorySeparatorChar, StringComparison.Ordinal);
    }

    static string Resolve(string root, string relative)
    {
        if (string.IsNullOrWhiteSpace(relative) || Path.IsPathRooted(relative) || relative.Contains(':'))
            throw new InvalidDataException("无效的示例路径 " + relative);
        var full = Path.GetFullPath(relative, root);
        if (!Within(root, full)) throw new InvalidDataException("示例路径超出允许的目录");
        return Path.TrimEndingDirectorySeparator(full);
    }

    static void CheckPath(string path)
    {
        for (var dir = new DirectoryInfo(path); dir != null; dir = dir.Parent)
            if (dir.Attributes.HasFlag(FileAttributes.ReparsePoint))
                throw new IOException("请使用真实目录，不能通过符号链接或目录联接复制示例。");
    }

    public static async Task<ExampleCopy> Create(string root, ExampleItem example, string destination, CancellationToken ct)
    {
        if (!example.Installed) throw new InvalidOperationException("请先安装示例所属的软件包。");
        var target = example.Pack with { Entry = example.Pack.Entry with { Version = example.Version } };
        string pack = Path.GetFullPath(History.InstalledPath(root, target));
        string source = Resolve(pack, example.Spec.Folder);
        string project = Resolve(source, example.Spec.Project);
        if (!Directory.Exists(source) || !File.Exists(project))
            throw new FileNotFoundException("安装包中没有找到示例工程文件 " + project);
        destination = Path.GetFullPath(destination);
        if (!Directory.Exists(destination) || Within(root, destination))
            throw new IOException("请选择 Pack 仓库之外的工程目录。");
        CheckPath(source);
        CheckPath(destination);
        string name = new DirectoryInfo(source).Name;
        if (source == pack) name = example.Pack.Name + "-Example";
        string stage = Path.Combine(destination, ".FastKeil-" + Guid.NewGuid().ToString("N"));
        ct.ThrowIfCancellationRequested();
        Directory.CreateDirectory(stage);
        int copied = 0;
        async Task CopyTree(string from, string to)
        {
            foreach (var part in new DirectoryInfo(from).EnumerateFileSystemInfos())
            {
                ct.ThrowIfCancellationRequested();
                if (part.Attributes.HasFlag(FileAttributes.ReparsePoint))
                    throw new IOException("示例包含链接，已停止复制 " + part.Name);
                string output = Path.Combine(to, part.Name);
                if (part is DirectoryInfo)
                {
                    Directory.CreateDirectory(output);
                    await CopyTree(part.FullName, output);
                }
                else
                {
                    await using var input = File.OpenRead(part.FullName);
                    await using var file = new FileStream(output, FileMode.CreateNew, FileAccess.Write, FileShare.None, 65536, true);
                    await input.CopyToAsync(file, ct);
                    copied++;
                }
            }
        }
        try
        {
            await CopyTree(source, stage);
            string relative = Path.GetRelativePath(source, project);
            if (!File.Exists(Path.Combine(stage, relative))) throw new IOException("工程文件未复制成功。");
            ct.ThrowIfCancellationRequested();
            var final = Path.Combine(destination, name);
            for (int i = 2; Directory.Exists(final) || File.Exists(final); i++)
                final = Path.Combine(destination, $"{name} ({i})");
            Directory.Move(stage, final);
            return new(final, Path.Combine(final, relative), copied);
        }
        finally
        {
            if (Directory.Exists(stage)) Directory.Delete(stage, true);
        }
    }

    public ProcessStartInfo KeilCommand(string executable)
    {
        if (!ExampleSpec.IsProject(Project) || !File.Exists(Project) || !Within(Folder, Project))
            throw new InvalidOperationException("未找到可由 µVision 打开的工程。");
        return new ProcessStartInfo(executable)
        {
            WorkingDirectory = Path.GetDirectoryName(Project)!,
            UseShellExecute = false,
            ArgumentList = { Project }
        };
    }
}
