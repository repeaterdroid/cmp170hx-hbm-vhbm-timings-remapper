// SPDX-License-Identifier: GPL-2.0-only
/*
 * GA100 CMP 170HX (10de:20c2 / 10de:2082) and A100-VBIOS-flashed 170HX (10de:20b5)
 * pre-driver HBMVDD (MP2888B @ Port-2 0x26) voltage configuration and optional
 * A100 80GB Strap-7 controller timings.
 *
 * Runs at the end of gpu_unlock's pre-driver transaction after Port-2 I2C
 * PLMs (0x0000d7a8 / 0x0000d7d8) are opened and SEC2/Booter have stopped,
 * strictly before nvidia.ko loads (zero GSP/PMU Port-2 I2C contention).
 *
 * VBIOS Falcon reference (92.00.6D.00.0A @ 0x3d6ef..0x3d8e0, DMEM @ 0x42693):
 *   - Slave 0x26 (8-bit 0x4C) IC_DEVICE_ID (0xAD) = 0x01F4, R46 = 0x1224
 *   - Unlock: MFR_USER_PWD (0xF2) <- 0x7B34, verify STATUS_CML (0x7E) & 0x08
 *   - Set:    VOUT_COMMAND (0x21) in 6.25 mV/LSB steps (0x00C0=1200mV, 0x00C8=1250mV, 0x00CC=1275mV, 0x00D0=1300mV)
 *   - Relock: MFR_USER_PWD (0xF2) <- 0x69AD (disabled by default: latches MP2888B security lockout until cold POR)
 */
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/string.h>
#include <linux/types.h>

#include "hbm_vrm.h"
#include "registers.h"

static DEFINE_MUTEX(hbm_vrm_lock);

static unsigned int hbm_vdd_mv = 1250;
module_param(hbm_vdd_mv, uint, 0444);
MODULE_PARM_DESC(hbm_vdd_mv,
		 "CMP 170HX default HBMVDD target voltage in mV (0 = keep VBIOS 1200 mV, range 1200..1300; default: 1250)");

static char *hbm_vdd_overrides = "";
module_param(hbm_vdd_overrides, charp, 0444);
MODULE_PARM_DESC(hbm_vdd_overrides,
		 "Optional per-PCI-bus HBMVDD overrides as comma-separated <hex_bus>:<mv> pairs (e.g. 05:1300,0c:1300,1f:1300)");

static bool hbm_vrm_relock = false;
module_param(hbm_vrm_relock, bool, 0444);
MODULE_PARM_DESC(hbm_vrm_relock,
		 "Write MP2888B 0x69AD lock key after HBMVDD update (locks out further warm-reboot changes until 12V cold POR; default: off)");

static bool hbm_a100_timings = true;
module_param(hbm_a100_timings, bool, 0444);
MODULE_PARM_DESC(hbm_a100_timings,
		 "Apply A100 80GB Strap-7 HBM2e timings on CMP 170HX (default: on)");

static bool hbm_a100_cl42 = true;
module_param(hbm_a100_cl42, bool, 0444);
MODULE_PARM_DESC(hbm_a100_cl42,
		 "Apply full 3-way A100 Strap-7 CL=42 (CONFIG1 + FBIO 0x248/250/254/3e4 + in-stack MRS1/2/3 + DDLL cal; default: on)");

#define PMGR_I2C2_OVERRIDE	0x0000d054u
#define PMGR_I2C2_PLM		0x0000d7a8u
#define PMGR_I2C2_B_PLM		0x0000d7d8u

#define PMGR_OVR_SCL_OUT	0x01u
#define PMGR_OVR_SDA_OUT	0x02u
#define PMGR_OVR_ENABLE		0x04u
#define PMGR_OVR_SCL_IN		0x10u
#define PMGR_OVR_SDA_IN		0x20u

#define HBMVDD_ADDR7		0x26u
#define MP2888_REG_VOUT_CMD	0x21u
#define MP2888_REG_VOUT_MAX	0x24u
#define MP2888_REG_CFG_R46	0x46u
#define MP2888_REG_STATUS_CML	0x7eu
#define MP2888_REG_READ_VOUT	0x8bu
#define MP2888_REG_DEVICE_ID	0xadu
#define MP2888_REG_MFR_PWD	0xf2u

#define MP2888_DEVICE_ID	0x01f4u
#define MP2888_HBM_R46		0x1224u
#define MP2888_CML_PWD_MATCH	0x08u
#define MP2888_HBM_UNLOCK_KEY	0x7b34u
#define MP2888_HBM_LOCK_KEY	0x69adu

#define HBM_VDD_MIN_MV		1200u
#define HBM_VDD_MAX_MV		1300u
#define HBM_SANITY_MIN_CODE	0x00b8u /* 1150.00 mV */
#define HBM_SANITY_MAX_CODE	0x00d8u /* 1350.00 mV */

static inline u32 i2c2_rd(void __iomem *bar)
{
	return readl(bar + PMGR_I2C2_OVERRIDE);
}

static inline void i2c2_wr(void __iomem *bar, u32 val)
{
	writel(val, bar + PMGR_I2C2_OVERRIDE);
	(void)readl(bar + PMGR_I2C2_OVERRIDE);
}

static inline void i2c2_drive(void __iomem *bar, bool scl, bool sda)
{
	u32 v = PMGR_OVR_ENABLE |
		(sda ? PMGR_OVR_SDA_OUT : 0u) |
		(scl ? PMGR_OVR_SCL_OUT : 0u);
	i2c2_wr(bar, v);
}

static bool i2c2_wait_scl_high(void __iomem *bar)
{
	unsigned int i;

	for (i = 0; i < 400; i++) {
		if (i2c2_rd(bar) & PMGR_OVR_SCL_IN)
			return true;
		udelay(5);
	}
	return false;
}

static int i2c2_claim_idle(void __iomem *bar)
{
	u32 plm_a = readl(bar + PMGR_I2C2_PLM);
	u32 plm_b = readl(bar + PMGR_I2C2_B_PLM);
	unsigned int streak = 0, tries;
	u32 claimed;

	if (!(plm_a & GU_PLM_HOST_WRITE) && !(plm_b & GU_PLM_HOST_WRITE))
		return -EPERM;

	for (tries = 0; tries < 4000; tries++) {
		u32 ovr = i2c2_rd(bar);

		if ((ovr & (PMGR_OVR_SCL_IN | PMGR_OVR_SDA_IN)) ==
		    (PMGR_OVR_SCL_IN | PMGR_OVR_SDA_IN)) {
			if (++streak >= 12)
				break;
		} else {
			streak = 0;
		}
		udelay(5);
	}
	if (streak < 12)
		return -EBUSY;

	i2c2_drive(bar, true, true);
	udelay(15);
	claimed = i2c2_rd(bar);
	if (!(claimed & PMGR_OVR_ENABLE)) {
		i2c2_wr(bar, PMGR_OVR_SDA_OUT | PMGR_OVR_SCL_OUT);
		return -EPERM;
	}
	if ((claimed & (PMGR_OVR_SCL_IN | PMGR_OVR_SDA_IN)) !=
	    (PMGR_OVR_SCL_IN | PMGR_OVR_SDA_IN)) {
		i2c2_wr(bar, PMGR_OVR_SDA_OUT | PMGR_OVR_SCL_OUT);
		return -EBUSY;
	}
	return 0;
}

static void i2c2_stop_and_release(void __iomem *bar)
{
	i2c2_drive(bar, false, false);
	udelay(5);
	i2c2_drive(bar, true, false);
	(void)i2c2_wait_scl_high(bar);
	udelay(5);
	i2c2_drive(bar, true, true);
	udelay(5);
	/* Hand Port-2 pads cleanly back to PMGR hardware I2C master */
	i2c2_wr(bar, PMGR_OVR_SDA_OUT | PMGR_OVR_SCL_OUT);
}

static bool i2c2_send_byte(void __iomem *bar, u8 byte)
{
	int bit;
	bool ack;

	for (bit = 7; bit >= 0; bit--) {
		bool sda = ((byte >> bit) & 1u) != 0;

		i2c2_drive(bar, false, sda);
		udelay(5);
		i2c2_drive(bar, true, sda);
		if (!i2c2_wait_scl_high(bar))
			return false;
		udelay(5);
		i2c2_drive(bar, false, sda);
	}
	i2c2_drive(bar, false, true);
	udelay(5);
	i2c2_drive(bar, true, true);
	if (!i2c2_wait_scl_high(bar))
		return false;
	udelay(3);
	ack = (i2c2_rd(bar) & PMGR_OVR_SDA_IN) == 0;
	udelay(2);
	i2c2_drive(bar, false, true);
	return ack;
}

static bool i2c2_recv_byte(void __iomem *bar, bool ack_master, u8 *out)
{
	u8 val = 0;
	int bit;

	for (bit = 7; bit >= 0; bit--) {
		i2c2_drive(bar, false, true);
		udelay(5);
		i2c2_drive(bar, true, true);
		if (!i2c2_wait_scl_high(bar))
			return false;
		udelay(3);
		if (i2c2_rd(bar) & PMGR_OVR_SDA_IN)
			val |= (u8)(1u << bit);
		udelay(2);
		i2c2_drive(bar, false, true);
	}
	/* Master drives ACK (SDA=0) or NACK (SDA=1) on 9th clock */
	i2c2_drive(bar, false, !ack_master);
	udelay(5);
	i2c2_drive(bar, true, !ack_master);
	if (!i2c2_wait_scl_high(bar))
		return false;
	udelay(5);
	i2c2_drive(bar, false, true);
	*out = val;
	return true;
}

static int i2c2_read_bytes(void __iomem *bar, u8 addr7, u8 reg, u8 *buf, size_t len)
{
	size_t i;
	int ret;

	ret = i2c2_claim_idle(bar);
	if (ret)
		return ret;

	/* START */
	i2c2_drive(bar, true, false);
	udelay(5);
	i2c2_drive(bar, false, false);
	udelay(5);

	if (!i2c2_send_byte(bar, (u8)(addr7 << 1)) ||
	    !i2c2_send_byte(bar, reg)) {
		ret = -EIO;
		goto out;
	}

	/* Repeated START */
	i2c2_drive(bar, false, true);
	udelay(5);
	i2c2_drive(bar, true, true);
	if (!i2c2_wait_scl_high(bar)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	udelay(5);
	i2c2_drive(bar, true, false);
	udelay(5);
	i2c2_drive(bar, false, false);
	udelay(5);

	if (!i2c2_send_byte(bar, (u8)((addr7 << 1) | 1u))) {
		ret = -EIO;
		goto out;
	}
	for (i = 0; i < len; i++) {
		if (!i2c2_recv_byte(bar, (i + 1) < len, &buf[i])) {
			ret = -EIO;
			goto out;
		}
	}
out:
	i2c2_stop_and_release(bar);
	return ret;
}

static int i2c2_read_byte(void __iomem *bar, u8 addr7, u8 reg, u8 *val)
{
	return i2c2_read_bytes(bar, addr7, reg, val, 1);
}

static int i2c2_read_word(void __iomem *bar, u8 addr7, u8 reg, u16 *val)
{
	u8 b[2] = { 0, 0 };
	int ret = i2c2_read_bytes(bar, addr7, reg, b, 2);

	if (!ret)
		*val = (u16)b[0] | ((u16)b[1] << 8);
	return ret;
}

static int i2c2_send_cmd(void __iomem *bar, u8 addr7, u8 cmd)
{
	int ret = i2c2_claim_idle(bar);

	if (ret)
		return ret;

	/* START */
	i2c2_drive(bar, true, false);
	udelay(5);
	i2c2_drive(bar, false, false);
	udelay(5);

	if (!i2c2_send_byte(bar, (u8)(addr7 << 1)) ||
	    !i2c2_send_byte(bar, cmd))
		ret = -EIO;

	i2c2_stop_and_release(bar);
	return ret;
}

static int i2c2_write_word(void __iomem *bar, u8 addr7, u8 reg, u16 val)
{
	int ret = i2c2_claim_idle(bar);

	if (ret)
		return ret;

	/* START */
	i2c2_drive(bar, true, false);
	udelay(5);
	i2c2_drive(bar, false, false);
	udelay(5);

	if (!i2c2_send_byte(bar, (u8)(addr7 << 1)) ||
	    !i2c2_send_byte(bar, reg) ||
	    !i2c2_send_byte(bar, (u8)(val & 0xffu)) ||
	    !i2c2_send_byte(bar, (u8)((val >> 8) & 0xffu)))
		ret = -EIO;

	i2c2_stop_and_release(bar);
	return ret;
}

static unsigned int resolve_target_vdd_mv(struct pci_dev *pdev)
{
	unsigned int bus = pdev->bus ? pdev->bus->number : 0xffu;
	const char *p = hbm_vdd_overrides;

	while (p && *p) {
		char *endp = NULL;
		unsigned long obus, omv;

		while (*p == ',' || *p == ' ')
			p++;
		if (!*p)
			break;
		obus = simple_strtoul(p, &endp, 16);
		if (endp == p || !endp || *endp != ':')
			break;
		p = endp + 1;
		omv = simple_strtoul(p, &endp, 10);
		if (endp == p)
			break;
		if (obus == bus)
			return (unsigned int)omv;
		p = endp;
		while (*p && *p != ',')
			p++;
	}
	return hbm_vdd_mv;
}

static bool apply_hbm_vdd(struct pci_dev *pdev, void __iomem *bar, resource_size_t bar_len)
{
	u16 dev_id = 0, r46 = 0, vmax = 0, vcmd_before = 0, vcmd_after = 0;
	u16 rvout_before = 0, rvout_after = 0, target_code, cur, next;
	u8 cml_before = 0, cml_unlock = 0, cml_lock = 0;
	unsigned int req_mv = resolve_target_vdd_mv(pdev);
	unsigned int target_mv_exact, try_id;
	bool id_ok = false;
	int ret = 0;

	if (!req_mv)
		return true;
	if (bar_len < 0x10000u) {
		pci_warn(pdev, "gpu_unlock: BAR0 too small for HBMVDD PMGR I2C (%pa)\n", &bar_len);
		return false;
	}
	if (req_mv < HBM_VDD_MIN_MV || req_mv > HBM_VDD_MAX_MV) {
		pci_err(pdev, "gpu_unlock: refusing target HBMVDD=%u outside safe range [%u..%u] mV\n",
			req_mv, HBM_VDD_MIN_MV, HBM_VDD_MAX_MV);
		return false;
	}

	target_code = (u16)((req_mv * 100u) / 625u);
	target_mv_exact = (target_code * 625u) / 100u;

	for (try_id = 0; try_id < 3; try_id++) {
		if (!i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_DEVICE_ID, &dev_id) &&
		    !i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_CFG_R46, &r46) &&
		    !i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_VOUT_MAX, &vmax) &&
		    !i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_VOUT_CMD, &vcmd_before) &&
		    !i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_READ_VOUT, &rvout_before) &&
		    !i2c2_read_byte(bar, HBMVDD_ADDR7, MP2888_REG_STATUS_CML, &cml_before) &&
		    dev_id == MP2888_DEVICE_ID && r46 == MP2888_HBM_R46) {
			id_ok = true;
			break;
		}
		usleep_range(500, 900);
	}
	if (!id_ok) {
		pci_warn(pdev, "gpu_unlock: HBMVDD 0x26 pre-flight identity/SMBus read failed after 3 tries (ID=%#06x R46=%#06x); leaving stock\n",
			 dev_id, r46);
		return false;
	}
	rvout_before &= 0x0fffu;
	vcmd_after = vcmd_before;
	rvout_after = rvout_before;
	cml_unlock = cml_before;
	cml_lock = cml_before;

	if (target_code > vmax ||
	    vcmd_before < HBM_SANITY_MIN_CODE || vcmd_before > HBM_SANITY_MAX_CODE ||
	    rvout_before < 1140u || rvout_before > 1360u) {
		pci_warn(pdev, "gpu_unlock: HBMVDD 0x26 pre-flight bounds check failed (VCMD=%#06x VMAX=%#06x RVOUT=%u mV)\n",
			 vcmd_before, vmax, rvout_before);
		return false;
	}
	if (vcmd_before == target_code &&
	    rvout_before + 20u >= target_mv_exact &&
	    rvout_before <= target_mv_exact + 25u) {
		pci_info(pdev, "gpu_unlock: HBMVDD 0x26 already at %#06x (%u mV, READ_VOUT=%u mV, CML=%#04x)\n",
			 vcmd_before, target_mv_exact, rvout_before, cml_before);
		return true;
	}

	/* Clear sticky CML fault bits (e.g. 0x82) via PMBus CLEAR_FAULTS (0x03) if set */
	if (cml_before & 0xf7u) {
		(void)i2c2_send_cmd(bar, HBMVDD_ADDR7, 0x03u);
		usleep_range(200, 350);
		(void)i2c2_read_byte(bar, HBMVDD_ADDR7, MP2888_REG_STATUS_CML, &cml_unlock);
	}

	/* Unlock MP2888B using VBIOS Falcon key 0x7B34 only if not already unlocked (PWD_MATCH) */
	if (!(cml_unlock & MP2888_CML_PWD_MATCH)) {
		for (cur = 0; cur < 3; cur++) {
			ret = i2c2_write_word(bar, HBMVDD_ADDR7, MP2888_REG_MFR_PWD, MP2888_HBM_UNLOCK_KEY);
			usleep_range(250, 400);
			if (!ret &&
			    !i2c2_read_byte(bar, HBMVDD_ADDR7, MP2888_REG_STATUS_CML, &cml_unlock) &&
			    (cml_unlock & MP2888_CML_PWD_MATCH))
				break;
			(void)i2c2_send_cmd(bar, HBMVDD_ADDR7, 0x03u);
			usleep_range(500, 800);
		}
	}
	if (!(cml_unlock & MP2888_CML_PWD_MATCH)) {
		/*
		 * Do NOT abort before the VOUT_CMD (0x21) ramp!
		 * After VBIOS POST func_9649 (0x69AD) latches MFR_USER_PWD, PWD_MATCH
		 * stays 0 until a 12V cold POR (blocking changes to a *different* VOUT_CMD
		 * code), HOWEVER if an ATX/riser EN glitch dropped live READ_VOUT back to
		 * VBOOT (1200 mV) while SRAM retained VOUT_CMD (e.g. 0x00d0 = 1300 mV),
		 * issuing the VOUT_CMD (0x21) SMBus write ramp still triggers MP2888B's
		 * DAC reference latch and immediately restores live READ_VOUT to VOUT_CMD.
		 */
		pci_warn(pdev, "gpu_unlock: HBMVDD 0x26 PWD_MATCH latched (ret=%d CML=%#04x); pulsing VOUT_CMD to latch DAC (12V cold POR required to change code)\n",
			 ret, cml_unlock);
	}

	/*
	 * Smooth 12.5 mV (2-LSB) ramp starting from live READ_VOUT (not stale VOUT_CMD,
	 * which stays cached in MP2888B SRAM if ATX EN toggled while 12V VIN stayed up).
	 * If PWD_MATCH is latched and VOUT_CMD is already higher/lower than target_code,
	 * ramp up to max(target_code, vcmd_before) when recovering from VBOOT so the
	 * cached VOUT_CMD code is guaranteed to be pulsed and latched onto the DAC.
	 */
	{
		u16 ramp_goal = (!(cml_unlock & MP2888_CML_PWD_MATCH) &&
				 rvout_before + 25u < ((vcmd_before * 625u) / 100u))
				? vcmd_before : target_code;

		cur = (u16)((rvout_before * 100u + 312u) / 625u);
		if (cur < HBM_SANITY_MIN_CODE)
			cur = HBM_SANITY_MIN_CODE;
		if (cur > HBM_SANITY_MAX_CODE)
			cur = HBM_SANITY_MAX_CODE;
		if (cur == ramp_goal)
			cur = (ramp_goal >= HBM_SANITY_MIN_CODE + 2u) ? (u16)(ramp_goal - 2u) : (u16)(ramp_goal + 2u);
		while (cur != ramp_goal) {
			if (cur < ramp_goal)
				next = (ramp_goal - cur > 2u) ? (u16)(cur + 2u) : ramp_goal;
			else
				next = (cur - ramp_goal > 2u) ? (u16)(cur - 2u) : ramp_goal;
			ret = i2c2_write_word(bar, HBMVDD_ADDR7, MP2888_REG_VOUT_CMD, next);
			if (ret) {
				pci_warn(pdev, "gpu_unlock: HBMVDD 0x26 write VOUT_CMD=%#06x failed (%d)\n",
					 next, ret);
				goto done;
			}
			usleep_range(600, 900);
			cur = next;
		}
	}

	usleep_range(1500, 2200);
	(void)i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_VOUT_CMD, &vcmd_after);
	(void)i2c2_read_word(bar, HBMVDD_ADDR7, MP2888_REG_READ_VOUT, &rvout_after);
	rvout_after &= 0x0fffu;

done:
	/*
	 * Do NOT send 0x69AD by default: MP2888B treats 0x69AD (non-matching password)
	 * as a security lockout that blocks subsequent 0x7B34 unlocks until a full 12V
	 * cold power cycle. Only send 0x69AD when hbm_vrm_relock=1 is explicitly requested.
	 */
	if (hbm_vrm_relock && (cml_unlock & MP2888_CML_PWD_MATCH)) {
		(void)i2c2_write_word(bar, HBMVDD_ADDR7, MP2888_REG_MFR_PWD, MP2888_HBM_LOCK_KEY);
		udelay(150);
	}
	(void)i2c2_read_byte(bar, HBMVDD_ADDR7, MP2888_REG_STATUS_CML, &cml_lock);

	{
		unsigned int latched_mv = (vcmd_after * 625u) / 100u;
		bool tracks_target = (vcmd_after == target_code &&
				      rvout_after + 20u >= target_mv_exact &&
				      rvout_after <= target_mv_exact + 25u);
		bool tracks_latched = (rvout_after + 20u >= latched_mv &&
				       rvout_after <= latched_mv + 25u);

		if (tracks_target) {
			pci_info(pdev,
				 "gpu_unlock: HBMVDD 0x26 applied %u mV: VOUT_CMD %#06x -> %#06x, READ_VOUT %u -> %u mV (CML %#04x -> %#04x -> %#04x, relock=%u)\n",
				 target_mv_exact, vcmd_before, vcmd_after, rvout_before, rvout_after,
				 cml_before, cml_unlock, cml_lock, hbm_vrm_relock ? 1u : 0u);
			return true;
		} else if (tracks_latched) {
			pci_info(pdev,
				 "gpu_unlock: HBMVDD 0x26 DAC latched at VOUT_CMD=%#06x (%u mV): READ_VOUT %u -> %u mV (requested %#06x/%u mV awaits 12V cold POR; CML %#04x -> %#04x)\n",
				 vcmd_after, latched_mv, rvout_before, rvout_after,
				 target_code, target_mv_exact, cml_before, cml_lock);
			return true;
		} else {
			pci_warn(pdev,
				 "gpu_unlock: HBMVDD 0x26 target %#06x (%u mV) incomplete: live VOUT_CMD=%#06x READ_VOUT=%u -> %u mV (CML %#04x -> %#04x -> %#04x)\n",
				 target_code, target_mv_exact, vcmd_after, rvout_before, rvout_after,
				 cml_before, cml_unlock, cml_lock);
			return false;
		}
	}
}

/* A100 80GB Strap-7 controller timings + optional full 3-way CL=42 (FBPA + FBIO + HBM2e MRS1..3 + DDLL). */
#define FBPA_UC_BASE		0x00900000u
#define FBPA_UC_STRIDE		0x00004000u
#define FBPA_UC_MAX		24u
#define FBPA_UC_CFG1		0x00000204u
#define FBPA_UC_SW_REF		0x00000310u

#define FBPA_CFG0		0x009a0200u
#define FBPA_CFG_210		0x009a0210u
#define FBPA_RD_PIPE		0x009a0248u
#define FBPA_RD_TURN		0x009a0250u
#define FBPA_DQS_GATE		0x009a0254u
#define FBPA_PRECHG		0x009a0280u
#define FBPA_CONFIG0		0x009a0290u
#define FBPA_CONFIG1		0x009a0294u
#define FBPA_CONFIG2		0x009a0298u
#define FBPA_CONFIG3		0x009a029cu
#define FBPA_CONFIG4		0x009a02a0u
#define FBPA_TIMING0_GEN	0x009a02b0u
#define FBPA_TIMING1_GEN	0x009a02b4u
#define FBPA_TIMING2_GEN	0x009a02b8u
#define FBPA_MRS1		0x009a0330u
#define FBPA_MRS2		0x009a0334u
#define FBPA_MRS3		0x009a0338u
#define FBPA_EXT_3E4		0x009a03e4u
#define FBIO_BCAST		0x009a0590u
#define DDLL_ST0		0x009a0674u
#define DDLL_ST1		0x009a0678u
#define DDLL_CAL		0x009a11dcu
#define FBPA_PRI_FENCE		0x001211fcu

#define CMP170_S7_CONFIG0	0x18569143u
#define A100_PCIE_S7_CONFIG0	0x1a5ecb48u /* A100 80GB PCIe 92.00.A0.00.03 Strap-7 (1512 MHz, CL=39) */
#define A100_S7_CONFIG0		0x1b62f24cu /* RC=76, RFC=754, RAS=49, RP=27 */
#define A100_S7_CONFIG1_CL42	0x3957c52au /* CL=42, WL=10, RD_RCD=31, WR_RCD=21 */
#define CONFIG1_RCD_MASK	0x03ffc000u
#define A100_S7_CONFIG2		0x881c0a11u /* WR=28, CDLR=10, W2R=8, R2W=8 */
#define A100_S7_CONFIG3		0x240031adu /* FAW=24 */
#define CONFIG4_RRD_MASK	0x001f8000u
#define A100_S7_RRD_FIELD	(6u << 15)

#define A100_S7_EXT_3E4		0x00000006u
#define A100_S7_RD_PIPE_248	0x0a347444u
#define A100_S7_RD_TURN_250	0x0bb800d1u
#define A100_S7_DQS_GATE_254	0x0322ff51u
#define A100_S7_MRS1		0x0010009cu
#define A100_S7_MRS2_CL42	0x00200041u
#define A100_S7_MRS3		0x003000f1u

static u32 gu_discover_fbpas(void __iomem *bar)
{
	u32 mask = 0;
	unsigned int i;

	for (i = 0; i < FBPA_UC_MAX; i++) {
		u32 g = readl(bar + FBPA_UC_BASE + i * FBPA_UC_STRIDE + FBPA_UC_CFG1);

		if (g && g != ~0u && (g & 0xfff00000u) != 0xbad00000u)
			mask |= (1u << i);
	}
	return mask;
}

static void gu_sw_refresh_all(void __iomem *bar, u32 fbpa_mask)
{
	unsigned int i;

	for (i = 0; i < FBPA_UC_MAX; i++) {
		if (fbpa_mask & (1u << i))
			writel(1u, bar + FBPA_UC_BASE + i * FBPA_UC_STRIDE + FBPA_UC_SW_REF);
	}
	writel(0u, bar + FBPA_PRI_FENCE);
	(void)readl(bar + FBPA_PRI_FENCE);
}

static void apply_a100_timings(struct pci_dev *pdev, void __iomem *bar, resource_size_t bar_len)
{
	u32 plm, cfg0, cfg1, cfg2, cfg3, cfg4, new_cfg1, new_cfg4;

	if (!hbm_a100_timings)
		return;
	if (bar_len < 0x009a2000u)
		return;

	plm = readl(bar + GU_FBPA_STATUS_PLM_OFFSET);
	cfg0 = readl(bar + FBPA_CONFIG0);
	if ((plm & 0xfff00000u) == 0xbad00000u || !(plm & GU_PLM_HOST_WRITE)) {
		pci_warn(pdev, "gpu_unlock: FBPA timing PLM closed (%#010x); skipping A100 timings\n", plm);
		return;
	}
	if (cfg0 != CMP170_S7_CONFIG0 && cfg0 != A100_PCIE_S7_CONFIG0 && cfg0 != A100_S7_CONFIG0) {
		pci_warn(pdev, "gpu_unlock: unexpected Strap-7 CONFIG0=%#010x; skipping A100 timings\n", cfg0);
		return;
	}

	cfg1 = readl(bar + FBPA_CONFIG1);
	cfg2 = readl(bar + FBPA_CONFIG2);
	cfg3 = readl(bar + FBPA_CONFIG3);
	cfg4 = readl(bar + FBPA_CONFIG4);
	new_cfg4 = (cfg4 & ~CONFIG4_RRD_MASK) | A100_S7_RRD_FIELD;

	if (hbm_a100_cl42) {
		u32 fbpa_mask = gu_discover_fbpas(bar);
		u32 fbio0 = readl(bar + FBIO_BCAST);
		u32 cfg200 = readl(bar + FBPA_CFG0);
		u32 cfg210 = readl(bar + FBPA_CFG_210);
		u32 ddll;

		new_cfg1 = A100_S7_CONFIG1_CL42;

		if (fbpa_mask) {
			gu_sw_refresh_all(bar, fbpa_mask);
			udelay(5);
		}

		/* 1. Alert FBIO & transmit in-stack HBM2e MRS1/MRS2(CL=42)/MRS3 via AUTO_MRS handshake */
		writel(fbio0 | 0x80000000u, bar + FBIO_BCAST);
		writel(0u, bar + FBPA_PRECHG);
		writel(cfg200 & ~0x00000800u, bar + FBPA_CFG0);
		writel(cfg210 & ~0x80000000u, bar + FBPA_CFG_210);
		writel(0u, bar + FBPA_PRI_FENCE);
		udelay(5);

		writel(A100_S7_MRS1, bar + FBPA_MRS1);
		writel(A100_S7_MRS2_CL42, bar + FBPA_MRS2);
		writel(A100_S7_MRS3, bar + FBPA_MRS3);
		writel(0u, bar + FBPA_PRI_FENCE);

		writel(cfg200 | 0x00000800u, bar + FBPA_CFG0);
		writel(cfg210 | 0x80000000u, bar + FBPA_CFG_210);
		writel(0u, bar + FBPA_PRI_FENCE);
		udelay(10);

		writel(A100_S7_MRS1, bar + FBPA_MRS1);
		writel(A100_S7_MRS2_CL42, bar + FBPA_MRS2);
		writel(A100_S7_MRS3, bar + FBPA_MRS3);
		writel(0u, bar + FBPA_PRI_FENCE);
		udelay(20);

		/* 2. Apply FBPA controller timings (CL=42) & FBPA<->FBIO read-capture pipeline */
		writel(A100_S7_CONFIG0, bar + FBPA_CONFIG0);
		writel(new_cfg1, bar + FBPA_CONFIG1);
		writel(A100_S7_CONFIG2, bar + FBPA_CONFIG2);
		writel(A100_S7_CONFIG3, bar + FBPA_CONFIG3);
		writel(new_cfg4, bar + FBPA_CONFIG4);
		writel(A100_S7_EXT_3E4, bar + FBPA_EXT_3E4);
		writel(A100_S7_RD_PIPE_248, bar + FBPA_RD_PIPE);
		writel(A100_S7_RD_TURN_250, bar + FBPA_RD_TURN);
		writel(A100_S7_DQS_GATE_254, bar + FBPA_DQS_GATE);
		writel(0u, bar + FBPA_PRI_FENCE);
		(void)readl(bar + FBPA_CONFIG1);

		/* 3. Recalibrate PHY DDLL delay lines + clear FBIO alert + refresh */
		ddll = readl(bar + DDLL_CAL);
		writel(ddll | 0x40u, bar + DDLL_CAL);
		writel(0u, bar + FBPA_PRI_FENCE);
		usleep_range(250, 350);
		(void)readl(bar + DDLL_ST0);
		(void)readl(bar + DDLL_ST1);
		writel(ddll & ~0x40u, bar + DDLL_CAL);
		writel(fbio0 & ~0x80000000u, bar + FBIO_BCAST);
		writel(0u, bar + FBPA_PRI_FENCE);
		if (fbpa_mask) {
			gu_sw_refresh_all(bar, fbpa_mask);
			udelay(5);
		}

		pci_info(pdev,
			 "gpu_unlock: 3-way A100 Strap-7 CL=42 applied pre-scrub: CFG0=%#x CFG1=%#x->%#x 0x248=%#x MRS2=%#x (T0=%#x T1=%#x T2=%#x)\n",
			 readl(bar + FBPA_CONFIG0), cfg1, readl(bar + FBPA_CONFIG1),
			 readl(bar + FBPA_RD_PIPE), readl(bar + FBPA_MRS2),
			 readl(bar + FBPA_TIMING0_GEN), readl(bar + FBPA_TIMING1_GEN),
			 readl(bar + FBPA_TIMING2_GEN));
	} else {
		new_cfg1 = (cfg1 & ~CONFIG1_RCD_MASK) | (A100_S7_CONFIG1_CL42 & CONFIG1_RCD_MASK);
		writel(A100_S7_CONFIG0, bar + FBPA_CONFIG0);
		writel(new_cfg1, bar + FBPA_CONFIG1);
		writel(A100_S7_CONFIG2, bar + FBPA_CONFIG2);
		writel(A100_S7_CONFIG3, bar + FBPA_CONFIG3);
		writel(new_cfg4, bar + FBPA_CONFIG4);
		writel(0u, bar + FBPA_PRI_FENCE);
		(void)readl(bar + FBPA_CONFIG0);

		pci_info(pdev,
			 "gpu_unlock: A100 Strap-7 HBM timings (CL=37) applied: CFG0 %#x->%#x CFG1 %#x->%#x (T0=%#x T2=%#x)\n",
			 cfg0, readl(bar + FBPA_CONFIG0), cfg1, readl(bar + FBPA_CONFIG1),
			 readl(bar + FBPA_TIMING0_GEN), readl(bar + FBPA_TIMING2_GEN));
	}
}

void gu_hbm_vrm_apply(struct pci_dev *pdev, void __iomem *bar, resource_size_t bar_len)
{
	if (!bar || (pdev->device != 0x20c2 && pdev->device != 0x2082 && pdev->device != 0x20b5))
		return;
	mutex_lock(&hbm_vrm_lock);
	(void)apply_hbm_vdd(pdev, bar, bar_len);
	apply_a100_timings(pdev, bar, bar_len);
	mutex_unlock(&hbm_vrm_lock);
}
