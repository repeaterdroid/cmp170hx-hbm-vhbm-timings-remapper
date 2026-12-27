# Integrating `HBMVDD` (`MP2888B`), 3-Way A100 Timings, and Hardware Row Remapper into `gpu-unlock` (`3.0.0`)

This guide shows the exact pre-driver `gpu_unlock` (`3.0.0`) kernel module hooks required on **GA100 CMP 170HX (`10de:20c2`, VBIOS `92.00.6D.00.0A`)** to enable:

1. **Pre-Driver `HBMVDD` (`MP2888B @ Port-2 0x26`)** + **3-Way A100 Strap-7 `CL=42` Pre-Scrub Timings** (`hbm_vrm.c` / `hbm_vrm.h`)
2. **Hardware HBM2e Row Remapper (`FEAT_OVR_ROW_REMAP` `0x00823824` + Spare-Row `MMU_LOCK` `0x001fa82c..30`)**
3. **80 GiB (`10 FBP` / `20 FBPA`) `LOCAL_MEMORY_RANGE` (`0x00100ce0 = 0x28b`)** alongside 64 GiB (`8 FBP` / `16 FBPA`, `0x20b`)

---

## 1. `registers.h` — Add Port-2 PMGR I2C PLMs

Open `NV_PMGR_I2C2` Privilege Level Masks inside the Booter transaction so host BAR0 bit-banging of `NV_PMGR_I2C_OVERRIDE(2)` (`0x0000d054`) is permitted after Booter halts and strictly before `nvidia.ko` loads:

```c
#define GU_PMGR_I2C2_PLM_OFFSET       0x0000d7a8u
#define GU_PMGR_I2C2_B_PLM_OFFSET     0x0000d7d8u
```

---

## 2. `recipes.c` — Open Port-2 I2C PLMs & Inject `FEAT_OVR_ROW_REMAP`

1. In both `ga100_hbm_access[]` and `ga100_privileged[]`, append:
```c
	GU_OPTIONAL(GU_PMGR_I2C2_PLM_OFFSET, 0xffffffff),
	GU_OPTIONAL(GU_PMGR_I2C2_B_PLM_OFFSET, 0xffffffff),
```

2. Add the **Hardware Row Remapper** override and top-of-FB `MMU_LOCK` tables:
```c
/* FEAT_OVR_ROW_REMAP (0x00823824) = override_enable (bit 1) | enabled (bit 0) = 0x3.
 * GSP-RM loads the InfoROM RRL object and activates spare-row remapping only when
 * FEAT_READOUT_2 bit 0 reads 1. Runs after ga100_privileged opens GU_FEAT2_PLM_OFFSET (0x00823814).
 *
 * IMPORTANT: Because enabling row remapping changes FBPA CSTATUS_RAMAMOUNT from 4096 MiB -> 4095 MiB
 * per FBPA, no subsequent Booter launch may follow it (otherwise SEC2 fails WPR validation with
 * 0xdead5ec1). Place ga100_row_remap in the final Booter invocation alongside the geometry suffix!
 */
static const struct gu_reg_write ga100_row_remap[] = {
	GU_OPTIONAL(0x00823824u, 0x00000003u),
};

/* Default 80 GiB (20 FBPA) MMU_LOCK placeholder; dynamically sized per-die (64 GiB vs 80 GiB) in unlock.c:
 *   80 GiB (10 FBP / 20 FBPA): usable = 20 * 4095 = 81900 MiB -> LO = 0x13fec000, HI = 0x13fffff0 (20 MiB spare slice)
 *   64 GiB ( 8 FBP / 16 FBPA): usable = 16 * 4095 = 65520 MiB -> LO = 0x0ffec000, HI = 0x0ffffff0 (16 MiB spare slice)
 */
static const struct gu_reg_write ga100_row_remap_lock[] = {
	GU_OPTIONAL(0x001fa82cu, 0x13fec000u),
	GU_OPTIONAL(0x001fa830u, 0x13fffff0u),
};
```

---

## 3. `unlock.c` — Dynamic `row_remap_lock()`, Pre-Scrub `gu_hbm_vrm_apply()`, and Handover Preservation

1. **Module parameters:**
```c
static char *row_remap;
module_param(row_remap, charp, 0444);
MODULE_PARM_DESC(row_remap, "\"all\" or comma-separated PCI BDFs of GA100 cards to enable hardware row remapper");

static bool row_remap_override = true;
module_param(row_remap_override, bool, 0444);
MODULE_PARM_DESC(row_remap_override, "Write FEAT_OVR_ROW_REMAP <- 0x3 alongside MMU_LOCK (default: on)");
```

2. **Dynamic Spare-Row `MMU_LOCK` Calculation (64 GiB & 80 GiB Mixed Fleets):**
```c
static bool row_remap_lock(struct unlock_transaction_work *work, u32 *lo, u32 *hi)
{
	u32 fbps = 0, fbp_dis = 0, active, usable_mb, top_mb;

	if (read_bar(work, GU_MEMORY_FBP_COUNT_OFFSET, &fbps) || inaccessible(fbps) || (fbps & 0x1fu) != 12u ||
	    read_bar(work, GU_MEMORY_FBP_DISABLED_OFFSET, &fbp_dis) || inaccessible(fbp_dis))
		return false;
	active = 12u - hweight32(fbp_dis & 0xfffu);
	if (!active)
		return false;
	top_mb = active * 2u * 4096u;
	usable_mb = active * 2u * 4095u;
	*lo = usable_mb << 12;
	*hi = ((top_mb << 8) - 1u) << 4;
	return true;
}
```

3. **Invoke `gu_hbm_vrm_apply()` Right Before Full-VRAM ECC Scrub, and Keep `MMU_LOCK` Across Handover:**
   - Calling `gu_hbm_vrm_apply(work->pdev, work->bar, work->bar_len)` immediately before `unlock_transaction_scrub(work)` ensures:
     - `HBMVDD` is ramped smoothly (`12.5 mV`/step, anchored from live `READ_VOUT`) to `1,250–1,300 mV` **before** both the 64/80 GiB NISO hardware ECC scrub and `GSP-RM`'s `1,728 MHz` `FBFALCON` 2D link training.
     - **Automatic Multi-PSU / `EN`-Reset `VBOOT` (`1,200 mV`) DAC Re-Latch:** Even if a prior warm reboot ran VBIOS POST `func_9649` (`0x69AD`, latching `PWD_MATCH == 0`) and an unclean host reset toggled `MP2888B` `EN` on one PSU bank (dropping live `READ_VOUT` back to `VBOOT = 1,201 mV` while SRAM kept `VOUT_COMMAND = 0x00D0`), `hbm_vrm.c` pulses the `VOUT_COMMAND (0x21)` write ramp regardless of `PWD_MATCH`, strobing `MP2888B`'s DAC reference latch to restore live `1,300 / 1,275 mV` output without requiring a physical `12 V` cold power-off.
   - During final handover (`family->handover`), replace `GU_MMU_LOCK_ADDR_LO_OFFSET` (`0x001fa82c`) and `GU_MMU_LOCK_ADDR_HI_OFFSET` (`0x001fa830`) with `rr_lo` / `rr_hi` instead of clearing `MMU_LOCK`, so `GSP-RM` sees the spare-row reservation above `WPR2` identically to an A100 VBIOS.

4. **Add `hbm_vrm.o` to `Kbuild`** and configure `/etc/modprobe.d/gpu-unlock-hbm.conf` + kernel cmdline:
```ini
# /etc/modprobe.d/gpu-unlock-hbm.conf
options gpu_unlock hbm_vdd_mv=1275 hbm_vdd_overrides=05:1300,0c:1300,1f:1300 hbm_vrm_relock=0 hbm_a100_timings=1 hbm_a100_cl42=1
```
```text
# /etc/default/grub (GRUB_CMDLINE_LINUX_DEFAULT)
gpu_unlock.targets=all gpu_unlock.hbm_governor=0 gpu_unlock.row_remap=all
```
Rebuild DKMS and `initramfs` (`sudo update-initramfs -u -k $(uname -r)`).

---

## 4. Fully Flashed A100 80 GB PCIe VBIOS (`10de:20b5`) Modded CMP 170HX Cards

Hardware-modified CMP 170HX cards that already carry an A100 80 GB PCIe PCI ID (`10de:20b5`, SubSys `10de:1533`) and full A100 VBIOS (e.g., `92.00.A0.00.03`) boot natively with `81,920 MiB` (`20 FBPAs`) and ECC enabled, but leave all HBM PLL / FBPA / Port-2 I2C PLMs closed (`0xffffffcf` / `0x8014ffcf`) and run at `1,512 MHz` (`NDIV 56`, `CL=39`, `CONFIG0 = 0x1a5ecb48`).

To enable `MP2888B` `VHBM` control and live `hbm_mclk_fb` `CL=46` overclocking on `10de:20b5`:

1. **Register `GA100(0x20b5)`** (in `gpu-unlock` `recipes.c`, or in a `cmpunlocker` SEC2 post-bootloader hook before GSP-RM starts) and open **only the required PLMs** — **do not** apply `20c2` geometry (`FBPA_CFG1` / `LOCAL_MEMORY_RANGE`), `fb_length`, or SM-reconfig overrides since `20b5` already boots 80 GiB natively:
   - `0x001fa7cc` (`WPR_CFG_PLM` ← `0xfffff0ff`) and `0x001fa7c4` (`WPR_PLM` ← `0xffffffff`)
   - `0x009a0148` (`FBPA_CFG_PLM` ← `0xffffffff`)
   - `0x009a0168` (`FBPA_REF_PLM` ← `0xffffffff`)
   - `0x009a3c7c` (`FBPA_PLL_PLM` ← `0xffffffff`)
   - `0x0000d7a8` / `0x0000d7d8` (`PMGR_I2C2_PLM` ← `0xffffffff`)
2. **`MP2888B` Identity & Unlock Behavior on `92.00.A0.00.03`:**
   - Modded 170HX boards retain the exact same `MP2888B @ Port-2 0x26` controller (`IC_DEVICE_ID = 0x01F4`, `R46 = 0x1224`, `VMAX = 0x00F8`). `hbm_vrm.c` verifies both IDs before touching I2C, so non-MP2888B retail boards are safely skipped.
   - Observed pre-GSP state on `92.00.A0.00.03`: `VOUT_COMMAND = 0x00C8` (`1,250 mV`), live `READ_VOUT = 1,200–1,201 mV`, `STATUS_CML = 0x00`. Notably, `92.00.A0.00.03` POST does not latch the `0x69AD` wrong-password lockout, so `0x7B34` unlocks directly (`CML 0x00 → 0x08`) and ramps live `READ_VOUT` cleanly to `1,274–1,275 mV` (`VOUT_COMMAND = 0x00CC`) without a cold POR.
3. **Runtime Switching (`tools/hbm_mclk_fb.c`):**
   - `hbm_mclk_fb` auto-discovers `10de:20b5` alongside `20c2`/`2082` and switches live from stock `NDIV 56` (`1,512 MHz`, `CL=39`, `REF=6`) to `NDIV 81–84` (`2,187–2,268 MHz`, Tight `CL=46`, `REF=24`).
   - Stepping below `NDIV 60` keeps the HBM2e in-stack DLL **ON** (`MR1[7]=1`) above `NDIV 24` (`648 MHz`) so returning to intermediate clocks such as stock `NDIV 56` (`1,512 MHz`) remains safe while `NDIV 20..22` P8 idle still disables the DLL.
