# LibApeNetwork - Fast cross-platform async network library

## Background

This project has evolved out of the Ajax Push Engine Project so that it can be used as a seperate library.

## APE C API

- All public functions are defined by "APE_" (uppercase)
- Non public functions are defined by "ape_" (lowercase)

## Build

libapenetwork is usually built by the project that includes it (`add_subdirectory()`, the target
is `apenetwork`; that project can give its own OpenSSL and c-ares in a target named
`apenetwork-deps`, see `CMakeLists.txt`).

To build it alone it needs CMake 3.25 or later, Ninja, OpenSSL (3.0 or later) and, on Linux, the
c-ares of the system (macOS, iOS and Windows resolve names with their own resolver). The unit
tests need googletest.

Debian and Ubuntu:

```
sudo apt install cmake ninja-build libssl-dev libc-ares-dev libgtest-dev
```

macOS, with Homebrew (`find_package` needs to be told where its OpenSSL is):

```
brew install cmake ninja openssl@3 googletest
export OPENSSL_ROOT_DIR=$(brew --prefix openssl@3)
```

Then:

```
cmake -G Ninja -B build -DAPENETWORK_UNIT_TESTS=ON
cmake --build build
./build/network-unittests
```

99 of the 99 tests pass on Linux.

## License

Copyright 2016 Nidium Inc. All rights reserved.
Use of this source code is governed by a MIT license that can be found in the LICENSE file.
