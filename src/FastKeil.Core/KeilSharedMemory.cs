using System.Buffers.Binary;
using System.Text;

namespace FastKeil.Core;

public enum KeilExtReqType : uint
{
    InstallPack = 0,
    InstallDfp = 1,
    QueryDfp = 2,
    SelectDevice = 3
}

/// <summary>
/// Binary layout for uVision's KeilUVPISharedMem_&lt;hwnd&gt; ring buffer (size 0x10218).
/// Header (24 bytes):
///   0x00: uint32 readIndex
///   0x04: uint32 packInstallerHwnd
///   0x08: uint32 flags (bit 0 = busy)
///   0x0C: uint32 capacity (0x40 = 64)
///   0x10: uint32 writeIndex
///   0x14: uint32 count
/// Entries (64 x 0x408 bytes starting at 0x18):
///   0x00: uint32 reqType (KeilExtReqType)
///   0x04: uint32 status (0 = ok/found, 1 = error/not found)
///   0x08: byte[512] requestId (NUL-terminated ASCII/UTF-8)
///   0x208: byte[512] resultPayload (NUL-terminated ASCII/UTF-8, e.g. "Keil::STM32F1xx_DFP@2.4.1")
/// </summary>
public static class KeilSharedMemory
{
    public const int TotalSize = 0x10218;
    public const int HeaderSize = 0x18;
    public const int EntrySize = 0x408;
    public const int DefaultCapacity = 0x40;
    public const int FieldSize = 0x200;

    public static string MemoryName(long callerHwnd) => "KeilUVPISharedMem_" + callerHwnd;
    public static string MutexName(long callerHwnd) => "KeilUVPISharedMutex_" + callerHwnd;

    public static string FormatPackResult(Package pack) =>
        pack.Version.Length > 0
            ? $"{pack.Vendor}::{pack.Name}@{pack.Version}"
            : $"{pack.Vendor}::{pack.Name}";

    public static void SetBusy(Span<byte> buffer, bool busy, uint installerHwnd)
    {
        if (buffer.Length < HeaderSize) return;
        uint flags = BinaryPrimitives.ReadUInt32LittleEndian(buffer.Slice(0x08, 4));
        if (busy)
        {
            flags |= 1u;
            BinaryPrimitives.WriteUInt32LittleEndian(buffer.Slice(0x04, 4), installerHwnd);
        }
        else
        {
            flags &= ~1u;
        }
        BinaryPrimitives.WriteUInt32LittleEndian(buffer.Slice(0x08, 4), flags);
    }

    public static bool TryEnqueue(Span<byte> buffer, KeilExtReqType reqType, bool ok, string requestId, string resultPayload)
    {
        if (buffer.Length < TotalSize) return false;
        uint capacity = BinaryPrimitives.ReadUInt32LittleEndian(buffer.Slice(0x0C, 4));
        if (capacity == 0 || capacity > DefaultCapacity) capacity = DefaultCapacity;
        uint writeIndex = BinaryPrimitives.ReadUInt32LittleEndian(buffer.Slice(0x10, 4));
        uint count = BinaryPrimitives.ReadUInt32LittleEndian(buffer.Slice(0x14, 4));
        if (count >= capacity) return false;

        int slot = (int)(writeIndex % capacity);
        int offset = HeaderSize + slot * EntrySize;
        if (offset + EntrySize > buffer.Length) return false;

        var entry = buffer.Slice(offset, EntrySize);
        entry.Clear();
        BinaryPrimitives.WriteUInt32LittleEndian(entry.Slice(0x00, 4), (uint)reqType);
        BinaryPrimitives.WriteUInt32LittleEndian(entry.Slice(0x04, 4), ok ? 0u : 1u);
        WriteCString(entry.Slice(0x08, FieldSize), requestId);
        if (reqType is KeilExtReqType.InstallPack or KeilExtReqType.InstallDfp or KeilExtReqType.QueryDfp)
            WriteCString(entry.Slice(0x208, FieldSize), resultPayload);

        uint nextWrite = (capacity & (capacity - 1)) == 0
            ? (writeIndex + 1) & (capacity - 1)
            : (writeIndex + 1) % capacity;
        BinaryPrimitives.WriteUInt32LittleEndian(buffer.Slice(0x10, 4), nextWrite);
        BinaryPrimitives.WriteUInt32LittleEndian(buffer.Slice(0x14, 4), count + 1);
        return true;
    }

    static void WriteCString(Span<byte> dest, string value)
    {
        if (string.IsNullOrEmpty(value) || dest.Length == 0) return;
        byte[] bytes = Encoding.UTF8.GetBytes(value);
        int len = Math.Min(bytes.Length, dest.Length - 1);
        bytes.AsSpan(0, len).CopyTo(dest);
        dest[len] = 0;
    }
}
