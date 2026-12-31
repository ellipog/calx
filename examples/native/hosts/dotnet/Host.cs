// What a .NET program does with the same jobs.dll that host.c uses: `Host PATH-OF-THE-LIBRARY`. Only
// functions from the generated header are called, so no other assembly is needed.
//
// Two ways to be called back are shown. A static method marked UnmanagedCallersOnly has an address that
// never moves and needs nothing kept alive. A delegate can hold state, but the library only knows its
// address, so the program has to keep the delegate alive until the library has stopped calling it.
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

[StructLayout(LayoutKind.Sequential)]
public struct JobsResult
{
    public ulong Job;
    public int Status;
    public uint Size;
    public ulong Sum;
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct JobsBytes
{
    public byte* Bytes;
    public uint Size;
    public uint Reserved;
}

[StructLayout(LayoutKind.Sequential)]
public struct JobsCounts
{
    public ulong Taken, Done, Cancelled, Unheard;
}

internal static unsafe partial class Native
{
    [LibraryImport("jobs")] internal static partial void calx_init();
    [LibraryImport("jobs")] internal static partial int calx_shutdown();
    [LibraryImport("jobs")] internal static partial int jobs_start(uint version);
    [LibraryImport("jobs")] internal static partial int jobs_end(int finish, out JobsCounts counts);
    [LibraryImport("jobs")] internal static partial int jobs_give(JobsBytes* jobs, uint count, ulong* numbers, out uint taken);
    [LibraryImport("jobs")] internal static partial int jobs_cancel(ulong job);
    [LibraryImport("jobs")] internal static partial int jobs_watch(delegate* unmanaged[Cdecl]<nint, JobsResult*, void> back, nint context);
    [LibraryImport("jobs", EntryPoint = "jobs_watch")] internal static partial int jobs_watch_delegate(nint back, nint context);
    [LibraryImport("jobs")] internal static partial int jobs_unwatch();
}

/// The library from its start to its end. Disposing of it ends its thread first, so no callback can come
/// into a program that has gone on. One host thread owns the library. Its callback can give work
/// and use the native reentry rules, but only the owner can dispose the handle.
public sealed unsafe class Jobs : SafeHandle
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Back(nint context, JobsResult* result);

    // jobs_start opens one process-wide queue, regardless of how many times it is called.
    private static int active;
    private readonly Thread owner = Thread.CurrentThread;
    [ThreadStatic] private static bool inCallback;

    // The library has only its address, so this is what keeps it alive.
    private Back? watching;

    public JobsCounts Counts;

    public Jobs() : base(0, true)
    {
        if (Interlocked.CompareExchange(ref active, 1, 0) != 0)
            throw new InvalidOperationException("The jobs library is already in use.");
        try
        {
            int status = Native.jobs_start(1);
            if (status != 0) throw new InvalidOperationException($"jobs_start: {status}");
            SetHandle(1);
        }
        catch
        {
            Volatile.Write(ref active, 0);
            throw;
        }
    }

    public override bool IsInvalid => handle == 0;

    // A second writer could replace the native callback and its managed root in opposite orders.
    private void CheckCaller()
    {
        if (IsClosed) throw new ObjectDisposedException(nameof(Jobs));
        if (!inCallback && Thread.CurrentThread != owner)
            throw new InvalidOperationException("Use Jobs on its owning thread.");
    }

    /// Has `told` called on the library's thread as each job ends.
    public void Watch(Action<JobsResult> told)
    {
        CheckCaller();
        Back back = (_, r) =>
        {
            // An exception mustn't leave a method that native code called.
            inCallback = true;
            try { told(*r); }
            catch (Exception e) { Console.WriteLine($"a callback threw: {e.Message}"); }
            finally { inCallback = false; }
        };
        int status = Native.jobs_watch_delegate(Marshal.GetFunctionPointerForDelegate(back), 0);
        if (status != 0) throw new InvalidOperationException($"jobs_watch: {status}");
        // What was watching before has stopped by now, so it can go.
        watching = back;
    }

    public int Unwatch()
    {
        CheckCaller();
        int status = Native.jobs_unwatch();
        if (status == 0) watching = null;
        return status;
    }

    public int Give(string text, out ulong number)
    {
        CheckCaller();
        byte[] bytes = Encoding.UTF8.GetBytes(text);
        ulong n = 0;
        int status;
        // The library copies the bytes before it returns, so they only have to stay put until then.
        fixed (byte* p = bytes)
        {
            var given = new JobsBytes { Bytes = p, Size = (uint)bytes.Length };
            status = Native.jobs_give(&given, 1, &n, out _);
        }
        GC.KeepAlive(this);
        number = n;
        return status;
    }

    public int End(bool finish)
    {
        CheckCaller();
        int status = Stop(finish);
        if (status == 0) SetHandleAsInvalid();
        return status;
    }

    private int Stop(bool finish)
    {
        int status = Native.jobs_end(finish ? 1 : 0, out var counts);
        GC.KeepAlive(watching);
        if (status == 0)
        {
            Counts = counts;
            watching = null;
            Volatile.Write(ref active, 0);
        }
        return status;
    }

    protected override void Dispose(bool disposing)
    {
        // SafeHandle closes before calling ReleaseHandle. Reject a callback's Dispose here,
        // while a failed jobs_end cannot leave a closed handle with a live native callback.
        if (disposing && !IsClosed && Thread.CurrentThread != owner)
            throw new InvalidOperationException("Dispose Jobs on its owning thread.");
        base.Dispose(disposing);
    }

    protected override bool ReleaseHandle() => Stop(false) == 0;
}

public static unsafe class Host
{
    private static void Say(string what, object n) => Console.WriteLine($"{what}: {n}");

    private static string Text(JobsCounts c) => $"taken {c.Taken}, done {c.Done}, cancelled {c.Cancelled}, unheard {c.Unheard}";

    private static int plainCalls;
    private static ulong plainSum;

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void Plain(nint context, JobsResult* r)
    {
        GC.Collect();
        plainSum ^= r->Sum + (ulong)context;
        plainCalls++;
    }

    private static void FunctionPointer()
    {
        using var jobs = new Jobs();
        Say("watch", Native.jobs_watch(&Plain, 5));
        jobs.Give("a", out _);
        jobs.Give("foobar", out _);
        Say("end", jobs.End(true));
        Say("calls", plainCalls);
        Say("sums", plainSum == ((0xaf63dc4c8601ec8cUL + 5) ^ (0x85944171f73967e8UL + 5)));
    }

    // Collections while callbacks run, with nothing but `Jobs` keeping the delegate alive.
    private static void Collected()
    {
        using var jobs = new Jobs();
        int calls = 0;
        WatchFrom(jobs, () => Interlocked.Increment(ref calls));
        GC.Collect();
        GC.WaitForPendingFinalizers();
        for (int i = 0; i < 100; i++)
        {
            while (jobs.Give($"job {i}", out _) == 3) Thread.Yield();
            if (i % 10 == 0)
            {
                GC.Collect(2, GCCollectionMode.Forced, true, true);
                GC.WaitForPendingFinalizers();
            }
        }
        Say("end", jobs.End(true));
        Say("calls", calls);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void WatchFrom(Jobs jobs, Func<int> count) => jobs.Watch(_ =>
    {
        count();
        GC.Collect(0);
    });

    // An exception stays in the callback, and calls from inside are answered.
    private static void Inside()
    {
        using var jobs = new Jobs();
        var said = new List<int>();
        int calls = 0;
        jobs.Watch(_ =>
        {
            if (calls++ > 0) throw new InvalidOperationException("on purpose");
            said.Add(jobs.End(true));
            said.Add(jobs.Unwatch());
            said.Add(jobs.Give("from inside", out ulong _));
        });
        jobs.Give("first", out _);
        // The second job is given by the first one's callback, so wait for that before ending.
        while (Volatile.Read(ref calls) < 2) Thread.Yield();
        Say("end", jobs.End(true));
        Say("inside", string.Join(" ", said));
        Say("counts", Text(jobs.Counts));
    }

    private static void Ownership()
    {
        using var jobs = new Jobs();
        try
        {
            using var duplicate = new Jobs();
            throw new Exception("two owners of the same library");
        }
        catch (InvalidOperationException) { }

        using var returned = new ManualResetEventSlim();
        int calls = 0;
        jobs.Watch(_ =>
        {
            if (Interlocked.Increment(ref calls) == 1)
            {
                try { jobs.Dispose(); }
                catch (InvalidOperationException) { returned.Set(); }
            }
        });
        if (jobs.Give("first", out _) != 0 || !returned.Wait(TimeSpan.FromSeconds(10)))
            throw new Exception("callback disposal wasn't refused");
        GC.Collect();
        GC.WaitForPendingFinalizers();
        if (jobs.Give("second", out _) != 0 || jobs.End(true) != 0 || calls != 2)
            throw new Exception("lost the callback after a failed Dispose");

        using var next = new Jobs();
        try
        {
            jobs.Watch(_ => { });
            throw new Exception("the previous owner replaced the next callback");
        }
        catch (ObjectDisposedException) { }
        Say("single owner, callback still live", calls);
    }

    // Disposed with work outstanding: every job is told of, and no callback comes after.
    private static void TornDown()
    {
        int calls = 0, after = 0;
        bool gone = false;
        using var entered = new ManualResetEventSlim();
        using var leave = new ManualResetEventSlim();
        var jobs = new Jobs();
        jobs.Watch(_ =>
        {
            if (Volatile.Read(ref gone)) Interlocked.Increment(ref after);
            if (Interlocked.Increment(ref calls) == 1)
            {
                entered.Set();
                leave.Wait();
            }
        });
        for (int i = 0; i < 6; i++) jobs.Give("work", out _);
        entered.Wait();
        var release = new Thread(() => leave.Set());
        release.Start();
        jobs.Dispose();
        Volatile.Write(ref gone, true);
        release.Join();
        Say("told of all", calls == 6 && jobs.Counts.Done + jobs.Counts.Cancelled == 6);
        Say("after it was gone", after);
        try
        {
            Say("give after that", jobs.Give("late", out _));
        }
        catch (ObjectDisposedException)
        {
            Say("give after that", "disposed");
        }
        jobs.Dispose();
    }

    public static int Main(string[] args)
    {
        if (args.Length != 1)
        {
            Console.Error.WriteLine("usage: Host PATH-OF-THE-LIBRARY");
            return 2;
        }
        // Found where the program says, and nowhere else.
        NativeLibrary.SetDllImportResolver(Assembly.GetExecutingAssembly(), (name, _, _) => name == "jobs" ? NativeLibrary.Load(args[0]) : 0);
        Native.calx_init();
        FunctionPointer();
        Collected();
        Inside();
        Ownership();
        TornDown();
        Say("shutdown", Native.calx_shutdown());
        return 0;
    }
}
