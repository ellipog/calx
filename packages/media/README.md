# media

What a program that records needs between its devices and its files: times that don't drift, packets, what an encoder is, keeping the last stretch of a recording in memory or on a disk, saving it to a file that's whole or not there, and commands from another program. None of it uses a device or a library, and all of it can be tested with made-up devices that are here too.

| Module | |
| --- | --- |
| `time` | Ticks of 1/705,600,000 s, frame and sample rates, exact rescaling, and counters that wrap |
| `timeline` | Missing, repeated and jumping timestamps, a clock that follows another, decode times for B-frames, and things that are done out of order put back in it |
| `packet` | One encoded frame or packet of sound |
| `encoder` | The interface `Encoder`, its settings and errors, and what came of trying one after another |
| `copies` | Counting where frames are copied to, and what may be said about it |
| `store`, `budget` | Keeping the last stretch on a disk, and how much room that takes |
| `save` | Saving it to a clip, and finding what was left when a program ended before it was done |
| `record`, `files` | How packets lie in a file, and the files themselves, behind an interface |
| `control`, `link` | Commands from another program: the rules, and a local socket that follows them |
| `audio`, `audio_input`, `audio_resample`, `audio_track` | [Sound](audio.md) |
| `picture` | A picture in the computer's memory, in another format too, a number to know bytes by, and a made-up scene |
| `synthetic`, `audio_synthetic`, `fake.*` | Encoders, sound, devices, disks and networks that are [made up](#made-up-devices), for tests |

`examples/pipeline` puts them together to a recorder from end to end. The package [winmedia](../winmedia) has Windows' screens and sound, and the package [ffmpeg](../ffmpeg) writes MP4 and Matroska.

## Times

A time is an `i64` of ticks. Every common frame rate, 60000/1001 included, and every common sample rate up to 192 kHz has a whole number of ticks to a frame, so `Rate.time_of(n)` is exact. A time is always worked out from the frame's number, never by adding a rounded length to the last, so nothing adds up over a day. For a rate that doesn't divide a second so well, `rescale` rounds once, the way it's told to, and gives `none` when the result doesn't fit.

A packet has a time to be shown, `pts`, and one to be decoded, `dts`. They differ when there are B-frames.

## Encoders

An encoder takes images of its own type, so that one on a graphics card is given textures and nothing comes back to the computer's memory. `submit` never waits: it fails with `Busy` when there's no room, and the caller takes a packet first. `open` never changes a setting quietly. One it can't do is an error that says which, and `Opened` says what's really running. Whoever tries another encoder after that has an `Outcome` that says what was asked for and why it isn't that.

`copies()` counts whole frames that were copied, by direction. "No readback" means that nothing went from the device to the computer's memory. It doesn't mean "zero copy", which needs every copy known, those inside the driver too, and few drivers say.

## Keeping the last stretch

`replay.window` keeps it in memory, and `store.DiskWindow` on a disk, through the same interface. Both have a limit in time and one in bytes, whichever comes first, and say how long the stretch is that they really have.

A packet that can't be taken is refused: one the store has no room for while saves hold on to what's there, or one that something's wrong with, such as a time that isn't after the one before it. After one of video, the packets up to the next keyframe are answered with `NeedsKey`, as they're made from it and can't be decoded without it. So ask the encoder for a keyframe when a packet is refused with anything else.

| | In memory | On a disk |
| --- | --- | --- |
| The program's memory | All of it, from the start | `buffer`, and some 72 bytes for each packet |
| Written to the disk | Only what's saved | Everything that's recorded, saved or not |
| 20 megabits a second for a day | Nothing | 216 GB, of the few hundred TB that an SSD takes |
| The system's file cache | Only while saving | Has much of it, which looks like used memory, and gives it up when a program needs it |
| Saving | Reads memory | Reads the file cache mostly, and the disk for what's older |
| When the program ends without warning | All of it is gone | All but the last `buffer` is there |
| When the power goes | All of it is gone | With `sync`, all but the last segment is there. Without, nothing is sure |

So memory is for a stretch that fits in it, and a disk for a longer one, or for one that has to be there after a crash. `sync` waits for the disk once in a segment, which a busy disk can take long for: do it on a thread that nobody waits for.

Room is more than bitrate times time. `budget` counts each thing by itself: 120 seconds at 20 megabits are 300,000,000 bytes of video, and besides come the sound, the stretch before the first keyframe, what each packet takes beside its data, what an encoder may be over its bitrate, and the segments. Room is given back a segment at a time, so a store also has up to a whole one that's only needed for its end.

Set a `DiskWindow`'s `bytes` to `total()` for recordings within the plan. The video bitrate plus `over` must hold over every stretch as long as the keyframe spacing. A ten-second average alone can hide two large bursts ten seconds apart that the store needs at the same time. For variable bitrate without a bound over those shorter stretches, check how much time the store actually retains.

The plan has to say the store's `segment`, and `packets` is a limit of its own, which has to be enough as well. Smaller segments need less room, which matters for a short stretch or a low bitrate. Ten seconds at 2 megabits with a keyframe every two take 8.6 MB with segments of 4 MiB, and 4.7 MB with ones of 256 KiB. A save that's read slowly holds on to its packets, so room for what's recorded meanwhile comes on top. Add that long to `keep`.

## Saving

A save holds on to what it needs from the moment it's begun, while recording goes on. `SaveJob.step` writes a little at a time, so it can take turns with something else.

A clip is written as `.NAME.ID.part`, synced, and then given its name in one step that never replaces a file. If anything goes wrong on the way, a full disk too, the `.part` is removed and `step` fails: there's a whole clip under that name, or none. When the program itself is ended, a note in the store's folder says what was being written. `recover` finds it the next time, and reports it with what can still be played of it. Nothing of it is gone until `rescue` or `discard` is called.

The store's folder is for one program at a time. Call `store.claim` on it before the first save and before `recover`, also when the recording itself is kept in memory. Without it, a second copy of the program takes a save that's still being written for one that was left, and can remove it.

`recover` reports each stretch of a session that can be played in `Leftover.stretches`. There's more than one after a cut, and where a segment is damaged or can't be read. `rescue_session` saves the newest, or the one that's asked for. `rescue` can give a clip another name, for when its own is taken by now. While the folder of a clip isn't there, as with a drive that was unplugged, its note is in `Found.failed` with `NotFound`, and `discard` leaves it.

Use a different save ID for each job. A collision leaves the earlier job and its files alone. After a crash, a draft note, a part without a matching save ID or a segment without a matching session and number appears in `Found.strange`. Keep these files for inspection. If a part cannot be identified, `discard` leaves both it and its note and reports `Denied`.

A program needs both packages in its `calx.toml`, as `replay` has the window:

```calx
import media.encoder.{Codec, Format, Frame, RateMode, Settings}
import media.fake.gpu.{Gpu}
import media.files.{Disk}
import media.packet.{to_window}
import media.record.{Holds, read_all}
import media.save.{SaveId, SaveJob}
import media.synthetic.{Rules, SyntheticEncoder}
import media.time.{TICKS}
import replay.packet.{Config}
import replay.window.{Window}
import std.fs.{make_dir, remove_dir, remove_file, temp_dir}

const FRAME: i64 = TICKS / 60

fn main() {
    let folder = temp_dir()!
    let state = "{folder}/state"
    make_dir(state)!
    let gpu = Gpu.new(1)
    var encoder = SyntheticEncoder.new(Rules {})
    _ = encoder.open(Settings {
        codec: Codec.Synthetic, width: 64, height: 36, format: Format.Bgra8, rate_num: 60, mode: RateMode.Quality, quality: 20, keyframe_every: 30,
    })!
    var window = Window.new(Config { packets: 1000, bytes: 1 << 24, keep: 5 * TICKS, tolerance: TICKS / 20, tracks: 1 }, 4)

    // Ten seconds, of which the last five stay.
    for n in 0..600u64 {
        encoder.submit(gpu.draw(n, 64, 36), Frame { id: n, pts: i64.wrap(n) * FRAME, duration: FRAME })!
        while let p = encoder.take(0)! {
            _ = window.push(to_window(p), p.data)
        }
    }

    // The last two of them, a piece at a time.
    var files = Disk.new()
    var job = SaveJob.begin(mut files, mut window, state, SaveId { session: 1, id: 1 }, folder, "two.clip", 2 * TICKS)!
    loop {
        if let clip = job.step(mut files, mut window, 4096)! {
            let c = read_all(mut files, clip.path, Holds.Clip)!!
            println("{c.packets.len()} packets from {c.packets[0].id} on, {c.ending}")    // out: 120 packets from 480 on, Whole
            break
        }
    }
    files.end()!
    remove_file("{folder}/two.clip")!
    remove_dir(state)!
    remove_dir(folder)!
}
```

Only files of the package's own are ever removed: plain files with a name of its pattern that also start as one. A link or a junction is never followed.

## Commands

`control` has the rules, and touches neither a clock nor a connection: a version in front, a size limit, a number for each request, one outcome for each however often it's sent, time limits, answers that come late, and a session number that tells a restarted program from the one before, and never leads back to that. `link` carries them over a local socket that only programs of the same user can open, checks who's at the other end, and connects again when it breaks.

When the program that controls goes away, nothing else changes. What it asked for is done. The same `Remote` hears of it once it's connected again. A program that was started again has a new client number, and has to ask how things are.

The server keeps the last answers of `Limits.clients` clients. One that others pushed out can go on asking for new things, but a repeat of an old request is `Forgotten`. It also remembers the numbers of 1024 clients that were pushed out. A new client gets `Busy` only when each of those has a request whose time isn't over, or was within the last minute.

## Made-up devices

They keep to rules that are written at the top of each, and a test makes them fail where it wants:

| | |
| --- | --- |
| `fake.device` | Jobs that take time and are done in any order; slow, held, failing, full, lost, and gone for a while |
| `fake.gpu` | Surfaces that can only be read by a counted copy, and that belong to one device |
| `fake.files` | A disk with little room, where any call can fail or be the last before a power cut |
| `fake.net` | A network that delays, loses, doubles, reorders and cuts, the same way each time for a seed |
| `synthetic` | An encoder and its decoder, with keyframes and B-frames. Every byte is checked, and a packet can't be decoded without the ones it's made from |

They're public because the programs that use the package have tests too. What one does when its disk is full, when a device goes or when a message comes twice can only be tried with a disk, a device and a network that do so when they're told to. A program that imports none of these modules has nothing of them in it, as no other module of the package imports one, which `tests/packages/media_imports.calx` checks. The scene in `picture` is one function beside the ones that others use, and no other module of the package calls it.

They stand for how a device may behave, not for how fast one is or what a picture looks like after a real codec. Nothing they show says that a certain card or driver works.
