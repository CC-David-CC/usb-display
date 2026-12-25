# Phase 4 on-device benchmark (S10+, native 3040x1440)

| backend | workload | wall s | cap/s | tx/s | presented/s | wire MiB/s | present px | host CPU % | phone CPU % | H2==H4 | final hash |
|---|---|---|---|---|---|---|---|---|---|---|---|
| canvas | static | 8.12 | 15.89 | 0.0 | 0.0 | 0.0 | 0 | 63.6 | None | 0/0 | None |
| canvas | sweep | 3.14 | 18.8 | 3.19 | 0.64 | 0.87 | 610304 | 40.3 | None | 0/2 | True |
| gl | static | 8.15 | 15.71 | 0.0 | 0.0 | 0.0 | 0 | 62.3 | None | 0/0 | None |
| gl | sweep | 3.3 | 23.32 | 3.03 | 0.91 | 1.38 | 4079616 | 49.2 | 0.0 | 0/3 | True |
| legacy | static | 8.14 | 15.72 | 0.0 | 0.0 | 0.0 | 0 | 64.1 | None | 0/0 | None |
| legacy | sweep | 3.0 | 23.33 | 3.33 | 0.67 | 1.11 | 8985600 | 45.5 | None | 0/0 | True |
