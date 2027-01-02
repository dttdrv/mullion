# Contributing

For a bug or a performance regression, [choose a report form](https://github.com/dttdrv/mullion/issues/new/choose).
For a fix, start from `main` and open a pull request. Discuss a new feature or a change to the architecture in an issue first.

| If you want to | Start here |
| --- | --- |
| Report a game that renders incorrectly | [Capture the problem](#1-reporting-a-problem) and [collect a log](docs/DEBUGGING.md) |
| Change the renderer or shader compiler | [Find the code](docs/ARCHITECTURE.md) and read the [coding rules](docs/CODE.md) |
| Check a fix | [Build the tests](docs/TESTING.md#2-building-the-tests) and [compare the results](#3-showing-that-it-works) |
| Submit a change | [Describe the change](#4-pull-requests) and [respond to review](#6-review) |

## 1. Reporting a problem

Search [existing issues](https://github.com/dttdrv/mullion/issues) first. Open one report per problem. Keep related
symptoms together until you can tell them apart.

| What you saw | Where to report it | What helps reproduce it |
|---|---|---|
| A game crashes, hangs or draws the wrong image | [Game or application problem](https://github.com/dttdrv/mullion/issues/new?template=1-application.yml) | Steps from launch to the scene and how often it happens. Attach a crash report, screenshot or short clip as appropriate. For flicker, include the frames immediately before and after the missing image. |
| Low frame rate or stutter | [Performance problem](https://github.com/dttdrv/mullion/issues/new?template=2-performance.yml) | Where and how you measured it. Include first and repeat runs, shader compilation, frame limits, upscaling and frame generation. Compare the same route on the same Mac with the same settings. |
| A build, test or instruction fails | [Development problem](https://github.com/dttdrv/mullion/issues/new?template=4-development.yml) | The exact command or a link to the section, the revision and the output. |
| A game works | [Game reports](https://github.com/dttdrv/mullion/discussions/categories/game-reports) | The API, settings and scene you measured. The completed form updates the [Games table](https://github.com/dttdrv/mullion/wiki/Games). |

For games, include the name, version and store, the [Mullion release](https://github.com/dttdrv/mullion/releases)
or commit and the last one that worked. Give the Mac model, chip, memory and macOS version. Name the Wine or
CrossOver build, the [installation method](README.md#install) and the emulator, if any. Include the game's
architecture separately. A 32-bit game can run in a 64-bit prefix, and its launcher can be a different architecture.

Include the Direct3D version, game settings, launch options, [Mullion settings](mullion.conf) and relevant environment
variables. Attach the [logs](docs/DEBUGGING.md#2-collect-and-read-the-logs) from that run. Save them before the
next launch and check them for personal information before posting.

Say what you expected, what you observed and which details are unknown. Mark any guess about the cause as a guess.
If you drafted the report with an AI tool, check each statement against the run before submitting it.

## 2. Preparing a change

**2.1 Discuss a larger change first.** New features, changes to the architecture, new dependencies and changes to
what Mullion supports start as an [issue](https://github.com/dttdrv/mullion/issues), before the work does. A bug fix
can go straight to a [pull request](https://github.com/dttdrv/mullion/pulls). Agreeing on the direction first saves
work that would not be accepted.

**2.2 Make the change complete.** A change starts from [`main`](https://github.com/dttdrv/mullion/tree/main). It
includes everything [CODE.md 1.2](docs/CODE.md#1-design) says it reaches, and its tests with their registration in the
test directory's `meson.build`. Unrelated cleanup goes in a pull request of its own
([CODE.md 7.1](docs/CODE.md#7-form)).

**2.3 Make every commit build and work.** Pull requests are merged with their commits as they are, so each commit is
one logical change that builds and works on its own. A fix and its test go in the same commit. Commits such as "fix
review" or "try again" are folded into the commits they correct before review, for example with
[`git rebase --autosquash`](https://git-scm.com/docs/git-rebase).

The size of a change is set by what a reviewer can check, not by a line count. Independent parts are separate pull
requests.

## 3. Showing that it works

**3.1 Show the test failing, then passing.** A change in behaviour carries a test
([CODE.md 6.1](docs/CODE.md#6-tests)). The author shows it failing for the reason the change addresses, on the code
without the change or with the repaired behaviour deliberately broken, and then passing with the change. A test only
ever seen passing has not shown that it detects the defect.

**3.2 Run the suite on what is submitted.** The new test and the existing tests of every path the change reaches run
on a build with [assertions enabled](docs/TESTING.md#2-building-the-tests) (`-Db_ndebug=false`), under Metal's API validation.
Use a [dedicated Wine and prefix](docs/TESTING.md#3-a-clean-environment). The runner installs Mullion into the
Wine it runs against. For example, `tests/run.py --build build --wine "$WINE_ROOT" --clone --validate d3d12_block_casts`
uses a copy of Wine and enables both API and shader validation. [TESTING.md section 6](docs/TESTING.md#6-running-tests-and-reading-results)
covers validation failures that can occur with indirect commands.

The runner uses the Mac's GPU (`native`).

Run new tests and tests of timing, threading or the order of work more than once. With `--repeat <n>`, a test passes
only if it gives the same passing answer every time.

**3.3 Test the final revision.** The evidence covers the exact revision submitted, built from that source, with the
tests loading the libraries that build produced. After a rebase, a split or any further edit, the checks it affects
run again. `tests/run.py` keeps each pass and skip under a hash of what the test depends on (its program and
arguments, the build's libraries it loads, directly or through Wine's, the shader compilers, the settings by name and
value, `mullion.conf` where the tests run, the Wine apart from the build installed in it, the runner, the macOS
version and the GPU). A rebuild runs only tests whose dependencies changed. Use `--fresh` to run every selected test.
The pull request gives the commit, the build options, the Mac and macOS version, the Wine distribution and
version, the commands and their results.

**3.4 Report everything that did not pass.** Failures, skipped tests and checks that could not run are listed
separately, and none of them counts as a pass. Failures from every attempt are included, also those that passed when
run again: with `--jobs`, a test that failed while others ran beside it runs once more alone, and the run lists each
test that passed only then. A failure counts as already known only when it matches an entry of the list of known
failures it was run against. Name the list and the cause in the report. Validation runs have their own
[default list](docs/TESTING.md#9-conformance-coverage-and-faults). An entry matches by GPU family, test and
diagnostic, including the count and digest of any wrong results. The run fails on an unlisted failure or skip, and on
a listed test that passes. A change that fixes a known failure removes its entry. The runner's exit status alone does
not show that every test passed.

**3.5 Measure a speed change.** Show [what work went away](docs/CODE.md#5-performance) and
[what changed over the whole run](docs/TESTING.md#10-performance). Give the conditions, the individual
results and their spread. Show that both builds did the same work and produced the right output. When a
change reaches [several APIs](docs/ARCHITECTURE.md#following-a-draw), name the ones you exercised.

**3.6 Without the right Mac, open a draft.** A contributor without access to a Mac, or to the GPU family a change
affects, opens the pull request as a draft and lists the checks that are missing. It can be reviewed, and leaves draft
once someone has run them. The bridge reports the GPU it runs on ([CODE.md 1.5](docs/CODE.md#1-design)) and masks no
answer to another family's, so a change for one GPU's own behaviour still needs that GPU.

**3.7 CI checks what a Mac without a GPU can.** [CI](.github/workflows/ci.yml) checks the workflows, scripts and
fault patches. For code changes it builds the ARM64X and i386 DLLs and the native arm64 bridge with LLVM 23,
packages the archive and runs the [affected host tests](.github/host-tests.py) with assertions. A second run
checks a subset under AddressSanitizer and UndefinedBehaviorSanitizer. The build fails on warnings about
undefined behaviour or unguarded calls to APIs newer than the [macOS deployment target](macos-min.txt).
CI compares compiler and linker warnings, packaged files and exported names against main. A new warning
fails the check. The archive comparison lists retired Intel libraries separately.

The host summary lists exclusions separately. A selected test that skips or returns no result fails the
check. GitHub's Macs build the Windows test programs but have no GPU Mullion runs on. Run the GPU checks
in sections 3.2 to 3.4 locally.

The `ci` check has to pass before a change can merge. Changes confined to documentation and issue or
discussion templates still run the workflow, script and fault checks. They skip the builds unless they
touch the [licences](docs/licenses) included in the archive.

## 4. Pull requests

**4.1 Explain the change in its description.** The title reads like a commit subject ([section 5](#5-commit-messages)).
The description opens with what the change does and why, then the cause and any design decision that is not obvious,
the contract behind it with a link to its source, and the issue it relates to. A reviewer should not need any other
conversation to follow it.

**4.2 Give the evidence.** The description gives what [section 3](#3-showing-that-it-works) asks for: the commands,
the failing result before the fix and the passing one after it, and what was not run. Long logs go in attachments.

**4.3 Keep the description true.** A pull request stays a draft while work remains. When the change is revised, its
title and description are updated to match it, and what no longer applies is removed.

## 5. Commit messages

The subject is `area: what is now true`. The area is the part of Mullion the commit changes, as in the
[history](https://github.com/dttdrv/mullion/commits/main): `d3d12`, `d3d11`, `dxgi`, `airconv`, `winemetal`, `tests`,
`install`, `readme`. After the colon, the subject states the behaviour the commit gives, in the present tense and
starting lowercase, as in
[this commit](https://github.com/dttdrv/mullion/commit/77e472908f790bd9b02e0af5b3dab6ed579344a5):

```
d3d12: a sampler feedback encode clears before it records

the clear and the record were dispatches of one pass, which Metal runs unordered, so a late clear could erase bits
a record had set in a coarser region.
```

The body explains what the subject cannot: the cause, why this change addresses it, the specification it follows and
any measurement. It reads on its own, without GitHub. A commit whose subject says everything needs no body.

## 6. Review

**6.1 The author reviews first.** The author reads the whole diff before asking for review, and answers questions
directly. Each revision says what changed, and the checks it affects run again.

**6.2 Reviewers read the code, not only the diff.** A review reads the code the change touches and checks, in this
order, that it is correct, handles failure, holds under load, is tested, is fast and is no larger than it has to be.
A finding that blocks a change names where, and the case that fails, the evidence that is missing or the rule it
breaks. Passing tests alone do not show that a change is correct, and an objection without a case is not a finding.

**6.3 Say what is required.** A reviewer marks what must change, what is a question and what is a suggestion. The
author may disagree, with evidence. A reviewer who cannot judge part of a change says so, and asks someone who can.

**6.4 Approval covers what was reviewed.** A change made after approval is reviewed again. A maintainer merges, and
may ask for a change to be split, return it to draft or close it with a reason. When a pull request waits without an
answer, one reminder is welcome.

## 7. AI tools

Changes written with AI tools are welcome, under the same rules as any other. The contributor who submits one is
responsible for it: they understand every line, have checked every claim it makes, and answer review themselves. An
agent does not open issues or pull requests, or post comments, unless a person has reviewed and authorized each one.
A review written by an AI tool is advice to a reviewer, never an approval.

## 8. Licensing

Contributions are licensed under the
[GNU Lesser General Public License, version 2.1](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html) or later
(see [LICENSE](LICENSE)). A contributor submits only work they have the right to contribute, and keeps the license
notices of the code they change or take from elsewhere.
