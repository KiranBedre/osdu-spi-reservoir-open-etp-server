# etpcppgen

`etpcppgen` is an ETP 1.2 C++ code generator. It is designed for developers who need to work with the ETP protocols implemented by the Open ETP Server.

It reads the ETP 1.2 Avro protocol specification ([`etp-1.2.avpr`](../../lib/oes/common/etp12/etp-1.2.avpr)) and generates the C++ message types, protocol API, metadata and embedded Avro spec used by [`src/lib/oes/common/etp12`](../../lib/oes/common/etp12).

## Build

`etpcppgen` is an optional developer tool and is not built by default. Enable it with the `BUILD_ETPCPPGEN` CMake option:

```shell
cmake -GNinja -B build/debug -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake -DCMAKE_BUILD_TYPE=Debug -DBUILD_ETPCPPGEN=ON
cmake --build build/debug --target etpcppgen
```

Alternatively, set `BUILD_ETPCPPGEN=true` at the top of [`devops/scripts/build.sh`](../../../devops/scripts/build.sh).

## Usage

From the build directory (e.g. `build/debug`), where the `etpcppgen` binary is generated:

```shell
mkdir -p codegen
./etpcppgen -i ../../src/lib/oes/common/etp12/etp-1.2.avpr -o codegen
```

The output directory must exist before running the tool.

### Options

| Option | Description |
| --- | --- |
| `-h`, `--help` | Show the help message |
| `-i`, `--input` | Input ETP 1.2 Avro protocol file (`.avpr`) |
| `-o`, `--output` | Output directory for the generated files |
| `--chdir` | Change the working directory before resolving the input/output paths |

### Generated files

| File | Content |
| --- | --- |
| `Messages.i.h`, `Messages.i.hpp`, `Messages.i.ipp` | ETP message/record C++ types and Avro codecs |
| `Protocols.i.h`, `Protocols.i.ipp` | ETP protocol API |
| `Metadata.i.ipp` | Message metadata |
| `AvroSpec.i.ipp` | Compressed embedded Avro spec |

These files are included by the sources in [`src/lib/oes/common/etp12`](../../lib/oes/common/etp12), whose checked-in copies live in [`src/lib/oes/common/etp12/codegen`](../../lib/oes/common/etp12/codegen). To update them, generate into a scratch directory, review the diff, and copy the files over.
