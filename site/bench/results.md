# Agent benchmark

- Started: 2026-12-24T22:37:13Z
- Finished: 2026-12-24T22:38:14Z (60.6 s)
- Quick mode: False
- Machine: macOS-26.3.1-arm64-arm-64bit-Mach-O / arm64 (Apple M3 Pro, 11 CPUs)
- Load average: before 2.28, after 3.50

| Agent | Kind | Path | Version | SHA-256 |
| --- | --- | --- | --- | --- |
| typ0 | typ0 | typ0-macos-arm64 | typ0 0.2.0 | 3acdc669bbdb45981099901310211ac96f3d7f333798798412ec871049663888 |
| fx | fx | ~/.local/bin/fx | 0.0.21 | 1e1110a90e22f8314dd547f3178cb7bcd554682ed69fdc6ea89e45c8c2547760 |

Cells show median [min, p95] n=runs; n/a includes the reason.

## Startup latency

| Agent | help (ms) | version (ms) | status-like (ms) | version, 200 runs (ms) |
| --- | --- | --- | --- | --- |
| typ0 | 2.22 [min 2.04, p95 2.40] n=100 | 2.28 [min 2.06, p95 2.63] n=100 | n/a (typ0 has no status command) | 2.25 [min 2.08, p95 2.46] n=200 |
| fx | 2.55 [min 2.37, p95 2.79] n=100 | 2.57 [min 2.39, p95 3.05] n=100 | 2.75 [min 2.58, p95 3.05] n=100 | 2.55 [min 2.40, p95 2.87] n=200 |

- `/usr/bin/true` floor (200 runs): 1.68 [min 1.54, p95 2.04] n=200

## Size

| Agent | On disk (bytes) | On disk | Release download, gzip -9 (bytes) | Download |
| --- | --- | --- | --- | --- |
| typ0 | 299456 | 0.29 MiB | 296199 | 0.28 MiB |
| fx | 7907168 | 7.54 MiB | 5533658 | 5.28 MiB |

## Terminal first output

| Agent | Time to first 200 bytes on terminal (ms) |
| --- | --- |
| typ0 | 1.50 [min 1.27, p95 1.75] n=15 |
| fx | 3.40 [min 3.00, p95 3.62] n=15 |

## Interactive first frame and exit

| Agent | First byte (ms) | First frame (ms) | Exit after Ctrl+D (ms) | CPU (ms) | Peak RSS (MiB) | Runs |
| --- | --- | --- | --- | --- | --- | --- |
| typ0 | 4.79 [min 4.40, p95 5.81] n=12 | 4.79 [min 4.40, p95 5.81] n=12 | 0.56 [min 0.34, p95 0.70] n=12 | 4.66 [min 3.92, p95 6.04] n=12 | 1.98 [min 1.98, p95 1.98] n=12 | 12 |
| fx | 5.86 [min 4.64, p95 6.61] n=12 | 7.79 [min 6.10, p95 8.67] n=12 | 2.77 [min 2.17, p95 3.08] n=12 | 16.03 [min 13.04, p95 17.97] n=12 | 9.22 [min 9.09, p95 9.41] n=12 | 12 |

## Shell command overhead (heavy startup files)

| Agent | Per-call ms | PATH probe ms | Startup-file loads | Requests | Completed |
| --- | --- | --- | --- | --- | --- |
| typ0 | 1.00 [min 1, p95 2] n=100 | 2 [min 2, p95 2] n=1 | 0 | 102 | yes |
| fx | 14.00 [min 13, p95 16] n=100 | 15 [min 15, p95 15] n=1 | 1 | 102 | yes |

## Long scripted turn memory

| Agent | Peak RSS (MiB) | Peak footprint (MiB) | Requests/steps | Completed |
| --- | --- | --- | --- | --- |
| typ0 | 2.94 [min 2.94, p95 2.94] n=1 | 2.45 [min 2.45, p95 2.45] n=1 | 151/150 | yes |
| fx | 14.41 [min 14.41, p95 14.41] n=1 | 10.09 [min 10.09, p95 10.09] n=1 | 151/150 | yes |

## Streamed reply screen latency

| Agent | First word (ms) | Per-word lag (ms) | Full reply (ms) | Raw-mark frames | Runs |
| --- | --- | --- | --- | --- | --- |
| typ0 | 0.91 [min 0.48, p95 0.99] n=5 | 0.89 [min 0.64, p95 0.96] n=5 | 869.42 [min 865.58, p95 871.40] n=5 | 0 [min 0, p95 0] n=5 | 5 |
| fx | 6.71 [min 6.41, p95 6.93] n=5 | 14.48 [min 14.27, p95 15.73] n=5 | 872.52 [min 870.19, p95 878.72] n=5 | 0 [min 0, p95 0] n=5 | 5 |

## First-request bytes

| Agent | blank | code | rules | code-and-rules |
| --- | --- | --- | --- | --- |
| typ0 | 8162 | 8172 | 8371 | 8386 |
| fx | 15057 | 15075 | 15444 | 15444 |

## Grep content search vs local floor

| Agent | Agent grep tool (ms) | Local floor (ms) | Ratio | Files |
| --- | --- | --- | --- | --- |
| typ0 | 218.50 [min 168.00, p95 269.00] n=2 | 296.87 [min 287.76, p95 317.69] n=5 | 0.74 | 20001 |
| fx | 442.00 [min 252.00, p95 632.00] n=2 | 317.51 [min 301.59, p95 713.59] n=5 | 1.39 | 20001 |

- Local floor: rg -l -F --hidden --no-ignore; fixture files: 20001

## Idle interactive session memory

| Agent | RSS (MiB) | Footprint (MiB) | Idle seconds | Runs |
| --- | --- | --- | --- | --- |
| typ0 | 1.95 [min 1.95, p95 1.95] n=1 | 1.53 [min 1.53, p95 1.53] n=1 | 8.0 | 1 |
| fx | 9.11 [min 9.11, p95 9.11] n=1 | 5.50 [min 5.50, p95 5.50] n=1 | 8.0 | 1 |
