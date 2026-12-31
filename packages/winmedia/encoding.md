# Video encoders

`encoding.calx` encodes Direct3D 11 textures to H.264 on the graphics card, as the `Encoder` of [`media.encoder`](../media/README.md). The four adapters share one queue and packet interface.

| | GPU | Library | Images |
| --- | --- | --- | --- |
| `nvenc.encoder(device)` | NVIDIA, driver 570 or newer | `nvEncodeAPI64.dll`, from the driver | BGRA, NV12 |
| `amf.encoder(device)` | AMD, AMF 1.4.24 or newer | `amfrt64.dll`, from the driver | BGRA, NV12 |
| `vpl.encoder(device)` | Intel with a oneVPL 2.x D3D11 runtime. Not tried on one yet | `libvpl.dll` dispatcher, optional at build time | NV12 |
| `mf.encoder(device)` | Any whose driver has an H.264 encoder for Media Foundation | `mfplat.dll`, a part of Windows | NV12 |

```calx
import media.encoder.{EncodeError, Frame, Settings}
import media.packet.{Packet}
import winmedia.d3d11.{Device, Texture}
import winmedia.encoding.{HardwareEncoder, Maker}

// The first encoder that this device's GPU has, open.
fn encoder_for(device: Device, s: Settings) -> HardwareEncoder? {
    for maker in [Maker.Nvenc, Maker.Amf, Maker.Vpl, Maker.MediaFoundation] {
        var e = HardwareEncoder.new(maker, device)
        match e.open(s) {
            ok(_) => return some(e),
            err(why) => println(why.text()),
        }
    }
    return none
}

// Gives it a frame, and all the packets that are ready to `out`. False when it's full: the frame
// wasn't taken, and may be dropped or given again.
fn encode(e: mut HardwareEncoder, image: Texture, f: Frame, out: mut List<Packet>) -> bool ! EncodeError {
    let taken = match e.submit(image, f) {
        ok => true,
        err(Busy) => false,
        err(Lost(_)) => {
            // The frames inside are gone, and the next one is a keyframe.
            _ = try e.reset()
            false
        }
        err(why) => fail why,
    }
    while let p = try e.take(0) {
        out.push(p)
    }
    return taken
}
```

- **Nothing is assumed.** `capabilities` asks the driver for the formats, sizes, rate controls, B-frames and limits. NVENC takes a session for that while it asks, of which a GeForce has only a few. `open` checks the settings against the answer, and refuses what isn't there with `Unsupported`, the setting's name and what there is instead. No setting is changed quietly.
- **A computer without the library is an ordinary answer,** `MissingRuntime`, and the program starts there. A library is looked for in Windows' own folder only, so one that's put beside the program isn't taken. Intel's dispatcher is too, but it looks for its runtimes by itself, also in the program's folder and those of `PATH`.
- **Pixels stay on the GPU.** The texture has to be of the encoder's own device. `submit` copies it there into one of the encoder's, so it can be drawn over at once.
- **At most `slots` frames are inside,** 8 unless it's said. `submit` then fails with `Busy` and takes nothing, and `take` waits only for as long as it's told to. A frame that `submit` fails for, whatever it says, isn't encoded later either.
- **Times are the ones given.** Each packet has its frame's `pts`, `duration` and `id`, and a `dts` that goes up from one to the next and is never after the `pts`, with B-frames too.
- **Keyframes are where `keyframe_every` and `Frame.key` put them,** the first frame, and the first after `flush` or `reset`. Each has the SPS and PPS, so a file or a stream can start at any.
- **After `Lost`, `Failed` or anything else the driver fails with, `reset` starts again,** and gives how many frames were inside. Until then every call says `Lost`. Only `Busy`, `BadFrame` and `NotOpen` leave the encoder as it was. The times after a reset may be any. When the GPU itself is gone, make another `Device` and `move_to` it first.
- **Dropping it gives back everything:** the session, the textures and the library, once the GPU is done with the frames it has begun.
- **Colour.** NV12 is taken to be BT.709 in limited range, as `Texture.convert` makes it. BGRA is converted by the driver, by BT.601 with NVENC and BT.709 with AMF, and the stream says which.

A recorder that has to work without any of them needs a software encoder, which isn't here. Encoding H.264 may need a patent licence, whichever encoder does it; the licences of the two headers that are part of the package are in [`vendor`](vendor/README.md).

## Intel oneVPL

Build with the [Intel oneVPL 2.15 headers](https://github.com/intel/libvpl/tree/v2.15.0/api/vpl) on Clang's include path. For example, set `CPATH` for the build process to the directory containing `vpl/mfxvideo.h` and `vpl/mfxdispatcher.h`. Use a fresh `CALX_CACHE` when changing SDKs. No vendor library is linked. A build without these headers reports `MissingRuntime` for this adapter.

At runtime the adapter looks for a shared dispatcher named `libvpl.dll`, as Intel's own build names it, in Windows' system folder. A different dispatcher filename can be passed to `with_library`. The Intel implementation must report the selected DXGI adapter's LUID and support D3D11 video memory. Software implementations, partial acceleration and other adapters are refused.

The first implementation deliberately limits H.264 to progressive NV12, Balanced CBR at a whole number of kilobits per second up to 60 Mbps, 640 by 360 through 1920 by 1080, with no B-frames. It asks the runtime about both endpoints and checks the requested settings again on open. Each input is copied into the visible region of a oneVPL surface on the same D3D11 device, and its last rows and columns are repeated up to a whole macroblock. The adapter keeps a single encode operation in flight while later frames wait in the bounded queue. Measure device-specific allocation and encode latency before choosing a queue size.

## Tests

`tests/encoding.calx` needs no hardware, and neither do `tests/nvidia`, `tests/amd` and `tests/mediafoundation`, which have made-up drivers that are slow, busy or fail when they're told to. `tests/encoders` uses the GPU for a few dozen small pictures that it draws itself, decodes what comes out with `ffmpeg`, and compares. `CALX_HARDWARE=nvidia,amd,intel,mf` runs them all with `tests/run.calx`; without it they're skipped, and named.
