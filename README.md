# LibApeNetwork - Fast cross-platform async network library

## Background

This project has evolved out of the Ajax Push Engine Project so that it can be used as a seperate library.

## APE C API

- All public functions are defined by "APE_" (uppercase)
- Non public functions are defined by "ape_" (lowercase)

## Build

libapenetwork is usually built by the project that includes it (`add_subdirectory()`, the
target is `apenetwork`). To build it alone, with the c-ares (not on macOS nor iOS, where the
system resolves names), OpenSSL (3.0 or later), zlib and LZ4 of the system:

```
cmake -G Ninja -B build -DAPENETWORK_UNIT_TESTS=ON
cmake --build build
./build/network-unittests
```

The unit tests need googletest.

## License

Copyright 2016 Nidium Inc. All rights reserved.
Use of this source code is governed by a MIT license that can be found in the LICENSE file.
