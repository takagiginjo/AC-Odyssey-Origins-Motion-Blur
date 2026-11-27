# Motion blur for Assassin's Creed Odyssey and Origins

> **Status: Stable — tested in-game by the maintainer.** Use the tested build; development snapshots and experimental revisions may require separate validation.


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
| `MotionBlurPercent` | 0 to 100, where 100 is the most this game looks right with |
| `MotionScalePercent` | 10 to 100, the same way; multiplies `MotionBlurPercent` |
| `MotionBlurLimit` | 1, 2 or 3: Low, Medium or High (starts at 2) |
| `Debug` | 1 shows the decoded motion vectors |

The sky is always blurred, with the motion the camera gives it.

The log, `00-ACOdyssey-MotionBlur.log`, is written next to the add-on.
