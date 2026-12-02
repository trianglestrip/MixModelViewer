# Vendored third-party dependencies

Both dependencies are vendored as source (not fetched at build time) because
the GitHub raw CDN is heavily rate-limited from this network — see the
"Network constraints" section of `AGENTS.md`.

## ufbx

| | |
|---|---|
| Upstream | https://github.com/ufbx/ufbx |
| Files | `ufbx/ufbx.h`, `ufbx/ufbx.c` |
| Version | `master` snapshot, 2026-12-02 |
| License | MIT (copyright ufbx contributors) |
| Role | FBX parser used by `fbx2fvm` |

Single-file C library, no external dependencies, MIT licensed (commercial use
allowed). The upstream `LICENSE` file is not vendored here; fetch it from the
upstream repository when redistributing binaries.

## Taskflow

| | |
|---|---|
| Upstream | https://github.com/taskflow/taskflow |
| Files | `taskflow/` (header-only, from the copy vendored inside Filament) |
| Version | 3.x header-only snapshot, 2026-12-02 |
| License | MIT (copyright taskflow authors) |
| Role | CPU task graph for parallel FBX parsing / conversion |

Header-only. The copy was taken from `filament/third_party/taskflow` on this
machine, which vendors Taskflow 3.x under the same MIT license.
