---
title: std.opus
description: The Opus codec, as Python's opuslib gives it, with libopus built in - Decoder and Encoder for SILK, CELT and hybrid packets, packet-loss concealment and in-band FEC, and Ogg Opus files read and written with OggOpus and OggWriter.
---

# `std.opus`

Opus, the codec of Discord's and WebRTC's voice and of Telegram's and WhatsApp's voice notes. A `Decoder` turns packets into 16-bit samples and an `Encoder` turns samples into packets, as Python's `opuslib` does, in every mode Opus has: SILK for speech, CELT for music and low delay, and hybrid. Ogg Opus files, `.opus` and `.ogg`, are read and written with `OggOpus`. libopus 1.5.2 is built into the program, so there's nothing to install, and every system gives the same samples and the same packets.

```calx
import std.opus.{Application, Decoder, Encoder, packet_mode}

fn main() ! Error {
    // Discord's voice: 48 kHz stereo, a packet every 20 ms, so 960 frames of 2 samples each.
    var enc = Encoder.new(48000, 2, Application.Voip)
    enc.set_bitrate(64000)
    var dec = Decoder.new(48000, 2)
    var frame: List<i16> = []
    for i in 0..960 {
        let v = i16.wrap((i % 96 - 48) * 300)
        frame.extend([v, v])
    }
    let packet = enc.encode(frame)
    let back = try dec.decode(packet)
    println("{packet.len()} bytes, {packet_mode(packet)!}, {back.len()} samples")    // out: 242 bytes, Celt, 1920 samples
}
```

The first program on a machine to use `std.opus` waits about 10 seconds while libopus compiles into the [cache](../reference/command.md), once for debug builds and once for release ones. After that it links from there, and libopus adds about 570 KB to a program.

## Decoding

A `Decoder` carries what it learned from each packet into the next, so a stream's packets go through the same one, in order: one for each speaker in a call. It gives the rate and channels it was made with, whatever the packets were encoded at, so a speech recognizer that wants 16 kHz mono gets it straight from a 48 kHz stereo stream.

| Method | Does |
| --- | --- |
| `Decoder.new(rate, channels)` | A decoder that gives `rate` samples a second, 8000, 12000, 16000, 24000 or 48000, in 1 or 2 channels. Panics for others. `opuslib.Decoder(fs, channels)` |
| `dec.decode(packet)` | The packet's samples, each frame's in channel order: 960 frames for 20 ms at 48 kHz. Fails with `Corrupt` for bytes that aren't a packet. An empty packet is a lost one. `decode(data, frame_size)` |
| `dec.decode_into(packet, mut out)` | The same, onto the end of `out`, which can be kept from one packet to the next |
| `dec.conceal(samples = 0)` | Sound to fill in for a packet that was lost, made from what came before: libopus's packet-loss concealment. `samples` is how long it is, a multiple of 2.5 ms up to 120 ms, and 0 is as long as the last packet. `decode(None, frame_size)` |
| `dec.decode_fec(packet, samples = 0)` | The packet before `packet`, which was lost, made from the copy of it that `packet` carries if its encoder sent one (in-band FEC), or concealed if not. Decode `packet` itself next. `decode(data, frame_size, decode_fec=True)` |
| `dec.reset()` | Forgets the stream, as if new: `OPUS_RESET_STATE` |
| `dec.last_samples()` | How many frames the last packet or concealment gave |
| `dec.set_gain(q8_db)` | Makes it louder or quieter by `q8_db` 256ths of a decibel, as an Ogg Opus file's gain is applied |
| `dec.final_range()` | The range decoder's state after the last packet, `OPUS_GET_FINAL_RANGE`, which matches the encoder's |
| `dec.rate()`, `dec.channels()` | What it gives |

```calx
import std.opus.{Decoder, Encoder}

fn main() ! Error {
    var enc = Encoder.new(16000, 1)
    enc.set_inband_fec(true)
    enc.set_packet_loss(10)
    var packets: List<List<u8>> = []
    for k in 0..5 {
        var frame: List<i16> = []
        for i in 0..320 {
            frame.push(i16.wrap((k * 320 + i) % 40 * 500 - 10000))
        }
        packets.push(enc.encode(frame))
    }
    // Packet 3 is lost: decode_fec makes it from packet 4, then packet 4 is decoded.
    var dec = Decoder.new(16000, 1)
    for p in packets[0..3] {
        _ = try dec.decode(p)
    }
    let lost = try dec.decode_fec(packets[4])
    let next = try dec.decode(packets[4])
    println("{lost.len()} {next.len()} {dec.conceal().len()}")    // out: 320 320 320
}
```

## Encoding

An `Encoder` takes one frame of sound at a time, each frame's samples in channel order, and gives its packet. A frame is 2.5, 5, 10, 20, 40, 60, 80, 100 or 120 ms of sound; 20 ms is what calls and voice notes use. Its settings start at libopus's defaults, and each `set_` changes one, as `opuslib`'s properties do.

| Method | Does |
| --- | --- |
| `Encoder.new(rate, channels, application = Voip)` | An encoder of `channels` channels at `rate`, as `Decoder.new` takes them. `opuslib.Encoder(fs, channels, application)` |
| `enc.encode(pcm)` | The packet for one frame. Panics for a length Opus doesn't have. `encode(pcm, frame_size)` |
| `enc.encode_into(pcm, mut out)` | The same, onto the end of `out` |
| `enc.set_bitrate(bits)` | The bitrate it aims for, which libopus keeps from 6 to 510 kb/s. 24000 is clear speech |
| `enc.bitrate()` | The bitrate it aims for |
| `enc.set_complexity(n)` | How much work it does for each packet, 0 to 10; 9 unless set |
| `enc.set_vbr(on)`, `enc.set_vbr_constraint(on)` | Whether packets vary in size with the sound, and stay near the bitrate; both on unless set |
| `enc.set_inband_fec(on)` | Whether each packet carries a copy of the one before at a lower rate, for `decode_fec`; SILK and hybrid packets only, once `set_packet_loss` is above 0 |
| `enc.set_packet_loss(percent)` | The share of packets it expects to be lost, 0 to 100 |
| `enc.set_dtx(on)` | Whether it sends almost nothing during silence |
| `enc.set_signal(signal)` | `Signal.Voice`, `Music` or `Auto`, the default |
| `enc.set_max_bandwidth(bandwidth)` | The widest band it codes, from `Bandwidth.Narrow` to `Full`, the default |
| `enc.lookahead()` | How many frames the sound comes out behind what goes in, at its rate: an Ogg Opus file's pre-skip |
| `enc.final_range()`, `enc.reset()` | As a decoder's |

| `Application` | For |
| --- | --- |
| `Voip` | Speech, as in calls and voice notes: it favors being understood |
| `Audio` | Music, and anything that should sound as it was |
| `LowDelay` | The least delay, CELT only |

At complexity 10, and only there, libopus looks at the sound with floating point and the C library's `log`, which may round its last bit differently on another system, so its packets can differ by a bit or two. At every other complexity the packets are the same everywhere.

## Packets

These read what a packet's first bytes say, without decoding it. Each fails with `Corrupt` for no bytes, or for bytes that don't say.

| Function | Gives |
| --- | --- |
| `packet_samples(packet, rate = 48000)` | How many frames it holds at `rate` |
| `packet_frames(packet)` | How many Opus frames are in it, 1 to 48 |
| `packet_channels(packet)` | 1 or 2 |
| `packet_bandwidth(packet)` | A `Bandwidth`: `Narrow` (4 kHz), `Medium` (6), `Wide` (8), `SuperWide` (12) or `Full` (20) |
| `packet_mode(packet)` | A `Mode`: `Silk`, `Hybrid` or `Celt` |
| `version()` | The libopus that's built in, `libopus 1.5.2-fixed` |

`OpusError` is why a packet didn't decode, with libopus's words for it: `Corrupt` ("corrupted stream"), `BadArgument` ("invalid argument") or `Internal` ("internal error").

## Ogg Opus files

An `OggOpus` is a whole file: its `OpusHead`, its tags, and its packets, read and written as RFC 7845 lays them out, on [std.ogg](ogg.md). Its first Opus stream is read, from the page that starts it to the page that ends it. Channel mapping family 0 is read and written, the one or two channels voice and most music have; a file of more channels fails to read.

```calx
import std.fs.{remove_dir_all, temp_dir}
import std.opus.{OggOpus}

fn main() ! Error {
    // A voice note: a second and a half of sound at 48 kHz, mono.
    var pcm: List<i16> = []
    for i in 0..72000 {
        pcm.push(i16.wrap(i % 109 * 200 - 10800))
    }
    var note = OggOpus.from_samples(pcm, 48000, 1)
    note.comments.push(String("TITLE=Standup"))
    let dir = try temp_dir()
    try note.save("{dir}/note.opus")

    // Read back at 16 kHz, as a speech recognizer takes it.
    let f = try OggOpus.open("{dir}/note.opus")
    let speech = try f.samples(16000)
    println("{f.head.channels} {f.head.pre_skip} {f.duration()} s {f.comments} {speech.len()}")    // out: 1 312 1.5 s [TITLE=Standup] 24000
    try remove_dir_all(dir)
}
```

| `OggOpus` | Is |
| --- | --- |
| `head` | Its `Head`: `channels`, `pre_skip` (samples at 48 kHz to drop from the start), `input_rate` (the rate it was made from, for show), `gain` (256ths of a decibel) and `mapping` |
| `vendor`, `comments` | Its tags: who wrote it, and each comment as `NAME=value` |
| `packets` | Its audio packets, in order |
| `granule` | Where it ends, in samples at 48 kHz with the pre-skip, which trims the last packet |

| Method | Does |
| --- | --- |
| `OggOpus.open(path)`, `OggOpus.decode(bytes)` | The file, or why it can't be read |
| `f.samples(rate = 48000)` | Its sound, each frame's samples in channel order, as libopusfile's `op_read` gives it: decoded at `rate`, the pre-skip dropped, the end trimmed to `granule`, and the gain applied |
| `f.duration()` | How long it plays, in seconds |
| `OggOpus.from_samples(pcm, rate, channels, application = Voip, bitrate = 0)` | Sound encoded as `opusenc` would: 20 ms packets, the encoder's lookahead as the pre-skip, and the end trimmed to the sound's length. A bitrate of 0 is libopus's choice |
| `OggOpus.new(channels, pre_skip = 312, input_rate = 48000)` | An empty file, for packets that are Opus already, such as Discord's, which `add` puts in as they are |
| `f.add(packet)` | Adds a packet, and moves `granule` on by its length |
| `f.encode(serial = ...)`, `f.save(path)` | The file's bytes, as opusenc lays them out: `OpusHead` and `OpusTags` on pages of their own, then a page for each second of packets |

`OggWriter` writes the same file a packet at a time, for a recording too long to keep, such as a call: `OggWriter.new(head, vendor, comments)` starts it, `add(packet)` adds each packet, `take()` gives the bytes done so far to append to the file, and `finish(granule = -1)` gives the rest, ending the stream at `granule`, or at the end of the packets.

## libopus

The codec is libopus 1.5.2's own C, unchanged, in [runtime/opus](../../runtime/opus/README.md): the fixed-point build, with no SIMD, the same on x64 and Arm64. It decodes every packet of RFC 8251's test vectors with the right final range, as [tools/opus/vectors.calx](../../tools/opus/vectors.calx) checks, and to the same samples libopus's `opus_demo` gives, which pass `opus_compare` against the RFC's references.

libopus is under the BSD license in [runtime/opus/COPYING](../../runtime/opus/COPYING): a program that uses `std.opus` has libopus in it, so give that notice with the program when you give the program to others.
