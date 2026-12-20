# MinerJMC

A small, dependency-free **SHA-256d (Bitcoin) Stratum V1 miner** for **CPU, GPU, or both at once**.
One C codebase, one binary, no SDKs needed at build time.

[فارسی](README.fa.md)

## What it does

| | |
|---|---|
| **CPU engines** | portable scalar, **AVX2** (8 hashes per pass), **x86 SHA-NI** (2-way interleaved), **ARMv8 SHA2**. The best engine is picked at runtime from CPUID / `AT_HWCAP`, so one binary runs everywhere. |
| **GPU** | **OpenCL** (NVIDIA, AMD, Intel, Adreno/Mali). The OpenCL runtime is loaded dynamically, so there is nothing to install to *build* and no crash on machines without a GPU. |
| **Hybrid + autotune** | CPU threads and every detected GPU work together on the same job. `--autotune` measures CPU-only, GPU-only and hybrid for a few seconds each and picks the fastest - useful on laptops where the iGPU and CPU share a power/thermal budget. |
| **Stratum V1** | automatic reconnect with backoff, `set_difficulty`, `set_extranonce`, `client.reconnect`, per-thread extranonce2 so workers never overlap, every share is re-verified locally before it is sent. |
| **Platforms** | Linux x86-64 / ARM64, Windows x86-64, Android/Termux ARM64 (same `make`; not yet tested on a phone). |

Not supported (yet): TLS pools (`stratum+ssl`), CUDA (use OpenCL on NVIDIA), version rolling, SV2.

## Quick start

```bash
make                       # Linux / Termux;  `make windows` cross-builds minerjmc.exe with mingw-w64
./minerjmc --selftest      # known-answer tests (genesis block, sha256d vectors, every engine)
./minerjmc --list-devices  # which CPU engines / OpenCL GPUs were found
./minerjmc --benchmark 5   # measure every engine on your machine

# solo mining to your own address (CPU + all GPUs, auto-detected)
./minerjmc -o stratum+tcp://solo.ckpool.org:3333 -u bc1q...yourAddress

./minerjmc ... --cpu                 # CPU only
./minerjmc ... --gpu                 # GPU only
./minerjmc ... --cpu --gpu -t 6      # hybrid with 6 CPU threads
./minerjmc ... --gpu-devices 0,2 --gpu-batch 24
./minerjmc ... --algo avx2           # force a CPU engine
./minerjmc ... --suggest-diff 1       # ask the pool for this share difficulty (default: 1)
./minerjmc ... --autotune            # measure CPU-only / GPU-only / hybrid for ~12 s, use the fastest
./minerjmc ... --no-color            # plain output (default: colours on a terminal: submit=yellow, accepted=blue, rejected=red, new block=purple, block found=green)
```

Pre-built binaries for Linux (x86-64, ARM64) and Windows are attached to each GitHub release / CI run.

## Developer fee (please read)

MinerJMC is free to use. In return it **mines for the developer 2% of the time**:

* every **2 hours** it switches to the developer's Stratum session for **144 seconds**, then switches back to your pool;
* the fee session mines to this Bitcoin address on `solo.ckpool.org:3333`:
  `bc1q7u4zf6f6f8m8mtaje00gzdgkzapq7grr60vt6s`
* it is **announced in the startup banner** and **logged when each window starts and ends**; fee shares are counted separately from yours;
* your wallet/login is never sent to the fee session, and the fee never touches your pool connection's credentials;
* the whole mechanism is ~15 lines in [`src/main.c`](src/main.c) (`controller_thread`) with its constants in [`src/fee.h`](src/fee.h). The code is MIT licensed - if you do not accept the fee, you can build a modified binary, or use a different miner.

## Performance - honest numbers

Measured with `--benchmark` (user-submitted runs, not a controlled lab):

| Hardware | Engine | Hashrate |
|---|---|---:|
| Intel i3-7100U laptop (2C/4T, Windows 10), 4 threads | scalar | 2.20 MH/s |
| Intel i3-7100U laptop, 4 threads | **AVX2** (auto-selected) | **15.10 MH/s** |
| Intel HD Graphics 620 (iGPU, OpenCL) | OpenCL | 23.79 MH/s |
| Cloud Xeon 2.1 GHz, 1 thread | scalar / AVX2 / SHA-NI | 2.4 / 12.4 / 13.4 MH/s |

* The OpenCL kernel passes the known-answer test on a **real GPU** (Intel HD 620) and on a CPU OpenCL runtime. It is a straightforward, untuned SHA-256d kernel; NVIDIA/AMD results are not measured yet - benchmarks from other cards are welcome as issues.
* The ARMv8 SHA2 engine passes all known-answer tests natively on a GitHub ARM64 runner and under `qemu-aarch64`; it has not been benchmarked on a phone/board.
* The Windows binary passes `--selftest` on a real Windows machine and in CI.

## Be realistic about Bitcoin mining

Bitcoin's network is dominated by ASICs that are millions of times faster than any CPU or GPU. Mining with a CPU/GPU - this program included - will almost certainly **never find a block** (solo mining is a lottery ticket) and cannot cover electricity costs. Use it to learn, to test pools, to benchmark hardware, or for fun. SHA-256d is also the algorithm of several smaller chains where CPU/GPU mining is less hopeless; the engines here are reusable for that.

## How it is tested

`make test` runs:

* **Known-answer tests** - `sha256d` vectors, Bitcoin's genesis block header (the nonce is found by every engine, including odd range sizes that exercise the vector-width tails).
* **End-to-end tests** against a mock Stratum pool written in Python whose share validator is an *independent* implementation of the merkle-root / header / target rules: scalar, AVX2 and SHA-NI engines, OpenCL, hybrid mode, job switching, reconnect after the pool restarts, and the developer-fee window (switch to the fee pool, correct address, return to your pool).

## Layout

```
src/sha256.c   scalar / AVX2 / SHA-NI / ARMv8 engines, midstate, target maths
src/gpu_cl.c   runtime-loaded OpenCL host code + SHA-256d kernel
src/stratum.c  Stratum V1 client, job building (coinbase, merkle branch, header)
src/main.c     CLI, CPU/GPU workers, fee scheduler, benchmark, selftest
src/fee.h      developer fee constants
tests/e2e.py   mock pool + end-to-end tests
```

## License

MIT - see [LICENSE](LICENSE).

## About shares and solo mining

On solo pools such as `solo.ckpool.org` the pool starts you at a high share difficulty (10000 at the time of writing). At 27 MH/s that means one share roughly every 18 days, so the counters stay at 0. MinerJMC therefore asks the pool for share difficulty **1** (`mining.suggest_difficulty`, change it with `--suggest-diff`; the pool may clamp it higher or ignore it) so you can see that submission works. Shares are **statistics only** on a solo pool: you are paid only if a whole block is found. The pool may ignore or clamp the suggestion: `solo.ckpool.org` never goes below difficulty 1, which at ~27 MH/s still means about one share every 2-3 minutes (not every ~20 s).

## Reading the status lines

```
SPEED   27.40 MH/s  (gpu0 21.11 MH/s + cpu 6.28 MH/s)    what this machine computed in the last 15 s
SHARES  315 accepted | 0 rejected | last 0s ago | up 1171m
POOL    credited ~19.80 MH/s  (average since start, +/-6% statistical error)
NETWORK height 980766 | difficulty 134.68 T | share diff 1 | 1 block per ~671 million years
```

The `POOL` line appears after 3 accepted shares. `POOL credited` is what the pool really counted (accepted shares x difficulty), averaged since start. It is the honest number: it includes every minute the miner was not hashing. If it stays far below `SPEED` for hours, the machine is losing time: Windows sleep or a power-saving plan, running on battery, thermal throttling, or pool disconnects. Use a high-performance power plan, keep the laptop plugged in, and never let it sleep.

A found share that could not be sent because the pool connection changed is now logged as a warning (a block candidate in red) instead of being dropped silently.

## If you find a block

The miner checks every hash against the network target. On a hit it prints a green `BLOCK FOUND!` banner with the block hash, appends a record (time, hash, nonce, address, mempool.space link) to `BLOCK_FOUND.txt` next to the program, and beeps for about a minute so you notice even if you were away. The pool then pays the reward to your address by itself; it becomes spendable after 100 confirmations. The status line shows a running `blocks N` counter. None of this adds any work to the hashing loop.

## Windows launcher

`scripts/MinerJMC-SmartPool.bat` + `scripts/Test-Pool.ps1`: measures the connect time to a few solo pools, mines on the best one and re-selects when the miner stops. Edit `WALLET` first. Keep both files next to the exe. Windows scripts are stored with CRLF line endings on purpose (`.gitattributes`).

### Pools that ignore the lowered difficulty

Some pools (it depends on the pool) answer `mining.suggest_difficulty` by keeping their own high share difficulty, for example 8000 - at ~29 MH/s that is one share per ~2 weeks, so the share counters never move. `solo.ckpool.org` is known to go down to 1. Use `--max-pool-diff 1.5` to make the miner quit with **exit code 42** if the pool still shows a higher difficulty after ~30 s (fee windows are ignored). `scripts/MinerJMC-SmartPool.bat` uses this: it marks that pool as bad, switches to the next one, and only if every reachable pool is too high does it mine anyway without the limit. Tune the limit with `MAXDIFF` at the top of the script.
