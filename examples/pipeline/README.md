# pipeline

A recorder from end to end, with everything around it made up: frames and sound are generated, encoded and retained, the last stretch is saved to a clip on command, and the clip is decoded and compared with what went in. It uses the package media, and no screen, sound device, graphics card or other program.

```text
capture --> convert --> encode --+
                                 +--> retain --> save --> notify
                        sound ---+
```

    calx run examples/pipeline/main.calx -- FOLDER

| File | |
| --- | --- |
| `pipeline.calx` | The stages, the commands, and what happens when something is slow, lost or full. One turn at a time, with the time given from outside |
| `machine.calx` | The states and the moves between them |
| `queue.calx` | The queue with a fixed amount of room that's between two stages |
| `threads.calx` | The same stages on threads of their own |
| `clip.calx` | Decoding a clip, the plain recorder that says what it should be, and the comparison |
| `rig.calx` | What the tests and `main.calx` use to run one |

Every queue has a bound, and what happens at it is written at the top of `pipeline.calx`: frames and sound are dropped and counted, of the notices the oldest go, and while nobody takes the replies to commands, no more commands are done. `ask` gives those back, and whoever carries them answers `Busy`.

A clip is right when each picture and each sound in it is the one that was made up for its number, at its time and for as long, on as many tracks. Sizes and headers aren't enough for that, so the tests decode every clip they make.

The clips are of a made-up codec in the package's own file format, for tests. A program that records for real has a real encoder and a muxer in their places.
