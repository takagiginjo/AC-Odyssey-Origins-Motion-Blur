# Motion blur for Assassin's Creed Odyssey and Origins

A ReShade add-on that adds camera and object motion blur to the finished frame
before the HUD is drawn, next to the DLSS mod. It uses the game's own motion
vectors, and works out the sky's motion from the camera the way the game's TAA
does.

Copy `00-ACOdyssey-MotionBlur.addon64` (or the Origins one) next to the game's
exe, beside the DLSS mod. Keep the `00-` at the start of the name: it makes
ReShade load this add-on first.

Settings are in the overlay, in the **Motion Blur** window, and in `ReShade.ini`
under `[MotionBlur]`:

| Key | Values |
| --- | --- |
| `Enabled` | 0 or 1 |
| `MotionBlur` | 0 to 100 |
| `MotionScale` | 10 to 100, multiplies `MotionBlur` (default 40) |
| `MotionBlurLimit` | 1 to 15 |
| `Samples` | 4 to 32 |
| `SkyBlur` | 0 or 1 |
| `Mode` | 0 = after TAA, 1 = at composite (use this one when DLSS upscales) |
| `Debug` | 1 shows the decoded motion vectors |

The log, `00-ACOdyssey-MotionBlur.log`, is written next to the add-on.
