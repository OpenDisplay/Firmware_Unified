/* od_hal_wdt for Zephyr on nRF. Contract and division of labour: shared/hal/od_hal_wdt.h.
 *
 * Three peripherals, one per function, all resolved from devicetree so the same file serves
 * nRF52840 (WDT0, GPREGRET2 in POWER) and nRF54L15 / nRF54LM20A (WDT31, GPREGRET2 in RESETINFO)
 * without a per-SoC arm. The boards differ only in whether the nodes ship enabled, which is a
 * devicetree overlay question and not a code one.
 */

#include "od_hal_wdt.h"
#include "od_watchdog.h"
#include "od_hal_reset.h"
#include "od_log.h"
#include "od_sec2_trace.h"
#include "od_test_bench.h"
#include "opendisplay_sensor_npm1300.h"

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/retained_mem.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/fatal.h>
#include <zephyr/kernel.h>          /* CMSIS NVIC_SystemReset */
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/sys_io.h>

#include <hal/nrf_wdt.h>

#define OD_WDT_NODE      DT_ALIAS(watchdog0)
#define OD_RETAINED_NODE DT_NODELABEL(gpregret2)

#define OD_WDT_HAVE_WDT      DT_NODE_HAS_STATUS(OD_WDT_NODE, okay)
#define OD_WDT_HAVE_RETAINED DT_NODE_HAS_STATUS(OD_RETAINED_NODE, okay)

/* --------------------------------------------------------------------------- reset cause --- */

/* A crash restarts the chip at once and leaves its mark for the next start: both tag bits of the
 * retained byte set, which od_watchdog.c never writes. Straight to the register, because the
 * retained_mem API takes a mutex. */
#define OD_WDT_CRASHED OD_WDT_RETAINED_TAG_MASK

/* All bits set is what other firmware left: nothing on this chip stamps phase 15. */
static bool crash_marked(uint8_t byte)
{
	return byte != 0xFFu && (byte & OD_WDT_CRASHED) == OD_WDT_CRASHED;
}

/* A copy of the retained byte: a reset by the watchdog clears the register of the nRF52840, but
 * not the RAM. The complement of the byte is in it too, as this RAM holds anything after a power
 * loss and a bootloader is free to write over it. */
static __noinit volatile uint32_t s_copy;

static uint32_t copy_of(uint8_t byte)
{
	return 0x4F440000u | ((uint32_t)(uint8_t)~byte << 8) | byte;
}

/* Brings the byte back if the watchdog cleared the register. */
static void restore_from_copy(uint32_t cause)
{
	(void)cause;
#if OD_WDT_HAVE_RETAINED
	const uint32_t copy = s_copy;

	if ((cause & RESET_WATCHDOG) != 0u && sys_read8(DT_REG_ADDR(OD_RETAINED_NODE)) == 0u &&
	    copy == copy_of((uint8_t)copy)) {
		sys_write8((uint8_t)copy, DT_REG_ADDR(OD_RETAINED_NODE));
	}
#endif
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	(void)reason;
	(void)esf;
#if OD_WDT_HAVE_RETAINED
	static bool marked;   /* a second fault in here belongs to the same crash */
	uint32_t cause = 0;
	uint8_t byte;

	/* The mark or the watchdog's cause is still there: this start crashed before it counted how
	 * the last one ended. That one is a strike now. */
	(void)hwinfo_get_reset_cause(&cause);
	restore_from_copy(cause);
	byte = sys_read8(DT_REG_ADDR(OD_RETAINED_NODE));
	if (!marked && (crash_marked(byte) || (cause & RESET_WATCHDOG) != 0u) &&
	    (byte & OD_WDT_RETAINED_CNT_MASK) != OD_WDT_RETAINED_CNT_MASK) {
		byte += 1u << OD_WDT_RETAINED_CNT_SHIFT;
	}
	marked = true;
	byte |= OD_WDT_CRASHED;
	s_copy = copy_of(byte);
	sys_write8(byte, DT_REG_ADDR(OD_RETAINED_NODE));
#endif
	LOG_PANIC();
	NVIC_SystemReset();
}

/* Takes the mark off again, so that the strikes and the breadcrumb below it are read as usual. */
static bool take_crash_mark(void)
{
	uint8_t byte;

	if (!od_hal_wdt_retained_read(&byte) || !crash_marked(byte)) {
		return false;
	}
	byte = (uint8_t)((byte & ~OD_WDT_RETAINED_TAG_MASK) | OD_WDT_RETAINED_TAG_VALUE);
	return od_hal_wdt_retained_write(byte);
}

/* The hwinfo cause word, read ONCE per boot and then cleared, serving both od_hal_wdt and
 * od_hal_reset. nRF latches causes cumulatively; reading it twice would see 0 the second time. */
static bool raw_cause(uint32_t *out)
{
	static uint32_t cached;
	static int      state;    /* 0 unread, 1 ok, -1 no backend */

	if (state == 0) {
		uint32_t cause = 0;

		if (hwinfo_get_reset_cause(&cause) != 0) {
			state = -1;
		} else {
			/* CLEAR IT: leaving the register alone makes one watchdog reset visible on every
			 * later boot, and a pin reset from days ago count as a power-cycle (SECURITY_V2
			 * 7.2). */
#if defined(CONFIG_SOC_SERIES_NRF52)
			OD_SEC2_TRACE("reset cause: hwinfo=0x%08x RESETREAS=0x%08x (read before clear)",
				      (unsigned)cause, (unsigned)NRF_POWER->RESETREAS);
#endif
			(void)hwinfo_clear_reset_cause();
			restore_from_copy(cause);
			/* The watchdog or a second fault can end a crash before its own restart. */
			if ((cause & (RESET_SOFTWARE | RESET_WATCHDOG | RESET_CPU_LOCKUP)) != 0u &&
			    take_crash_mark()) {
				cause |= RESET_CPU_LOCKUP;
			}
			if (od_test_bench_take_fake_cause(&cause)) {
				OD_SEC2_TRACE("reset cause: BENCH FAKE -> hwinfo=0x%08x", (unsigned)cause);
			}
			cached = cause;
			state = 1;
		}
	}
	*out = cached;
	return state == 1;
}

uint32_t od_hal_wdt_reset_reason(void)
{
	uint32_t cause = 0;
	uint32_t out   = 0;

	if (!raw_cause(&cause)) {
		/* No hwinfo backend, or the SoC could not answer. Distinct from "nothing latched". */
		return OD_HAL_WDT_RESET_UNKNOWN;
	}
	if ((cause & RESET_POR) != 0u) {
		out |= OD_HAL_WDT_RESET_POWER_ON;
	}
	if ((cause & RESET_WATCHDOG) != 0u) {
		out |= OD_HAL_WDT_RESET_WATCHDOG;
	}
	if ((cause & RESET_PIN) != 0u) {
		out |= OD_HAL_WDT_RESET_PIN;
	}
	if ((cause & RESET_SOFTWARE) != 0u) {
		out |= OD_HAL_WDT_RESET_SOFTWARE;
	}
	if ((cause & RESET_CPU_LOCKUP) != 0u) {
		out |= OD_HAL_WDT_RESET_LOCKUP;
	}
	if ((cause & RESET_BROWNOUT) != 0u) {
		out |= OD_HAL_WDT_RESET_BROWNOUT;
	}
	/* DEBUG, SECURITY, LOW_POWER_WAKE and the rest: real causes this policy does not model.
	 * They must still report as OTHER rather than fall through to zero, or a debugger-triggered
	 * reset would be indistinguishable from a cold start. */
	if (cause != 0u && out == 0u) {
		out = OD_HAL_WDT_RESET_OTHER;
	}
	/* A cold start latches nothing on nRF. Mapping zero to POWER_ON here is what keeps
	 * OD_HAL_WDT_RESET_UNKNOWN meaning "could not tell" and nothing else. */
	if (cause == 0u) {
		out = OD_HAL_WDT_RESET_POWER_ON;
	}
	return out;
}

/* od_hal_reset.h, from the same word (SECURITY_V2 7.2 table). Nothing latched is a cold start
 * OR a brown-out on nRF52 (RESETREAS cannot separate them): POWER_ON_OR_BROWNOUT. A SoC whose
 * driver reports RESET_POR / RESET_BROWNOUT separately (nRF54L, H8) gets the exact answer. */
uint32_t od_hal_reset_cause(void)
{
	uint32_t cause = 0;
	uint32_t out = 0;

	if (!raw_cause(&cause)) {
		return OD_HAL_RESET_OTHER;
	}
	if (cause == 0u) {
		return OD_HAL_RESET_POWER_ON_OR_BROWNOUT;
	}
	if ((cause & RESET_POR) != 0u) {
		out |= OD_HAL_RESET_POWER_ON;
	}
	if ((cause & RESET_PIN) != 0u) {
		out |= OD_HAL_RESET_PIN;
	}
	if ((cause & RESET_BROWNOUT) != 0u) {
		out |= OD_HAL_RESET_BROWNOUT;
	}
	if ((cause & RESET_SOFTWARE) != 0u) {
		out |= OD_HAL_RESET_SOFTWARE;
	}
	if ((cause & RESET_WATCHDOG) != 0u) {
		out |= OD_HAL_RESET_WATCHDOG;
	}
	if ((cause & RESET_CPU_LOCKUP) != 0u) {
		out |= OD_HAL_RESET_LOCKUP;
	}
	if ((cause & RESET_LOW_POWER_WAKE) != 0u) {
		out |= OD_HAL_RESET_SLEEP_WAKE;
	}
	if ((cause & RESET_DEBUG) != 0u) {
		out |= OD_HAL_RESET_DEBUG;
	}
	if ((cause & ~(uint32_t)(RESET_POR | RESET_PIN | RESET_BROWNOUT | RESET_SOFTWARE |
				 RESET_WATCHDOG | RESET_CPU_LOCKUP | RESET_LOW_POWER_WAKE |
				 RESET_DEBUG)) != 0u || out == 0u) {
		out |= OD_HAL_RESET_OTHER;
	}
	return out;
}

/* OS2C. __noinit RAM: kept across a software reset, garbage after power loss (the record's own
 * magic and CRC reject that). MCUboot or the Adafruit bootloader may overwrite it on the way
 * through; then a planned reboot simply ends the claim-mode session instead of continuing it. */
static __noinit uint8_t s_retained[OD_HAL_RETAINED_LEN];

bool od_hal_retained_read(uint8_t buf[OD_HAL_RETAINED_LEN])
{
	memcpy(buf, s_retained, OD_HAL_RETAINED_LEN);
	return true;
}

bool od_hal_retained_write(const uint8_t buf[OD_HAL_RETAINED_LEN])
{
	memcpy(s_retained, buf, OD_HAL_RETAINED_LEN);
	return true;
}

void od_hal_retained_clear(void)
{
	memset(s_retained, 0, OD_HAL_RETAINED_LEN);
}

void od_hal_reset_reboot(void)
{
	/* A factory reset has erased the settings. The power chip keeps its charger on without them. */
	opendisplay_sensor_npm1300_release();
	NVIC_SystemReset();
}

/* ----------------------------------------------------------------------- retained storage --- */

/* GPREGRET2, through the retained_mem API rather than the register.
 *
 * GPREGRET2 AND NOT GPREGRET: in Zephyr's devicetree the two nodes are labelled gpregret1 and
 * gpregret2, and gpregret1 is retained-register 0 -- the one MCUboot and the DFU handshake use.
 * Taking it would make a breadcrumb write cancel a pending DFU request.
 *
 * A hardware register, and the copy in .noinit RAM only where a reset clears it: MCUboot runs
 * before the application and its stack and bss are free to sit anywhere in RAM, so a retained RAM
 * byte may be clobbered on exactly the reset paths that pass through the bootloader. The whole
 * value of the strike counter is that it survives those.
 */
static const struct device *retained_device(void)
{
#if OD_WDT_HAVE_RETAINED
	const struct device *dev = DEVICE_DT_GET(OD_RETAINED_NODE);

	return device_is_ready(dev) ? dev : NULL;
#else
	return NULL;
#endif
}

bool od_hal_wdt_retained_read(uint8_t *out)
{
	const struct device *dev = retained_device();

	if (out == NULL || dev == NULL) {
		return false;
	}
	return retained_mem_read(dev, 0, out, 1) == 0;
}

bool od_hal_wdt_retained_write(uint8_t value)
{
	const struct device *dev = retained_device();

	if (dev == NULL) {
		return false;
	}
	s_copy = copy_of(value);
	return retained_mem_write(dev, 0, &value, 1) == 0;
}

/* -------------------------------------------------------------------------- the watchdog --- */

#if OD_WDT_HAVE_WDT

#define OD_WDT_REG ((NRF_WDT_Type *)DT_REG_ADDR(OD_WDT_NODE))

/* Set when wdt_setup() armed the peripheral this boot; feed() then goes through the driver. */
static const struct device *s_dev;
static int                  s_channel;

/* Set when the peripheral was ALREADY running before this boot configured anything. The Zephyr
 * driver cannot be told about it -- wdt_install_timeout() only refuses a setup this boot has
 * already done -- so the feed goes straight to the reload registers. */
static bool s_inherited;

/* Reload an inherited watchdog by writing every ENABLED request register.
 *
 * RREN is an AND, not an OR: the counter reloads only once every enabled RR has been written,
 * so feeding RR0 alone would never reload a watchdog armed with a different subset. What that
 * subset is cannot be known -- a previous build chose it -- so read it back and satisfy it. */
static void feed_inherited(void)
{
	for (uint32_t i = (uint32_t)NRF_WDT_RR0; i <= (uint32_t)NRF_WDT_RR7; i++) {
		nrf_wdt_rr_register_t rr = (nrf_wdt_rr_register_t)i;

		if (nrf_wdt_reload_request_enable_check(OD_WDT_REG, rr)) {
			nrf_wdt_reload_request_set(OD_WDT_REG, rr);
		}
	}
}

enum od_hal_wdt_arm_result od_hal_wdt_arm(uint32_t timeout_s)
{
	const struct device *dev = DEVICE_DT_GET(OD_WDT_NODE);
	struct wdt_timeout_cfg cfg;
	int ch;

	if (!device_is_ready(dev)) {
		return OD_HAL_WDT_ARM_UNSUPPORTED;
	}

	/* PROBE BEFORE CONFIGURING, and probe the peripheral rather than the driver. On nRF52840 the
	 * watchdog has no stop task and keeps running across a soft reset, so a build reached by DFU
	 * from one that armed it inherits a live watchdog. Not detecting that is a brick: nothing
	 * feeds it, and it resets forever until someone pulls the battery. Checked ahead of the
	 * timeout_s == 0 return for the same reason -- disabled must not mean unfed. */
	if (nrf_wdt_started_check(OD_WDT_REG)) {
		/* Dumped here because this is the only layer that can see the peripheral, and
		 * because what an inherited watchdog's period actually is decides whether the
		 * feed cadence above is fast enough for it. CRV is in 32768 Hz ticks. */
		od_log_warn("[WDT] ALREADY RUNNING at boot (not started by this call). "
			    "CRV=%lu (%lus) RREN=0x%lX CONFIG=0x%lX - cannot be reconfigured; "
			    "feeding it as-is.",
			    (unsigned long)nrf_wdt_reload_value_get(OD_WDT_REG),
			    (unsigned long)((nrf_wdt_reload_value_get(OD_WDT_REG) + 1UL) / 32768UL),
			    (unsigned long)OD_WDT_REG->RREN,
			    (unsigned long)OD_WDT_REG->CONFIG);
		s_inherited = true;
		feed_inherited();
		return OD_HAL_WDT_ARM_INHERITED;
	}

	if (timeout_s == 0u) {
		return OD_HAL_WDT_ARM_DISABLED;
	}

	cfg.window.min = 0u;
	cfg.window.max = timeout_s * 1000u; /* bounded to 3600 s by od_watchdog.h */
	cfg.callback   = NULL;
	cfg.flags      = WDT_FLAG_RESET_SOC;

	ch = wdt_install_timeout(dev, &cfg);
	if (ch < 0) {
		return OD_HAL_WDT_ARM_ERROR;
	}

	/* WDT_OPT_PAUSE_HALTED_BY_DBG and NOT WDT_OPT_PAUSE_IN_SLEEP. Halting on a debug probe is
	 * routine here and must not reset the board mid-inspection. Sleep is the opposite case: the
	 * main loop spends nearly all of its time in k_msleep(), so pausing there would suspend the
	 * watchdog for the whole idle period and leave it watching almost nothing.
	 *
	 * THIS REPRODUCES THE CANONICAL REGISTER STATE through the Zephyr driver rather than by
	 * writing CRV/RREN/CONFIG directly the way Firmware/src/watchdog_nrf.cpp does. The two
	 * agree bit for bit: wdt_nrfx sets RUN_SLEEP unless WDT_OPT_PAUSE_IN_SLEEP is passed and
	 * RUN_HALT unless WDT_OPT_PAUSE_HALTED_BY_DBG is, which is exactly
	 * NRF_WDT_BEHAVIOUR_RUN_SLEEP; wdt_install_timeout hands out channels from RR0 up, so the
	 * single timeout installed above is RR0, the one reload register the canonical arm enables.
	 * Going through the driver is what lets the nRF54L boards -- whose WDT has a stop task the
	 * nRF52840's lacks -- share this file instead of forking the register sequence per SoC. */
	if (wdt_setup(dev, WDT_OPT_PAUSE_HALTED_BY_DBG) < 0) {
		return OD_HAL_WDT_ARM_ERROR;
	}

	s_dev     = dev;
	s_channel = ch;
	return OD_HAL_WDT_ARM_OK;
}

void od_hal_wdt_feed(void)
{
	if (s_dev != NULL) {
		(void)wdt_feed(s_dev, s_channel);
		return;
	}
	if (s_inherited) {
		feed_inherited();
	}
}

#else /* !OD_WDT_HAVE_WDT */

enum od_hal_wdt_arm_result od_hal_wdt_arm(uint32_t timeout_s)
{
	(void)timeout_s;
	return OD_HAL_WDT_ARM_UNSUPPORTED;
}

void od_hal_wdt_feed(void)
{
}

#endif /* OD_WDT_HAVE_WDT */
