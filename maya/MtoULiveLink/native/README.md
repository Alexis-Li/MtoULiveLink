# Build the Maya sampler

The Maya component is for 64-bit Windows and Maya 2024. The release archive
contains the prebuilt sampler. Installers drag the extracted `install.mel`
into Maya.

## Developer build

Use Visual Studio 2022 with the C++ desktop tools, a Maya 2024 installation,
and its 2024 C++ SDK, Python 3.10 development files, and the Qt development
files provided with Maya. Open
**x64 Native Tools Command Prompt for VS 2022** and run from the repository
root:

    python tools/build_maya_sampler.py --maya "<Maya2024>" --stage "<scratch>"
    python tools/package.py maya --maya-native-stage "<scratch>" --apply

Add `--sdk "<Maya2024 SDK>"` if the SDK is separate from the Maya
installation. From an extracted release use `source/tools/build_maya_sampler.py`
in the first command. Keep the working stage outside the component. The build
checks the extension in Maya's Python and records its compiler, SDK, and
source and binary SHA-256 digests. A release requires the sampler source
and build script to match their exact bytes in the recorded Git commit.
For a local test archive from uncommitted inputs, add `--maya-preview` to
the packaging command. Its receipt has a null source commit and still tracks
the source digest. The archive contains both build inputs in `source/` so
that the sampler can be rebuilt with the same toolchain.

## Updating or removing an installation

If Maya has already loaded the extension from a managed copy and the
installer needs to replace or remove that copy, close all Maya sessions
using the installation. Start Maya again and drag in the new package before
opening MtoU. To uninstall, close Maya,
remove `MtoULiveLink.mod` from its modules folder, then remove the registered
component directory and the MtoU shelf button.
