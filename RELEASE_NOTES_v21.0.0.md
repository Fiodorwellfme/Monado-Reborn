<!-- DRAFT. Release title on GitHub: "Monado Reborn 1.0 (build 21.0.0)". Publish v21.0.0-rc.1 as a pre-release
     first. Before publishing, check every item marked TODO and remove this comment. -->

# Monado Reborn 1.0 (build 21.0.0)

**Monado Reborn 1.0 is the first stable release.** Builds before this one were numbered v1 to v20. This release is
build **21.0.0**, and from here on the project follows semantic versioning (see "Versions" in `CONTRIBUTING.md`):

- **1.x updates (21.x.y builds)** add features and fixes. They keep your saves, your `xcde.ini` and your dump as
  they are.
- A **2.0** (build 22.0.0) would only come with a change you have to act on, and its notes would say so.

The launcher now shows both names, for example "This version: 1.0 (build 21.0.0)". Updating from v20 works as usual:
the launcher and RecompLauncher both see 21.0.0 as newer.

**Requirements are unchanged:** your own copy of Xenoblade Chronicles: Definitive Edition, version 2.0.0, as
extracted `exefs/` + `romfs/` folders or an uncompressed `.nup` package.

## Highlights

<!-- TODO: confirm that T283–T285 shipped after v20.0.0 (they are not in its notes), and add anything else merged
     since v20 (git log v20.0.0..HEAD). -->

- **Enhanced bloom (T283, T284).** In F1 and the launcher, bloom can now be Off, Original or Enhanced. Enhanced
  renders a smoother half-resolution bloom whose falloff is tuned to match the original look. Existing
  `bloom = on` settings carry over as Enhanced.
- **HDR10 output (T285).** HDR10 is a new option, with scene grading controls and a separate brightness setting for
  the HUD. You can switch it on in the launcher, and it stays set when you save. HDR doesn't work with frame
  generation yet. It has been tested on only a few HDR displays and drivers, so please report what you see.

## Stability and packaging

- Packages now include the project's `LICENSE` and `NOTICE.md`, next to the NVIDIA and AMD licences that were
  already shipped. In the Windows zip they sit at the top of the folder; in the AppImage they are under
  `usr/share/doc/monado/`.
- <!-- TODO: list the release-candidate fixes here (GPU matrix results, soak results, issues closed during the RC). -->

## Tested on

<!-- TODO: fill in from docs/reference/gpu-compatibility-matrix.md once rows are verified (GPU, driver, OS, result). -->

| GPU | Driver | OS | Result |
|---|---|---|---|
| | | | |

## Known issues

- HDR is not yet supported together with frame generation.
- <!-- TODO: carry over anything still open at release time. -->

## Updating

Extract the new package over a fresh folder, or replace the AppImage. Keep your `save/` folder and `xcde.ini`. On
the first start, the game code is built again from your dump.
