# SuperTuxKart UWP Port

This folder contains the Xbox Dev Mode / UWP package host for SuperTuxKart.

The package files live here so the shared game code can stay in the normal upstream tree and the UWP work stays easy to spot in diffs.

## What is included

- UWP app manifest and package assets
- SDL WinRT startup entry
- bridge into the normal SuperTuxKart entry point
- local dependency bundle for SDL, Mesa, DXIL, zlib and GLAD compatibility glue
- CMake project that builds the game and deploys the files the UWP package needs

The port is intended to be buildable from a fresh checkout once the normal SuperTuxKart Windows dependencies and the SVN asset checkout are in place.

## Required tools

Install these first:

- Visual Studio 2022 with the Desktop C++ workload
- Windows 10/11 SDK with UWP support
- CMake 3.14 or newer
- Subversion command line tools

On Windows, Slik Subversion is a simple way to get `svn` on the command line:

```powershell
winget install --id Slik.Subversion --exact
```

## Repository layout

This README uses `<workspace>` for the folder that contains the SuperTuxKart code checkout.

```text
<workspace>\stk-code
```

SuperTuxKart keeps the playable game assets in a separate SVN checkout named `stk-assets`. Put that checkout beside the code repo:

```powershell
cd "<workspace>"
svn checkout https://svn.code.sf.net/p/supertuxkart/code/stk-assets stk-assets
```

The UWP CMake file looks for:

```text
<workspace>\stk-assets
```

When that folder exists, the package folds those assets into `data` alongside the core data files from the code repository. License and credit files are packaged with the assets, because the Xbox port still needs to carry the original notices.

## Windows dependencies

The normal SuperTuxKart Windows dependency bundle is still needed at the repo root:

```text
<workspace>\stk-code\dependencies-win-x86_64
```

That bundle provides the desktop libraries STK already expects during the build. The UWP specific runtime files are separate and live under:

```text
<workspace>\stk-code\ports\uwp\third_party\uwp-deps
```

GLAD compatibility glue lives under:

```text
<workspace>\stk-code\ports\uwp\third_party\glad-compat
```

Those UWP third party files are part of this port folder so another developer does not have to hunt them down before configuring.

## Build configurations

The UWP CMake presets expose:

- `uwp-debug`
- `uwp-release`

Release is the build to use for Xbox testing. Debug works, but the overhead is heavy enough to make performance misleading.

## Quick start

From the UWP port folder:

```powershell
cd "<workspace>\stk-code\ports\uwp"
cmake --preset uwp-release
cmake --build --preset uwp-release
```

For a debug build:

```powershell
cmake --preset uwp-debug
cmake --build --preset uwp-debug
```

The release package is written under:

```text
<workspace>\stk-code\ports\uwp\build\stk\AppPackages\supertuxkart
```

The `.msix` inside the latest `_x64_Test` folder is the package to deploy to Xbox Dev Mode.

## Visual Studio

You can also open the generated solution after configuring:

```text
<workspace>\stk-code\ports\uwp\build\supertuxkart-uwp.sln
```

Build the `supertuxkart` project as `Release | x64`. Visual Studio will produce the same app package under `build\stk\AppPackages`.

## Runtime storage

Packaged game data is read from the installed app package.

Writable data goes to UWP `LocalState`:

- config files
- downloaded addons
- screenshots
- generated files and caches

There is no extra `supertuxkart` folder inside `LocalState`; the game treats `LocalState` itself as the writable SuperTuxKart root.

## Networking

Xbox users can't host public servers because of the usual console, router and NAT limits.

Xbox users can join public servers. A normal 24/7 SuperTuxKart server with the right ports forwarded is the best route for public play.

Local split screen works normally.

## Notes

- The renderer is OpenGL through the Mesa UWP runtime.
- The Xbox build is forced fullscreen. The shell owns the real surface size.
- Texture compression is off by default because Mesa's compressed cubemap path bands the sky.
- Bloom, ambient occlusion and light scattering use the fragment blur path. The compute blur path works until libgallium craps itself.
- Shared code changes for the UWP port should stay behind `UWP_BUILD` checks wherever practical so rebases against upstream stay manageable.
