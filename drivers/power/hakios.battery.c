/*
 * Battery monitor for Xiaomi redwood (POCO X5 Pro).
 *
 * The phone selects PM7325B and qcom,battery-charger over PMIC GLINK/ADSP, not
 * the local PM7250B/QG layout.  The resident UEFI contains the matching
 * Qualcomm charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
hakios_battery_temperature(void)
{
	return battery_temperature_c;
}

SYSCTL_DECL(_kern_hakios);              /* the node is drivers/core/hakios.platform.c's: every driver hangs its sysctls there */
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

extern void HakiosBatteryReport(const void *state, unsigned size);     /* drivers/power/hakios.battery.cpp */

static int filtered_soc_percent = -1;

/* Darwin sees the same reading through the power source, or it shows no battery at all (only the DSP path used to tell it). */
static void
battery_tell_darwin(const struct loader_battery *sample)
{
	struct hakios_battery_state state;
	bool external = (sample->flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	bool charging = (sample->flags & LOADER_BATTERY_CHARGING) != 0;
	int target_soc = sample->soc_percent;

	if (filtered_soc_percent < 0) {
		filtered_soc_percent = target_soc;
	} else if (charging) {
		/* While charging, smooth large jumps to at most +2% per poll (5s) */
		if (target_soc > filtered_soc_percent + 2) {
			filtered_soc_percent += 2;
		} else {
			filtered_soc_percent = target_soc;
		}
	} else {
		/* When discharging, filter out sudden glitch drops (> 2% in 5s) while cell voltage is healthy (> 3400 mV) */
		if (target_soc < filtered_soc_percent - 2 && sample->voltage_mv > 3400) {
			filtered_soc_percent--;
		} else if (target_soc > filtered_soc_percent + 2) {
			/* If newly calibrated higher hardware SOC arrives, step up smoothly (+2% per poll) */
			filtered_soc_percent += 2;
		} else {
			filtered_soc_percent = target_soc;
		}
	}

	bzero(&state, sizeof(state));
	state.size = sizeof(state);
	state.percent_hundredths = filtered_soc_percent * 100;
	state.voltage_uv = (sample->flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample->voltage_mv * 1000 : 0;
	state.current_ua = sample->current_ma * 1000;
	state.temperature_hundredths = sample->temperature_c * 100;
	state.present = (sample->flags & LOADER_BATTERY_PRESENT) != 0;
	state.external = external;
	state.status = charging ? 1 :          /* charging */
	    external ? (filtered_soc_percent >= 100 ? 4 : 3) : 2;                /* full / not charging / discharging */
	HakiosBatteryReport(&state, sizeof(state));
}

static void
battery_poll(void)
{
	struct loader_battery sample;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = sample.temperature_c;
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	battery_updates++;
	battery_tell_darwin(&sample);
}

/*
 * What the audio DSP's battery manager says (drivers/audio/hakios.adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that Darwin reads (drivers/power/hakios.battery.cpp).
 */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow an int, and a full battery would read 0%) */
	int percent = (int)(((int64_t)b->percent_hundredths + 50) / 100);

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/* (in 64 bits for the same reason: an overflow here would make a hot battery read as cold) */
	battery_temperature_c = (int)(((int64_t)b->temperature_hundredths + 50) / 100);
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_updates++;
	HakiosBatteryReport(b, sizeof(*b));
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		if (tick % 12 == 0) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}

/* ---- battery=2: veux (SM6375) I2C fuel gauge (TI BQ27Z561 @ 0x55) + charger (TI BQ25890 @ 0x6a) ---- */

#define VEUX_TLMM_PHYS          0x00500000UL
#define VEUX_TLMM_SIZE          0x100000UL
#define VEUX_GPIO_CFG(base, n)  ((base) + 0x1000UL * (n))
#define VEUX_GPIO_IO(base, n)   ((base) + 0x1000UL * (n) + 4)
#define VEUX_CFG_PULL_UP        3u
#define VEUX_CFG_OUTPUT         (1u << 9)

/* qupv3_se0_i2c (i2c@4a80000): bq27z561@55 */
#define VEUX_FG_SDA             0u
#define VEUX_FG_SCL             1u
#define VEUX_FG_ADDR            0x55u

/* qupv3_se10_i2c (i2c@4c90000): bq25890@6a */
#define VEUX_CHG_SDA            4u
#define VEUX_CHG_SCL            5u
#define VEUX_CHG_ADDR           0x6au

/*
 * The gauge's I2C is its firmware's: it needs a pause after each byte before the next one's clock. Without one it missed a
 * pulse and the byte arrived shifted right by one bit -- 4343 mV as 2270, the design's 5000 mAh (0x1388) as 0x0988 -- and
 * was reported as it came (2026-12-06, logs/225628-run.log).
 */
#define VEUX_I2C_HALF_US        10u
#define VEUX_I2C_BYTE_US        100u

static bool veux_stretched_out;         /* SCL was held low past the wait: what this transfer brought is not to be used */
static vm_offset_t veux_tlmm;
static bool veux_use_chg;

static void __printflike(1, 2)
veux_say(const char *fmt, ...)
{
	char line[320];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
}

static inline uint32_t
veux_rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
veux_wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
}

static void
veux_spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

static void
veux_i2c_line(unsigned pin, bool high)
{
	veux_wr(VEUX_GPIO_IO(veux_tlmm, pin), 0);
	veux_wr(VEUX_GPIO_CFG(veux_tlmm, pin), high ? VEUX_CFG_PULL_UP : VEUX_CFG_OUTPUT);
}

static bool
veux_i2c_in(unsigned pin)
{
	return (veux_rd(VEUX_GPIO_IO(veux_tlmm, pin)) & 1u) != 0;
}

static void
veux_i2c_scl_high(unsigned scl)
{
	uint64_t deadline;

	veux_i2c_line(scl, true);
	/* TI BQ27Z561 stretches SCL between command and data bytes; wait up to 2 ms for release. */
	nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &deadline);
	deadline += mach_absolute_time();
	while (!veux_i2c_in(scl)) {
		if (mach_absolute_time() >= deadline) {
			veux_stretched_out = true;
			break;
		}
	}
	veux_spin_us(VEUX_I2C_HALF_US);
}

static void
veux_i2c_start(unsigned sda, unsigned scl)
{
	veux_i2c_line(sda, true);
	veux_i2c_scl_high(scl);
	veux_i2c_line(sda, false);
	veux_spin_us(VEUX_I2C_HALF_US);
	veux_i2c_line(scl, false);
	veux_spin_us(VEUX_I2C_HALF_US);
}

static void
veux_i2c_stop(unsigned sda, unsigned scl)
{
	veux_i2c_line(sda, false);
	veux_spin_us(VEUX_I2C_HALF_US);
	veux_i2c_scl_high(scl);
	veux_i2c_line(sda, true);
	veux_spin_us(VEUX_I2C_HALF_US);
}

static void
veux_i2c_recover(unsigned sda, unsigned scl)
{
	veux_i2c_line(sda, true);
	veux_i2c_line(scl, true);
	veux_spin_us(VEUX_I2C_HALF_US);
	if (!veux_i2c_in(sda)) {
		for (unsigned i = 0; i < 9; i++) {
			veux_i2c_line(scl, false);
			veux_spin_us(VEUX_I2C_HALF_US);
			veux_i2c_scl_high(scl);
			if (veux_i2c_in(sda)) {
				break;
			}
		}
		veux_i2c_stop(sda, scl);
	}
}

static bool
veux_i2c_put(unsigned sda, unsigned scl, uint8_t byte)
{
	bool ack;

	for (int bit = 7; bit >= 0; bit--) {
		veux_i2c_line(sda, ((byte >> bit) & 1u) != 0);
		veux_spin_us(VEUX_I2C_HALF_US);
		veux_i2c_scl_high(scl);
		veux_i2c_line(scl, false);
		veux_spin_us(VEUX_I2C_HALF_US);
	}
	veux_i2c_line(sda, true);
	veux_spin_us(VEUX_I2C_HALF_US);
	veux_i2c_scl_high(scl);
	ack = !veux_i2c_in(sda);
	veux_i2c_line(scl, false);
	veux_spin_us(VEUX_I2C_BYTE_US);
	return ack;
}

static uint8_t
veux_i2c_get(unsigned sda, unsigned scl, bool ack)
{
	uint8_t byte = 0;

	veux_i2c_line(sda, true);
	for (int bit = 7; bit >= 0; bit--) {
		veux_spin_us(VEUX_I2C_HALF_US);
		veux_i2c_scl_high(scl);
		if (veux_i2c_in(sda)) {
			byte |= (uint8_t)(1u << bit);
		}
		veux_i2c_line(scl, false);
	}
	veux_i2c_line(sda, !ack);
	veux_spin_us(VEUX_I2C_HALF_US);
	veux_i2c_scl_high(scl);
	veux_i2c_line(scl, false);
	veux_i2c_line(sda, true);
	veux_spin_us(VEUX_I2C_BYTE_US);
	return byte;
}

static bool
veux_i2c_read_reg(unsigned sda, unsigned scl, uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len)
{
	bool ok;

	veux_stretched_out = false;
	veux_i2c_start(sda, scl);
	ok = veux_i2c_put(sda, scl, (uint8_t)(addr << 1)) && veux_i2c_put(sda, scl, reg);
	if (ok) {
		veux_i2c_start(sda, scl);
		ok = veux_i2c_put(sda, scl, (uint8_t)((addr << 1) | 1u));
		if (ok) {
			for (unsigned i = 0; i < len; i++) {
				buf[i] = veux_i2c_get(sda, scl, i + 1 < len);
			}
		}
	}
	veux_i2c_stop(sda, scl);
	veux_spin_us(VEUX_I2C_BYTE_US);
	return ok && !veux_stretched_out;
}

/*
 * A 16-bit value of the gauge: two reads in a row that agree within `apart` and lie in low..high (as signed numbers).
 * There is no checksum on these reads, and one wrong bit would be a wrong battery on the screen.
 */
static bool
bq27z561_value(uint8_t reg, int32_t low, int32_t high, int32_t apart, int32_t *out)
{
	int32_t before = 0;
	bool have = false;

	for (unsigned tries = 0; tries < 6; tries++) {
		uint8_t b[2];
		int32_t v;
		bool ok;

		hakios_i2c0_lock();
		ok = veux_i2c_read_reg(VEUX_FG_SDA, VEUX_FG_SCL, VEUX_FG_ADDR, reg, b, 2);
		if (!ok) {
			veux_i2c_recover(VEUX_FG_SDA, VEUX_FG_SCL);
		}
		hakios_i2c0_unlock();
		if (!ok) {
			have = false;
			continue;
		}
		v = b[0] | b[1] << 8;
		if (low < 0) {
			v = (int16_t)v;
		}
		if (v < low || v > high) {
			have = false;
			continue;
		}
		if (have && v - before <= apart && before - v <= apart) {
			*out = v;
			return true;
		}
		before = v;
		have = true;
	}
	return false;
}

/* A register of the charger, read twice alike. Registers are only ever read here: nothing of the charging is changed. */
static bool
bq25890_read8(uint8_t reg, uint8_t *out)
{
	for (unsigned tries = 0; tries < 4; tries++) {
		uint8_t a, b;

		if (veux_i2c_read_reg(VEUX_CHG_SDA, VEUX_CHG_SCL, VEUX_CHG_ADDR, reg, &a, 1) &&
		    veux_i2c_read_reg(VEUX_CHG_SDA, VEUX_CHG_SCL, VEUX_CHG_ADDR, reg, &b, 1) && a == b) {
			*out = a;
			return true;
		}
		veux_i2c_recover(VEUX_CHG_SDA, VEUX_CHG_SCL);
	}
	return false;
}

/*
 * The charger's bus (gpio4 and gpio5, qupv3_se10_i2c, "qcom,shared" in the stock tree) is UEFI's as well, which reads the
 * charger all the time from core 0 (hakios_bus_take(), drivers/storage/hakios.ufs.c); going to it without asking hung the
 * phone (2026-12-06, logs/230001-run.log, and again 10 s into a boot). So it is taken for each use, and the pins are put back
 * as they were found. battery=4 says each step and waits 8 s before it, long enough for the computer to fetch the log: the
 * last one said is then the one that hangs.
 */
static bool veux_chg_slow;
static uint32_t veux_chg_at = 40;       /* boot-arg battery_at=N: seconds after this driver's start to go to the charger */
static uint32_t chg_cfg[2], chg_io[2];

static bool
chg_bus_take(void)
{
	if (!hakios_bus_take()) {
		return false;
	}
	/* as found each time: UEFI's, between two of its transfers */
	chg_cfg[0] = veux_rd(VEUX_GPIO_CFG(veux_tlmm, VEUX_CHG_SDA));
	chg_cfg[1] = veux_rd(VEUX_GPIO_CFG(veux_tlmm, VEUX_CHG_SCL));
	chg_io[0] = veux_rd(VEUX_GPIO_IO(veux_tlmm, VEUX_CHG_SDA));
	chg_io[1] = veux_rd(VEUX_GPIO_IO(veux_tlmm, VEUX_CHG_SCL));
	veux_i2c_line(VEUX_CHG_SDA, true);
	veux_i2c_line(VEUX_CHG_SCL, true);
	veux_spin_us(VEUX_I2C_BYTE_US);
	return true;
}

static void
chg_bus_back(void)
{
	veux_wr(VEUX_GPIO_IO(veux_tlmm, VEUX_CHG_SDA), chg_io[0] & 2u);
	veux_wr(VEUX_GPIO_IO(veux_tlmm, VEUX_CHG_SCL), chg_io[1] & 2u);
	veux_wr(VEUX_GPIO_CFG(veux_tlmm, VEUX_CHG_SDA), chg_cfg[0]);
	veux_wr(VEUX_GPIO_CFG(veux_tlmm, VEUX_CHG_SCL), chg_cfg[1]);
	hakios_bus_give();
}

static void bq25890_settings(void);

static void
chg_announce(const char *what)
{
	if (veux_chg_slow) {
		veux_say("battery: charger: about to %s\n", what);
		delay_for_interval(8000, NSEC_PER_MSEC);
	}
}

/* true: the charger answers and may be asked from here on */
static bool
chg_steps(void)
{
	uint8_t v = 0;
	bool ok;

	chg_announce("make them inputs with a pull-up, and put them back");
	if (!chg_bus_take()) {
		return false;
	}
	veux_say("battery: charger: released, the lines read %u %u\n", veux_i2c_in(VEUX_CHG_SDA), veux_i2c_in(VEUX_CHG_SCL));
	ok = veux_i2c_in(VEUX_CHG_SDA) && veux_i2c_in(VEUX_CHG_SCL);
	chg_bus_back();
	if (!ok) {
		veux_say("battery: charger: the bus is not idle: left alone\n");
		return false;
	}
	chg_announce("send address 0x6a alone (a write of nothing)");
	if (!chg_bus_take()) {
		return false;
	}
	veux_i2c_start(VEUX_CHG_SDA, VEUX_CHG_SCL);
	ok = veux_i2c_put(VEUX_CHG_SDA, VEUX_CHG_SCL, VEUX_CHG_ADDR << 1);
	veux_i2c_stop(VEUX_CHG_SDA, VEUX_CHG_SCL);
	chg_bus_back();
	veux_say("battery: charger: 0x6a %s\n", ok ? "answers" : "DOES NOT ANSWER");
	if (!ok) {
		return false;
	}
	chg_announce("read its status, register 0x0b");
	if (!chg_bus_take()) {
		return false;
	}
	ok = bq25890_read8(0x0b, &v);
	chg_bus_back();
	veux_say("battery: charger: status %#x (%s)\n", v, ok ? "read twice alike" : "NO TWO READS ALIKE");
	if (!ok) {
		return false;
	}
	chg_announce("read its settings");
	if (!chg_bus_take()) {
		return false;
	}
	bq25890_settings();
	chg_bus_back();
	return true;
}

/* How the charger is set, once: whether it charges at all, how far and how fast (0x0c is left out: a read clears its faults) */
static void
bq25890_settings(void)
{
	static const uint8_t regs[] = { 0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x0b, 0x0d, 0x0e, 0x11, 0x12, 0x13, 0x14 };
	char line[200];
	size_t at = 0;

	for (unsigned i = 0; i < sizeof(regs); i++) {
		uint8_t v = 0;
		bool ok = bq25890_read8(regs[i], &v);

		at += (size_t)snprintf(line + at, sizeof(line) - at, ok ? " %02x=%02x" : " %02x=?", regs[i], v);
	}
	veux_say("battery: bq25890's registers:%s\n", line);
}

static void
veux_battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	int last_external = -1, last_status = -1;
	uint64_t chg_from;

	nanoseconds_to_absolutetime(veux_chg_at * NSEC_PER_SEC, &chg_from);
	chg_from += mach_absolute_time();

	/* Wait for IOKit and boot logging to come up before probing I2C. */
	delay_for_interval(3000, NSEC_PER_MSEC);

	veux_say("battery: probing bq27z561@0x55 on gpio%u/%u (cfg 0x%x/0x%x io %u/%u)\n",
	    VEUX_FG_SDA, VEUX_FG_SCL,
	    veux_rd(VEUX_GPIO_CFG(veux_tlmm, VEUX_FG_SDA)),
	    veux_rd(VEUX_GPIO_CFG(veux_tlmm, VEUX_FG_SCL)),
	    veux_i2c_in(VEUX_FG_SDA), veux_i2c_in(VEUX_FG_SCL));
	hakios_i2c0_lock();
	veux_i2c_recover(VEUX_FG_SDA, VEUX_FG_SCL);
	hakios_i2c0_unlock();
	for (unsigned tick = 0;; tick++) {
		static int32_t rem_mah, full_mah, design_mah, cycles;   /* (the last good ones stay if one read fails) */
		static uint8_t chg_r0b;
		static bool got_chg, chg_answers;
		int32_t soc, volt_mv, curr_ma, temp_dk, flags;

		if (!bq27z561_value(0x2c, 0, 100, 0, &soc) || !bq27z561_value(0x08, 2500, 4800, 60, &volt_mv) ||
		    !bq27z561_value(0x0c, -12000, 12000, 1500, &curr_ma) || !bq27z561_value(0x06, 2331, 3631, 5, &temp_dk) ||
		    !bq27z561_value(0x0a, 0, 0xfffe, 0, &flags)) {
			battery_failures++;
			if (tick == 0 || (tick % 12) == 0) {
				veux_say("battery: bq27z561@0x55: no two reads alike (failures=%llu, fg sda=%u scl=%u)\n",
				    battery_failures, veux_i2c_in(VEUX_FG_SDA), veux_i2c_in(VEUX_FG_SCL));
			}
			delay_for_interval(5000, NSEC_PER_MSEC);
			continue;
		}
		(void)bq27z561_value(0x10, 0, 10000, 5, &rem_mah);
		(void)bq27z561_value(0x12, 500, 10000, 5, &full_mah);
		(void)bq27z561_value(0x3c, 500, 10000, 0, &design_mah);
		(void)bq27z561_value(0x2a, 0, 10000, 0, &cycles);
		if (veux_use_chg && !chg_answers && mach_absolute_time() >= chg_from) {
			veux_use_chg = chg_answers = chg_steps();
		}
		if (chg_answers) {
			if (chg_bus_take()) {
				got_chg |= bq25890_read8(0x0b, &chg_r0b);
				chg_bus_back();
			}
		}

		int32_t temp_c100 = temp_dk * 10 - 27315;
		bool external, charging, full;
		int status;

		if (got_chg) {
			uint8_t vbus_stat = (chg_r0b >> 5) & 7u;
			uint8_t chrg_stat = (chg_r0b >> 3) & 3u;

			external = vbus_stat != 7 && ((chg_r0b & 4u) != 0 || vbus_stat != 0);   /* (7: it feeds the port itself) */
			charging = external && (chrg_stat == 1 || chrg_stat == 2);
			full = external && (chrg_stat == 3 || soc >= 100);
		} else {
			/* the gauge alone knows only which way the current goes: a cable that just holds the battery is not seen */
			charging = external = curr_ma > 0;
			full = external && soc >= 100;
		}

		status = charging ? 1 : full ? 4 : external ? 3 : 2;

		struct hakios_battery_state st;
		bzero(&st, sizeof(st));
		st.size = sizeof(st);
		st.percent_hundredths = soc * 100;
		st.voltage_uv = volt_mv * 1000;
		st.current_ua = curr_ma * 1000;
		st.temperature_hundredths = temp_c100;
		st.present = 1;
		st.external = external ? 1 : 0;
		st.status = status;
		st.charge_uah = rem_mah * 1000;
		st.full_uah = full_mah * 1000;
		st.design_uah = design_mah * 1000;
		st.cycles = cycles;
		hakios_battery_report(&st);

		if (tick == 0 || (tick % 12) == 0 || (int)external != last_external || status != last_status) {
			veux_say("battery: bq27z561 SOC=%d%%, V=%d mV, I=%d mA, T=%d.%d C, rem=%d/%d mAh (design %d, cycles %d), "
			    "flags=0x%04x, bq25890=0x%02x(%s) -> ext=%d status=%d\n",
			    soc, volt_mv, curr_ma, temp_c100 / 100, (temp_c100 < 0 ? -temp_c100 : temp_c100) % 100 / 10,
			    rem_mah, full_mah, design_mah, cycles, flags, chg_r0b, got_chg ? "ok" : "none",
			    st.external, st.status);
			last_external = (int)external;
			last_status = status;
		}
		/*
		 * The gauge every 5 s, the charger's status twice a second: a cable put in or pulled out, or a charge that begins or
		 * ends, is told at once and not up to 5 s later. (One look is two short reads, some 3 ms of one core.)
		 */
		for (unsigned look = 0; look < 10; look++) {
			uint8_t now = chg_r0b;

			delay_for_interval(500, NSEC_PER_MSEC);
			if (chg_answers) {
				if (chg_bus_take()) {
					(void)bq25890_read8(0x0b, &now);
					chg_bus_back();
				}
				if (((now ^ chg_r0b) & 0xfcu) != 0) {
					break;
				}
			} else if (veux_use_chg && mach_absolute_time() >= chg_from) {
				break;
			}
		}
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	if (enabled >= 2 && enabled <= 4) {
		veux_use_chg = enabled >= 3;
		veux_chg_slow = enabled == 4;
		PE_parse_boot_argn("battery_at", &veux_chg_at, sizeof(veux_chg_at));
		veux_tlmm = ml_io_map(VEUX_TLMM_PHYS, VEUX_TLMM_SIZE);
		if (veux_tlmm == 0) {
			veux_say("battery: failed to map TLMM 0x%lx\n", VEUX_TLMM_PHYS);
			return;
		}
		veux_say("battery: veux I2C mode=%u (bq27z561@0x55 on gpio%u/%u%s); polling every 5 s\n",
		    enabled, VEUX_FG_SDA, VEUX_FG_SCL, veux_use_chg ? " + bq25890@0x6a on gpio4/5" : "");
		if (kernel_thread_start(veux_battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
		return;
	}
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	/* The cache must lie inside the one page that is mapped: an address near its end would be read past the mapping. */
	if ((shared_pa & (LOADER_PAGE_SIZE - 1)) + sizeof(struct loader_battery) > LOADER_PAGE_SIZE) {
		printf("battery: battery_shared_pa %#llx: the cache would cross the end of its page\n", shared_pa);
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 5 seconds\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
