# YT2MP3-WAV (legacy project)

> **Legacy / not recommended for use.** The current `main` implementation is
> a historical prototype, not a supported converter or network service.
> Do not run the checked-in executables, expose its API, or copy its old
> setup instructions into a new deployment.

## Successor and review status

The preferred consolidation path is [YT-Converter](https://github.com/NovrusShehaj/YT-Converter),
a separate local converter project. Its [hardening PR #1](https://github.com/NovrusShehaj/YT-Converter/pull/1)
is a review candidate, not an installed or approved release. Review its
current commit, tests, and local-only limitations before choosing it.

This repository also has an alternative [replacement PR #1](https://github.com/NovrusShehaj/YT2MP3-WAV/pull/1)
which replaces the old implementation with a shell-free core, bounded jobs
and an optional loopback API. It is not part of this historical branch.

See [migration and retirement](docs/migration.md) for the decision and
verification checklist. Neither candidate should be exposed to the public
Internet. Only process material you own or are authorized to use.

No software is installed, released, or archived by this notice.
