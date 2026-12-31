# The desktop without a window

`ui.calx` is what a program that runs in the background needs of the desktop: one loop for messages and events, an icon beside the clock, notices, and hotkeys. It has no windows, menus or controls to show.

```calx
import winmedia.{Event}
import winmedia.ui.{Desktop, Held, Picture}

fn main() {
    let done = Event.new(manual: true)!
    var desktop = Desktop.new("example")!
    _ = desktop.add(done.share()!)!    // another thread sets it to end this one
    _ = desktop.show_icon(Picture.Program, "Running")!
    desktop.set_key(0, Held { ctrl: true, shift: true }, 0x78)!    // F9
    loop {
        match desktop.wait()! {
            Event(_) | Close | Ending => break,
            Key(_) => desktop.notify("Example", "The hotkey was pressed")!,
            _ => {},
        }
    }
}
```

- **`wait` gives one thing at a time,** in the order it happened, on the thread that made the `Desktop`. The thread uses no processor time in between. Messages and events take turns, so neither holds the other up; of several events that are set, the first one added comes first.
- **The icon comes back** when the taskbar starts again. `show_icon` gives false while there's no taskbar yet, as while a user signs in, and the icon is added once there's one. A taskbar that's too busy is asked ten times more, two seconds apart, from within `wait`. One that hangs held up the first try for about 7 seconds when it was measured, and the later ones not at all.
- **Notices** come from the icon, make no sound unless asked, and are kept back while the user doesn't want any.
- **Hotkeys.** Holding one down is one press. Changing one sets the new keys before it gives the old ones back, so if another program has them (`KEY_TAKEN`) the old ones go on working. After `clear_key` or a change, a press of the old keys that was on its way isn't told.
- **Leaving.** Dropping the `Desktop`, however the function ends, gives back the hotkeys, the icon, and then the window. A `Desktop` can't go to another thread.
- **`Close` only asks.** An installer or `taskkill` sends it, and the program ends if it wants to.
- **`Ending` leaves no time.** Windows may end the program as soon as it's told, so don't count on finishing a file after it. Write one that's good up to where it stops.

`Desktop.simulated(name, log)` is the same code with its last calls into Windows written to a `DesktopLog`, and `pretend` sends it what the system would. A program can test its own handling that way, with nothing shown and no keys taken from anyone. The package's tests do only that. `calx run packages/winmedia/tests/real/ui.calx -- --show-it` shows the real ones. It ends with 0 if the system did all of it, with 1 if something failed, and with 3 if there's no taskbar or another program has the hotkey.
