namespace FastKeil.Core;

// RTEPATH is shared by µVision, Pack Installer and cpackget.
public sealed class CachedArchive
{
    public string FullName { get; }
    public long Size { get; }
    readonly DateTime modified;

    CachedArchive(FileInfo file)
    {
        FullName = file.FullName;
        Size = file.Length;
        modified = file.LastWriteTimeUtc;
    }

    public static string Folder(string root) => Path.Combine(root, ".Download");
    internal static string PathFor(string root, Entry entry) => Path.Combine(Folder(root), entry.Archive);

    public static CachedArchive? Inspect(string root, Package target)
    {
        History.InstalledPath(root, target); // Validate vendor, name and version before building paths.
        var file = new FileInfo(PathFor(root, target.Entry));
        return file.Exists ? new CachedArchive(file) : null;
    }

    public void Delete()
    {
        var file = new FileInfo(FullName);
        if (!file.Exists) return;
        if ((file.Attributes | file.Directory!.Attributes).HasFlag(FileAttributes.ReparsePoint))
            throw new IOException("缓存目录或文件为链接，已跳过删除。");
        if (file.Length != Size || file.LastWriteTimeUtc != modified)
            throw new IOException("缓存文件已发生变化，请重新确认。");
        // cpackget marks its shared copies read-only. Restore the flag if deletion fails.
        bool readOnly = file.IsReadOnly;
        if (readOnly) file.IsReadOnly = false;
        try { file.Delete(); }
        catch
        {
            if (readOnly && File.Exists(FullName)) file.IsReadOnly = true;
            throw;
        }
    }
}
