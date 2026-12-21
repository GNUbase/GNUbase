# Contributing to GNUbase

Thanks for helping. GNUbase is licensed under the [GPL-3.0-or-later](LICENSE), and contributions are accepted under the same license.

[CLAUDE.md](CLAUDE.md) holds the rules for everyone, human or AI: architecture rules, test-driven development and code conventions. This file covers the workflow around them. Read both, plus [docs/architecture.md](docs/architecture.md) before you change module boundaries, threads or the engine API.

## Before you start

- Pick an issue from the earliest open [milestone](https://github.com/GNUbase/GNUbase/milestones). Basic functionality comes first, optional features later.
- Claim it: check the open pull requests and branches, then comment on the issue that you're taking it. Don't change files that another open pull request is changing.
- Many issues cite the reference's manual ("Reference manual: pp. N"). It is private; if you need those details, ask in the issue.

## Setting up

Clone with submodules and install the Git hooks, as described in the [README](README.md#building):

```bash
git clone --recursive https://github.com/GNUbase/GNUbase.git
cd GNUbase
tools/install-git-hooks.sh      # on Windows, run it in Git Bash
```

Formatting and static analysis use clang-format 22.1.3 and clang-tidy 22.1.8, the versions CI pins. Visual Studio 2026 includes them in `VC/Tools/Llvm/x64/bin`; elsewhere `pipx install clang-format==22.1.3` and `pipx install clang-tidy==22.1.8` install them.

## Naming policy

GNUbase follows the feature set and workflow of an established commercial DAW, called "the reference". Never write the reference's product name, its vendor's name or any of its branded feature names anywhere public: code, comments, file names, commit messages, branch names, issues, pull requests, the wiki and docs. Say "the reference", and use generic feature names, for example "mixer" or "sampler track".

Two checks enforce this:

- **Git hooks:** `tools/install-git-hooks.sh` makes Git run `tools/git-hooks`. Maintainers keep the private keyword list in `.git/info/private-keywords`, and the hooks block commits whose files, file names or messages contain a keyword. Contributors don't have the list, so their hooks don't scan and CI does instead. Never bypass the hooks with `--no-verify`.
- **CI:** the keyword scan checks every pull request: added lines, file names, commit messages, title and description. If it fails, its log lists where the keywords are, without repeating them. Remove them with new commits, or edit the title or description.

One exception: the VST3 SDK's C++ namespace is a keyword, so the list allows it in file content under `src/pluginhost/vst3/`, the VST3 adapter, and nowhere else. A list entry does that with a tab and the folders after the keyword, e.g. `<keyword><TAB>src/pluginhost/vst3/`; `tools/keyword-scan.sh` describes the format. If you keep a copy of the list, update that entry the same way: the CI secret has it. File names, commit messages and pull request texts are still scanned there, and all other keywords stay blocked in that folder.

## Workflow

1. Create one branch per issue from an up-to-date `main`. Work that needs a pull request that isn't merged yet starts from that pull request's branch instead, and its pull request targets that branch; once the first one is merged, it targets `main`.
2. Write the failing test first and make sure it fails, then implement until it passes. Tag every Catch2 test case `[unit]`, `[integration]` or `[ui]`, plus `[slow]` for long ones and `[benchmark]` for timing measurements (CI leaves those out; run them with `ctest -L benchmark`). Shared helpers are in `tests/testutils/`.
   Use `test::StopAndJoin` (`tests/testutils/stopandjoin.h`) for a thread that must be joined even when an assertion
   fails. Pass its stop flag too if the worker needs one to finish.
3. Before committing, run `tools/format.sh` and build and test with your preset (see the [README](README.md#building)). clang-tidy must report nothing: `tools/tidy-changed.sh` (Windows and Linux) runs it on the lines your branch changes and 5 lines around each change (readability-function-size, which reports on a function's first line, on the whole changed files), with only a configured compile database and no build (on Windows in WSL, where it has clang-tidy 22 and the Linux setup in `tools/ci-local.sh`'s header, on the commit at HEAD: CI's clang-tidy runs on Linux, and some checks find nothing with Windows' headers; on Linux it also compiles the changed files whole with Clang and GCC as CI's Linux jobs do, with `-Werror`), or configure with `-DGNUBASE_CLANG_TIDY=ON` to run it on every file while compiling. On Linux, `-DGNUBASE_CLANG_TIDY_CACHE=<folder>` also keeps its passes in that folder and skips files whose input hasn't changed since, as CI does ([tools/clang-tidy-cache.sh](tools/clang-tidy-cache.sh)). Fix findings rather than silencing them; `NOLINT` only with the check name and a reason. CI on GitHub checks every pull request. To reproduce a CI failure on your machine, `tools/ci-local.sh` runs all of CI except macOS at once, the Linux jobs in WSL on Windows; its header says what it needs.
4. Make small, focused commits with a summary line and a body that explains why.
5. Open a pull request: say what changed and why, list what you deliberately left out, and add "Closes #N". Code, build and CI changes always go through a pull request.
6. CI must pass on every platform: builds and tests on Windows and Linux (macOS builds and runs the UI tests only after a merge, see [docs/features/ui-tests.md](docs/features/ui-tests.md)), sanitizers (on pull requests without the UI tests, which run under them after a merge), clang-tidy, formatting and license headers, the generated themes (`resources/themes` must be what `tools/skin/generate.py` writes: run `python tools/skin/generate.py resources/themes` again after changing it), and the keyword scan. When a check fails, read its log and fix it with a new commit. Don't force-push a pull request branch.
7. Merge `main` into your branch only when it conflicts or you need something from it: a pull request doesn't have to be up to date to be merged, and every push runs all of CI again. If a branch from before #919 changed the generated API references, follow the conflict resolution in [docs/api-reference.md](docs/api-reference.md).
8. A review agent reads every pull request when it opens and after each push, and answers with a review that approves or requests changes. Answer a request for changes with new commits, not a force-push. It skips a push that only merges `main` into your branch cleanly, and reviews one that resolves a conflict or changes anything else by hand. If you open a pull request from a fork, GitHub must know you already (a collaborator or an earlier contributor); a maintainer reviews the first pull request of a new contributor by hand. The agent starts at most 5 reviews for a fork's pull request in 24 hours, and a push that stops a running review counts too, so collect small fixes into one push.
9. Maintainers squash-merge, so `main` gets one commit per pull request.

Keep pull requests out of each other's way: a feature's notes go into its own file in [docs/features/](docs/features/), not into [docs/architecture.md](docs/architecture.md), which only covers what features build on; and CMake lists sources one per line, sorted.

An issue is done when its tests came first and pass in CI on all platforms, it is reachable through the engine API and the MCP server, the UI uses only the engine API, the real-time rules hold and the docs are updated.

## Rules that reviews check

These are summaries; [CLAUDE.md](CLAUDE.md) has the full rules.

- **Engine and UI stay separate.** The engine is a headless library. The UI only sends commands through the engine API and renders engine events. CMake fails if the engine links UI code.
- **Real-time safety.** On audio threads: no allocations, no locks, no blocking system calls, no file or network I/O, no exceptions, and logging only through the real-time logger. The RT checker in the tests must stay green.
- **Plugins never run inside GNUbase.** They run in separate `gnubase-pluginhost` processes.
- **Deterministic rendering.** The same project and input give bit-identical output with any number of threads.
- **License headers.** Every source file starts with `SPDX-License-Identifier: GPL-3.0-or-later`. CI checks this with `tools/check-spdx.sh`.
- **Third-party code** comes in as a pinned git submodule in `ext/` under a GPLv3-compatible license. List it in [docs/third-party.md](docs/third-party.md); [docs/dependencies.md](docs/dependencies.md) explains how to add and update submodules.
- **Binary files** (images, fonts, audio, archives) go into Git LFS. Add a new file type to `.gitattributes` before committing the first file of that type.
