# Direct3D and screen capture

`d3d11.calx` and `d3d12.calx` are the parts of Direct3D 11 and 12 that a program needs to make, copy, convert and share pictures on the GPU. `capture.calx` and `screen.calx` capture a window or a display with them. `winmedia.calx` has what they stand on: handles, COM, events, errors and the performance counter.

```calx
import winmedia.{WinError}
import winmedia.capture.{Capture, Settings}
import winmedia.d3d11.{Device}
import winmedia.screen.{Graphics, screen_of}

// Hands on the pictures of the window `window`, an HWND, until it's closed.
fn pictures_of(window: u64) ! WinError {
    let on = try screen_of(window)
    var c = try Capture<Graphics>.start(try Graphics.window(window), try Device.on(on.adapter), Settings())
    loop {
        match c.next(100) {
            Picture(p) => println("{p.number}: {p.texture.width()} x {p.texture.height()} at {p.time}"),
            Quiet => {},
            Full => println("every picture is in use"),
            Changed(change) => println("{change}"),
            Ended(end) => {
                println("{end}")
                return
            },
        }
    }
}
```

## Handles, COM and time

- **A handle is closed once,** by the value that holds it going away or by `close`. `share` gives another handle to the same object. So does a COM reference: `Com.share` adds one, and dropping gives it back.
- **`Apartment.start` begins COM on a thread, and dropping it ends that,** on the same thread. Starting it a second time with the other model fails with `CHANGED_MODE`. An interface that belongs to one thread is refused on another with `WRONG_THREAD`.
- **Every failure is a `WinError`:** what was being done, the HRESULT, its name and Windows' own text.
- **`Clock` turns the performance counter into nanoseconds and 100 ns units,** without losing any at large counts.
- **Waits can be ended.** `Waits` waits for several events, so one more event is how another thread ends a wait. A call with a time limit is `unsafe`, since its result depends on when it's made; without one it waits for as long as it takes.
- **`open_now` counts what the package holds open:** handles, references, apartments and devices. A test that ends with zeros leaked nothing.

## Direct3D 11

- **One device's calls run in the order they're made,** also from several threads.
- **Pictures stay on the GPU.** The one way to the CPU is a `Reader`, or `Device.read_back`, which is one for a single use. `Device.moves` counts each kind of copy.
- **A `Reader` goes through its steps in order:** `copy_from`, `map`, `pixels`, `unmap`. One that's out of order fails with `INVALID_CALL`.
- **A texture is shared with another device by its `handle`.** With `Sharing.Keyed` the two take turns: `acquire(key)` waits until the other side did `release(key)`, and using it without is refused. With `Sharing.Fenced` a `Fence` that both have gives the order, which is also how Direct3D 12 takes part.
- **BGRA becomes NV12 with `convert`,** in BT.709 with limited or full range, or in BT.601. It uses two shaders that were compiled ahead and are part of the package, not the GPU's video processor, so the result is the same on every adapter. Each chroma sample is centred between two rows and on the left one of two columns.
- **A lost device fails every call** with an error whose `is_device_lost` is true. Drop everything that was made with it, and make another.

## Direct3D 12

Its rules are others, and so are its types: a texture, fence or device of one API can't be passed to the other.

- **Nothing runs until a queue is given a finished list.** `begin`, commands, `finish`, `submit`. A list can be begun again once the GPU is done with it, and is refused before. An `Upload` or `Readback` can be filled or read once the GPU is done with it, and a list that uses it is refused while another thread does that.
- **A texture is in one `State`.** Each command brings its textures into the one it needs, from one list to the next too, with a barrier only where the state changes. `Device.done` counts them.
- **The kinds of queue differ:** `Direct` draws, `Compute` has shaders and copies, `Copy` only copies. A state that a queue doesn't have is refused. What `Copy` uses has to be in `State.Common`, also after another queue copied it, and is in it again once its list has run.
- **Two queues run at the same time.** The second to use a texture is told `after` the first, or its list is refused.
- **Completion is a fence's value.** `signal` has the GPU set it after what's submitted, `wait` waits for it on the CPU, `gpu_wait` on the GPU. A value only goes up.
- **It has no keyed mutexes.** What the two APIs share is `Sharing.Fenced` on one side and `shared: true` on the other, handed over in `State.Common`.

## Capture

`Capture` takes frames from a `Source` and gives pictures: upright, in SDR, in textures of its own.

| Source | Captures | Cursor | Notes |
| --- | --- | --- | --- |
| `Graphics.window`, `Graphics.screen` | A window or a display, with Windows Graphics Capture | Drawn by Windows | Windows 10 1903. Windows shows a border around what's captured |
| `Duplication.screen` | A display, with Desktop Duplication | Drawn by `Capture` | The device has to be on the display's adapter, and Windows allows only a few at once |
| `Scripted` | What a script says, on the software device | Either | For tests: the same at every run |

`support` says what this Windows can do, without starting any of it.

- **A frame goes back once,** as soon as it's been copied or drawn into a picture, whether that worked or not. `Counts` has how many were taken, given back, copied and drawn.
- **Times go up:** each picture's is after the one before.
- **The cursor** that `Capture` draws is in a new picture when only it moved, over what the display showed last. Each frame is copied once more for that, which `Counts.kept` counts. `Settings.cursor` leaves both out.
- **A `Picture` is one of a ring** (`Settings.pictures`), and is free again when it's dropped, from any thread. While all are in use `next` gives `Full`, takes the frame off the source all the same, and counts it as dropped.
- **A change of size** is told as `Resized`. With `Settings.size` pictures keep that one, with black where the target's shape differs. Without it their sides are even, and there are none while the target has a side under two pixels: `next` gives `Quiet` until it's larger.
- **A display on its side** gives upright pictures.
- **Moving to another display** is told as `Moved`. If that's on another adapter the capture ends with `OtherAdapter`, and one on a device there can take over.
- **Lost access,** as when the secure desktop comes up or the display's mode changes, is told as `AccessLost`, and then `Regained` once it can be opened again. Before each try it waits longer than before the last, from 8 ms up to half a second, and after `Settings.tries` ends with `GaveUp`. The 60 it has by default take 28 seconds, whatever time `next` is given: a call that's shorter than such a wait gives `Quiet` and uses up no try.
- **A lost device** is told as `DeviceLost` and `Remade`. Pictures of the old one have to be dropped first: `Picture.device` says which it's of.
- **HDR becomes SDR** by dividing by the display's SDR white, keeping everything below `Settings.knee` as it is, and rolling off what's brighter towards white. With a knee of 1 it's cut off. Each surface's own format says whether it needs that: what a program that has the whole display shows in sRGB bytes is taken as it is.
- **What's protected stays protected.** Windows blacks out windows that ask for it; a picture then says `protected`, and `Changed(Protected(true))` is told once. `Graphics.screen` can't tell, as Windows doesn't say so there. If Windows or its user refuses the capture, it ends with `Refused`, and nothing tries again or another way.

## Tests

The tests use Windows' software adapter, scripts, and COM objects of their own, so they run without a GPU or a display and look at neither. Two more capture a window that they show themselves. They run only where `CALX_HARDWARE` names them:

```
CALX_HARDWARE=wgc,dup calx run tests/run.calx -- tests/packages/winmedia_screen_wgc.calx tests/packages/winmedia_screen_dup.calx
```
