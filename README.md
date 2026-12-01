# Photon Renderer

Photon Renderer is arendering project for CyberEngine. i dont know what else to say.
## Build and test

### Windows

Install Visual Studio 2022 with the Desktop C++ workload, CMake 3.28 or newer,
and Ninja. From a PowerShell prompt at the repository root:

```powershell
cmake --preset ci-windows
cmake --build --preset ci-windows
ctest --preset ci-windows --output-on-failure
```

For a Release build:

```powershell
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

### Linux

The CI Linux presets use Clang, Ninja, and UBSan or ASan:

```sh
cmake --preset ci-linux
cmake --build --preset ci-linux
ctest --preset ci-linux --output-on-failure
```

## Run a sample

The showcase renders the software-reference feature set to PPM images:

```powershell
cmake --preset release
cmake --build --preset release --target cyber_sample_showcase
.\build\release\samples\13_showcase\cyber_sample_showcase.exe
```

The GPU-driven sample requires a Direct3D 12 adapter:

```powershell
cmake --build --preset release --target cyber_sample_gpu_driven
.\build\release\samples\17_gpu_driven\cyber_sample_gpu_driven.exe
```

See [all samples](samples/README.md) for descriptions and
[showcase instructions](samples/13_showcase/README.md). Phase 33 also provides
a [CPU virtual-texture sample](samples/19_virtual_texture/README.md).

## Continuous integration

GitHub Actions checks formatting and module boundaries, builds and tests with
MSVC on Windows, and builds and tests with Clang plus sanitizers on Linux. It
also verifies installed-package and source-tree consumers. Workflow details
are in [`.github/workflows/ci.yml`](.github/workflows/ci.yml).

## License

Photon Renderer is distributed under the project-specific terms in
[LICENSE](LICENSE).
