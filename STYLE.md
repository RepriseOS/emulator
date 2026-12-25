# Style

These rules apply to the files this repository adds to QEMU. Changes to QEMU's own files follow [QEMU's coding style](docs/devel/style.rst).

## Documentation

- Write for a person who knows the domain but has not read the code. Plain sentences, one idea each.
- Use a table when it is shorter than the prose would be.
- Describe current behaviour, interfaces, constraints and the reasoning needed to maintain the code. Nothing else.
- Say what is missing with a one-line TODO that names the missing piece.
- No filler, no restating what the code already says, no marketing.

Documentation of the iPod machines lives in `docs/ipod/`, one page per topic, with an index in `docs/ipod/README.md`. A new machine property or environment variable goes into `docs/ipod/options.md` in the same commit.

Never committed, in docs or code:

| Not allowed | Where it goes instead |
|---|---|
| Development history ("changed to", "previously", "now uses") | commit message |
| Session logs, handoff notes, dated progress, status reports | conversation or local ignored notes |
| Notes addressed to LLMs, echoed prompts | nowhere |
| Measurements and benchmark results | pull request description |

A measurement that sets a value in a model belongs in the comment at that value.

## Code comments

Comment what the code cannot say: hardware facts, where a register's meaning comes from, invariants, units. No comments that narrate the code.

## Code

C follows QEMU's coding style, with device models as QOM devices. Python uses the standard library where it can. `tools/ipodvm` has no other dependency.

## Licences and credits

New files are GPL-2.0-or-later and say so with an SPDX line. QEMU is GPL-2.0, so GPL-3.0-only code cannot go into QEMU or its plugins.

Keep upstream copyright, licence and attribution lines. A file with adapted code says "Adapted from" with the project, path and authors. A file that uses only facts such as a register map says "Based on". List third-party work in NOTICE.

## Commits

Use `type(scope): summary` in lower case with an imperative verb, no final period. The summary has at most 72 characters. Explain why in the body. Keep history in commit messages. No generated-by trailers.

| Type | Use |
|---|---|
| feat | new behaviour |
| fix | corrected behaviour |
| perf | less memory or time, same behaviour |
| refactor | same behaviour, different code |
| style | formatting only, such as include order |
| docs | documentation only |
| test | tests only |
| build | build scripts, toolchain, dependencies |
| ci | workflows |
| chore | everything else, such as repository setup |

Scope is the machine, directory or tool touched, in lower case letters, digits, `-` and `/`, for example `ipod-classic`, `ipod-video`, `ipodvm`, `funcprof`, `docs`, `repo`.

This repository ships `.githooks/commit-msg` and a workflow that rejects other subjects. Merge commits keep the subject Git gives them. A revert needs a subject in this form. Enable the hook once per clone:

```sh
git config core.hooksPath .githooks
```
