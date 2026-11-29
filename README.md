# Assassin's Creed Origins / Odyssey — Vector Motion Blur

**Vector Motion Blur** is our cross-game family of centered velocity-based camera and per-object motion blur shaders. Each port retains game-specific velocity decoding and integration. See the [reference library](https://github.com/takagiginjo/Shader-References) for lineage.

> **Status: Stable — tested in-game by the maintainer.** Use the tested build; development snapshots and experimental revisions may require separate validation.

## Downloads

- [Releases](https://github.com/takagiginjo/AC-Odyssey-Origins-Motion-Blur/releases) — published packages, when available.
- [Successful GitHub Actions build](https://github.com/takagiginjo/AC-Odyssey-Origins-Motion-Blur/actions/runs/46009029024) — artifact `motionblur`. Sign in to GitHub to download the ZIP, then extract it before installation. Workflow success confirms compilation, not independent gameplay validation of that exact binary.
- [ReShade 6.8.0](https://github.com/crosire/reshade/releases/tag/v6.8.0) — use the installer with full add-on support.


A ReShade add-on that adds camera and object motion blur to the finished frame
before the HUD is drawn, next to the DLSS mod. It uses the game's own motion
vectors, and works out the sky's motion from the camera the way the game's TAA
does.

## Installation

Install ReShade 6.8.0 with full add-on support for the selected game. Extract the artifact and use only the add-on for the game you are playing.

Copy `00-ACOdyssey-MotionBlur.addon64` (or the Origins one) next to the game's
exe, beside the DLSS mod. Keep the `00-` at the start of the name: it makes
ReShade load this add-on first.

## Configuration

Settings are in the overlay, in the **Motion Blur** window, and in `ReShade.ini`
under `[MotionBlur]`:

| Key | Values |
| --- | --- |
| `Enabled` | 0 or 1 |
| `MotionBlurPercent` | 0 to 100, where 100 is the most this game looks right with |
| `MotionScalePercent` | 10 to 100, the same way; multiplies `MotionBlurPercent` |
| `MaximumBlurLength` | 25–1200, hundredths of a percent of screen height (UI: 0.25–12.00%) |
| `Debug` | 1 shows the decoded motion vectors |

Sky velocity is reconstructed from camera constants when available. v9.2 uses one centered shutter for sky and land, with hard sky/geometry rejection when rejection is enabled and masked bilinear sampling at silhouettes. v9.3 fixes the sampling count at 32 taps for pixels requiring blur and combines the old length preset and multiplier into a single Maximum blur length slider. Existing length settings migrate automatically unless the new key is present. Start at 2–3% maximum blur length. In v9.4, rejection is permanently disabled and its control removed following gameplay feedback that it separated the sky from world geometry. Existing saved rejection values are ignored. Native TAA capture remains required; this is not a new TAA implementation. The maintainer tested v9.3 in both games and preferred the new sampling with rejection disabled. v9.4 compilation and gameplay require validation. The previous version is preserved in known-good/pre-vector-upgrade.

The log, `00-ACOdyssey-MotionBlur.log`, is written next to the add-on.

## Build from source

Run the Build workflow in GitHub Actions. It uses Visual Studio 2022, ReShade v6.8.0 and the matching ImGui revision, and uploads the compiled `.addon64` files.

## Troubleshooting

Install only one version of this add-on at a time. If the effect does not appear, confirm ReShade was installed with full add-on support and check `ReShade.log`. Include the game version, GPU, add-on build and relevant logs when reporting issues.
