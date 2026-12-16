# Nelzic Tree Sway

An SKSE plugin that makes every tree in Skyrim sway in the wind: loaded trees of any mesh, and
distant DynDOLOD tree LOD. It doesn't need Community Shaders and replaces no shaders, so it works
under ENB. One DLL for Skyrim SE 1.5.97 and AE 1.6.1170, and a separate one for Skyrim VR.

## What sways

| Trees | How |
|---|---|
| The nearest loaded trees (48 by default) | A real bend: the lower trunk stays still, the bend grows towards the top, and the outer branches swing a little on their own |
| Every other loaded tree | The whole tree leans from its foot. Costs no extra memory |
| Distant DynDOLOD tree LOD | Billboards, 3D tree LOD and hybrids. Each tree's trunk and crown move as one |

- Near and far trees share one wind field, so the whole forest moves together.
- Wind speed, direction and gusts follow the weather. Rain and storms are gustier.
- The game's own leaf flutter keeps running on top.
- Nothing sways in interiors or while the map is open.

Any tree mesh works without setup. A reference counts as a tree when its base form is a TREE, or
a STATIC whose model is in a `trees` folder. Stumps, logs, roots, ivy, hanging moss and
clutter, architecture and furniture models are excluded (see `sExcludeWords` in the INI).

## Requirements

- SKSE64
- Address Library for SKSE Plugins
- Skyrim VR: the VR download, with SKSEVR and VR Address Library for SKSEVR instead
- Optional: SKSE Menu Framework, for in-game settings
- Optional: DynDOLOD tree LOD, for distant trees

## Install

Install the release zip with your mod manager. It contains:

```
SKSE/Plugins/NelzicTreeSway.dll
SKSE/Plugins/NelzicTreeSway.pdb   (optional, for crash logs)
SKSE/Plugins/NelzicTreeSway.ini
```

Don't use it together with Windswept or Community Shaders' Tree Wind, or trees sway twice. If the
CS version of Windswept (`K747_LodWind.dll`) is loaded, this plugin stays off (`bYieldToWindswept`).

Known issue: with Community Shaders Expanded (CSX) in Skyrim VR, some nearby trees can show a dark
second copy of themselves. The cause isn't known, so that combination isn't supported.

## Settings

Every setting is in `NelzicTreeSway.ini`, with a comment for each. With SKSE Menu Framework
installed they are also in game under **Nelzic Tree Sway**, along with live statistics.

To check what is detected, tick *Debug > Paint swaying trees red* and press *Rebuild*: swaying
distant billboards and bent nearby leaves turn red.

The log is `Documents/My Games/Skyrim Special Edition/SKSE/NelzicTreeSway.log`.

## Build

Requirements: Visual Studio 2022 (C++ desktop workload), CMake 3.21+, Ninja, and
[vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.

From the *x64 Native Tools Command Prompt for VS 2022*:

```
git clone --recursive https://github.com/Cizlen/NelzicTreeSway
cd NelzicTreeSway
cmake --preset release
cmake --build build/release
```

The DLL lands in `build/release`; the INI is in `dist/SKSE/Plugins`. For Skyrim VR, build the `release`
preset first (the VR build reuses its packages), then `cmake --preset vr` and `cmake --build build/vr`.

The LOD tree detector is plain C++ and has an offline test:

```
cl /std:c++20 /EHsc /I src test\analyze_test.cpp src\Analyze.cpp && analyze_test
```

## How it works

The plugin hooks `SetupGeometry`/`RestoreGeometry` of the game's lighting and utility shaders.
Bending trees and LOD shapes get a GPU copy of their vertex buffer that a compute shader updates
once per frame; during the draw the shape points at the copy, and afterwards back at the
original. Leaning trees have their world transform rotated around their foot for the draw only.
Nothing on disk changes, and every buffer and transform is restored after each draw.

Distant tree LOD is analysed once per block on a worker thread: billboard cards are grouped into
trees, and 3D trunks are found as unbroken columns from the ground, with every crown piece joining
the trunk it belongs to.

## Credits and licence

- The wind maths is ported from *Windswept - Wind Animated Tree LOD* by K747 (GPL-3).
- Built on [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG).
- `src/SKSEMenuFramework.h` is the API header from SKSE Menu Framework.

Nelzic Tree Sway is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE).
