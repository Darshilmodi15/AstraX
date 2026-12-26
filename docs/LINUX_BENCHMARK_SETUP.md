# AstraX — Bare-Metal Linux Host Setup & Benchmarking Guide

> **Purpose:** Step-by-step guide to provisioning, tuning, and benchmarking AstraX on controlled bare-metal Linux hardware so published throughput, p99, and p99.9 latency numbers are scientifically repeatable and free of hypervisor/scheduler noise (per [`BLUEPRINT_V2_REVIEW.md`](../BLUEPRINT_V2_REVIEW.md) §8).

---

## 1. Choosing the Right Linux Host

| Option | Verdict | Why |
| --- | --- | --- |
| **Dedicated bare-metal Linux server** (e.g., local Linux PC/workstation, university lab machine, free academic [CloudLab](https://www.cloudlab.us/), Hetzner, OVHcloud, or AWS `.metal`) | **Best for formal Linux p99.9** | Physical CPU cores, real hardware PMU counters (`perf`), deterministic TSC/CNTVCT clock, zero hypervisor steal time. |
| **Local bare-metal Apple Silicon Mac (your MacBook Air)** | **Great zero-cost alternative (with honest caveats)** | Real bare-metal ARM64 silicon (no hypervisor). Valid for throughput, V1 vs V2 speedups, exact `0`-alloc proofs, ITCH replay, and real hardware PMU profiling via `xcrun xctrace` (Instruments). Note `41.67 ns` `steady_clock` tick quantization and non-pinned Darwin scheduler tails. |
| **GitHub Actions `ubuntu-latest` / Local Linux Container (Docker/OrbStack/Lima)** | **Great for Linux CI & `cachegrind`** | Free Linux GCC/Clang verification, ASan/UBSan, and deterministic `valgrind --tool=cachegrind` instruction/cache-miss counts. Not suitable for p99.9 wall-clock latency claims. |
| **Shared cloud VM** | **Do not publish latency** | Hypervisor vCPU preemption injects 100 µs–10 ms spikes unrelated to AstraX. |

**Minimum hardware checklist:**
- Linux kernel `>= 6.1` (Ubuntu 24.04 LTS or Debian 12/13 recommended)
- At least **4 physical cores** (so Core 0 handles OS/IRQs while Cores 1, 2, 3 are dedicated to Producer, Matching Worker, and Publisher/Journal threads)
- NVMe SSD (if benchmarking `DurabilityMode::SyncPerBatch` / `fsync` journal latency)
- `>= 16 GB` RAM

---

## 2. Base Toolchain & Profiling Packages (Ubuntu 24.04 / Debian)

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential \
  g++ \
  clang \
  cmake \
  ninja-build \
  zlib1g-dev \
  git \
  numactl \
  hwloc \
  linux-tools-common \
  linux-tools-$(uname -r) \
  cpufrequtils \
  irqbalance
```

Verify versions:
```bash
g++ --version        # GCC >= 12 (C++20 <bit> & concepts)
clang++ --version    # Clang >= 16
cmake --version      # CMake >= 3.24
ninja --version
perf --version
```

---

## 3. Kernel & CPU Isolation Tuning (For Low-Jitter p99 / p99.9 Measurements)

First inspect your CPU topology so you pick **physical sibling cores on the same NUMA node** (avoiding hyper-thread siblings):
```bash
lscpu -e=CPU,NODE,SOCKET,CORE,ONLINE
```

Suppose Cores `2, 3, 4` are three distinct physical cores on NUMA Node 0 (and their SMT siblings, if enabled, are e.g. `10, 11, 12`).

### 3.1 GRUB Kernel Parameters (`/etc/default/grub`)
Add to `GRUB_CMDLINE_LINUX_DEFAULT` (adjust core numbers to match your `lscpu` output):
```text
isolcpus=2,3,4 nohz_full=2,3,4 rcu_nocbs=2,3,4 intel_idle.max_cstate=0 processor.max_cstate=1 skew_tick=1
```
*(For AMD EPYC/Ryzen CPUs, use `processor.max_cstate=1` and disable Global C-state Control in BIOS if available.)*

Apply and reboot:
```bash
sudo update-grub
sudo reboot
```

Verify isolation after reboot:
```bash
cat /sys/devices/system/cpu/isolated
cat /sys/devices/system/cpu/nohz_full
```

### 3.2 Lock CPU Frequency & Disable Turbo Boost / SMT During Runs
Turbo Boost changes clock frequency dynamically and causes artificial latency drift across runs. Lock all benchmark cores to a fixed nominal frequency:

```bash
# 1. Set governor to performance on all cores
for cpu in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  echo performance | sudo tee "$cpu" > /dev/null
done

# 2. Disable Intel Turbo Boost (if present)
if [ -f /sys/devices/system/cpu/intel_pstate/no_turbo ]; then
  echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
fi

# 3. Disable AMD Boost (if present)
if [ -f /sys/devices/system/cpu/cpufreq/boost ]; then
  echo 0 | sudo tee /sys/devices/system/cpu/cpufreq/boost
fi

# 4. Disable Transparent Huge Pages defrag stalls
echo never | sudo tee /sys/kernel/mm/transparent_hugepage/enabled
echo never | sudo tee /sys/kernel/mm/transparent_hugepage/defrag

# 5. Allow non-root perf hardware counters (for benchmarking session)
sudo sysctl -w kernel.perf_event_paranoid=-1
sudo sysctl -w kernel.kptr_restrict=0
```

*(Optional, if SMT is on in BIOS and you don't want to reboot: disable hyper-threading temporarily with `echo off | sudo tee /sys/devices/system/cpu/smt/control`.)*

---

## 4. Clone, Build & Verify AstraX on Linux

```bash
git clone https://github.com/Darshilmodi15/AstarX.git AstraX
cd AstraX

# Full Debug + ASan/UBSan + Release verification
cmake --preset dev-debug && cmake --build --preset dev-debug && ctest --preset dev-debug --output-on-failure
cmake --preset ci-asan-ubsan && cmake --build --preset ci-asan-ubsan && ctest --preset ci-asan-ubsan --output-on-failure
cmake --preset dev-release && cmake --build --preset dev-release && ctest --preset dev-release --output-on-failure
```

For native CPU instruction tuning on your benchmark box (enables `tzcnt`/`lzcnt`/`bmi2` on x86_64 or native ARMv8.4+):
```bash
cmake -G Ninja -B build/bench-native \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-O3 -march=native -DNDEBUG"
cmake --build build/bench-native
```

---

## 5. Running Pinned Benchmarks & Hardware Counter Analysis

### 5.1 Single-Threaded V1 vs V2 Comparative Benchmark (Pinned to Isolated Core 2)
```bash
sudo taskset -c 2 chrt -f 99 ./build/bench-native/astrax_bench_v1_vs_v2
```

### 5.2 Hardware Performance Counters (`perf stat`)
```bash
sudo taskset -c 2 perf stat \
  -e cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses,LLC-loads,LLC-load-misses,context-switches,cpu-migrations \
  ./build/bench-native/astrax_bench_v1_vs_v2
```
Verify:
- `context-switches` and `cpu-migrations` should be near `0` on the isolated core.
- Compare `L1-dcache-load-misses`, `LLC-load-misses`, and `instructions per cycle (IPC)` between `V1Engine` and `V2Engine`.

### 5.3 Multi-Threaded 3-Stage Pipeline Benchmark (Cores 2, 3, 4 on Same NUMA Node)
```bash
sudo taskset -c 2,3,4 ./build/bench-native/astrax_bench_pipeline
```
*(Or pin each thread explicitly via `numactl --membind=0 --physcpubind=2,3,4`.)*

### 5.4 Real NASDAQ ITCH 5.0 Replay on Linux
```bash
sudo taskset -c 2 ./build/bench-native/astrax_itch_replay \
  --input /data/01302020.NASDAQ_ITCH50.gz \
  --symbols AAPL,MSFT,NVDA,TSLA,AMZN,SPY \
  --verify-book --diff-v1
```

---

## 6. Zero-Cost Alternatives (If Renting Bare-Metal Linux Is Not Practical)

You do **not** need to pay for a dedicated server to collect strong, honest engineering evidence:

1. **Bare-Metal Apple Silicon Profiling (Right on your MacBook Air — $0):**
   - Your MacBook Air *is* bare-metal silicon (zero hypervisor). Publish exact comparative numbers (`V1` vs `V2StdMap` vs `V2FlatMap`), hot-path allocation counts (`0` vs `19,561`), and real NASDAQ ITCH 5.0 replay throughput, explicitly disclosing Apple Silicon hardware, `41.67 ns` `steady_clock` resolution, and unpinned Darwin scheduling.
   - Capture real hardware CPU counters and call-tree profiles using Xcode's built-in `xctrace`:
     ```bash
     xcrun xctrace record --template 'CPU Counters' --output /tmp/astrax.trace --launch -- ./build/dev-release/astrax_bench_v1_vs_v2
     ```
2. **Deterministic Cache/Branch Profiling in Free Linux Container (`valgrind --tool=cachegrind` — $0):**
   - Inside Docker / OrbStack / Lima (`ubuntu:24.04`), `valgrind --tool=cachegrind` measures **exact, reproducible, hardware-independent** instruction counts, branch mispredictions, and L1/LL cache misses comparing `V1Engine` vs `V2Engine` — zero bare-metal server needed.
3. **Free Linux CI on GitHub Actions (`ubuntu-latest` — $0):**
   - Automatically verifies GCC + Clang builds, ASan + UBSan, and all 5 CTest suites on Linux on every push.
4. **Free Physical Linux Access (Optional, for `perf stat` & `isolcpus` — $0):**
   - Any physical university lab Linux workstation / spare Linux laptop, or **CloudLab** (`https://www.cloudlab.us/`, free bare-metal x86_64/ARM64 clusters for students/researchers with a university email).

---

## 7. Publication Checklist (Required Metadata Alongside Any Published Numbers)

Whenever publishing AstraX benchmark results, always report:
1. Exact CPU model (`lscpu`), kernel version (`uname -a`), compiler & flags (`g++ --version`, `-O3 -march=native`).
2. Core isolation & frequency settings (`isolcpus`, `nohz_full`, governor, turbo off, SMT state).
3. Exact git commit hash (`git rev-parse HEAD`).
4. Workload definition (command mix, instrument count, tick span, active resting depth, arrival rate).
5. Separate reporting of **queueing delay**, **service time**, and **end-to-end latency** (p50, p99, p99.9, max), plus `perf stat` IPC / cache-miss / context-switch counts.
