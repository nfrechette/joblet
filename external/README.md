# External dependencies

Good news! There are no external dependencies needed by this library at runtime!

## Benchmark

[Google Benchmark v1.6.1](https://github.com/google/benchmark/releases/tag/v1.6.1) (Apache License 2.0) is used to benchmark various functions. You will only need it if you run the benchmark tool and it is included as-is without modifications.

## Catch2

[Catch2 v2.13.7](https://github.com/catchorg/Catch2/releases/tag/v2.13.7) (Boost Software License v1.0) is used by our [unit tests](../tests). You will only need it if you run the unit tests and it is included as-is without modifications.

## Work Contracts

[Work Contracts](https://github.com/buildingcpp/concurrency) and its [include](https://github.com/buildingcpp/include) dependency (both MIT) are benchmarked head to head against the joblet tree, see [benchmark.md](../docs/benchmark.md). You will only need them if you pass `-compare_wc` to `make.py`, nothing else in the project refers to them, and they are included as-is without modifications. Only the library is used, not their benchmark harness, which is Linux only.

Both submodules point to unmodified forks ([buildingcpp-concurrency](https://github.com/nfrechette/buildingcpp-concurrency) and [buildingcpp-include](https://github.com/nfrechette/buildingcpp-include)) rather than upstream `HEAD`. Upstream force-pushed `main` in both repositories, which removed the pinned commits (`63f7a57` and `15bc1a2`) from history. The new upstream `HEAD` also includes Linux-only `<linux/futex.h>` headers unconditionally, which breaks macOS, iOS, and Windows builds. Each fork keeps its original pinned commit on the `joblet-pin` branch so fresh clones stay reproducible.

## oneTBB

[oneTBB v2023.1.0](https://github.com/uxlfoundation/oneTBB/releases/tag/v2023.1.0) (Apache License 2.0) is benchmarked head to head against the joblet tree, see [benchmark.md](../docs/benchmark.md). You will only need it if you pass `-compare_tbb` to `make.py`, nothing else in the project refers to it, and it is included as-is without modifications.

Unlike Work Contracts, which is headers plus one translation unit and so gets compiled straight into the benchmark, oneTBB is a real CMake project and is configured as a subproject. Only the `tbb` target is consumed: their tests, examples, allocator and install rules are all turned off, and it is linked as the shared library they build by default rather than statically, because their CMake turns interprocedural optimization off for a static build and a less optimized TBB is not the one a caller would be comparing against.

Note that only two of the five submodules are needed for an ordinary benchmark run:

```sh
git submodule update --init external/catch2 external/benchmark   # build, test and benchmark
git submodule update --init                                      # also the two comparisons
```
