## Crash matrix (every crash point)

| mode | workload | flags | writes | points | pass | fail | old | new | mixed | neither | recovery-crash pts |
|---|---|---|---|---|---|---|---|---|---|---|---|
| none | fixed | - | 68 | 68 | 19 | 49 | 43 | 0 | 2 | 23 | 0 |
| none | rand:1:40 | - | 103 | 103 | 30 | 73 | 74 | 0 | 0 | 29 | 0 |
| none | rand:2:40 | - | 66 | 66 | 22 | 44 | 52 | 0 | 0 | 14 | 0 |
| none | rand:3:40 | - | 118 | 118 | 41 | 77 | 82 | 0 | 7 | 29 | 0 |
| metadata | fixed | - | 164 | 164 | 164 | 0 | 95 | 67 | 2 | 0 | 0 |
| metadata | rand:1:40 | - | 263 | 263 | 263 | 0 | 148 | 104 | 11 | 0 | 0 |
| metadata | rand:2:40 | - | 181 | 181 | 181 | 0 | 100 | 75 | 6 | 0 | 0 |
| metadata | rand:3:40 | - | 303 | 303 | 303 | 0 | 161 | 131 | 11 | 0 | 0 |
| data | fixed | - | 184 | 184 | 184 | 0 | 100 | 84 | 0 | 0 | 0 |
| data | rand:1:40 | - | 290 | 290 | 290 | 0 | 159 | 131 | 0 | 0 | 0 |
| data | rand:2:40 | - | 192 | 192 | 192 | 0 | 106 | 86 | 0 | 0 | 0 |
| data | rand:3:40 | - | 335 | 335 | 335 | 0 | 184 | 151 | 0 | 0 | 0 |
| metadata | rand:1:40 | cache | 263 | 263 | 263 | 0 | 149 | 104 | 10 | 0 | 0 |
| metadata | rand:2:40 | torn | 181 | 181 | 181 | 0 | 80 | 95 | 6 | 0 | 0 |
| metadata | fixed | recovery-crash | 164 | 164 | 164 | 0 | 95 | 67 | 2 | 0 | 332 |
| metadata | rand:3:40 | recovery-crash | 303 | 303 | 303 | 0 | 161 | 131 | 11 | 0 | 576 |
| data | rand:1:40 | cache | 290 | 290 | 290 | 0 | 159 | 131 | 0 | 0 | 0 |
| data | rand:2:40 | torn | 192 | 192 | 192 | 0 | 86 | 106 | 0 | 0 | 0 |
| data | fixed | recovery-crash | 184 | 184 | 184 | 0 | 100 | 84 | 0 | 0 | 612 |
| data | rand:3:40 | recovery-crash | 335 | 335 | 335 | 0 | 184 | 151 | 0 | 0 | 862 |
| none | fixed | - | 68 | 68 | 19 | 49 | 43 | 0 | 2 | 23 | 0 |
| data | fixed | cache no-barrier | 184 | 184 | 6 | 178 | 21 | 1 | 0 | 162 | 0 |
| metadata | fixed | cache no-barrier | 164 | 164 | 6 | 158 | 21 | 1 | 0 | 142 | 0 |

## Wide sweep (random workloads of 60 operations)

| mode | flags | runs | crash points | pass | fail |
|---|---|---|---|---|---|
| data | - | 20 | 10051 | 10051 | 0 |
| data | cache | 20 | 10051 | 10051 | 0 |
| data | torn | 20 | 10051 | 10051 | 0 |
| metadata | - | 20 | 9021 | 9021 | 0 |
| metadata | cache | 20 | 9021 | 9021 | 0 |
| metadata | torn | 20 | 9021 | 9021 | 0 |

Total: 57216 crash points, 0 failures.

## What goes wrong without a journal (mode none, first violation per failing crash point)

| failure kind | crash points |
|---|---|
| fsck clean, wrong content | 77 |
| I3 bitmap/type mismatch | 68 |
| I3 orphan | 45 |
| I2 leak | 30 |
| I4 entry to free inode | 12 |
| I5 | 9 |
| I3 two entries | 2 |

## Ablation: write cache without flush barriers (states after recovery)

| mode | state | crash points |
|---|---|---|
| data | neither | 162 |
| data | new | 1 |
| data | old | 21 |
| metadata | neither | 142 |
| metadata | new | 1 |
| metadata | old | 21 |

## Performance (mean ± sd over repetitions; same seeds for every mode)

| workload | fsync | mode | n | ops/s | writes/op | flushes/op | write amplification |
|---|---|---|---|---|---|---|---|
| bulk8192 | off | none | 5 | 21041 ± 292 | 10.69 ± 0.00 | 1.00 ± 0.00 | 1.39 ± 0.00 |
| bulk8192 | off | metadata | 5 | 15095 ± 697 | 16.66 ± 0.00 | 5.00 ± 0.00 | 2.16 ± 0.00 |
| bulk8192 | off | data | 5 | 10500 ± 397 | 24.38 ± 0.00 | 4.00 ± 0.00 | 3.16 ± 0.00 |
| bulk8192 | on | none | 5 | 438 ± 6 | 10.69 ± 0.00 | 1.00 ± 0.00 | 1.39 ± 0.00 |
| bulk8192 | on | metadata | 5 | 174 ± 10 | 16.66 ± 0.00 | 5.00 ± 0.00 | 2.16 ± 0.00 |
| bulk8192 | on | data | 5 | 144 ± 9 | 24.38 ± 0.00 | 4.00 ± 0.00 | 3.16 ± 0.00 |
| random | off | none | 5 | 70361 ± 6720 | 3.07 ± 0.15 | 0.79 ± 0.02 | 5.12 ± 0.46 |
| random | off | metadata | 5 | 37903 ± 1900 | 7.66 ± 0.26 | 3.94 ± 0.12 | 12.79 ± 1.36 |
| random | off | data | 5 | 31099 ± 2098 | 8.51 ± 0.34 | 3.16 ± 0.10 | 14.21 ± 1.39 |
| random | on | none | 5 | 1057 ± 142 | 3.07 ± 0.15 | 0.79 ± 0.02 | 5.12 ± 0.46 |
| random | on | metadata | 5 | 303 ± 35 | 7.66 ± 0.26 | 3.94 ± 0.12 | 12.79 ± 1.36 |
| random | on | data | 5 | 260 ± 34 | 8.51 ± 0.34 | 3.16 ± 0.10 | 14.21 ± 1.39 |

## Recovery time for one committed transaction (µs, mean ± sd)

| blocks in transaction | fsync | n | time (µs) | recovery writes | replayed |
|---|---|---|---|---|---|
| 1 | off | 5 | 144 ± 91 | 2 | True |
| 1 | on | 5 | 4758 ± 967 | 2 | True |
| 8 | off | 5 | 168 ± 38 | 9 | True |
| 8 | on | 5 | 4508 ± 865 | 9 | True |
| 32 | off | 5 | 446 ± 41 | 33 | True |
| 32 | on | 5 | 4362 ± 361 | 33 | True |
| 64 | off | 5 | 576 ± 169 | 65 | True |
| 64 | on | 5 | 4522 ± 469 | 65 | True |
| 125 | off | 5 | 1078 ± 160 | 126 | True |
| 125 | on | 5 | 5072 ± 494 | 126 | True |
