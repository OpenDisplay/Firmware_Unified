#include "opendisplay_sensor_npm1300.h"
#include "od_log.h"
#include "opendisplay_sensor_common.h"
#include "od_config.h"
#include "od_hal_i2c.h"
#include "od_health_app.h"
#include "od_smp_lock.h"
#include "od_store_display.h"
/* OD_SENSOR_TYPE_NPM1300 (6) is not in the canonical contract yet -- see the header. */
#include "protocol_pending.h"
#include "opendisplay_ble.h"
#include "opendisplay_i2c.h"
#include "od_runtime_types.h"

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>

#define NPM1300_DEFAULT_ADDR_7BIT 0x6Bu
#define NPM1300_MSD_CHARGING_BIT  0x80u
#define NPM1300_CHECK_MS          30000u
#define NPM1300_CHECK_STARTED_MS  1000u     /* the state of a charger that has just started */
#define NPM1300_TIMEOUT_PAUSE_MS  3600000u
#define NPM1300_TIMEOUTS_MAX      5u
#define NPM1300_TIMEOUT_MAH       500u      /* of the cell for each of them */

#define NPM1300_VBUS_BASE  0x02u
#define NPM1300_ADC_BASE   0x05u
#define NPM1300_CHGR_BASE  0x03u
#define NPM1300_SHIP_BASE  0x0Bu
#define NPM1300_TIME_BASE  0x07u

#define NPM1300_VBUS_ILIM_TASK 0x00u
#define NPM1300_VBUS_ILIM      0x01u
#define NPM1300_VBUS_ILIM_START 0x02u
#define NPM1300_ADC_TASK_VBAT  0x00u
#define NPM1300_ADC_NTC_TYPE   0x0Au
#define NPM1300_ADC_TASK_AUTO  0x0Cu
#define NPM1300_ADC_RESULTS    0x10u
#define NPM1300_CHGR_RELEASE_ERR 0x00u
#define NPM1300_CHGR_CLEAR_ERR 0x01u
#define NPM1300_CHGR_CLEAR_TIMER 0x02u
#define NPM1300_CHGR_EN_SET    0x04u
#define NPM1300_CHGR_EN_CLR    0x05u
#define NPM1300_CHGR_DISABLE_CLR 0x07u
#define NPM1300_CHGR_ISET      0x08u
#define NPM1300_CHGR_VTERM     0x0Cu
#define NPM1300_CHGR_CHG_STAT  0x34u
#define NPM1300_CHGR_ERR_REASON 0x36u
#define NPM1300_CHGR_VBATLOW   0x50u
#define NPM1300_SHIP_HIBERNATE 0x00u
#define NPM1300_TIME_TIMER     0x08u
#define NPM1300_TIME_LOAD      0x03u

#define NPM1300_ADC_CONV_TIME_US 250u
#define NPM1300_ADC_MSB_SHIFT    2u
#define NPM1300_ADC_LSB_MASK     0x03u
#define NPM1300_ADC_LSB_DIE_SHIFT 4u

#define NPM1300_CHG_STAT_FULL     0x02u
#define NPM1300_CHG_STAT_CHARGING 0x1Cu /* trickle, constant current or constant voltage */
#define NPM1300_ERR_CHARGE_TIMEOUT 0x20u
#define NPM1300_ERR_TRICKLE_TIMEOUT 0x40u
#define NPM1300_NOT_EMPTY_V       3.1f  /* clearly above the 2.9 V that end the trickle charge */
#define NPM1300_NTC_10K           1u
#define NPM1300_RECHARGE_AND_NTC  3u
#define NPM1300_ILIM_500MA        5u    /* 100 mA per step */
#define NPM1300_ISET_100MA_MSB    25u   /* 4 mA per step; the LSB register adds 2 mA */
#define NPM1300_VTERM_4V00        4u    /* 50 mV per step */
#define NPM1300_VTERM_4V10        6u
#define NPM1300_TRICKLE_2V9       0u    /* 1 = 2.5 V */
#define NPM1300_CHARGE_MIN_MAH    100u  /* 100 mA fills a smaller cell in less than an hour */
/* Temperature of the chip in 0.1 degC. Charging warms it by 5 degC, so the range in which the
 * charger starts is narrower than the one in which it goes on charging. */
#define NPM1300_STAY_MIN_DC       100
#define NPM1300_STAY_MAX_DC       450
#define NPM1300_START_MIN_DC      120
#define NPM1300_START_MAX_DC      380

/* The rules below are made for the wiring of this board, see npm1300_may_charge(). */
#ifdef CONFIG_BOARD_XIAO_NRF54LM20A
#define NPM1300_CHARGES_HERE true
#elif !defined(NPM1300_CHARGES_HERE)   /* the host test sets it */
#define NPM1300_CHARGES_HERE false
#endif

/* Main loop only, except for the battery values, which the advertisement also reads. */
static float s_batt_v = -1.0f;
static bool s_gauge_ok;
static bool s_charging;
static int16_t s_die_dc;
static uint8_t s_error;          /* why the chip has stopped its charger, 0 = it has not */
static bool s_enabled;
static bool s_charger_on;        /* by this program, with the values above */
static bool s_started;           /* the charger, at least once since the device started */
static bool s_fault;
static uint32_t s_fault_ms;
static uint8_t s_timeouts;       /* charge timeouts cleared in a row */
static bool s_checked;
static uint32_t s_check_ms;
static uint32_t s_check_wait_ms;
static int16_t s_published = -1; /* the advertised byte, -1 = not yet with these settings */
/* The way to a chip that has answered and may be charging, and its complement. The pair outlives a
 * restart, after which the settings may no longer lead to the chip. A loss of power spoils it, and
 * switches the charger off as well. */
static __noinit uint32_t s_kept[2];

static const struct SensorData *npm1300_config(void)
{
	const struct od_config *cfg = opendisplay_get_global_config();

	/* Settings that were read only in part do not say what cell this is. */
	if (cfg == NULL || !cfg->loaded) {
		return NULL;
	}
	for (uint8_t i = 0; i < cfg->sensor_count; i++) {
		if (cfg->sensors[i].sensor_type == OD_SENSOR_TYPE_NPM1300) {
			return &cfg->sensors[i];
		}
	}
	return NULL;
}

static uint8_t npm1300_addr_7bit(const struct SensorData *s)
{
	uint8_t a = s->i2c_addr_7bit;

	if (a == 0u || a == 0xFFu) {
		return NPM1300_DEFAULT_ADDR_7BIT;
	}
	return a;
}

/* SCL, SDA and address in one word, 0 = none. */
static uint32_t npm1300_way(const struct SensorData *s)
{
	const struct DataBus *bus = od_config_data_bus(opendisplay_get_global_config(), s->bus_id);

	if (bus == NULL) {
		return 0u;
	}
	return bus->pin_1 | ((uint32_t)bus->pin_2 << 8) | ((uint32_t)npm1300_addr_7bit(s) << 16);
}

static uint32_t npm1300_kept(void)
{
	return s_kept[1] == ~s_kept[0] ? s_kept[0] : 0u;
}

static void npm1300_keep(uint32_t way)
{
	s_kept[0] = way;
	s_kept[1] = ~way;
}

static bool npm1300_reg_write(const struct SensorData *s, uint8_t base, uint8_t offset,
			      const uint8_t *data, size_t len)
{
	uint8_t buf[8];

	if (len + 2u > sizeof(buf) || s->bus_id == 0xFFu) {
		return false;
	}
	buf[0] = base;
	buf[1] = offset;
	if (len > 0u) {
		memcpy(&buf[2], data, len);
	}
	return od_hal_i2c_write(s->bus_id, npm1300_addr_7bit(s), buf,
				(uint16_t)(2u + len)) == OD_HAL_I2C_OK;
}

static bool npm1300_reg_write_u8(const struct SensorData *s, uint8_t base, uint8_t offset,
				 uint8_t value)
{
	return npm1300_reg_write(s, base, offset, &value, 1u);
}

static bool npm1300_reg_read(const struct SensorData *s, uint8_t base, uint8_t offset,
			     uint8_t *data, size_t len)
{
	uint8_t hdr[2] = {base, offset};

	if (s->bus_id == 0xFFu) {
		return false;
	}
	/* Repeated START: the register pointer and the read are one transaction. */
	return od_hal_i2c_write_read(s->bus_id, npm1300_addr_7bit(s), hdr, sizeof(hdr),
				     data, (uint16_t)len) == OD_HAL_I2C_OK;
}

static uint8_t soc_from_voltage(float volts)
{
	if (volts < 3.30f) {
		return 0u;
	}
	if (volts >= 4.20f) {
		return 100u;
	}
	return (uint8_t)((volts - 3.30f) * (100.0f / 0.90f));
}

/* True when every value below comes from this call. */
static bool npm1300_sample(const struct SensorData *s)
{
	/*
	 * Trigger VBAT (+ TEMP + DIE tasks as consecutive writes, matching the
	 * Zephyr npm13xx_charger sample_fetch burst), wait, then read results.
	 * Voltage: millivolts = code * 5000 / 1024 (datasheet / Zephyr driver).
	 */
	const uint8_t tasks[3] = {1u, 1u, 1u};
	uint8_t results[11];
	uint8_t chg_stat;
	uint8_t enabled;

	if (s->bus_id == 0xFFu) {
		od_log_info("nPM1300: no data_bus assigned (bus_id 0xFF); not probed");
		return false;
	}

	if (!npm1300_reg_write(s, NPM1300_ADC_BASE, NPM1300_ADC_TASK_VBAT, tasks, sizeof(tasks))) {
		od_log_info("nPM1300: ADC task NACK (addr=0x%02X bus=%u)",
		       (unsigned)npm1300_addr_7bit(s), (unsigned)s->bus_id);
		return false;
	}

	/* A chip that has not switched off yet stays the one that is kept. */
	if (npm1300_kept() == 0u) {
		npm1300_keep(npm1300_way(s));
	}

	const bool status_ok =
		npm1300_reg_read(s, NPM1300_CHGR_BASE, NPM1300_CHGR_CHG_STAT, &chg_stat, 1u) &&
		npm1300_reg_read(s, NPM1300_CHGR_BASE, NPM1300_CHGR_ERR_REASON, &s_error, 1u) &&
		npm1300_reg_read(s, NPM1300_CHGR_BASE, NPM1300_CHGR_EN_SET, &enabled, 1u);
	k_busy_wait(NPM1300_ADC_CONV_TIME_US * 4u);

	if (!status_ok ||
	    !npm1300_reg_read(s, NPM1300_ADC_BASE, NPM1300_ADC_RESULTS, results, sizeof(results))) {
		od_log_info("nPM1300: ADC results read failed");
		return false;
	}

	uint8_t msb_vbat = results[1];
	uint8_t msb_die = results[3];
	uint8_t lsb_a = results[5];
	uint16_t code = (uint16_t)(((uint16_t)msb_vbat << NPM1300_ADC_MSB_SHIFT) |
				   (lsb_a & NPM1300_ADC_LSB_MASK));
	int32_t mv = (int32_t)code * 5000 / 1024;
	const int32_t die = ((int32_t)msb_die << NPM1300_ADC_MSB_SHIFT) |
			    ((lsb_a >> NPM1300_ADC_LSB_DIE_SHIFT) & NPM1300_ADC_LSB_MASK);

	s_batt_v = (float)mv / 1000.0f;
	/* Below threshold is a successfully measured steady state -- no battery fitted, or a flat
	 * one -- not a fault, so it is not logged at any level. It repeats on every retry of every
	 * poll, and npm1300_publish_msd() already reports it on the wire as 0xFF. */
	s_gauge_ok = s_batt_v > 0.5f;
	s_charging = (chg_stat & NPM1300_CHG_STAT_CHARGING) != 0u && s_error == 0u;
	s_die_dc = (int16_t)((3946700 - die * 7926) / 1000);   /* degC = 394.67 - 0.7926 * code */
	s_enabled = (enabled & 1u) != 0u;
	if ((chg_stat & NPM1300_CHG_STAT_FULL) != 0u && s_error == 0u) {
		s_timeouts = 0u;
	}
	return true;
}

/* True when the last attempt has measured, 0 V included: no battery, or one that its protection has
 * cut off. */
static bool npm1300_sample_retries(const struct SensorData *s, unsigned attempts)
{
	bool measured = false;

	for (unsigned i = 0u; i < attempts; i++) {
		measured = npm1300_sample(s);
		if (measured && s_gauge_ok) {
			break;
		}
		k_msleep(5);
	}
	return measured;
}

static uint32_t npm1300_cell_mah(void)
{
	const uint8_t *mah = opendisplay_get_global_config()->power_option.battery_capacity_mah;

	return (uint32_t)mah[0] | ((uint32_t)mah[1] << 8) | ((uint32_t)mah[2] << 16);
}

/* Only a cell the settings call a LiPo, of a known size. The chip's input for the temperature of the
 * cell is a fixed resistor on the XIAO nRF54LM20A and always reads 25 degC. The chip's own temperature, a
 * few degrees above the air, keeps a cell from being charged in frost or heat. A board that is wired in
 * another way does not charge. */
static bool npm1300_may_charge(void)
{
	const struct PowerOption *p = &opendisplay_get_global_config()->power_option;
	const bool charging = s_charger_on && s_charging;

	return NPM1300_CHARGES_HERE &&
	       (p->power_mode == OD_POWER_MODE_BATTERY || p->power_mode == OD_POWER_MODE_SOLAR) &&
	       (p->capacity_estimator == OD_CAPACITY_EST_LI_ION ||
		p->capacity_estimator == OD_CAPACITY_EST_SEEED_LI_ION) &&
	       npm1300_cell_mah() >= NPM1300_CHARGE_MIN_MAH &&
	       s_die_dc >= (charging ? NPM1300_STAY_MIN_DC : NPM1300_START_MIN_DC) &&
	       s_die_dc <= (charging ? NPM1300_STAY_MAX_DC : NPM1300_START_MAX_DC);
}

/* A fault stops the charger until USB is plugged in again, which clears it in the chip, or until the
 * device restarts. Two exceptions are cleared here after an hour, but in a row only as often as a cell of
 * this size can need it: the chip's charge timer of seven hours, too short for a large cell at 100 mA, and
 * its trickle timer of ten minutes when the cell is not empty. Then the source was too weak for 100 mA,
 * for example a solar panel at dawn, and the chip fell back to 10 mA. A full battery, or a fault that USB
 * has cleared, ends the row. */
static bool npm1300_fault_holds(uint32_t now)
{
	if (s_error == 0u) {
		if (s_fault) {
			s_timeouts = 0u;
		}
		s_fault = false;
	} else if (!s_fault) {
		s_fault = true;
		s_fault_ms = now;
		od_log_info("nPM1300: charger fault 0x%02X", (unsigned)s_error);
	}
	const bool passes = s_error == NPM1300_ERR_CHARGE_TIMEOUT ||
			    (s_error == NPM1300_ERR_TRICKLE_TIMEOUT && s_batt_v >= NPM1300_NOT_EMPTY_V);

	return s_fault && s_started &&
	       (!passes || s_timeouts >= NPM1300_TIMEOUTS_MAX ||
		s_timeouts >= npm1300_cell_mah() / NPM1300_TIMEOUT_MAH ||
		(now - s_fault_ms) < NPM1300_TIMEOUT_PAUSE_MS);
}

static bool npm1300_charger_off(const struct SensorData *s)
{
	if (!npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_EN_CLR, 1u)) {
		return false;
	}
	if (s_charger_on) {
		od_log_info("nPM1300: charger off");
	}
	s_charger_on = s_charging = false;
	if (npm1300_kept() == npm1300_way(s)) {
		npm1300_keep(0u);
	}
	return true;
}

/* The same for a charger that did not obey before its settings were replaced or the device restarted,
 * over the pins of that time. */
static void npm1300_left_off(void)
{
	static const uint8_t off[3] = {NPM1300_CHGR_BASE, NPM1300_CHGR_EN_CLR, 1u};
	const uint32_t way = npm1300_kept();
	struct od_i2c_bus bus;

	if (way != 0u && !s_charger_on &&
	    od_i2c_init(&bus, (uint8_t)way, (uint8_t)(way >> 8), 100000u, true, true) &&
	    od_i2c_write_ex(&bus, (uint8_t)(way >> 16), off, sizeof(off), true) == OD_I2C_RES_OK) {
		npm1300_keep(0u);
		s_charging = false;
		od_log_info("nPM1300: charger off");
	}
}

static bool npm1300_charger_start(const struct SensorData *s)
{
	static const uint8_t current[2] = {NPM1300_ISET_100MA_MSB, 0u};
	/* The end of the charge, the same for a warm cell, and the end of the 10 mA. */
	static const uint8_t volts[3] = {NPM1300_VTERM_4V10, NPM1300_VTERM_4V00, NPM1300_TRICKLE_2V9};
	uint8_t set[sizeof(volts)];

	/* Off first: the charger takes over a new current only when it starts. */
	const bool ready =
	       npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_EN_CLR, 1u) &&
	       /* An interruption must not give a bad cell the full ten minutes or seven hours again. */
	       (s_error == 0u ||
		npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_CLEAR_TIMER, 1u)) &&
	       npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_CLEAR_ERR, 1u) &&
	       npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_RELEASE_ERR, 1u) &&
	       /* Another program may have switched these off, and no restart brings them back. */
	       npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_DISABLE_CLR,
				    NPM1300_RECHARGE_AND_NTC) &&
	       /* Below 2.1 V too: a cell that its protection has cut off reads 0 V. It gets 10 mA, and
	        * the chip gives up after ten minutes when that does not bring it to 2.9 V. */
	       npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_VBATLOW, 1u) &&
	       npm1300_reg_write_u8(s, NPM1300_ADC_BASE, NPM1300_ADC_NTC_TYPE, NPM1300_NTC_10K) &&
	       npm1300_reg_write_u8(s, NPM1300_ADC_BASE, NPM1300_ADC_TASK_AUTO, 1u) &&
	       /* After a reset the chip takes 100 mA from USB: too little for board and battery. */
	       npm1300_reg_write_u8(s, NPM1300_VBUS_BASE, NPM1300_VBUS_ILIM_START, NPM1300_ILIM_500MA) &&
	       npm1300_reg_write_u8(s, NPM1300_VBUS_BASE, NPM1300_VBUS_ILIM, NPM1300_ILIM_500MA) &&
	       npm1300_reg_write_u8(s, NPM1300_VBUS_BASE, NPM1300_VBUS_ILIM_TASK, 1u) &&
	       npm1300_reg_write(s, NPM1300_CHGR_BASE, NPM1300_CHGR_ISET, current, sizeof(current)) &&
	       npm1300_reg_write(s, NPM1300_CHGR_BASE, NPM1300_CHGR_VTERM, volts, sizeof(volts)) &&
	       npm1300_reg_read(s, NPM1300_CHGR_BASE, NPM1300_CHGR_VTERM, set, sizeof(set)) &&
	       memcmp(set, volts, sizeof(set)) == 0;

	if (!ready) {
		return false;
	}
	s_started = true;    /* the chip may start and its answer get lost */
	return npm1300_reg_write_u8(s, NPM1300_CHGR_BASE, NPM1300_CHGR_EN_SET, 1u);
}

/* Measures, decides whether the battery may be charged, and switches the charger. The chip starts
 * with its charger off and forgets its registers whenever it loses power, also in hibernate. A charger
 * that is on begins by itself when USB is plugged in, and draws nothing until then. */
static void npm1300_check(const struct SensorData *s, unsigned attempts)
{
	const bool follow_up = s_checked && s_check_wait_ms == NPM1300_CHECK_STARTED_MS;
	/* A second chip waits until the one that is kept has switched off. A firmware on trial charges
	 * nothing, and neither does an update: the one before it, or an older one, may come back and
	 * leave the charger alone. */
	const bool allowed = npm1300_sample_retries(s, attempts) && npm1300_may_charge() &&
			     od_health_app_confirmed() && npm1300_kept() == npm1300_way(s) &&
			     !od_smp_update_running(k_uptime_get_32());
	const uint32_t now = k_uptime_get_32();
	const bool fault = allowed && npm1300_fault_holds(now);
	bool started = false;

	if (!allowed || (fault && !s_charger_on)) {
		(void)npm1300_charger_off(s);
	} else if (!fault && (s_error != 0u || !s_enabled || !s_charger_on)) {
		if (s_fault && s_started) {
			s_timeouts++;
		}
		s_fault = false;
		started = npm1300_charger_start(s);
		od_log_info("nPM1300: charger %s", started ? "on" : "did not start");
		if (started) {
			s_charger_on = true;
		} else {
			(void)npm1300_charger_off(s);
		}
	}
	s_checked = true;
	s_check_ms = now;
	/* A start that did not last a second is not repeated every second. */
	s_check_wait_ms = started && !follow_up ? NPM1300_CHECK_STARTED_MS : NPM1300_CHECK_MS;
}

bool opendisplay_sensor_npm1300_is_configured(void)
{
	return npm1300_config() != NULL;
}

float opendisplay_sensor_npm1300_voltage_volts(void)
{
	return s_gauge_ok ? s_batt_v : -1.0f;
}

/* True when the advertisement cannot wait for its next refresh: a battery came or went, or its
 * charging began or ended. */
static bool npm1300_publish_msd(const struct SensorData *s)
{
	uint8_t packed = 0xFFu;

	if (s == NULL || s->msd_data_start_byte == 0xFFu || s->msd_data_start_byte > 10u) {
		return false;
	}
	if (s_gauge_ok) {
		packed = soc_from_voltage(s_batt_v);
		if (s_charging) {
			packed |= NPM1300_MSD_CHARGING_BIT;
		}
	}
	opendisplay_ble_set_dynamic_byte(s->msd_data_start_byte, packed);

	const bool changed = s_published < 0 ||
			     ((packed ^ s_published) & NPM1300_MSD_CHARGING_BIT) != 0 ||
			     (packed == 0xFFu) != (s_published == 0xFF);

	s_published = packed;
	return changed;
}

void opendisplay_sensor_npm1300_init(void)
{
	const struct SensorData *s = npm1300_config();

	if (s == NULL) {
		npm1300_left_off();
		return;
	}
	k_msleep(30);
	npm1300_check(s, 5u);
	(void)npm1300_publish_msd(s);
	if (!s_gauge_ok) {
		od_log_info("nPM1300: I2C sample failed (bus/config)");
		return;
	}
	od_log_info("nPM1300: VBAT=%d mV (config I2C)", (int)(s_batt_v * 1000.0f));
}

void opendisplay_sensor_npm1300_poll(void)
{
	const struct SensorData *s = npm1300_config();
	const uint32_t now = k_uptime_get_32();
	/* Asked on every pass, so that an old update is forgotten in time. A new one can end before the
	 * next check, so a charger that may be on is switched off right away. */
	const bool update = od_smp_update_running(now);
	const uint32_t wait_ms = update && npm1300_kept() != 0u ? NPM1300_CHECK_STARTED_MS
								: s_check_wait_ms;

	if ((s == NULL && npm1300_kept() == 0u) || (s_checked && (now - s_check_ms) < wait_ms)) {
		return;
	}
	npm1300_left_off();
	if (s == NULL) {
		s_checked = true;
		s_check_ms = now;
		s_check_wait_ms = NPM1300_CHECK_MS;
		return;
	}
	npm1300_check(s, 3u);
	/* Without a battery value this is silent: the common cause is an absent battery, a standing
	 * condition that would otherwise reprint every poll forever. */
	if ((s_check_wait_ms == NPM1300_CHECK_MS || s_published < 0) && npm1300_publish_msd(s)) {
		opendisplay_ble_update_msd(true);
	}
}

void opendisplay_sensor_npm1300_release(void)
{
	const struct SensorData *s = npm1300_config();

	npm1300_left_off();
	if (s != NULL) {
		bool off = false;

		for (unsigned i = 0u; !off && i < 3u; i++) {
			off = npm1300_charger_off(s);
		}
		if (s_published >= 0) {
			opendisplay_ble_set_dynamic_byte(s->msd_data_start_byte, 0u);
		}
	}
	s_charger_on = s_checked = false;
	s_published = -1;
}

void opendisplay_sensor_npm1300_enter_hibernate(void)
{
	const struct SensorData *s = npm1300_config();
	uint8_t timer[3] = {0u, 0u, 0u};

	if (s == NULL) {
		od_log_info("nPM1300: hibernate skipped (no sensor config)");
		return;
	}
	od_log_info("nPM1300: entering hibernate");
	(void)npm1300_reg_write(s, NPM1300_TIME_BASE, NPM1300_TIME_TIMER, timer, sizeof(timer));
	(void)npm1300_reg_write_u8(s, NPM1300_TIME_BASE, NPM1300_TIME_LOAD, 1u);
	k_msleep(1);
#if OD_CAP_STORE_DISPLAY
	/* The hibernate task can cut power before the display loop runs again. */
	if (s->bus_id != 0xFFu) {
		od_store_display_drop();
	}
#endif
	(void)npm1300_reg_write_u8(s, NPM1300_SHIP_BASE, NPM1300_SHIP_HIBERNATE, 1u);
}
