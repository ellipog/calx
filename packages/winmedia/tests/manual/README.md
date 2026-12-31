# Operator-assisted Windows capture checks

These checks need a dedicated Windows test setup and explicit permission to capture the selected synthetic fixture. Keep them out of unattended runs. Use an isolated, empty desktop with notifications off, no personal content and no other audio. Desktop Duplication can see everything on its output. System loopback can hear everything on the default output. Nothing here starts playback, opens a microphone, moves a pointer, changes a system setting or saves frames or audio.

Run one case at a time from the repository root. Set the process environment variable and pass the same option on the command line. On an approved fixture with the preconditions below, use a fresh PowerShell process.

```powershell
$env:CALX_MANUAL_CAPTURE = '--rotation'
calx run packages/winmedia/tests/manual/display.calx -- --rotation
```

Keep the output and exit status with the code revision, OS build, graphics driver version, display orientation and HDR state, and the steps the operator performed. Record no device identifiers or user content. A successful case prints its name and status 0. Status 3 means incomplete, including a missing opt-in, unsuitable equipment or an operator timeout. Any other exit or missing success line requires investigation. A run without its stated preconditions cannot certify the case.

## Display

Use exactly two extended displays. Keep the console on the primary. Use a secondary test display of at least 640 by 360 pixels with even dimensions. Prepare its mode before starting the case. Only the unplug case needs a hardware change during capture.

| Option | Preparation and expected observation |
| --- | --- |
| `--cursor` | Use SDR and the standard arrow cursor. Hold it in the middle 32 by 32 pixels of the grey 640 by 360 window at the secondary display's upper left. Windows Graphics Capture must exclude the pointer, include it, then exclude it again. Both alternate corner patterns have to arrive in each mode. |
| `--rotation` | Use a rotated SDR secondary display. Desktop Duplication must deliver the upright dimensions and the four coloured corners in their expected positions, including a change of the two upper corners. |
| `--hdr` | Use an HDR secondary display with scRGB desktop composition and no colour filters. With the knee set to zero, SDR white maps to linear 0.5, about 188 in sRGB. Both patterns must match within five levels per channel. A direct copy of 255 does not meet this check. This covers the desktop's SDR reference colours in an HDR surface. It does not measure highlights above reference white. |
| `--unplug` | Use a removable SDR secondary test display. Disconnect only that display when prompted after two valid patterns. The capture must end with `OutputGone` and enumeration must no longer find the target. Reconnect the fixture after the process exits. This checks removal alone. It gives no evidence for a live rotation or HDR toggle. |

## Audio

Use two connected, independent test playback endpoints with a synthetic signal and no other sound. Use silent test sinks. Keep the first endpoint connected throughout the run. The source needs to follow the default output, or the operator must start it again on the new output.

```powershell
$env:CALX_MANUAL_CAPTURE = '--switch'
calx run packages/winmedia/tests/manual/audio.calx -- --switch
```

Follow the prompts within a minute. Start the test signal, switch the default playback device once, verify the new endpoint is active, then pause the signal until asked to resume. The listener must observe a default-device change, reopen, deliver signal, deliver at least 48,000 consecutive zero frames at 48 kHz and then deliver signal again. Its output positions must remain continuous. Losing a device alone does not qualify. The operator confirms the physical routing independently because the test does not expose device IDs.

After the run restore the fixture's original default output and close the test shell.
