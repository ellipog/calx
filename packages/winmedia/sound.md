# Sound from Windows

`wasapi.calx` opens Windows' sound devices for the package media's [`Listener`](../media/audio.md): what the computer plays, what one program plays, or a microphone. It uses shared mode, so other programs keep the device, and it sleeps until the device has something.

```calx
import media.audio_input.{Listener}
import media.audio_track.{TrackOptions}
import media.time.{TICKS}
import winmedia.wasapi.{SoundFrom, Wasapi}

fn main() {
    let input = Wasapi.new(SoundFrom.System, 480)!
    let start = input.now()
    var sound = Listener.new(input, TrackOptions { most: 480, start: start })!
    var block: List<f32> = [0.0; 960]
    while sound.input.now() < start + 10 * TICKS {
        _ = sound.step(TICKS / 10)!
        while sound.pull(mut block, 0, 480).frames > 0 {
            // 480 frames or fewer, for an encoder or a mixer.
        }
    }
}
```

| `SoundFrom` | What's heard | Needs |
| --- | --- | --- |
| `System` | All that plays on the default device | Windows 10 1703 |
| `Program(id)`, `AllBut(id)` | What a process and those it started play, or everything else | Windows 11, or Server 2022 |
| `Microphone` | The default microphone | The user's leave, in Windows' privacy settings |

- **The format** is the device's own where the media package reads it and it has one channel or as many as you want. Otherwise the system converts: to floats, at the device's rate.
- **What WASAPI says of a packet goes along.** Its time by the performance counter, the count of frames before it, silence (whose samples aren't looked at), frames lost before it, and a time that can't be trusted. A packet is given back to WASAPI before `next` returns, and may be longer than the buffer Windows says it has.
- **Another default device, or one that goes,** comes out as `Changed` or `Lost`, and the listener opens the one that's there. What the old one still had comes first. With no device, waiting ends as soon as there's one.
- **Stopping from another thread:** `wake_with` takes an event that ends a wait.
- **`Boost.start("Audio")`** puts the thread under Windows' multimedia scheduler until it's dropped.
- No name or ID of a device leaves the package.

The tests run all of this against made-up devices behind WASAPI's own COM interfaces ([tests/wasapi](tests/wasapi)). They open none of the computer's. `calx run packages/winmedia/tests/real/sound.calx -- --listen` listens to a real one for ten seconds and keeps nothing. It ends with 0 if sound came, each packet after the one before, with 1 if something failed, and with 3 if there was no device or nothing played.
