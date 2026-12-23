# Building GizmoXR GX95

## Requirements
- Visual Studio Build Tools with C++ and UWP support
- Windows SDK 10.0.26100.0 (tested)
- CMake
- Xbox Series X with Developer Mode enabled
- Meta Quest with GizmoXR OpenXR receiver

## Dependencies
- SuperTuxKart Windows x64 dependencies: see INSTALL.md.
- UWP SDL and Mesa dependencies: see ports/uwp/third_party/README.md.
- Official SuperTuxKart assets in the sibling stk-assets directory.

## Build
Run from the repository root:

    cmake -S ports/uwp -B ports/uwp/build
    cmake --build ports/uwp/build --config Release --parallel

## Deployment
Sign the generated MSIX using your own development certificate and deploy through Xbox Device Portal.

## Current limitations
External dependency binaries are not included in this source release. Exact dependency acquisition and clean-machine build reproducibility still require verification.
Direct Xbox USB connectivity remains experimental.
This is not an official Xbox VR product.
