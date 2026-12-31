# Legacy retirement and migration

## Status and scope

The historical `main` commit `9441fef` combines conversion with an
unqualified legacy API and generated executables. It has no current
supported-release evidence. Its handling of external processes and request
lifecycle is not suitable for use with untrusted input. This documentation
does not alter or claim to remediate that implementation.

Do not run legacy binaries, expose the API, or reuse saved build directories.
Keep any local outputs that the operator owns or may retain in a separate
directory; do not migrate them into source control. Historical generated
artifacts remain in Git history; no history rewrite is proposed here.

## Choose one path

| Option | Decision |
| --- | --- |
| Preferred: consolidate into [YT-Converter](https://github.com/NovrusShehaj/YT-Converter) | Review [its hardening PR #1](https://github.com/NovrusShehaj/YT-Converter/pull/1), which is a candidate for a personal/local tool only. Retire the old repository once the owner accepts the replacement. |
| Alternative: keep this repository active | Review [YT2MP3-WAV PR #1](https://github.com/NovrusShehaj/YT2MP3-WAV/pull/1) as a full replacement. It removes current tracked generated media/build output without rewriting history, separates CLI/API, and adds tests and resource bounds. |

These are alternatives, not sequential releases. Do not merge both into a
single product by default. This notice targets the legacy `main`, so the
replacement PR's rewritten README deliberately supersedes it if the owner
selects that path. Keep the local-only warning and link to this checklist in
any replacement release notes.

## Acceptance checklist (owner review required)

- [ ] Select one maintained project and exact candidate commit.
- [ ] Check its required CI and review findings at that exact head. A green
  result on a candidate does not certify the old branch.
- [ ] Build from a clean checkout, not a tracked old binary or CMake cache.
  Confirm the selected CLI's help/version and offline test suite without
  real downloader calls. Use synthetic, non-musical fixtures or mocked
  process boundaries; do not fetch or reuse third-party media.
- [ ] Check CLI-only behavior and, if the optional API is needed, verify its
  loopback-only configuration, authentication, request/job limits, cleanup,
  and lifecycle in an isolated test environment with inert stub tools.
- [ ] Check supported platforms and actual artifact contents. Do not treat
  local tests as signed release or clean-device compatibility.
- [ ] Confirm applications that depended on the old API are not silently
  switched to the new, different contract.
- [ ] Decide whether the historical repository should remain visible as a
  learning archive or be marked archived using GitHub settings. No archive,
  delete, release, or history rewrite without a separate owner decision.

Never make either conversion service accessible to unrelated users, forwarded
ports, public networks, or shared hosting. Changing a bind address or adding an
API token is not a substitute for service isolation.
