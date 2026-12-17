# Getting started

This guide explains how to configure, build, and test joblet locally. All builds and test runs go through `make.py`, which generates into `build/` and installs executables to `build/bin/`.

## Prerequisites

* **CMake** 3.21 or newer
* **Python** 3
* A **C++20** compiler (GCC 14+, Clang 22+, Xcode Clang, or Visual Studio 2022/2026)
* **Git** submodules for tests and benchmarks (the core library itself needs none)

Fetch the test submodule:

```sh
git submodule update --init external/catch2
```

To build benchmarks, also fetch `external/benchmark` (or fetch all submodules for comparison arms; see [external/README.md](https://github.com/nfrechette/joblet/blob/main/external/README.md)).

## Windows, Linux, and macOS (x64 and ARM64)

Build and run all unit tests, setting variants, examples, and the tail-call check:

```sh
python3 make.py -build -unit_test
```

`-config` defaults to `release`. Common flags:

* `-config debug` or `-config release` -- select the build configuration.
* `-compiler <name>` -- select a toolchain (`gcc14`, `gcc15`, `clang22`, `clang23`, `vs2022`, `vs2022-clang`, `vs2026`, `vs2026-clang`).
* `-isa baseline|v2|v3` -- select the x86-64 instruction set level for every target (`x64` only).
* `-tests_matching <regex>` -- run a subset of CTest targets, for example `joblet_unit_tests_`, `joblet_codegen_tail_calls`, or `joblet_example`.

You can also run Catch2 tests directly by name or tag:

```sh
./build/bin/joblet_unit_tests "[joblet_tree]"
```

## Sanitizers and GenMC model checks

Build and run the unit test suite with ThreadSanitizer, AddressSanitizer, or UndefinedBehaviorSanitizer:

```sh
python3 make.py -build -unit_test -sanitizer tsan
```

Replace `tsan` with `asan` or `ubsan` for the other sanitizers.

Run the GenMC RC11 memory-model checks with Docker (or pass `--native` if `genmc` is installed locally):

```sh
python3 tests/genmc/run_genmc.py --docker
```

## Benchmarks

Fetch `external/benchmark`, build the benchmark binary, and run a filtered subset:

```sh
git submodule update --init external/benchmark
python3 make.py -build -bench -run_bench -config release '-bench_filter=bm_add'
```

Optional benchmark switches:

* `-compare_tbb` -- add oneTBB comparison rows (requires `external/onetbb`).
* `-compare_wc` -- add Work Contracts comparison rows (requires `external/work_contract` and `external/buildingcpp_include`).
* `-counters` -- enable raw CPU counter rows on Apple Silicon (run `joblet_bench` under `sudo`) and Android.

Read [benchmark.md](./benchmark.md) for methodology and table reproduction with `bench/regen.py`.

## Android (ARM64)

Install the Android NDK and place `adb` in your `PATH`. `make.py` locates the NDK through `ANDROID_NDK_HOME`, `ANDROID_NDK_ROOT`, the SDK `ndk/` directory, or the Homebrew cask, in that order.

Build and run tests on a connected ARM64 phone:

```sh
python3 make.py -compiler android -build -unit_test
```

The build writes to `build/android/`. `-unit_test` copies the test binaries and examples to `/data/local/tmp/joblet` and runs them over `adb` (`-tests_matching` is not supported on Android).

Pass `-android_arch armv8-a`, `armv8.2-a+rcpc`, or `armv9.2-a` to select the target architecture. Keep the device screen on during benchmark runs so the phone does not suspend.

## iOS (ARM64)

iOS builds require full Xcode (set `DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer` if `xcode-select -p` points to Command Line Tools).

Build, sign, and run benchmarks on a connected iPhone or iPad:

```sh
python3 make.py -compiler ios -bench -build -run_bench -ios_team <team ID> '-bench_filter=bm_add'
```

The build writes to `build/ios/` and uses `devicectl` to install and launch the benchmark app. Keep the app in the foreground for the full pass.

## Commit message format

This repository uses the [Angular commit message format](https://github.com/angular/angular/blob/main/CONTRIBUTING.md#commit) in ASCII only:

```text
<type>(<scope>): <summary>

<body>

<footer>
```

* `type` is one of `build`, `ci`, `docs`, `feat`, `fix`, `perf`, `refactor`, `test`, or `chore`.
* Omit `scope` in most commits.
* Write `summary` in imperative present tense, lowercase first letter, and no final period.
