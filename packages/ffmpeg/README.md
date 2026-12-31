# ffmpeg

Puts encoded video and sound in MP4 and Matroska files, and reads, checks, mends and joins them, with the `ffmpeg` and `ffprobe` programs that are installed. The package links nothing and ships nothing of FFmpeg's: it starts the two programs and talks to them through pipes. Without them `find` fails with `Missing`, and the rest of a program goes on.

It needs FFmpeg 6.1 or later on PATH, or in a folder given to `find_in`.

```calx
import ffmpeg.mux.{AudioTrack, Clip, Container, Muxer, Sound, VideoTrack}
import ffmpeg.tools.{find, MediaError}
import media.packet.{Packet}

fn save(packets: List<Packet>, at: String) ! MediaError {
    let tools = try find()
    var m = try Muxer.open(tools, at, Clip {
        container: Container.Mp4,
        video: some(VideoTrack { scale: 60000, title: "Screen" }),
        audio: [AudioTrack { sound: Sound.Float32, rate: 48000, channels: 2, title: "Desktop", aac_bits: 160000 }],
        tags: [],
    })
    for p in packets {
        try m.write(p)
    }
    let w = try m.finish()
    println("{w.video_packets} pictures, {w.info.micros ?? 0} microseconds")
}
```

## What there is

| Module | |
| --- | --- |
| `tools` | `find`, `find_in`, and the `Tools` they give: where the programs are, their version and licence, and how long a run may take. `MediaError`, which every function here fails with |
| `mux` | `Muxer`: H.264 packets with start codes, AAC packets, and 16-bit and float samples into a file. Samples are kept as they are, or encoded to AAC with `aac_bits` |
| `probe` | `probe`, `packets` and `frames`: the streams of a file and their tags, its packets as they're stored, with a hash of each if it's asked for, and its pictures as they're shown |
| `decode` | `Pictures`, one at a time in the format asked for, `sound`, and `check`, which decodes everything and says what's wrong |
| `mend` | `mend`: what can be saved of a file that was cut short or damaged |
| `join` | `join`: files that follow each other into one, with the packets as they are |
| `h264`, `aac` | Taking H.264 and AAC apart, with no program |
| `sample` | Numbered pictures and beeps for tests |

## Times

A packet's times go in as ticks of 1/705,600,000 of a second and are rounded once, from the clip's start, to the units of its track: `VideoTrack.scale` a second for video, and the sample rate for sound. So they never drift, and a time that is a whole number of units is exact, as every frame of 60000/1001 a second is with a scale of 60000. `Written.rounded` counts those that weren't.

- **MP4** keeps every packet's decoding time, showing time, length and keyframe flag as it was given, B-frames too.
- **Matroska** counts in milliseconds whatever it's given, and has no decoding times. The packets, their order and their flags are kept.
- **Sound** goes on from its last sample when a packet's time is within a millisecond of it, which is how a clock is read. A longer hole in samples is filled with silence, which `Written.filled` counts, so what follows is heard when it should be. Sound that overlaps what came before it by more than that is refused.

A device has a clock of its own, and one that's a little fast overlaps by a millisecond after a while: 20 seconds for 50 millionths. Give a device's sound to `Track` in [`media.audio_track`](../media/audio.md) first, which evens that out, and write what comes out of it.

In MP4 two pictures can't be more than 2,147,483,647 units apart, so `write` refuses that. It's 6.6 hours with the usual scale of 90000, and 2.1 seconds with one of 1000000000. Matroska has no such limit.

`write` waits until `ffmpeg` has taken the packet, however long that takes. When the disk stands still it does too, so a recorder calls it from a thread of its own.

## Which container

`Container.Mp4` is what most players and editors open, and it has its index at the end: one that's cut short can't be read at all. `Container.Pieces` is MP4 with an index in each keyframe's piece, and it and `Container.Matroska` can be read up to where they stop. While something's being recorded, write one of those two.

Whichever it is, a file is written as `NAME.part`, read back, synced to the disk and then given its name. A file that's there already is never replaced, even one that came while this one was written, and one that isn't finished leaves nothing. The `.part` stays if the program itself is killed, or if `finish` fails after `ffmpeg` has ended the file, as when another one took the name. `mend` saves what's in it, also under the name the file was to have.

## Damaged files

`mend` decodes the whole file. If something's wrong it writes a new file with everything up to the last keyframe before the damage, without encoding it again, and checks that all of that decodes and is what the damaged file starts with. If sound from before that keyframe is stored after the damage, the new file ends one keyframe earlier. It says how many pictures were saved, and what went wrong. The new file starts at 0, whenever the damaged one did, and that one is never changed. A timecode, or another stream that isn't pictures, sound or subtitles, isn't in the new one.

FFmpeg passes over what it can't read and goes on after it, so `check` goes through the file's own structure too. In Matroska every element has to be a known one that fits in what it's in, and every block has to have given a packet. In MP4 the same goes for the outermost boxes. In one that's in pieces it also goes for each piece's index, and packets have to fill the piece.

Pictures before the first keyframe that can be read can't be shown, and `mend` leaves them out: `Saved.skipped` says how many. That's also so when the first keyframe itself is damaged. An MP4 that ends in the index of a piece can't be read by FFmpeg at all, so `check` fails with `Damaged`, and `mend` saves the pieces before that one. Up to 64 KiB after the end of a Matroska file that says where it ends is no damage, unless there's a cluster in it.

`mend` fails with `Damaged` when there's nothing to save, as in an MP4 whose index is missing. What isn't noticed:

- **Damage that still decodes**, to a wrong picture. Only a hash of what was written tells that.
- **Damage in the index of an MP4 that isn't in pieces**, where FFmpeg reads it without a complaint. Pictures at the end or a whole track can be missing then.
- **A piece or a cluster that's gone altogether**, from its first byte to its last.
- **Packets missing from a piece that has a chapter in it too.** FFmpeg doesn't say where a chapter's bytes are. A `Muxer` writes no chapters.

A file cut short may lack one or two pictures that are shown just before its last.

## Joining

`join` takes files whose streams have the same codec, profile, level, size, format, rate, channels, units and encoder settings, which is what one encoder gives from one session to the next. Any difference fails with `Incompatible`, which names them all, and nothing's written. Each file starts where the longest stream of the one before it ends. Where its own first packet is makes no difference, so one that starts late leaves no hole. A timecode, or another stream that isn't pictures, sound or subtitles, is left out.

H.264 parameter sets can be in the stream header or in the keyframes. The join keeps them where they were. It uses packet timestamps and durations to find the end of each part, falling back to the stream or file duration when the last packet has no duration.

Joining preserves every AAC packet, including each encoder's lead-in and final padding. A player that decodes the samples back to back, including `sound`, can fall further behind the picture at each join. For sample-accurate joins, keep uncompressed audio through the join and encode it once afterwards.

## Licences

This package is under Calx's licence. FFmpeg isn't, and which licence it has is up to how it was built:

| Build | `Tools.licence` | |
| --- | --- | --- |
| No `--enable-gpl` | `Lgpl` | LGPL 2.1 or later. It has no x264 or x265, and has the encoders of the graphics cards |
| `--enable-gpl` | `Gpl` | GPL 2 or later, or 3 with `--enable-version3`. Most builds for Windows with x264 in them are these |
| `--enable-nonfree` | `Nonfree` | It may be used, and not passed on |

- **Using the one that's installed**, as this package does, gives nobody a copy of FFmpeg, so its licence asks nothing of the program.
- **Shipping one beside a program** is passing it on, and its licence's terms go with it: its text, and its source or an offer of it, for exactly that build. An LGPL build is enough for everything here but `sample.encode`, which uses x264 to make pictures for tests. Never ship a `Nonfree` one.
- **Starting it as a program** of its own, with files and pipes between, is what the FSF calls separate programs, and linking FFmpeg's libraries into one isn't. That's why nothing here links them.
- **Patents** are another matter than either licence. H.264 and AAC are covered by some in some countries, and a build of FFmpeg gives no right to those.

This says how the package is made, and isn't legal advice.

## Tests

`calx test packages/ffmpeg/tests/units.calx` needs no FFmpeg. `mux.calx`, `files.calx` and `saved.calx` beside it do, one with `libx264`, and so do `tests/packages/ffmpeg_mux.calx`, `ffmpeg_files.calx` and `ffmpeg_saved.calx`, which run them in both modes. They're skipped where there's none.
