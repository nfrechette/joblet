# GEMINI.md

`CLAUDE.md` is the full guide for this repository. Read the sections of `CLAUDE.md` that apply to your task before you build, test, measure, or edit code.

## CLAUDE.md index

- `## Build and test` -- `make.py` commands, test variants, disassembly, benchmarks, `bench/regen.py`, comparison arms, and cross-platform builds.
- `## Comments` -- Public API comment rules and ASCII-only text.
- `## Communication style` -- ASD-STE100 prose rules.
- `## Commit messages` -- Angular commit message format.
- `## Layout` -- Subsections for `The library`, `Settings`, `Tests`, `Benchmarks`, `Examples`, and `Documents and tools`.
- `## Architecture` -- Tree design, invariants, memory order, cache-line layout, and rules that changes must preserve.
- `## Conventions` -- Names, branch hints, and memory-order comments.

## Communication style

Write prose in ASD-STE100 (Simplified Technical English). This rule applies to replies, commit messages, comments, and documents in the tree. Code identifiers keep their names.

- Use one word with one meaning and one part of speech. Do not use a noun as a verb (write "measure the row", not "benchmark the row").
- Use the approved word when one exists (write "start", not "kick off"; "remove", not "strip out"; "let", not "permit"). Technical names of this tree -- mask, subtree, joblet, descent, cache line -- stay approved.
- Use active voice and name the agent. Use passive voice only when the agent is not known or not important.
- Write short sentences: maximum 20 words in an instruction, 25 words in a description. Put one instruction in one sentence.
- Do not use the `-ing` form as a noun or as an adjective.
- Keep articles and helper words.
- Use present tense, no figures of speech, and no opinion words.
- Use only ASCII characters in prose, comments, commit messages, and string literals (for example `--`, `->`, `<->`).

## Comments

- Add `///` comments to all public APIs so Doxygen generates the API reference; use `//` for implementation details.
- Explain why the code exists and what its purpose is. Do not repeat details that the API already shows.
- Keep comments concise and use only ASCII.

## Commit messages

Use the Angular format in ASCII only:

```
<type>(<scope>): <summary>

<body>

<footer>
```

- `type` is one of `build`, `ci`, `docs`, `feat`, `fix`, `perf`, `refactor`, `test`, or `chore`.
- Omit `scope` in almost all commits.
- Write `summary` in imperative present tense, lowercase first letter, and no final period.
- Write `body` in imperative present tense to explain motivation and behavior changes.

## Conventions

- Use `_t` for types, `k_` for constants, `m_` for private members, and `g_` for globals.
- Treat `[[likely]]` and `[[unlikely]]` on hot paths as measured performance choices.
- Keep memory-order comments accurate whenever you change an atomic operation.
- Run builds, tests, and benchmarks through `make.py`. Read `## Build and test` in `CLAUDE.md` before you run commands.
