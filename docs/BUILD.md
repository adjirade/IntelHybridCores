# Local build

`build.sh` needs a `DEPS` folder laid out as the release zips are:

```
DEPS/
  MacKernelSDK/            # acidanthera/MacKernelSDK (Headers, Library/x86_64/libkmod.a)
  Lilu.kext/Contents/Resources/
    Headers/               # Lilu/Lilu/Headers  (+ the hde64.h, hde32.h, capstone links materialised)
    Library/plugin_start.cpp
    PrivateHeaders/
```

Setup used on this machine (workspace root is `MY EFI`, so every path contains a space):

```sh
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git /tmp/MacKernelSDK-src
git clone --depth 1 --branch 1.7.3 https://github.com/acidanthera/Lilu.git /tmp/Lilu-src

mkdir -p driver/ihc-deps/Lilu.kext/Contents
cp -R /tmp/MacKernelSDK-src              driver/ihc-deps/MacKernelSDK
cp -R /tmp/Lilu-src/Lilu                 driver/ihc-deps/Lilu.kext/Contents/Resources

# Lilu's Headers contains relative symlinks into the repo root; materialise them
R=driver/ihc-deps/Lilu.kext/Contents/Resources
cp /tmp/Lilu-src/Lilu/Headers/hde64.h "$R/Headers/hde64.h"
cp /tmp/Lilu-src/Lilu/Headers/hde32.h "$R/Headers/hde32.h"
rm "$R/Headers/capstone" && cp -R /tmp/Lilu-src/Lilu/Headers/capstone "$R/Headers/capstone"
```

Build (absolute `DEPS`, because `build.sh` changes directory to a temp dir):

```sh
cd driver/IntelHybridCores
DEPS="$(cd ../ihc-deps && pwd)" bash build.sh "$(cd .. && pwd)/ihc-build"
# -> ../ihc-build/IntelHybridCores.kext/Contents/MacOS/IntelHybridCores
```

Notes:

- `build.sh` was patched in this fork to quote `$SDK/Headers`, `$LILU` and the `libkmod.a` path.
  Upstream splits those arguments on the space in "MY EFI".
- Three warnings from Lilu's `kern_util.hpp` (`init(T (&)[N])` shadowing a member) are expected with
  the current clang and are not errors.
- The ad-hoc signature (`codesign -s -`) is enough for OpenCore to inject the kext.

## Offline offset validation

Before installing a build on a new macOS version, check the signatures against that kernel:

```sh
python3 tools/scan-kernel.py /System/Library/Kernels/kernel
```

It resolves the same displacements the kext looks for, positionally inside one
`_choose_processor_smt` window and one `_sched_dualq_dispatch` block, and exits non-zero when an
offset cannot be recovered. The kext must then refuse to install the affected hook rather than
falling back blindly.

## Diagnostics and baselines

```sh
tools/collect-diag.sh                      # one text file with every hc_* / perflevel value
tools/baseline.sh 20                       # P/E usage per README scenario -> docs/baseline/*.csv
```

Run `baseline.sh` with an otherwise idle desktop: background load from other apps lands on P-cores
and inflates the `idle` and `fg1` rows.
