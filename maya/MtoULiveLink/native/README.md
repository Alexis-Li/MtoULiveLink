# Build the Maya sampler

The Maya component targets Maya 2024 on 64-bit Windows. The packaging step
bundles the compiled sampler with the scripts. Extract the resulting Maya
archive and drag `install.mel` into Maya.

## Developer build

Use Visual Studio 2022 with the C++ desktop tools, Maya 2024 and its
2024 C++ SDK. The build also needs Maya's Python 3.10 and Qt development
files.

Keep the stage outside the component. From the repository root, run both
commands in **x64 Native Tools Command Prompt for VS 2022**. If the SDK is
separate from the Maya installation, add `--sdk "<Maya2024 SDK>"` to the
first command.

    python tools/build_maya_sampler.py --maya "<Maya2024>" --stage "<scratch>"
    python tools/package.py maya --maya-native-stage "<scratch>" --apply

The first command builds the sampler, checks the extension in Maya's Python
and records the compiler, SDK, and SHA-256 digests of the source and binary.
The second command packages the Maya component and requires a repository
checkout.

- For a release, the sampler source and build script must match the exact
  bytes in the recorded Git commit.
- For a local test archive from uncommitted inputs, add `--maya-preview` to
  the packaging command. The receipt still records the source digest but
  has a null source commit.

The archive includes both build inputs under `source/`. To rebuild just the
sampler with the same toolchain, run the first command from the extracted
archive's root using `source/tools/build_maya_sampler.py`.

## Updating or removing an installation

If Maya has already loaded the extension from a managed copy and the
installer needs to replace or remove that copy, close all Maya sessions
using the installation. Start Maya again and drag in the new package before
opening MtoU.

To uninstall, close Maya and remove `MtoULiveLink.mod` from its modules
folder. Then remove the registered component directory and the MtoU shelf
button.
