# Pushing CMP 170HX HBM2e Past 3.0 TB/s: Pre-Driver `VHBM` (`MP2888B`), 3-Way A100/`CL=46` Timings, `1,728` vs. `1,512 MHz` Link-Training Physics, and Hardware Row Remapper Unlock

**Card:** NVIDIA CMP 170HX (`10de:20c2`, VBIOS `92.00.6D.00.0A`, 64 GiB & 80 GiB unlocked GA100 dies — **no `DEVID` mod, no A100 VBIOS flash, no PCB resistor mod**)  
**Stack:** Unmodified stock Ubuntu `nvidia-615srv-open` (`615.71.09`) + `gpu-unlock` (`3.0.0`) + `hbm_mclk_fb` / `cmp-governor`  
**8-Card (`624 GiB`) Fleet Result:** **`2,214–2,376 MHz` (`NDIV 82–88`)** · **`3.04 TB/s` single-card peak (`2,693.6 GB/s` sustained Copy)** · **`23.02 TB/s` fleet peak (`20.53 TB/s` sustained Copy, `89.2%` efficiency)** · **`23.8–25.6 W` software-P8 DLL-off idle**

---

## 1. Executive Summary: Before vs. Retail A100 vs. Unlocked 170HX

Out of the box, a memory-unlocked CMP 170HX running stock VBIOS `92.00.6D.00.0A` hits a hard serving-load HBM2e ceiling around **`NDIV 69–72` (`1,863–1,944 MHz`)**, whereas the *exact same physical GA100 die* running an A100 80 GB VBIOS clocks substantially higher.

Exhaustive reverse engineering of both VBIOS images (`92.00.6D.00.0A` vs. A100 80 GB `92.00.36.00.xx`), Falcon PMGR routines, and Strap-7 FBPA/FBIO/MRS tables proved that stock 170HX VBIOS is held back by **two software-programmable bottlenecks**—and, once both are removed, **170HX VBIOS actually holds a structural boot-training advantage over A100 VBIOS**:

1. **Pre-Driver `HBMVDD` (`VHBM`) via MP2888B (`Port-2 I2C @ 0x26`):** Stock 170HX VBIOS leaves `HBMVDD` at **`1,200 mV` (`0x00C0`)**. By opening `PMGR_I2C2_PLM` (`0x0000d7a8` / `0x0000d7d8`) in `gpu_unlock` and unlocking `MP2888B` (`MFR_USER_PWD 0xF2 ← 0x7B34`) strictly before `nvidia.ko` loads, `HBMVDD` ramps cleanly in `6.25 mV` LSBs (`1,250–1,300 mV`) with zero hardware soldering.
2. **Full 3-Way A100 Strap-7 Port + `CL=46 / WL=11` + Turnaround Tuning (`5/5`):** Stock 170HX Strap-7 runs tight `1,728 MHz` timings (`CL=37, WL=10`, `RD_RCD=27, WR_RCD=18`, `RC=67`). Synchronizing in-stack HBM2e `MRS1..3`, A100's FBPA↔FBIO read-return capture pipeline (`0x9a0248/250/254`), `CL=46 / WL=11`, linearly scaled row timings, `tFAW=24`, `W2R/R2W=5/5`, and live `DDLL_CAL` (`0x9a11dc`) raises every card by **`+324` to `+459 MHz` (`+12` to `+17 NDIV`)** under sustained `200 W` LLM load (`0/0` ECC).
3. **Why 170HX VBIOS (`1,728 MHz` Boot Training) Out-Clocks A100 80 GB PCIe VBIOS (`1,512 MHz`) Once `VHBM` & Timings Are Solved:** On PCIe boards, A100 80 GB PCIe VBIOS runs and trains its HBM2e `P0` link at just **`1,512 MHz` (`NDIV 56`, `3.024 Gbps/pin`)** *(and even SXM4 only trains at `1,593 MHz` / `NDIV 59`; 40 GB SKUs train down at `1,215 MHz` / `NDIV 45`)*, whereas CMP 170HX natively trains at **`1,728 MHz` (`NDIV 64`, `3.456 Gbps/pin` — `+216 MHz` / `+14.3%` higher than A100 80 GB PCIe)**. Because RSA-3K signed `FBFALCON` ucode runs its one-time 2D IEEE-1500 `(phase × VREFDQ)` per-bit DQ deskew sweep at the VBIOS `P0` frequency—and because `gpu_unlock` raises `VHBM` *before* `GSP-RM` triggers `P8 → P0` training—170HX trains its static 2D eye at **both a `+14.3%` higher data rate (`1,728` vs. `1,512 MHz`) and the actual target `1.275–1.30 V` rail voltage**.
4. **Native Hardware HBM2e Row Remapper (`RRL`) on 170HX VBIOS:** Writing `FEAT_OVR_ROW_REMAP` (`0x00823824 ← 0x3`) in the final Booter geometry invocation alongside a top-of-FB spare-row `MMU_LOCK` (`0x001fa82c..30`, `1 MiB/FBPA` above `WPR2`) activates `GSP-RM`'s native InfoROM `RRL` hardware row remapper on `10de:20c2`.

| Configuration | `VHBM` | Boot `FBFALCON` Eye Anchor | High-Clock `CL` / Pipeline | 80 GiB Clock (`NDIV`) | Single-Card Peak / Sustained Copy BW | Software `P8` Idle |
|---|---|---|---|---|---|---|
| **Retail A100 80 GB PCIe** | `~1.25 V` | `1,512 MHz` (`3.02 Gbps`) | `CL=42 / WL=10` | `1,512 MHz` (`56`) | `1,935 GB/s` / `~1,730 GB/s` | Fixed `P0` (~42 W) |
| **Retail A100 80 GB SXM4** | `~1.25 V` | `1,593 MHz` (`3.19 Gbps`) | `CL=42 / WL=10` | `1,593 MHz` (`59`) | `2,039 GB/s` / `~1,820 GB/s` | Fixed `P0` (~45 W) |
| **CMP 170HX (Stock VBIOS + Unlock)** | `1.20 V` | `1,728 MHz` (`3.46 Gbps`) | `CL=37 / WL=10` | `1,728 MHz` (`64`) | `2,212 GB/s` / `~1,970 GB/s` | `24–26 W` (`540 MHz`) |
| **CMP 170HX (Old `CL=37` OC Wall)** | `1.20 V` | `1,728 MHz` (`3.46 Gbps`) | `CL=37 / WL=10` | `1,863–1,944 MHz` (`69–72`) | `2,385–2,488 GB/s` / `~2,180 GB/s` | `24–26 W` |
| **CMP 170HX (This Repo: `VHBM` + 3-Way `CL=46`)** | **`1.275–1.30 V`** | **`1,728 MHz` @ `1.275–1.30 V`** | **`CL=46 / WL=11` + `5/5`** | **`2,214–2,376 MHz` (`82–88`)** | **`2,834–3,041 GB/s` / `2,541–2,694 GB/s`** | **`23.8–25.6 W` (`540–594 MHz` DLL-off)** |

---

## 2. 8-GPU Fleet Progression & Measured Bandwidth (`624 GiB` Total)

Every card was qualified independently under sustained **`200 W` `Qwen4-35B-A3B` (`vLLM` + `DFlash2` speculative decoding, 16 concurrent streams, unique 1.6K–3.2K prefill prompts)** for **10 full minutes per step** with strict **`0` corrected ECC, `0` uncorrected ECC, and `0` Xids**:

| GPU | Geometry | Old `CL=37` (`1.20 V`) | A100 `CL=42` (`1.25 V`*) | Loose `CL=46` (`1.275 V`) | Loose `CL=46` (`1.30 V`) | Final Target (`VHBM` / Profile) | **Measured Copy BW (% of Peak)** |
| :-: | :-: | :-: | :-: | :-: | :-: | :--- | :--- |
| **0** | `64 GiB` *(16 FBPA)* | `69` (`1,863`) | `80` *(1.20 V)* | `84` (`2,268`) | **`85` (`2,295 MHz`)** | `1,300 mV` · Tight · `5/5` · `REF 24` | **`2,107.8 GB/s`** (`89.7%` of `2,350.1`) |
| **1** | `80 GiB` *(20 FBPA)* | `69` (`1,863`) | `83` (`2,241`) | **`82` (`2,214`)** | `82` (`2,214 MHz`) | `1,275 mV` · Tight · `5/5` · `REF 24` | **`2,541.1 GB/s`** (`89.7%` of `2,833.9`) |
| **2** | `80 GiB` *(20 FBPA)* | `71` (`1,917`) | `80` (`2,160`) | `81` (`2,187`) | **`83` (`2,241 MHz`)** | `1,300 mV` · Loose · `8/8` · `REF 6` | **`2,559.5 GB/s`** (`89.2%` of `2,868.5`) |
| **3** | `80 GiB` *(20 FBPA)* | `69` (`1,863`) | `84` (`2,268`) | **`85` (`2,295`)** | `85` (`2,295 MHz`) | `1,275 mV` · Tight · `5/5` · `REF 24` | **`2,625.0 GB/s`** (`89.4%` of `2,937.6`) |
| **4** | `80 GiB` *(20 FBPA)* | `70` (`1,890`) | `86` (`2,322`) | **`87` (`2,349`)** | `87` (`2,349 MHz`) | `1,275 mV` · Tight · `5/5` · `REF 24` | **`2,678.1 GB/s`** (`89.1%` of `3,006.7`) |
| **5** | `80 GiB` *(20 FBPA)* | `72` (`1,944`) | `86` (`2,322`) | **`87` (`2,349`)** | `87` (`2,349 MHz`) | `1,275 mV` · Tight · `5/5` · `REF 24` | **`2,677.3 GB/s`** (`89.0%` of `3,006.7`) |
| **6** | `80 GiB` *(20 FBPA)* | `71` (`1,917`) | `83` (`2,241`) | `84` (`2,268`) | **`86` (`2,322 MHz`)** | `1,300 mV` · Loose · `8/8` · `REF 6` | **`2,644.7 GB/s`** (`89.0%` of `2,972.2`) |
| **7** | `80 GiB` *(20 FBPA)* | `72` (`1,944`) | `85` (`2,295`) | **`88` (`2,376`)** | `88` (`2,376 MHz`)* | `1,275 mV` · Loose · `8/8` · `REF 6` | **`2,693.6 GB/s`** (`88.6%` of `3,041.3`) |
| **Sum** | **`624 GiB` *(156 FBPA)*** | `1,897 MHz` avg | `2,238 MHz` avg | `2,288 MHz` avg | **`2,305 MHz` avg** | Hybrid `1.275 / 1.30 V` | **`20,527.1 GB/s` (`20.53 TB/s` real / `23.02 TB/s` pk)** |

*\*Note on dynamic power-pooling (`280–300 W` boost): `GPU 7` passes 10-minute `200 W` real-load qualification at `NDIV 88` (`2,376 MHz`, `3.04 TB/s` peak / `2,693.6 GB/s` Copy), and is parked 1 notch lower at `NDIV 87` (`2,349 MHz`, `3.01 TB/s` peak / `~2,678 GB/s` Copy) when `gpu-power-pool` lends `280+ W` boost headroom.*

### 2.1. Real-World LLM Decode Scaling Matrix (`Qwen4-35B-A3B-W4A16-FP8PLE`, Single 80 GiB Card @ `280 W`)

To isolate real inference gains without prefill-cache misses or power-cap throttling, we benchmarked **`Qwen4-35B-A3B` (`W4A16-FP8PLE`, `fp8` KV cache, `vLLM`, greedy `temperature=0`)** across all six HBM2e clock/timing milestones on the exact same physical 80 GiB CMP 170HX (`GPU 4`, live `250 µs` `FB_STOP` frequency transitions without restarting `vLLM`):

#### A. Pure Autoregressive Decode (`tok/s`, Speculative Decoding Disabled — Zero Draft-Acceptance Jitter)

| HBM2e Milestone | `NDIV` | Clock (`Peak BW`) | **`Batch = 1`** (`tok/s`) | **`Batch = 8`** (`tok/s`) | **`Batch = 32`** (`tok/s`) | Gain vs. A100 PCIe (`B=1` / `B=8` / `B=32`) | Gain vs. Stock 170HX (`B=1` / `B=8` / `B=32`) |
|---|:-:|:---|---:|---:|---:|:---|:---|
| **A100 80 GB PCIe Clock** *(CL=42)* | `56` | `1,512 MHz` (`1.94 TB/s`) | `167.4` | `967.6` | `2,648.2` | baseline | `-6.5%` / `-6.1%` / `-5.7%` |
| **A100 80 GB SXM4 Clock** *(CL=42)* | `59` | `1,593 MHz` (`2.04 TB/s`) | `170.4` | `1,014.0` | `2,429.7`* | `+1.8%` / `+4.8%` / — | `-4.8%` / `-1.6%` / — |
| **CMP 170HX Stock VBIOS** *(CL=37)* | `64` | `1,728 MHz` (`2.21 TB/s`) | `179.0` | `1,030.7` | `2,809.6` | `+6.9%` / `+6.5%` / `+6.1%` | baseline |
| **Old `1.20 V` `CL=37` OC Wall** | `70` | `1,890 MHz` (`2.42 TB/s`) | `187.8` | `1,096.3` | `2,930.8` | `+12.2%` / `+13.3%` / `+10.7%` | `+4.9%` / `+6.4%` / `+4.3%` |
| **`1.25 V` + 3-Way A100 `CL=42`** *(`8/8`, `REF=6`)* | `86` | `2,322 MHz` (`2.97 TB/s`) | `203.7` | `1,182.2` | `3,089.4` | `+21.7%` / `+22.2%` / `+16.7%` | `+13.8%` / `+14.7%` / `+10.0%` |
| **`1.275 V` + Tight `CL=46` + `FAW=24` + `5/5` + `REF=24`** | **`87`** | **`2,349 MHz` (`3.01 TB/s`)** | **`205.6`** | **`1,185.0`** | **`3,169.9`** | **`+22.8%` / `+22.5%` / `+19.7%`** | **`+14.9%` / `+15.0%` / `+12.8%`** |

*\*(`B=32` at `NDIV 59` crossed a vLLM scheduler chunk boundary during warmup transition; `B=1` and `B=8` reflect pure memory-bandwidth scaling.)*

#### B. With `DFlash2` Speculative Decoding Enabled (`num_speculative_tokens = 7`)

| HBM2e Milestone | `NDIV` | Clock (`Peak BW`) | **`Batch = 1`** (`tok/s`) | **`Batch = 4`** (`tok/s`) | **`Batch = 16`** (`tok/s`) |
|---|:-:|:---|---:|---:|---:|
| **A100 80 GB PCIe Clock** | `56` | `1,512 MHz` (`1.94 TB/s`) | `515.7` | `1,294.5` | `2,917.4` |
| **A100 80 GB SXM4 Clock** | `59` | `1,593 MHz` (`2.04 TB/s`) | `563.1` | `1,380.1` | `2,931.9` |
| **CMP 170HX Stock VBIOS** | `64` | `1,728 MHz` (`2.21 TB/s`) | `577.4` | `1,570.7` | `2,951.0` |
| **Unlocked `VHBM` + 3-Way `CL=42..46` Peak** | **`86–87`** | **`2,322–2,349 MHz` (`3.01 TB/s`)** | **`639.7` (`+24.0%`)** | **`1,577.1` (`+21.8%`)** | **`3,330.9` (`+14.2%`)** |

#### C. Fixed `200 W`-Capped 10-Minute Mixed Prefill+Decode Validation (`conc=16`, Unique 1.6K–3.2K Prefills) — Efficiency Impact of Tightening Timings (`5/5 + FAW=24 + REFRESH=24`)

Even under a strict **`200 W` total board power cap** (where HBM2e and 124–128 SMs share a fixed 200 W envelope across heavy prefill + speculative decode), tightening row timings (`RC 95→82`), DQ bus turnaround (`8/8 → 5/5`), `tFAW=24`, and `REFRESH 6 → 24` lowers HBM refresh power while cutting bank/turnaround stalls—delivering **`+24.5` to `+40.7 tok/s` extra per card at the exact same `NDIV` and `199 W` draw**:

| Card | `NDIV` (`Clock`) | Loose `CL=46` (`8/8`, `REF=6`) @ `200 W` | **Tight `CL=46` (`5/5`, `FAW=24`, `REF=24`) @ `200 W`** | Same-Clock Timing Efficiency Gain |
| :-: | :--- | ---: | ---: | :--- |
| **GPU 0** *(64 GiB)* | `85` (`2,295 MHz`) | `1,121.0 tok/s` *(198.3 W)* | **`1,131.0 tok/s`** *(198.5 W)* | **`+10.0 tok/s`** (`0/0` ECC, 10m) |
| **GPU 1** *(80 GiB)* | `82` (`2,214 MHz`) | `1,098.4 tok/s` *(R1 base)* | **`1,148.8 tok/s`** *(198.5 W)* | **`+50.4 tok/s`** (`0/0` ECC, 10m) |
| **GPU 3** *(80 GiB)* | `85` (`2,295 MHz`) | `1,132.0 tok/s` *(198.2 W)* | **`1,156.5 tok/s`** *(199.0 W)* | **`+24.5 tok/s`** (`0/0` ECC, 10m) |
| **GPU 4** *(80 GiB)* | `87` (`2,349 MHz`) | `1,111.4 tok/s` *(198.2 W)* | **`1,149.9 tok/s`** *(199.0 W)* | **`+38.5 tok/s`** (`0/0` ECC, 10m) |
| **GPU 5** *(80 GiB)* | `87` (`2,349 MHz`) | `1,109.8 tok/s` *(198.7 W)* | **`1,150.5 tok/s`** *(198.8 W)* | **`+40.7 tok/s`** (`0/0` ECC, 10m) |

### Voltage Scaling Breakdown (`1,250 mV → 1,275 mV → 1,300 mV` @ `200 W`)
- **`1,200 → 1,250 mV` + 3-Way A100 `CL=42..46`:** Biggest single jump (`+10` to `+16 NDIV` / `+270` to `+432 MHz` across every card), proving stock 170HX was simultaneously voltage-starved (`1.20 V`) and CAS-latency-bound (`CL=37`).
- **`1,250 → 1,275 mV` (`+8 NDIV` fleet-wide, `+216 MHz` aggregate):** Unlocked top-bin silicon (`GPUs 4, 5, 7`) to `2,349–2,376 MHz` (`3.04 TB/s` peak on GPU 7) and solidified `200 W` stability across the middle bins.
- **`1,275 → 1,300 mV` (`+5 NDIV` concentrated on `GPUs 0, 2, 6`):** The 5 timing/eye-limited cards (`1, 3, 4, 5, 7`) gained `+0 NDIV` (and are kept at `1,275 mV` via `hbm_vdd_overrides`), whereas the 3 voltage-limited stacks (`GPUs 0, 2, 6`) jumped `+1, +2, +2 NDIV`—lifting the slowest 80 GiB card (`GPU 2`) from `81 → 83` (`2,187 → 2,241 MHz`), directly raising synchronized Tensor-Parallel / Expert-Parallel throughput.

---

## 3. Pre-Driver `VHBM` (`HBMVDD`) Control via `MP2888B` (`Port-2 I2C @ 0x26`)

Disassembling the unencrypted PMGR Falcon image inside CMP 170HX VBIOS `92.00.6D.00.0A` (`0x3d6ef..0x3d8e0`, `DMEM @ 0x42693`) revealed the exact MPS **`MP2888B`** digital controller protocol governing `HBMVDD`:

```mermaid
sequenceDiagram
    participant GU as gpu_unlock (initramfs, pre-nvidia.ko)
    participant Booter as SEC2 / Booter Payload
    participant PMGR as BAR0 NV_PMGR_I2C_OVERRIDE(2) (0x0000d054)
    participant VRM as MP2888B @ Port-2 0x26 (HBMVDD)
    participant GSP as nvidia.ko (GSP-RM + FBFALCON)

    GU->>Booter: Open PMGR_I2C2_PLM (0x0000d7a8 / 0x0000d7d8 <- 0xffffffff)
    Booter-->>GU: Booter halted, Port-2 host write enabled (zero GSP/PMU contention)
    GU->>PMGR: Bit-bang SMBus read IC_DEVICE_ID (0xAD)==0x01F4, R46 (0x46)==0x1224
    GU->>VRM: Write MFR_USER_PWD (0xF2) <- 0x7B34
    VRM-->>GU: Check STATUS_CML (0x7E) & 0x08 (PWD_MATCH; may stay 0 if latched across warm/EN reset)
    GU->>VRM: Smooth 2-LSB (12.5 mV) ramp on VOUT_COMMAND (0x21) from READ_VOUT (0x8B) (strobes DAC latch even if PWD_MATCH==0!)
    VRM-->>GU: Verify live READ_VOUT (0x8B) tracks target / latched VOUT_COMMAND within [-20, +25] mV
    GU->>PMGR: Release I2C override pads back to PMGR HW master (hbm_vrm_relock=0)
    GU->>GU: Apply 3-way A100 CL=42 pre-scrub + 64/80 GiB NISO ECC scrub
    GU->>GSP: Hand over device -> GSP-RM runs 1,728 MHz FBFALCON training AT verified VHBM!
```

### Critical `MP2888B` Hardware Rules Discovered
1. **Never Bit-Bang `0x0000d054` While `nvidia.ko` Is Loaded:** Once `GSP-RM` / `PMU` starts polling board telemetry over Port-2 I2C, host bit-banging collides mid-byte with PMU SMBus transactions. Performing the ramp inside `gpu_unlock` (`kernel/hbm_vrm.c`) right before NISO scrub guarantees **zero bus contention**.
2. **PMBus Scaling (`6.25 mV / LSB`):**
   - `0x00C0` = `1,200.00 mV` (stock 170HX VBOOT)
   - `0x00C8` = `1,250.00 mV`
   - `0x00CC` = `1,275.00 mV`
   - `0x00D0` = `1,300.00 mV` *(well inside JEDEC HBM2e `1.32 V` absolute max; water-cooled HBM stays `25–57 °C` and MP2888B VRM stays `26–34 °C` at `200 W`)*
3. **The `0x69AD` Wrong-Password Lockout Trap (`hbm_vrm_relock=0`):**
   - VBIOS Falcon (`func_9649` @ `IMEM+0x9649`) writes `0x69AD` to `MFR_USER_PWD (0xF2)` after its own init. On `MP2888B`, `0x69AD` is intentionally a *non-matching* password that clears `PWD_MATCH` (`0x7E & 0x08`) **and latches a wrong-password security lockout** ignoring subsequent `0x7B34` unlocks until a full `12 V` cold Power-On Reset drains `VCC` below UVLO.
   - Leaving `hbm_vrm_relock=0` avoids latching the controller from Linux. *(During a warm `PERST#` reboot after an unlocked session, VBIOS POST itself executes `func_9649` and sends `0x69AD`—preserving the already-programmed `VOUT_COMMAND` across warm reboots while requiring a `12 V` cold POR if changing to a different VID code later.)*
4. **Multi-PSU / Host-Reset `EN` Glitch (`VBOOT = 1,201 mV` vs. Cached `VOUT_CMD = 0x00D0`) & DAC Re-Latch Recovery Without Cold POR:**
   - On multi-PSU rigs (e.g., host ATX + PSU-1 feeding GPUs 0–3 while auxiliary PSU-2 feeds GPUs 4–7, or across an unclean host reset button cycle where `12 V` standby/bulk capacitance keeps `MP2888B` digital SRAM alive), `MP2888B`'s **`EN` pin can toggle LOW → HIGH without a `12 V` UVLO reset**.
   - Across that `EN` toggle, `MP2888B` digital SRAM **retains** both `VOUT_COMMAND` (`0x21 = 0x00D0` = `1,300 mV`) **and** the `0x69AD` security latch (`PWD_MATCH == 0`, `MFR_WRITE_PROTECT` `0x13 = 0x63`), **while its analog output reference DAC soft-starts back to `VBOOT = 1,200 mV` (`READ_VOUT = 1,200–1,201 mV`)**!
   - **Crucial Silicon Finding:** If pre-driver code aborts when `0x7B34` fails to set `PWD_MATCH == 1` (or checks only `VOUT_COMMAND == target_code`), those cards silently boot at `1,201 mV` (`FBFALCON` trains at `1.20 V` and high-`NDIV` HBM clocks lose `100 mV` of headroom). Pre-driver testing proved that **even while `PWD_MATCH == 0` blocks changing `VOUT_COMMAND` to a *different* VID code, issuing the `VOUT_COMMAND` (`0x21`) SMBus write ramp (`0x00C2 → ... → 0x00D0`) still strobes `MP2888B`'s internal DAC reference latch**, immediately restoring live `READ_VOUT` from `1,201 mV` → `1,300–1,301 mV` with zero physical PSU power cycle!
   - Accordingly, [`kernel/hbm_vrm.c`](kernel/hbm_vrm.c):
     1. Requires **both** `VOUT_COMMAND == target_code` **and** live `READ_VOUT (0x8B)` within `[-20, +25] mV` before early-returning.
     2. Anchors its `12.5 mV`/step (`2-LSB`) ramp from live `READ_VOUT (0x8B)` rather than cached `VOUT_COMMAND (0x21)`.
     3. **Continues through the `VOUT_COMMAND (0x21)` ramp even when `PWD_MATCH == 0`** so any `EN`-reset `VBOOT` fallback is automatically re-latched back onto the DAC pre-driver before `GSP-RM` and `FBFALCON` run `1,728 MHz` link training.

---

## 4. Full 3-Way A100 Strap-7 Port, `CL=46 / WL=11`, and Software `P8` Idle

Diffing every Strap-7 register between `uploaded-a100.rom` and `src_6D_from05.rom` showed why changing `FBPA_CONFIG1` (`0x009a0294`) alone immediately corrupts memory: **CAS Read/Write Latency on GA100 is a 3-way contract across the HBM2e stack, the FBPA scheduler, and the FBIO read-capture PHY**.

### 4.1. Exact Strap-7 Register Map (`170HX` Stock vs. `A100` Stock vs. `Tight CL=46`)

| Register | Address | `170HX` Stock (`CL=37`) | `A100` Stock (`CL=42`) | **Tight `CL=46` (`5/5`)** | Decoded Role |
|---|---|---|---|---|---|
| `FBPA_CONFIG0` | `0x009a0290` | `0x18569143` | `0x1b62f24c` | **`0x1d6b2252`** | `RP=29, RAS=53, RFC=802, RC=82` (`ceil(A100 × 85/80)`) |
| `FBPA_CONFIG1` | `0x009a0294` | `0x3926c525` | `0x3957c52a` | **`0x397845ae`** | `CL=46, WL=11, RD_RCD=33, WR_RCD=23` |
| `FBPA_CONFIG2` | `0x009a0298` | `0x88190911` | `0x881c0a11` | **`0x551e0b11`** | `R2W=5, W2R=5, WR=30, CDLR=11` *(or `8/8` on razor-edge bins)* |
| `FBPA_CONFIG3` | `0x009a029c` | `0x24002d6b` | `0x240031ad` | **`0x240031ad`** | `CCDS=2, CCDL=4, FAW=24` |
| `FBPA_CONFIG4` | `0x009a02a0` | `RRD=5, REF=6` | `RRD=6, REF=6` | **`RRD=7, REF=24`** | `tRRD=7`, `tREFI` `4×` loosened (`+2.2%` GEMV4 efficiency) |
| `FBPA_EXT_3E4` | `0x009a03e4` | `0x00000005` | `0x00000006` | **`0x00000007`** | Companion `RRD` scheduler shadow |
| `FBPA_RD_PIPE` | `0x009a0248` | `0x0a2c7444` | `0x0a347444` | **`0x0a347444`** | FBPA↔FBIO read-return pipeline depth |
| `FBPA_RD_TURN` | `0x009a0250` | `0x0bb800b1` | `0x0bb800d1` | **`0x0bb800d1`** | Read-return strobe turnaround window |
| `FBPA_DQS_GATE`| `0x009a0254` | `0x02baff4e` | `0x0322ff51` | **`0x0322ff51`** | FBIO `RDQS` capture gate delay |
| `FBPA_MRS1` | `0x009a0330` | `0x00100099` | `0x0010009c` | **`0x0010009e`** | HBM2e `MR1`: DLL ON (`bit 7=1`), `WR=30` *(Idle: `0x00100019` DLL OFF)* |
| `FBPA_MRS2` | `0x009a0334` | `0x00200019` | `0x00200041` | **`0x00200062`** | HBM2e `MR2`: `((CL - 34) << 3) \| (WL - 9)` → `CL=46, WL=11` |
| `FBPA_MRS3` | `0x009a0338` | `0x003000eb` | `0x003000f1` | **`0x003000f5`** | HBM2e `MR3`: `0x003000C0 \| (RAS & 0x3F)` → `RAS=53` |

### 4.2. Hard GA100 Silicon Ceilings & Software `P8` (`540 MHz`) Fixes
- **`HBMPLL` VCO Lock Ceiling (`NDIV 91 = 2,457 MHz`):** `NDIV 92` fails PLL lock (`0x903c90 & 0x20`). `GPU 7` at `NDIV 88` (`2,376 MHz`) runs just **3 notches (`81 MHz`) below GA100's physical PLL VCO ceiling**.
- **In-Stack `CL` Ceiling (`CL=46 / WL=11`):** `CL=48 / WL=12` overflows the FBPA/GSP read-return credit window (`Xid 119`).
- **DQ Bus Turnaround Floor (`W2R_BUS / R2W_BUS = 5/5`):** Sweeping `8/8 → 7/7 → 6/6 → 5/5 → 4/4` under random 512 B mixed Read/Write traffic showed `0` ECC from `8/8` down to **`5/5`** (`+2.1%` random-512 B throughput), while `4/4` triggers immediate DQ drive collisions.
- **Software `P8` Idle (`NDIV 20–22 = 540–594 MHz`, `23.8–25.6 W`) at `1.275–1.30 V`:**
  1. **Turn off the HBM2e in-stack DLL (`MRS1 = 0x00100019`, clearing `MR1[7]`)** when dropping below `NDIV 60` (`1,620 MHz`), matching JEDEC HBM2e low-frequency DLL-off mode.
  2. **Never pulse `DDLL_CAL` (`0x009a11dc | 0x40`) at `540 MHz`:** At `1.275–1.30 V`, buffer propagation speeds up, so a `1.852 ns` (`540 MHz`) clock period overflows the delay-line tap counter if `DDLL_CAL` is triggered at `P8`. Switch `CL=46 → CL=37` while still at `P0` without pulsing `DDLL_CAL`, then drop `HBMPLL` to `NDIV 20–22` and `REFRESH 384`.

---

## 5. Evaluation: Why CMP 170HX VBIOS (`1,728 MHz` Boot Training) Beats A100 80 GB PCIe VBIOS (`1,512 MHz`) Once `VHBM` & Timings Are Solved

A key hypothesis emerged during testing:
> *CMP 170HX natively trains its HBM2e bus at **`1,728 MHz` (`NDIV 64`)** on boot, whereas **A100 80 GB PCIe VBIOS** (its direct PCIe counterpart) trains way down at **`1,512 MHz` (`NDIV 56`)** *(and even SXM4 is `1,593 MHz`, while 40 GB A100 is `1,215 MHz`)*. Previously, A100 80 GB VBIOS clocked higher on identical dies only because of its higher `VHBM` and `CL=42` Strap-7 timings. Now that both `VHBM` and 3-way `CL=46` timings are solved on 170HX VBIOS, should 170HX VBIOS achieve the highest ceiling?*

**Yes—this hypothesis holds up directly against GA100's two-layer PHY calibration architecture:**

### 5.1. GA100's Split PHY Calibration (`FBFALCON` 2D Sweep vs. Live `DDLL_CAL`)
1. **What `DDLL_CAL` (`0x009a11dc`) re-trains live at `2,214–2,376 MHz`:** Whenever `hbm_mclk_fb` locks a new `HBMPLL` frequency, pulsing `DDLL_CAL` re-locks the FBIO master Digital Delay-Locked Loop to the new unit interval (`UI`), scaling fractional `RDQS`/`WDQS` strobe offsets proportionally with `1 / f`.
2. **What `FBFALCON` (`0x009a4000`) freezes at boot `P0`:** During `GSP-RM` initialization (`P8 → P0`), `GSP-RM` executes NVIDIA's RSA-3072 Heavy-Secure (`HS`) signed `FBFALCON` ucode. Using the VBIOS `M+37` 107-byte Memory Training Config table (**verified bit-for-bit identical between A100 80 GB and CMP 170HX VBIOS**), `FBFALCON` performs an active 2D `(phase × VREFDQ/VREFCA)` IEEE-1500 pattern sweep across all 1,024 DQ pins per stack to solve **per-bit DQ deskew trims** and **optimal receiver `VREFDQ`**. Because both the `P0` clock table and `FBFALCON` ucode live inside the RSA-3K signed VBIOS envelope (and post-boot `FBFALCON` registers are Level-2/3 HS-PLM locked), this 2D per-bit trim pass runs only once at the VBIOS `P0` clock.

### 5.2. Two Compounding Physical Advantages on Unlocked 170HX VBIOS (`1,728 MHz` vs. `1,512 MHz`)
1. **Much Smaller Frequency Extrapolation Gap (`+35.9–37.5%` vs. `+55.4–57.1%` on A100 80 GB PCIe):**
   - **A100 80 GB PCIe VBIOS (`1,512 MHz`, `3.024 Gbps/pin`, `UI = 330.7 ps`) → `2,349–2,376 MHz` (`UI = 210.4–212.9 ps`):** **`+55.4%` to `+57.1%` (`+837` to `+864 MHz`)** extrapolation beyond the trained eye! *(Even A100 SXM4 at `1,593 MHz` must extrapolate `+47.5–49.2%` / `+756–783 MHz`.)*
   - **CMP 170HX VBIOS (`1,728 MHz`, `3.456 Gbps/pin`, `UI = 289.4 ps`) → `2,349–2,376 MHz` (`UI = 210.4–212.9 ps`):** Only **`+35.9%` to `+37.5%` (`+621` to `+648 MHz`)** extrapolation beyond the trained eye—cutting the untrained frequency jump by **`216 MHz` (`25%` less extrapolation distance)** compared to A100 80 GB PCIe!
   Even across ~1–2 mm CoWoS silicon interposer microbumps (where trace dispersion is far smaller than GDDR6X FR4), **inter-symbol interference (ISI), simultaneous switching noise (SSN) on `HBMVDDQ`, and optimal CMOS slicer `VREFDQ`** vary monotonically with data rate. Anchoring per-bit deskew and `VREFDQ` at **`3.456 Gbps` (`1,728 MHz`)** instead of **`3.024 Gbps` (`1,512 MHz`)** centers the static eye substantially closer to our `4.50–4.75 Gbps` (`2,250–2,376 MHz`) operating regime.
2. **2D Eye Training Executes *At Target `1.275–1.30 V` `VHBM`*:**
   - Because `gpu_unlock` ramps `MP2888B` (`0x26`) in `initramfs` **before** `nvidia.ko` loads `GSP-RM`, `FBFALCON`'s `1,728 MHz` 2D `(phase × VREFDQ)` sweep runs with `HBMVDD` **already at `1,275–1,300 mV`**—matching the exact CMOS output swing and slew rate used at `2,214–2,376 MHz` (whereas stock A100 VBIOS trains at its fixed VBIOS rail voltage and caps `CL` at `42`, four cycles tighter than our post-GSP `CL=46`).
3. **Caveat Checked (Why Booting `1,728 MHz` at `CL=37` Does Not Hurt `CL=46` Analog Eye Centering):**
   - During `GSP-RM`'s `P0` init, `FBFALCON` trains `1,728 MHz` at `CL=37` before `hbm_mclk_fb` transitions to `CL=46` + A100 `0x248/0x250/0x254`. Because `CL` and `0x248/0x250/0x254` are synchronous **integer-cycle** FIFO/gate counters while `FBFALCON`'s per-bit DQ deskew and `VREFDQ` calibrate **sub-UI analog** pin skew and voltage threshold, shifting integer `CL` later via `AUTO_MRS` + `DDLL_CAL` preserves the `3.456 Gbps @ 1.275–1.30 V` analog eye center intact.

### 5.3. Empirical Verification on Fully Flashed A100 80 GB PCIe VBIOS (`10de:20b5`, `92.00.A0.00.03`) Modded CMP 170HX

We also validated this stack on a 4× **modded CMP 170HX fully flashed to A100 80 GB PCIe (`10de:20b5`, SubSys `10de:1533`, VBIOS `92.00.A0.00.03`, `81,920 MiB` / `20 FBPAs`)** by opening only the HBM/I2C PLMs (`0x9a0148`, `0x9a0168`, `0x9a3c7c`, `0xd7a8/d7d8`) via SEC2 Booter prior to GSP-RM boot (no geometry/SM overrides):

- **Pre-GSP `MP2888B` (`Port-2 @ 0x26`):** All 4 cards matched `IC_DEVICE_ID=0x01F4`, `R46=0x1224`, `VMAX=0x00F8`, booting with `VOUT_COMMAND=0x00C8 (1,250 mV)` but live `READ_VOUT=1,200–1,201 mV` (`STATUS_CML=0x00`). Sending `0x7B34` unlocked all 4 cards cleanly (`CML 0x00 → 0x08`) and ramped `READ_VOUT` to **`1,274–1,275 mV`** (`0x00CC`).
- **Per-Card `CL=46` Scaling (`Tight 5/5 + FAW=24 + REF=24`):**
  - Stock (`NDIV 56`, `1,512 MHz`, `CL=39`, `REF=6`, `1,201 mV`): **`1,670–1,673 GB/s`** Copy (`6.69 TB/s` 4-card aggregate).
  - Pre-voltage GPU 0 (`1,201 mV` + Tight `CL=46`): clean up to `NDIV 80` (`2,160 MHz`, `2,479.4 GB/s`, `+48.2%`; wall at `NDIV 82`).
  - At **`1,275 mV` + Tight `CL=46`**: GPUs 0/2/3 passed 8 s stress cleanly up to **`NDIV 82` (`2,214 MHz`, `2,531–2,537 GB/s`, `+51.5%`)** (wall at `84`) and GPU 1 up to **`NDIV 84` (`2,268 MHz`, `2,585.7 GB/s`, `+54.6%`)** (wall at `85`).
  - **Fleet-Wide Validation (`NDIV 81 = 2,187 MHz`, `1,275 mV`, Tight `CL=46`):** **`2,500–2,505 GB/s`** per card (**`10.01 TB/s` 4-card sustained Copy, `+49.6%`**), passing 60 s simultaneous 4-card `47.3 GiB/card` (`189.3 GiB` total, `~385 TB` traffic) stress with **`0/0` ECC** and **`0` Xids** (HBM `60–65 °C`), followed by live 4-card TP4+EP4 vLLM inference with `0/0` ECC.
- **Physics Cross-Check:** The `20b5` (`1,512 MHz` boot-trained) fleet ceiling (`NDIV 82–84` at `1.275 V`) sits ~3–4 notches below the `20c2` (`1,728 MHz` boot-trained) top bins (`NDIV 85–88`), directly corroborating Section 5.2 while still unlocking ~`+50%` real HBM2e bandwidth on already-flashed `20b5` cards.

---

## 6. Unlocking & Maintaining Hardware HBM2e Row Remapper (`RRL`) on 170HX VBIOS

On retail A100, uncorrectable HBM2e row faults are retired in hardware via the InfoROM **`RRL` (Row Remap List)** object and spare HBM rows. On stock CMP 170HX (`10de:20c2`), `GSP-RM` skips loading `RRL` even after ECC is enabled because `FEAT_READOUT_2` bit `0` reads `0` and no spare-row slice is locked at the top of framebuffer memory.

Enabling full hardware row remapping on `92.00.6D.00.0A` requires three pieces (see [`kernel/gpu_unlock_integration.md`](kernel/gpu_unlock_integration.md)):

### 6.1. Step 1 — Provision `EEN` / `ECC` in InfoROM (Offline, Driver Unloaded)
CMP 170HX InfoROMs already contain a factory `RRL` object (`RRL\x01\x00\x70\x1c\x01`, `7,280` bytes), while `EEN` and `ECC` must be provisioned once using `gpu-unlock/tools/patch_inforom.py --enable-ecc` with `nvidia.ko` unloaded.

### 6.2. Step 2 — Enable `FEAT_OVR_ROW_REMAP` (`0x00823824 ← 0x3`) in the Final Booter Launch
After `ga100_privileged` opens `GU_FEAT2_PLM_OFFSET` (`0x00823814 ← 0xffffffff`), write:
```c
/* FEAT_OVR_ROW_REMAP: bit 1 = override_enable, bit 0 = row_remapper_enabled */
GU_OPTIONAL(0x00823824u, 0x00000003u)
```
> [!IMPORTANT]
> **Must Ride the Final Booter Geometry Invocation (`0xdead5ec1` Guard)**
> Activating `0x00823824 = 0x3` changes every live FBPA's `CSTATUS_RAMAMOUNT` from `4096 MiB` (`0x1000`) to **`4095 MiB` (`0xfff`)**, reserving `1 MiB` per FBPA for spare-row remapping. No subsequent Booter launch may follow a memory-layout change (a second launch fails SEC2 WPR range validation with `0xdead5ec1`), so `0x00823824` must be placed in the **final** Booter payload slot alongside `FBPA_CFG1` / `LOCAL_MEMORY_RANGE`.

### 6.3. Step 3 — Reserve the Spare-Row `MMU_LOCK` Slice Above `WPR2` (`0x001fa82c` / `0x001fa830`)
With `CSTATUS_RAMAMOUNT = 4095 MiB/FBPA` while `LOCAL_MEMORY_RANGE` keeps the round capacity (`80 GiB` = `0x28b`, `64 GiB` = `0x20b`), `MMU_LOCK` (`NV_PFB_PRI_MMU_LOCK_ADDR_LO/HI`) must lock `[usable_mb, top_mb)` across `gpu_unlock` handover just like A100 VBIOS:
- **80 GiB (`10 FBP` / `20 FBPA`):** `usable = 20 × 4,095 = 81,900 MiB`, `top = 81,920 MiB` (`20 MiB` spare slice) → `LO = 0x13fec000`, `HI = 0x13fffff0`
- **64 GiB (`8 FBP` / `16 FBPA`):** `usable = 16 × 4,095 = 65,520 MiB`, `top = 65,536 MiB` (`16 MiB` spare slice) → `LO = 0x0ffec000`, `HI = 0x0ffffff0`

Boot with `gpu_unlock.row_remap=all` on the kernel command line and verify via `nvidia-smi -q -d ROW_REMAPPER`:
```text
    Remapped Rows
        Correctable Error                              : 4
        Uncorrectable Error                            : 48
        Pending                                        : No
        Remapping Failure Occurred                     : No
        Bank Remap Availability Histogram
            Max                                        : 593 bank(s)
            High                                       : 46 bank(s)
            Partial                                    : 1 bank(s)
```

### 6.4. Step 4 — Cleaning Overclock-Induced `RRL` Pollution (`tools/clean_rrl_inforom.py`)
Aggressive HBM overclock sweeps that trigger transient `Xid 94` uncorrectable ECC events while finding per-card NDIV walls will record spurious remap entries into the InfoROM `RRL` table (consuming spare bank slots or tripping `Remapping Failure Occurred: Yes` once a bank's spare rows fill). Once final `0/0` ECC operating points are locked in, boot once with `nvidia*` blacklisted and run [`tools/clean_rrl_inforom.py`](tools/clean_rrl_inforom.py) to seal-backup each card's InfoROM, zero OC-polluted `RRL` payloads (while optionally preserving any card with known genuine factory remaps via `--preserve-serials`), flash, and verify byte-exact SPI readback.

---

## 7. Repository Layout

```text
cmp170hx-hbm-vhbm-timings-remapper/
├── README.md                           # Full engineering write-up, physics evaluation & 8-GPU benchmarks
├── LICENSE                             # GPL-2.0-only (kernel/tools) + CC0-1.0 (documentation)
├── kernel/
│   ├── hbm_vrm.h                       # Pre-driver HBMVDD & A100 Strap-7 hook header
│   ├── hbm_vrm.c                       # Pre-driver MP2888B (0x26) I2C unlock/ramp + 3-way A100 CL=42 pre-scrub
│   └── gpu_unlock_integration.md       # Exact registers.h / recipes.c / unlock.c hooks incl. Row Remapper
└── tools/
    ├── hbm_mclk_fb.c                   # Live FB-stopped HBMPLL + 3-way CL=37 (DLL-off P8) <-> CL=46 (P0) switcher
    └── clean_rrl_inforom.py            # Offline InfoROM RRL backup, OC-pollution wipe & readback verifier
```

## Credits & References
- [`Zagitta/gpu-unlock`](https://github.com/Zagitta/gpu-unlock) (`3.0.0`) — Pre-driver Booter/PLM transaction framework, NISO ECC scrub, and `patch_inforom.py`
- `170tune` / `cmpunlocker` — GA100 `FB_STOP` `HBMPLL` switching & `CONFIG0..4` field characterization
- Companion hardware unlock write-up: [`repeaterdroid/cmp170hx-mig-nvdec-nvjpg-ofa-unlock`](https://github.com/repeaterdroid/cmp170hx-mig-nvdec-nvjpg-ofa-unlock)
