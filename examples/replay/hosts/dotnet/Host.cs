// Uses the replay window from .NET, through the same C functions as host.c.
//
//     Host LIBRARY FILE.trace [N]    does what a trace says and prints what came back, a line for each.
//                                    With N, packets that come one after another go in up to N to a call
//     Host LIBRARY                   does what no program should, and prints what came of it
//
// The library is opened from the path it's given. The declarations are written by hand from
// replay.h, whose layout checks .NET can't run, so `Layout.Check` holds the sizes against it.

using System.Buffers;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

[StructLayout(LayoutKind.Sequential)]
struct ReplayConfig
{
    public uint StructSize, Saves;
    public ulong Packets, Bytes;
    public long Keep, Tolerance;
    public uint Tracks, Reserved;
}

[StructLayout(LayoutKind.Sequential)]
struct ReplayPacket
{
    public ulong Id;
    public long Pts, Dts, Duration;
    public uint Size;
    public byte Track, Flags;
    public ushort Reserved;
}

[StructLayout(LayoutKind.Sequential)]
unsafe struct ReplayItem
{
    public ReplayPacket Packet;
    public byte* Bytes;
    public ulong Size;
}

[StructLayout(LayoutKind.Sequential)]
struct ReplayTrack
{
    public uint Packets, Gaps;
    public long Missing;
}

[InlineArray(5)]
struct ReplayTracks
{
    ReplayTrack first;
}

[StructLayout(LayoutKind.Sequential)]
struct ReplaySelection
{
    public long Start, From, End;
    public ulong Bytes;
    public uint Packets, Epoch, Flags, Reserved;
    public ReplayTracks Tracks;
}

[StructLayout(LayoutKind.Sequential)]
struct ReplayCounts
{
    public ulong Kept, LetGo, Full, Undecodable, Refused;
}

static class Layout
{
    public static void Check()
    {
        Same<ReplayConfig>(48);
        Same<ReplayPacket>(40);
        Same<ReplayItem>(56);
        Same<ReplaySelection>(128);
        Same<ReplayCounts>(40);
    }

    static void Same<T>(int size) where T : unmanaged
    {
        if (Unsafe.SizeOf<T>() != size) throw new InvalidOperationException($"{typeof(T).Name} has another size here");
    }
}

static partial class Native
{
    const string Library = "replay";

    [LibraryImport(Library, EntryPoint = "calx_init")] internal static partial void Init();
    [LibraryImport(Library, EntryPoint = "calx_shutdown")] internal static partial int Shutdown();
    [LibraryImport(Library, EntryPoint = "replay_start")] internal static partial int Start(uint version);
    [LibraryImport(Library, EntryPoint = "replay_end")] internal static partial int End();
    [LibraryImport(Library, EntryPoint = "replay_window_new")] internal static partial int WindowNew(in ReplayConfig config, out WindowHandle window);
    [LibraryImport(Library, EntryPoint = "replay_window_free")] internal static partial int WindowFree(ulong window);
    [LibraryImport(Library, EntryPoint = "replay_push")] internal static partial int Push(WindowHandle window, in ReplayPacket packet, ReadOnlySpan<byte> bytes, ulong size);
    [LibraryImport(Library, EntryPoint = "replay_push_all")] internal static partial int PushAll(WindowHandle window, ReadOnlySpan<ReplayItem> items, uint count, Span<int> statuses);
    [LibraryImport(Library, EntryPoint = "replay_cut")] internal static partial int Cut(WindowHandle window);
    [LibraryImport(Library, EntryPoint = "replay_stop")] internal static partial int Stop(WindowHandle window);
    [LibraryImport(Library, EntryPoint = "replay_save_open")] internal static partial int SaveOpen(WindowHandle window, long length, out ulong save, out ReplaySelection selection);
    [LibraryImport(Library, EntryPoint = "replay_save_read")] internal static partial int SaveRead(WindowHandle window, ulong save, out ReplayPacket packet, Span<byte> bytes, ulong room);
    [LibraryImport(Library, EntryPoint = "replay_save_close")] internal static partial int SaveClose(WindowHandle window, ulong save);
    [LibraryImport(Library, EntryPoint = "replay_window_counts")] internal static partial int Counts(WindowHandle window, out ReplayCounts counts);
}

// The number of a window, given back exactly once, and not while a call on another thread has it.
// A window's number fits in a handle on a 64-bit system, which is all the library is built for.
sealed class WindowHandle : SafeHandle
{
    public static int Freed;

    public WindowHandle() : base(0, ownsHandle: true) { }

    public override bool IsInvalid => handle == 0;

    protected override bool ReleaseHandle()
    {
        Interlocked.Increment(ref Freed);
        return Native.WindowFree((ulong)handle) == 0;
    }
}

static class Program
{
    static int Main(string[] args)
    {
        Layout.Check();
        var library = NativeLibrary.Load(Path.GetFullPath(args[0]));
        NativeLibrary.SetDllImportResolver(Assembly.GetExecutingAssembly(), (name, _, _) => name == "replay" ? library : 0);
        Console.OutputEncoding = new UTF8Encoding(false);
        Native.Init();
        var started = Native.Start(1);
        if (started != 0) return started;
        var status = args.Length > 1 ? Trace(args[1], args.Length > 2 ? int.Parse(args[2]) : 1) : Misuse();
        Native.End();
        return Native.Shutdown() is var end and not 0 ? end : status;
    }

    static void Fill(in ReplayPacket p, Span<byte> bytes)
    {
        for (var i = 0; i < bytes.Length; i++) bytes[i] = unchecked((byte)(p.Id * 31 + (ulong)i * 7));
    }

    static uint Mark(ReadOnlySpan<byte> bytes)
    {
        var h = 2166136261u;
        foreach (var b in bytes) h = unchecked((h ^ b) * 16777619u);
        return h;
    }

    static unsafe int Trace(string path, int batch)
    {
        var saves = new List<ulong>();
        ulong Number(long n) => n >= 0 && n < saves.Count ? saves[saves.Count - 1 - (int)n] : (ulong)n;
        var text = new StringBuilder();
        var buffer = ArrayPool<byte>.Shared.Rent(1 << 20);
        WindowHandle? window = null;
        var tracks = 0;
        // Packets that wait for the call that adds them. The library is given where their bytes are, so
        // those are in memory the collector never moves.
        var items = new List<ReplayItem>();
        var pinned = GC.AllocateUninitializedArray<byte>(1 << 20, pinned: true);
        var used = 0;
        void PushWaiting()
        {
            if (items.Count == 0) return;
            var statuses = new int[items.Count];
            var status = Native.PushAll(window!, CollectionsMarshal.AsSpan(items), (uint)items.Count, statuses);
            foreach (var s in statuses) text.Append($"push {s}\n");
            var first = statuses.FirstOrDefault(s => s != 0);
            if (status != first) text.Append($"the call gave {status}\n");
            items.Clear();
            used = 0;
        }
        foreach (var row in File.ReadLines(path))
        {
            var words = row.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (words.Length == 0 || words[0].StartsWith('#')) continue;
            var n = words[1..].Select(long.Parse).ToArray();
            if (words[0] != "push") PushWaiting();
            switch (words[0])
            {
                case "window":
                {
                    var config = new ReplayConfig
                    {
                        StructSize = (uint)Unsafe.SizeOf<ReplayConfig>(), Packets = (ulong)n[0], Bytes = (ulong)n[1], Keep = n[2],
                        Tolerance = n[3], Tracks = (uint)n[4], Saves = (uint)n[5],
                    };
                    tracks = (int)n[4];
                    var status = Native.WindowNew(config, out window);
                    if (status != 0) return status;
                    break;
                }
                case "push":
                {
                    var p = new ReplayPacket
                    {
                        Id = (ulong)n[0], Pts = n[1], Dts = n[2], Duration = n[3], Size = (uint)n[4], Track = (byte)n[5], Flags = (byte)n[6],
                    };
                    if (batch > 1)
                    {
                        if (p.Size >= pinned.Length - used) PushWaiting();
                        Fill(p, pinned.AsSpan(used, (int)p.Size));
                        items.Add(new ReplayItem { Packet = p, Bytes = (byte*)Unsafe.AsPointer(ref pinned[used]), Size = p.Size });
                        used += (int)p.Size;
                        if (items.Count == batch) PushWaiting();
                        break;
                    }
                    var bytes = buffer.AsSpan(0, (int)p.Size);
                    Fill(p, bytes);
                    // An empty span is passed as a null pointer, which is another mistake than a size of 0.
                    text.Append($"push {Native.Push(window!, p, bytes.IsEmpty ? buffer.AsSpan(0, 1) : bytes, (ulong)bytes.Length)}\n");
                    break;
                }
                case "cut":
                    text.Append(Native.Cut(window!) is var cut and not 0 ? $"cut {cut}\n" : "cut\n");
                    break;
                case "stop":
                    text.Append(Native.Stop(window!) is var stop and not 0 ? $"stop {stop}\n" : "stop\n");
                    break;
                case "open":
                {
                    var status = Native.SaveOpen(window!, n[0], out var save, out var s);
                    if (status != 0)
                    {
                        text.Append($"open {status}\n");
                        break;
                    }
                    saves.Add(save);
                    text.Append($"open 0 {save} {s.Start} {s.From} {s.End} {s.Packets} {s.Bytes} {s.Epoch} {s.Flags}");
                    for (var t = 0; t < tracks; t++) text.Append($" {s.Tracks[t].Packets} {s.Tracks[t].Gaps} {s.Tracks[t].Missing}");
                    text.Append('\n');
                    break;
                }
                case "read":
                {
                    buffer.AsSpan().Fill(0xee);
                    var status = Native.SaveRead(window!, Number(n[0]), out var p, buffer, (ulong)buffer.Length);
                    text.Append(status != 0
                        ? $"read {status}\n"
                        : $"read 0 {p.Id} {p.Pts} {p.Dts} {p.Duration} {p.Size} {p.Track} {p.Flags} {Mark(buffer.AsSpan(0, (int)p.Size))}\n");
                    break;
                }
                case "close":
                    text.Append($"close {Native.SaveClose(window!, Number(n[0]))}\n");
                    break;
            }
        }
        PushWaiting();
        Native.Counts(window!, out var c);
        text.Append($"counts {c.Kept} {c.LetGo} {c.Full} {c.Undecodable} {c.Refused}\n");
        Console.Out.Write(text);
        window!.Dispose();
        return 0;
    }

    // What .NET adds to what can go wrong: a handle given back twice or never, and calls from the
    // thread pool while another thread gives the window back.
    static int Misuse()
    {
        var config = new ReplayConfig
        {
            StructSize = (uint)Unsafe.SizeOf<ReplayConfig>(), Packets = 64, Bytes = 4096, Keep = 1000, Tracks = 1, Saves = 2,
        };
        Console.Write($"new: {Native.WindowNew(config, out var window)}\n");
        var number = (ulong)window.DangerousGetHandle();
        var packet = new ReplayPacket { Duration = 1, Size = 3, Flags = 1 };
        Console.Write($"push: {Native.Push(window, packet, new byte[] { 1, 2, 3 }, 3)}\n");
        Cut(window);
        window.Dispose();
        window.Dispose();
        Console.Write($"given back: {WindowHandle.Freed}\n");
        try
        {
            Native.Cut(window);
            Console.Write("a call with a handle given back went through\n");
        }
        catch (ObjectDisposedException)
        {
            Console.Write("a call with a handle given back is refused\n");
        }
        Console.Write($"its number: {Native.WindowFree(number)}\n");

        Console.Write($"bad config: {Native.WindowNew(default, out var none)}, {none.IsInvalid}\n");

        Forget(config);
        for (var i = 0; i < 20 && WindowHandle.Freed < 2; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }
        Console.Write($"forgotten: {WindowHandle.Freed}\n");

        Native.WindowNew(config, out var shared);
        var odd = 0;
        var pushes = Enumerable.Range(0, 4).Select(k => Task.Run(() =>
        {
            for (var i = 0; i < 2000; i++)
            {
                try
                {
                    // Four threads give out times in no order, so most packets are refused as late.
                    var p = new ReplayPacket { Pts = i * 4 + k, Dts = i * 4 + k, Duration = 4, Size = 3, Flags = 1 };
                    if (Native.Push(shared, p, new byte[] { 1, 2, 3 }, 3) is not (0 or 4)) Interlocked.Increment(ref odd);
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
            }
        })).ToArray();
        Thread.Sleep(1);
        shared.Dispose();
        Task.WaitAll(pushes);
        Console.Write($"other answers while it was given back: {odd}, given back: {WindowHandle.Freed}\n");
        return 0;
    }

    // Packets of which fewer bytes came than they say, by themselves and between others.
    static unsafe void Cut(WindowHandle window)
    {
        var packet = new ReplayPacket { Pts = 1, Dts = 1, Duration = 1, Size = 1000, Flags = 1 };
        ReadOnlySpan<byte> came = [1, 2, 3];
        Console.Write($"cut short: {Native.Push(window, packet, came, 3)}\n");
        fixed (byte* bytes = came)
        {
            var items = new ReplayItem[3];
            for (var i = 0; i < 3; i++)
            {
                packet.Pts = packet.Dts = 2 + i;
                packet.Size = i == 1 ? 1000u : 3u;
                items[i] = new ReplayItem { Packet = packet, Bytes = bytes, Size = 3 };
            }
            var statuses = new int[3];
            var status = Native.PushAll(window, items, 3, statuses);
            Console.Write($"one of three cut short: {status}, each {string.Join(" ", statuses)}\n");
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Forget(in ReplayConfig config)
    {
        Native.WindowNew(config, out _);
    }
}
