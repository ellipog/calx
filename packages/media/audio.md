# Sound

The sound half of the package `media`: samples as devices give them, mixing, changing the rate, and one even track from a device that isn't even. Everything is worked on in blocks, in buffers made at the start, so a thread that records asks for no memory while it does.

Sound is `f32` samples from -1 to 1 with a frame's channels side by side, and times are `i64` ticks of 1/705,600,000 s ([time.calx](time.calx)), of which every usual rate up to 192,000 has a whole number to a frame. For another, such as 384,000, each time is rounded once.

| Module | What's in it |
| --- | --- |
| `media.audio` | `pack` and `unpack` between floats and 16, 24 and 32-bit samples; `Mixer` and `Gain` |
| `media.audio_resample` | `Resampler`, from one rate to another, a block at a time |
| `media.audio_track` | `Track`, an even track from packets with gaps, silence and a clock of their own |
| `media.audio_input` | `SoundInput`, what a device looks like, and `Listener`, which keeps a track going as devices come and go |
| `media.audio_synthetic` | `Synthetic`, made-up devices for tests |

## Recording

```calx
import media.audio_input.{Listener}
import media.audio_synthetic.{Act, Synthetic, SyntheticDevice}
import media.audio_track.{TrackOptions}
import media.time.{TICKS}

fn main() {
    // A device that plays 0.1 s, loses 1,000 frames, plays on and is unplugged, and another that's there
    // half a second later, at another rate and with one channel.
    let input = Synthetic.new([
        SyntheticDevice { acts: [Act.Play(10), Act.Lose(1000), Act.Play(10), Act.Unplug] },
        SyntheticDevice { after: TICKS / 2, rate: 44100, channels: 1, packet: 441, acts: [Act.Play(10)] },
    ], 0)
    var sound = Listener.new(input, TrackOptions { rate: 48000, channels: 2, most: 480, start: 0 })!
    var block: List<f32> = [0.0; 960]
    var frames: i64 = 0
    while not sound.input.is_over() {
        match sound.step(TICKS / 10)! {
            Opened(o) => println("opened at {o.rate} Hz"),
            Closed => println("gone"),
            Missing(why) => println(why),
            Sound(p) => {
                if p.filled > 0 {
                    println("frame {p.at}: {p.filled} frames of silence before it")
                }
            },
            _ => {},
        }
        loop {
            let b = sound.pull(mut block, 0, 480)
            if b.frames == 0 {
                break
            }
            // Here they'd go to an encoder, or a mixer.
            frames = b.at + i64.wrap(u64(b.frames))
        }
    }
    println("{f64.nearest(frames) / 48000.0 > 0.7} {sound.counts().broken}")
}
// out: opened at 48000 Hz
// out: frame 5800: 1000 frames of silence before it
// out: gone
// out: there's no device yet
// out: there's no device yet
// out: there's no device yet
// out: there's no device yet
// out: there's no device yet
// out: opened at 44100 Hz
// out: frame 34600: 13230 frames of silence before it
// out: true 1
```

- **Frame `n` is what was heard `n / rate` seconds after `start`.** That holds from the first frame to the last, so tracks with one start line up with each other and with video, however their devices behave.
- **Silence has the right length.** A packet a device calls silent is zeros, whatever is in it. Where frames are missing, the device's count of them says how many, or the packets' times where the count doesn't agree with those. Where nothing comes at all, as from a computer that plays nothing, silence follows `late` behind the clock.
- **Nothing is hidden.** `Placed` says for each packet what was filled, dropped or skipped before it, in the device's own frames, and whether the device lost something. A gap over `longest` isn't filled: the next `Block.at` jumps.
- **Drift is corrected by resampling**, by at most 0.1%, steered by how far the packets' times are from their place. A clock that's 500 millionths off, with times that shake by 1 ms, is never more than 3 ms from its place, and under 0.25 ms after a minute. One that's over 1,000 millionths off can't be followed: it's put right by a jump each time it's `jump` away, 10 ms unless you say otherwise.
- **A wrong time does little harm.** A packet stamped later than now goes after the last one, and one whose time is over is left out. When the clock itself is set back, the track goes on without a gap, and `Placed.set_back` and `TrackCounts.set_back` say so. That's told by a `now` that is before the last one and before the track's end. A clock set back by less than the sound is late isn't told: that much sound or silence is left out, and the track follows the clock from there.
- **A device that changes or goes is followed.** The listener closes it and opens the one that's there, tries again while there's none, and the track goes on.

## Mixing

`Mixer` adds tracks up exactly, in 64-bit integers, and rounds and limits once, at the end: the order doesn't matter, and two loud tracks that cancel out aren't cut on the way. `finish` says how many samples were over full scale. A `Gain` is held in steps of 1/65,536, up to 16 times.

Floats can be louder than full scale, as a sound that's nearly at it is after its rate was changed. The mixer takes them as they are, so a gain that brings one back in range loses nothing. A track's samples are only cut before the sum where they're over 16 times full scale after the gain.

```calx
import media.audio.{Gain, Mixer, pack, SampleFormat}

fn main() {
    var mixer = Mixer.new(4)
    let game: List<f32> = [0.5, -0.5, 0.9, 0.0]
    let voice: List<f32> = [0.25, 0.25, 0.9, -1.0]
    var out: List<f32> = [0.0; 4]
    mixer.start(4)
    mixer.add(game, Gain.one())
    mixer.add(voice, Gain.times(0.5))
    println("{mixer.finish(mut out)} over: {out}")    // out: 1 over: [0.625, -0.375, 1.0, -0.5]

    var bytes: List<u8> = [0; 8]
    pack(mut bytes, out, SampleFormat.I16, 4)
    println("{bytes}")    // out: [0, 80, 0, 208, 255, 127, 0, 192]
}
```

`pack` multiplies by 2 to the bits less one, rounds halves to even and limits: 1.0 is the largest number there is, -1.0 the smallest, and what isn't a number is 0. `unpack` divides by the same, so 16 and 24-bit samples come back as they were. Neither dithers.

## Changing the rate

`Resampler.new(from, to, channels, most)` works from 8,000 to 384,000 frames a second, and down by at most 16 times. What's below 0.9 of the lower rate's half goes through unchanged, and what the lower rate can't hold is 80 dB down from 1.12 of it. The output has no delay, it's exactly `ceil(frames * to / from)` long, and it's the same bits whatever pieces the sound came in. The same rate gives the same samples, untouched. A sample that isn't a finite number makes the ones the filter reaches around it not finite either, 52 of them or so, and nothing after those.

Sources: [audio.calx](audio.calx), [audio_resample.calx](audio_resample.calx), [audio_track.calx](audio_track.calx), [audio_input.calx](audio_input.calx), [audio_synthetic.calx](audio_synthetic.calx).
