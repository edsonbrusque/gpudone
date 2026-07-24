# TODO

## Publish to GitHub

Remaining prep before the repo goes public. The release cut comes last so it
captures everything above it.

### Docs

- README: add a screenshot or asciinema GIF of the live ticker and the Ctrl+C run summary.

### Release

- Cut 0.1.0: drop `-dev` in `src/gpudone.cpp`, rename CHANGELOG `[Unreleased]` to `## v0.1.0 — <UTC timestamp>`, tag `v0.1.0`, re-bump to `0.2.0-dev`.
- Attach a prebuilt `gpudone.exe` to the v0.1.0 release, noting in the release body that it is unsigned (SmartScreen will warn).

### Infrastructure

- GitHub Actions workflow: build both targets and run `--selftest` on push — `--selftest` is currently the only automated test and nothing runs it. Have it also diff `./bin/linux/gpudone --help` against README.md's usage block, which is a hand-maintained copy with no drift detection today.

### Housekeeping

- Confirm `gpudone` is free on GitHub before the first push.
