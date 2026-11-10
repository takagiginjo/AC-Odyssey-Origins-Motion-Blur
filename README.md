# Motion blur for Assassin's Creed Odyssey and Origins

A ReShade add-on that adds camera and object motion blur to the finished frame
before the HUD is drawn, next to the DLSS mod. It uses the game's own motion
vectors.

Copy `00-ACOdyssey-MotionBlur.addon64` (or the Origins one) next to the game's
exe, beside the DLSS mod. Keep the `00-` at the start of the name: it makes
ReShade load this add-on first.

Settings are in the overlay, in the **Motion Blur** window, and in `ReShade.ini`
under `[MotionBlur]`: `Enabled`, `MotionBlur` (0 to 100), `MotionBlurLimit`
(1 to 15), `Samples` (4 to 32) and `Debug` (1 shows the decoded motion vectors).

The log, `00-ACOdyssey-MotionBlur.log`, is written next to the add-on.
