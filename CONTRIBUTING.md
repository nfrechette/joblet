# How to contribute

Thank you for your interest in the Joblet Framework. We welcome contributions that follow these guidelines and the [code of conduct](CODE_OF_CONDUCT.md).

Project contact email: zeno490@gmail.com

## Set up your environment

Read [docs/getting_started.md](./docs/getting_started.md) to configure the project, build the library, and run the unit tests.

Every pull request triggers continuous integration across Linux (`x64` and `arm64`), macOS (`arm64`), Windows (`x64`), and Android NDK (`arm64`). CI also runs TSan, ASan, UBSan, and GenMC RC11 model checks. Unit tests run automatically on desktop runners; Android and iOS devices are tested manually.

## Code and documentation rules

* **Warnings are errors:** Builds enable `-Wall -Wextra -Wshadow -Werror` (and `/WX` on MSVC). Fix all warnings before you open a pull request.
* **Tail-call contract:** Optimized builds run `joblet_codegen_tail_calls` through CTest to verify that hot tree paths stay frameless and end in tail jumps. Keep that test green.
* **Memory-order comments:** Update the memory-order comments beside any atomic operation you modify.
* **Prose and comments:** Use ASCII characters only in comments, docs, and commit messages. Write prose in short, active sentences (ASD-STE100).
* **Commit messages:** Use the [Angular commit message format](https://github.com/angular/angular/blob/main/CONTRIBUTING.md#commit) with a lowercase imperative summary and no final period.

## Contributions we welcome

* Bug fixes and new unit tests or GenMC model checks.
* Compiler, platform, and CMake integration fixes for 64-bit C++20 targets.
* Performance improvements backed by measurements (see [docs/benchmark.md](./docs/benchmark.md)).
* Documentation clarifications and runnable examples.
* Feature requests that fit the project scope. Open an issue with your use case before you start a large change.

## Contributions outside the project scope

* **Pre-C++20 compilers:** Joblet requires C++20 (`<bit>` and `std::atomic`). There is no plan to support older C++ standards.
* **32-bit platforms:** The bitmask layout and atomic word sizes target 64-bit platforms only.
* **OS scheduler dependencies in the core headers:** The core library stays portable C++20 with no OS kernel calls.

If you are unsure whether a change fits the scope, reach out by email before you write code.
