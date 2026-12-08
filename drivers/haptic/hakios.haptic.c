/*
 * The vibration motor of the Moto G85 (blair/malmo): a linear resonant actuator driven by an
 * Awinic AW86927 (chip ID 0x9270, read back as 0x9270 here), Android's "haptic_hv" (Awinic's driver
 * aw_haptic_hv v1.5). Every address and number below belongs to this phone, from Android's own
 * device tree, its kernel's log and the chip's registers as Android leaves them (read from sysfs,
 * read-only):
 *
 *   I2C        the serial engine 8 (qupv3_se8_i2c at 0x4c88000, function qup12 on GPIO 19 data and
 *              20 clock, internal pull-ups, 400 kHz under Android), address 0x5a; done by hand here
 *              as for the amplifiers (hakios.speaker.c), the two pins taken for each transaction
 *              and given back as they were found
 *   reset      GPIO 89, high = running (Android: low for 5 ms, then high, at its driver's start)
 *   interrupt  GPIO 88, pulled up, low when the chip has something to say (not used: polled)
 *   the motor  f0 195.1 Hz as Android calibrated it (f0_pre 205.0 Hz, calibration data 0x2c)
 *   effects    Android's RAM waveforms, /vendor/firmware/haptic_ram.bin of the phone (fw-haptic/
 *              here, not in the repository; userland/build.sh puts it into /fw of the system image):
 *              four of them; Android plays 2 for a short tap, and 1 (the longest) is looped for a
 *              vibration of some length
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   haptic=1   a look, reading only: the pins, and whether the chip answers (its ID and registers,
 *              against what Android leaves in them). Out of Android's bootloader the reset pin is an
 *              input with a pull-down: the chip is held in reset and does not answer.
 *   haptic=2   ... and the reset released as Android's driver releases it (low 5 ms, then high; it
 *              stays released until the run ends), and the chip's registers read as they come out
 *              of reset, against Android's. Nothing is written to the chip.
 *   haptic=3   ... and Android's configuration written (every write read back), Android's
 *              waveforms loaded into its RAM and read back; then standby. Nothing moves.
 *   haptic=4   ... and one short effect played (haptic_effect=N, default 1: Android's effect 0)
 *   haptic=5   ... configured and loaded as for 3, and instead of the effect the motor for Darwin until
 *              the run ends: what Darwin plays on its "Actuator" device (the HAL plug-in's,
 *              userland/src/audio_plugin.c: the system's feedbacks and vibrations, CoreHaptics'
 *              patterns, UIKit's feedbacks) is written to /dev/hakios-haptic as samples of one
 *              channel, and the motor plays Android's waveforms by it: each waveform of Darwin's (a
 *              stretch of samples after a pause) a short tap (waveform 2, as Android plays a tap), and one that goes on
 *              for longer than a tap the longest waveform (1) looped, until it ends -- or
 *              for HAPTIC_MAX_MS at most, after which the motor rests for as long before it plays
 *              again. The gain follows how loud Darwin's waveform is: Android's own (0x80) from a third
 *              of full scale up, five eighths of it for the softest, never above it (gain_for()).
 *
 * Limits, whatever asks: Android's own values only (its gain 0x80, its boost and drive levels, its
 * waveforms); no effect longer than HAPTIC_MAX_MS, and the chip is told to stop and put into
 * standby when that is over whether it has stopped or not; any fault the chip reports (under-
 * voltage, over-current, over-temperature, the boost's short circuit or over-voltage), a write that
 * does not read back or a byte nobody acknowledges, and the chip is put into reset and nothing more
 * is done for the rest of the run. At the run's end (and on a panic's way out) the chip goes back
 * into reset. Nothing is written anywhere but to the chip's registers and its RAM.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);
extern void hakios_spmi_lock(void);
extern void hakios_spmi_unlock(void);
extern void hakios_i2c0_lock(void);
extern void hakios_i2c0_unlock(void);

#define ARB_CORE_PHYS           0x01c40000UL
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x01c0a000UL
#define ARB_CNFG_SIZE           0x2000UL
#define ARB_CHNLS_PHYS          0x01e00000UL
#define ARB_CHNLS_SIZE          0x2000000UL
#define ARB_OBSERVER_PHYS       0x03e00000UL
#define ARB_OBSERVER_SIZE       0x100000UL

#define SPMI_CH_COMMAND         0x00
#define SPMI_CH_CONFIG          0x04
#define SPMI_CH_STATUS          0x08
#define SPMI_CH_WDATA0          0x10
#define SPMI_CH_RDATA0          0x18
#define SPMI_STATUS_DONE        0x01
#define SPMI_CMD_EXT_WRITE      (0u << 27)
#define SPMI_CMD_EXT_READ       (1u << 27)

static vm_offset_t tlmm;
static uint32_t level;
static bool is_aw8624;
static bool broken, released, leaving;
static uint32_t drop_at;
static bool faulted;                    /* given up on for a fault the chip reported, not for a transfer that went wrong */

/* every line to the loader's log as well (and to the console when that may be written) */
static int say(const char *format, ...) __printflike(1, 2);

static inline uint32_t rd(vm_offset_t address);
static inline void wr(vm_offset_t address, uint32_t value);
static void wait_ms(uint32_t ms);

/* Power on PMIC Vibrator LDO (PM7250B slave 3, channel 390, 0x5300) */
static bool
haptic_power_on_pmic(void)
{
	vm_offset_t cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	vm_offset_t chnls = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * 390, 0x1000);
	vm_offset_t obs = ml_io_map(ARB_OBSERVER_PHYS + 0x80UL * 390, 0x80);

	if (!cnfg || !chnls || !obs) {
		say("haptic: failed to map SPMI regions for vibrator LDO\n");
		return false;
	}

	uint32_t owner_val = rd(cnfg + 0x700 + 4 * 390);
	say("haptic: PMIC channel 390 (slave 3 0x5300) owner_val = %#x (ee = %u)\n", owner_val, owner_val & 7);

	/* Check initial status via observer */
	uint8_t status1 = 0;
	hakios_spmi_lock();
	wr(obs + SPMI_CH_COMMAND, SPMI_CMD_EXT_READ | (0x08u << 4) | 0);
	uint64_t start = mach_absolute_time(), interval;
	nanoseconds_to_absolutetime(2000 * (uint64_t)NSEC_PER_USEC, &interval);
	while (!(rd(obs + SPMI_CH_STATUS) & SPMI_STATUS_DONE) && mach_absolute_time() - start < interval) {}
	status1 = (uint8_t)rd(obs + SPMI_CH_RDATA0);
	hakios_spmi_unlock();
	say("haptic: PMIC vibrator LDO 0x5308 initial status = %#x\n", status1);

	/* Set Voltage: 3.0V (0xBB) at reg 0x40 */
	hakios_spmi_lock();
	wr(chnls + SPMI_CH_CONFIG, 0);
	wr(chnls + SPMI_CH_WDATA0, 0xbb);
	wr(chnls + SPMI_CH_COMMAND, SPMI_CMD_EXT_WRITE | (0x40u << 4) | 0);
	start = mach_absolute_time();
	while (!(rd(chnls + SPMI_CH_STATUS) & SPMI_STATUS_DONE) && mach_absolute_time() - start < interval) {}
	uint32_t st_v = rd(chnls + SPMI_CH_STATUS);
	hakios_spmi_unlock();

	/* Enable LDO: 0x80 at reg 0x46 */
	hakios_spmi_lock();
	wr(chnls + SPMI_CH_CONFIG, 0);
	wr(chnls + SPMI_CH_WDATA0, 0x80);
	wr(chnls + SPMI_CH_COMMAND, SPMI_CMD_EXT_WRITE | (0x46u << 4) | 0);
	start = mach_absolute_time();
	while (!(rd(chnls + SPMI_CH_STATUS) & SPMI_STATUS_DONE) && mach_absolute_time() - start < interval) {}
	uint32_t st_en = rd(chnls + SPMI_CH_STATUS);
	hakios_spmi_unlock();

	say("haptic: PMIC LDO write 0x40=0xbb status=%#x, 0x46=0x80 status=%#x\n", st_v, st_en);

	wait_ms(10);

	/* Read back status */
	hakios_spmi_lock();
	wr(obs + SPMI_CH_COMMAND, SPMI_CMD_EXT_READ | (0x08u << 4) | 0);
	start = mach_absolute_time();
	while (!(rd(obs + SPMI_CH_STATUS) & SPMI_STATUS_DONE) && mach_absolute_time() - start < interval) {}
	status1 = (uint8_t)rd(obs + SPMI_CH_RDATA0);
	hakios_spmi_unlock();

	say("haptic: PMIC vibrator LDO 0x5308 ready status after enable = %#x\n", status1);
	return true;
}

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

static void
wait_ms(uint32_t ms)
{
	if (leaving) {
		spin_us(ms * 1000);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               0x00500000UL      /* blair's pinctrl (the redwood one was 0x0f100000) */
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_PULL_UP             3
#define CFG_OUTPUT              (1u << 9)

#define PIN_SDA                 19      /* the serial engine's first pin is the data line, the second the clock */
#define PIN_SCL                 20
#define PIN_RESET               89
#define PIN_INT                 88

/* veux (SM6375): Awinic AW8624 on qupv3_se0_i2c (shared with bq27z561@0x55 in hakios.battery.c) */
#define AW8624_PIN_SDA          0
#define AW8624_PIN_SCL          1
#define AW8624_PIN_RESET        2
#define AW8624_PIN_INT          3

static unsigned pin_sda = PIN_SDA, pin_scl = PIN_SCL, pin_reset = PIN_RESET, pin_int = PIN_INT;

static void
show_pins(void)
{
	const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { pin_sda, "I2C data" }, { pin_scl, "I2C clock" }, { pin_reset, "reset" }, { pin_int, "interrupt" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("haptic: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what, (cfg >> 2) & 15,
		    cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

static bool level_of(unsigned pin);

static uint32_t
reset_egpio_bit(void)
{
	return (rd(GPIO_CFG(pin_reset)) & 0x800u) ? 0x1000u : 0u;
}

static void
reset_pin(bool high)
{
	wr(GPIO_IO(pin_reset), high ? 2 : 0);
	/* Explicitly clear func bits [5:2] = 0, set drive 16mA (7<<6) and pull-up (3); set EGPIO_ENABLE (0x1000) if EGPIO_PRESENT (0x800) */
	wr(GPIO_CFG(pin_reset), CFG_OUTPUT | CFG_PULL_UP | (7u << 6) | reset_egpio_bit());
	released = high;
}

/*
 * Let the reset line out and report what it reads two ways: with the pad's pull-up alone (open drain,
 * the chip must not hold it down) and driven high push-pull (as Android drives it). A line that reads
 * 0 both ways is held down by something outside the pad -- an unpowered chip's protection diode, most
 * likely -- and no reset sequence can help.
 */
static void
release_and_look(unsigned attempt)
{
	uint32_t before = rd(GPIO_CFG(pin_reset)), before_io = rd(GPIO_IO(pin_reset));
	unsigned pull_up, driven;
	uint32_t pull_up_cfg, driven_cfg, driven_io;

	uint32_t egpio = reset_egpio_bit();

	wr(GPIO_IO(pin_reset), 0);
	wr(GPIO_CFG(pin_reset), CFG_PULL_UP | egpio);
	spin_us(200);
	pull_up_cfg = rd(GPIO_CFG(pin_reset));
	pull_up = level_of(pin_reset);
	wr(GPIO_IO(pin_reset), 2);
	wr(GPIO_CFG(pin_reset), CFG_OUTPUT | CFG_PULL_UP | (7u << 6) | egpio);
	spin_us(200);
	driven_cfg = rd(GPIO_CFG(pin_reset));
	driven_io = rd(GPIO_IO(pin_reset));
	driven = level_of(pin_reset);
	say("haptic: reset %u: gpio%u was cfg %#x io %#x; pull-up cfg %#x reads %u; driven cfg %#x io %#x reads %u\n",
	    attempt, pin_reset, before, before_io, pull_up_cfg, pull_up, driven_cfg, driven_io, driven);
}

/* Whether this pad reads back the line while it drives it (then the reset pin's readback means something):
 * pin 20 is the I2C clock, idle high, and nobody is talking yet. */
static void
output_selftest(void)
{
	unsigned high, low;

	wr(GPIO_IO(PIN_SCL), 2);
	wr(GPIO_CFG(PIN_SCL), CFG_OUTPUT | CFG_PULL_UP);
	spin_us(100);
	high = level_of(PIN_SCL);
	wr(GPIO_IO(PIN_SCL), 0);
	spin_us(100);
	low = level_of(PIN_SCL);
	wr(GPIO_IO(PIN_SCL), 0);
	wr(GPIO_CFG(PIN_SCL), CFG_PULL_UP);
	say("haptic: gpio%u driven high reads %u, driven low reads %u\n", PIN_SCL, high, low);
}

/* ---- I2C by hand (as in hakios.speaker.c) ---------------------------------------------------------- */

static unsigned half_us = 5;

static void
half_bit(void)
{
	spin_us(half_us);
}

static void
line(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), 0);
	wr(GPIO_CFG(pin), CFG_PULL_UP | (high ? 0 : CFG_OUTPUT));
}

static bool
level_of(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static unsigned bus_sda = PIN_SDA, bus_scl = PIN_SCL;

static void
i2c_start(void)
{
	line(bus_sda, true);
	line(bus_scl, true);
	half_bit();
	line(bus_sda, false);
	half_bit();
	line(bus_scl, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(bus_sda, false);
	half_bit();
	line(bus_scl, true);
	half_bit();
	line(bus_sda, true);
	half_bit();
}

static bool
i2c_bit(bool out)
{
	bool in;

	line(bus_sda, out);
	half_bit();
	line(bus_scl, true);
	for (unsigned stretched = 0; !level_of(bus_scl) && stretched < 100; stretched++) {
		half_bit();
	}
	half_bit();
	in = level_of(bus_sda);
	line(bus_scl, false);
	return in;
}

static bool
i2c_write(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

static uint32_t taken_cfg[2], taken_io[2];
static bool i2c0_locked;

static bool
bus_take(void)
{
	if (!leaving && bus_sda == AW8624_PIN_SDA && bus_scl == AW8624_PIN_SCL) {
		hakios_i2c0_lock();
		i2c0_locked = true;
	}
	taken_cfg[0] = rd(GPIO_CFG(bus_sda));
	taken_cfg[1] = rd(GPIO_CFG(bus_scl));
	taken_io[0] = rd(GPIO_IO(bus_sda));
	taken_io[1] = rd(GPIO_IO(bus_scl));
	line(bus_sda, true);
	line(bus_scl, true);
	half_bit();
	if (is_aw8624 && (!level_of(bus_sda) || !level_of(bus_scl))) {
		/*
		 * GPIO 0/1 is shared with TI bq27z561@0x55 (which may clock-stretch or hold SDA briefly)
		 * and starts in QUPv3 function 2. Wait briefly, then run 9-clock I2C bus recovery if needed.
		 */
		for (unsigned w = 0; w < 50 && (!level_of(bus_sda) || !level_of(bus_scl)); w++) {
			spin_us(10);
		}
		if (!level_of(bus_sda) || !level_of(bus_scl)) {
			line(bus_sda, true);
			for (unsigned c = 0; c < 9; c++) {
				line(bus_scl, false);
				half_bit();
				line(bus_scl, true);
				half_bit();
			}
			i2c_stop();
			spin_us(100);
		}
	}
	if (!level_of(bus_sda) || !level_of(bus_scl)) {
		unsigned sda_lvl = level_of(bus_sda), scl_lvl = level_of(bus_scl);

		if (!is_aw8624) {
			wr(GPIO_IO(bus_sda), taken_io[0] & 2);
			wr(GPIO_IO(bus_scl), taken_io[1] & 2);
			wr(GPIO_CFG(bus_sda), taken_cfg[0]);
			wr(GPIO_CFG(bus_scl), taken_cfg[1]);
		}
		if (i2c0_locked) {
			i2c0_locked = false;
			hakios_i2c0_unlock();
		}
		say("haptic: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", bus_sda,
		    sda_lvl, bus_scl, scl_lvl);
		return false;
	}
	return true;
}

static void
bus_give_back(void)
{
	if (is_aw8624) {
		/* Keep GPIO 0/1 in released GPIO pull-up state (do not switch back to QUPv3 func 2). */
		line(bus_sda, true);
		line(bus_scl, true);
		spin_us(100);
	} else {
		wr(GPIO_IO(bus_sda), taken_io[0] & 2);
		wr(GPIO_IO(bus_scl), taken_io[1] & 2);
		wr(GPIO_CFG(bus_sda), taken_cfg[0]);
		wr(GPIO_CFG(bus_scl), taken_cfg[1]);
	}
	if (i2c0_locked) {
		i2c0_locked = false;
		hakios_i2c0_unlock();
	}
}

#define AW_ADDRESS              0x5a

/* `count' 8-bit registers from `reg' on (the chip's address counts up, but for its RAM data port) */
static bool
regs_read_once(uint8_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(AW_ADDRESS << 1) && i2c_write(reg);
	if (answered) {
		i2c_start();
		answered = i2c_write(AW_ADDRESS << 1 | 1);
	}
	for (unsigned i = 0; answered && i < count; i++) {
		values[i] = i2c_read(i + 1 < count);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

static bool
regs_write_once(uint8_t reg, const uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(AW_ADDRESS << 1) && i2c_write(reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_write(values[i]);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

/*
 * The gauge holds the data line low for longer than the three quick tries at times (logs/133244-run.log: not at rest three times in
 * 3 ms, and the motor given up on over one read): after them, a millisecond between tries.
 */
#define AW8624_TRIES            24

static void
retry_pause(unsigned tries)
{
	if (tries < 4) {
		spin_us(200);
	} else {
		wait_ms(1);
	}
}

/*
 * veux's AW8624 is asked again: one transfer in hundreds is not acknowledged (the clock is this thread's, and
 * the gauge is on the same two wires), and a motor was given up on for the rest of the run over one read (2026-12-07,
 * logs/122953-run.log). Its registers can be read and written twice without harm.
 */
static bool
regs_read(uint8_t reg, uint8_t *values, unsigned count)
{
	for (unsigned tries = 0; tries < (is_aw8624 ? AW8624_TRIES : 1); tries++) {
		if (tries != 0) {
			retry_pause(tries);
		}
		if (regs_read_once(reg, values, count)) {
			return true;
		}
	}
	return false;
}

static bool
regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
	for (unsigned tries = 0; tries < (is_aw8624 ? AW8624_TRIES : 1); tries++) {
		if (tries != 0) {
			retry_pause(tries);
		}
		if (regs_write_once(reg, values, count)) {
			return true;
		}
	}
	return false;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define AW_RSTCFG               0x00            /* 0xaa: a soft reset */
#define AW_SYSST                0x01
#define AW_SYSINT               0x02            /* read: cleared */
#define AW_SYSINTM              0x03
#define AW_PLAYCFG1             0x06            /* [7] boost on, [6:0] its voltage */
#define AW_PLAYCFG2             0x07            /* the gain */
#define AW_PLAYCFG3             0x08            /* [1:0] the play mode: 0 RAM */
#define AW_PLAYCFG4             0x09            /* [1] stop, [0] go */
#define AW_WAVCFG1              0x0a            /* the first waveform to play, 1..127 (0: the end) */
#define AW_WAVCFG2              0x0b
#define AW_WAVCFG9              0x12            /* [7:4] how often the first is repeated, 15: until told to stop */
#define AW_BASEADDRH            0x2d
#define AW_BASEADDRL            0x2e
#define AW_GLBRD5               0x3f            /* [3:0] the state: 0 standby */
#define AW_RAMADDRH             0x40
#define AW_RAMADDRL             0x41
#define AW_RAMDATA              0x42
#define AW_SYSCTRL3             0x45            /* [5] standby, [2] the RAM open for loading */
#define AW_TMCFG                0x5b            /* 0x7d opens the analog registers 0x70.. for writing, 0 closes them */
#define AW_TRIM_LRA             0x79            /* the motor's f0 calibration */
#define AW_CHIPIDH              0x57
#define AW_CHIPIDL              0x58
#define AW_CHIPID               0x9270

/* Awinic AW8624 register map (verified from awinic-driver/aw8624/aw8624_reg.h) */
#define AW8624_REG_ID           0x00            /* chip ID: 0x24 */
#define AW8624_CHIPID           0x24
#define AW8624_REG_SYSST        0x01
#define AW8624_REG_SYSINT       0x02            /* read: cleared */
#define AW8624_REG_SYSINTM      0x03
#define AW8624_REG_SYSCTRL      0x04            /* [0] 1=standby 0=active, [3:2] 0=RAM 1=RTP 2=CONT, [5] RAMINIT */
#define AW8624_REG_GO           0x05            /* [0] 1=go 0=stop */
#define AW8624_REG_DATCTRL      0x2b            /* [6] FC, [5] LPF_ENABLE */
#define AW8624_REG_DATDBG       0x3b            /* gain (RAM/RTP) */
#define AW8624_REG_GLB_STATE    0x47            /* [3:0] 0=standby */
#define AW8624_REG_CONT_CTRL    0x48            /* [7] ZC_DETEC, [4] 0=BY_GO, [3] 0=OPEN 1=CLOSE, [0] AUTO_BRK */
#define AW8624_REG_F_PRE_H      0x49            /* 1000000000 / (f0_pre * 260) */
#define AW8624_REG_F_PRE_L      0x4a
#define AW8624_REG_TIME_NZC     0x7a
#define AW8624_REG_DRV_LVL      0x7b            /* CONT drive level (veux DTB: 0x6a) */
#define AW8624_REG_DRV_LVL_OV   0x7c            /* CONT overdrive level */

#define AW8624_SYSINT_UVLI      0x20
#define AW8624_SYSINT_FAULTS    0x66            /* OVI (0x40), UVLI (0x20), OCDI (0x04), OTI (0x02) */
#define AW8624_VEUX_F0_PRE_REG  0x0754          /* 1000000000 / (2050 * 260) = 1876 for veux 205.0 Hz LRA */
#define AW8624_VEUX_DRV_LVL     0x6a            /* veux DTB vib_cont_drv_lev */

#define SYSINT_FAULTS           0xe6            /* boost short circuit and over-voltage, under-voltage, over-current, over-temperature */
#define HAPTIC_MAX_MS           1000

static void
give_up(const char *why)
{
	broken = true;
	say("haptic: %s: THE CHIP IS PUT INTO RESET (gpio%u low) and nothing more is done\n", why, pin_reset);
	if (tlmm != 0) {
		reset_pin(false);
	}
}

static bool
get(uint8_t reg, uint8_t *value)
{
	if (!regs_read(reg, value, 1)) {
		say("haptic: %#04x NOT READ\n", reg);
		return false;
	}
	return true;
}

/* One register written and read back. */
static bool
put(uint8_t reg, uint8_t value)
{
	uint8_t after = 0;

	if (broken) {
		return false;
	}
	if (!regs_write(reg, &value, 1)) {
		say("haptic: %#04x <- %#04x NOT ACKNOWLEDGED\n", reg, value);
		give_up("a write was not acknowledged");
		return false;
	}
	if (!regs_read(reg, &after, 1)) {
		give_up("a register could not be read back");
		return false;
	}
	for (unsigned tries = 0; is_aw8624 && after != value && tries < 3; tries++) {
		spin_us(500);
		if (!regs_write(reg, &value, 1) || !regs_read(reg, &after, 1)) {
			give_up("a register could not be written again");
			return false;
		}
	}
	say("haptic: %#04x <- %#04x, reads %#04x%s\n", reg, value, after, after == value ? "" : ": NOT AS WRITTEN");
	if (after != value) {
		give_up("a register did not read back as written");
		return false;
	}
	return true;
}

/* The chip's interrupt flags (reading clears them): false, and the chip given up on, if one is a fault. */
static bool
healthy(const char *when)
{
	uint8_t flags = 0;

	if (is_aw8624) {
		if (!get(AW8624_REG_SYSINT, &flags)) {
			give_up("the flags could not be read");
			return false;
		}
		/*
		 * Under-voltage is kept in the register from whenever it was until it is read, and the motor's start is enough to set it
		 * with the battery at 4.2 V: the motor was switched off for the run after two taps (2026-12-07, logs/123416-run.log).
		 * Awinic's driver notes it and goes on. So it counts only if it is there again 2 ms after it was read away; the others
		 * (over-current, over-temperature, over-voltage) count at once.
		 */
		if ((flags & AW8624_SYSINT_FAULTS) == AW8624_SYSINT_UVLI) {
			static unsigned dips;

			wait_ms(2);
			if (!get(AW8624_REG_SYSINT, &flags)) {
				give_up("the flags could not be read");
				return false;
			}
			if (!(flags & AW8624_SYSINT_UVLI) && dips++ < 5) {
				say("haptic: %s: a short under-voltage, over by now: it goes on\n", when);
			}
		}
		if (flags & AW8624_SYSINT_FAULTS) {
			say("haptic: %s: AW8624 reports %#04x:%s%s%s%s\n", when, flags,
			    flags & 0x40 ? " OVER-VOLTAGE" : "", flags & 0x20 ? " UNDER-VOLTAGE" : "",
			    flags & 0x04 ? " OVER-CURRENT" : "", flags & 0x02 ? " OVER-TEMPERATURE" : "");
			faulted = true;
			give_up("a fault");
			return false;
		}
		return true;
	}
	if (!get(AW_SYSINT, &flags)) {
		give_up("the flags could not be read");
		return false;
	}
	if (flags & SYSINT_FAULTS) {
		say("haptic: %s: the chip reports %#04x:%s%s%s%s%s\n", when, flags, flags & 0x80 ? " BOOST SHORT CIRCUIT" : "",
		    flags & 0x40 ? " BOOST OVER-VOLTAGE" : "", flags & 0x20 ? " UNDER-VOLTAGE" : "", flags & 0x04 ? " OVER-CURRENT" : "",
		    flags & 0x02 ? " OVER-TEMPERATURE" : "");
		faulted = true;
		give_up("a fault");
		return false;
	}
	return true;
}

/* Android's registers as its driver leaves them, read from the phone's sysfs (fw-haptic/android/haptic-sysfs.txt) */
static const uint8_t android_regs[0x7d] = {
	[0x00] = 0x82, [0x01] = 0x10, [0x02] = 0x11, [0x03] = 0x59, [0x04] = 0x09, [0x05] = 0x00, [0x06] = 0xd0, [0x07] = 0x80,
	[0x08] = 0x00, [0x09] = 0x00, [0x0a] = 0x02, [0x18] = 0x1e, [0x19] = 0x8d, [0x1a] = 0x56, [0x1b] = 0x06,
	[0x1c] = 0x58, [0x1d] = 0xff, [0x1e] = 0x59, [0x1f] = 0x04, [0x20] = 0x14, [0x21] = 0x08, [0x22] = 0x0f, [0x23] = 0x0c,
	[0x24] = 0x62, [0x25] = 0x07, [0x26] = 0xac, [0x27] = 0x07, [0x28] = 0xa6, [0x29] = 0xd4, [0x2a] = 0x7f, [0x2b] = 0x7f,
	[0x2c] = 0x7f, [0x2d] = 0x08, [0x2f] = 0x46, [0x33] = 0x01, [0x34] = 0x01, [0x35] = 0x01, [0x36] = 0x02, [0x37] = 0x02,
	[0x38] = 0x02, [0x3b] = 0x05, [0x3c] = 0x08, [0x3e] = 0x1b, [0x40] = 0x08, [0x41] = 0x03, [0x45] = 0x12, [0x46] = 0x09,
	[0x47] = 0x5a, [0x49] = 0x28, [0x4a] = 0xbf, [0x4b] = 0x32, [0x4d] = 0x24, [0x4e] = 0x04, [0x4f] = 0x06, [0x50] = 0xac,
	[0x51] = 0xb3, [0x57] = 0x92, [0x58] = 0x70, [0x59] = 0x03, [0x5a] = 0xe8, [0x5d] = 0xf5, [0x5e] = 0x0d, [0x5f] = 0xf5,
	[0x60] = 0x41, [0x61] = 0x81, [0x62] = 0x5d, [0x63] = 0x0e, [0x64] = 0xf3, [0x68] = 0x05, [0x69] = 0x21, [0x6b] = 0x02,
	[0x6c] = 0x15, [0x6d] = 0x89, [0x6e] = 0xc2, [0x6f] = 0x48, [0x70] = 0x0f, [0x71] = 0x93, [0x72] = 0x69, [0x73] = 0xa4,
	[0x74] = 0x89, [0x75] = 0x88, [0x77] = 0x40, [0x79] = 0x2d,
};

/* What the chip holds now, against Android's (registers 0x00..0x7c; 0x32 and 0x42 are data ports, not read). */
static void
show_registers(void)
{
	unsigned differ = 0;

	for (unsigned reg = 0; reg <= 0x7c; reg++) {
		uint8_t value = 0;

		if (reg == 0x32 || reg == 0x42) {
			continue;
		}
		if (!regs_read((uint8_t)reg, &value, 1)) {
			say("haptic: %#04x NOT READ\n", reg);
			return;
		}
		if (value != android_regs[reg]) {
			differ++;
			say("haptic: %#04x = %#04x (Android leaves %#04x)\n", reg, value, android_regs[reg]);
		}
	}
	say("haptic: %u registers differ from what Android leaves in them\n", differ);
}

static void
scan_bus(unsigned sda, unsigned scl)
{
	bus_sda = sda;
	bus_scl = scl;
	say("haptic: scanning I2C bus SDA=%u SCL=%u:\n", sda, scl);
	for (unsigned address = 1; address < 128; address++) {
		bool answered;

		if (!bus_take()) {
			break;
		}
		i2c_start();
		answered = i2c_write((uint8_t)(address << 1));
		i2c_stop();
		bus_give_back();
		if (answered) {
			say("haptic:   I2C ACK at address %#04x on SDA=%u SCL=%u\n", address, sda, scl);
		}
	}
}

static bool
chip_answers(void)
{
	uint8_t id[2] = { 0, 0 };

	if (!regs_read(AW_CHIPIDH, id, 2)) {
		return false;
	}
	say("haptic: the chip at %#x is %#06x%s\n", AW_ADDRESS, id[0] << 8 | id[1], (id[0] << 8 | id[1]) == AW_CHIPID ? ", an AW86927" :
	    ": NOT THE AW86927 EXPECTED");
	return (id[0] << 8 | id[1]) == AW_CHIPID;
}

/*
 * Android's configuration: the registers its driver sets (and the mainline Linux driver aw86927.c sets the
 * same way), with Android's values -- those that differ from the chip's own after a reset, as the phone
 * showed (haptic=2). Not written: the status and interrupt flags, the RAM's address and data ports, the
 * results of the chip's measurements (0x25..0x28: they do not take what is written, they are what its f0
 * tracking found under Android; 0x4f, 0x51, 0x59, 0x5a likewise), and what is set for each playing (0x08 the mode,
 * 0x0a/0x12 the waveform and its repeats). The values are all read from the chip as Android leaves it.
 */
static const uint8_t android_config[][2] = {
	{ 0x03, 0x59 },         /* the interrupt mask */
	{ 0x06, 0xd0 },         /* PLAYCFG1: boost on (0x80), voltage setting 0x50 (Android's vmax 8500 mV) */
	{ 0x1a, 0x56 },         /* CONTCFG3 */
	{ 0x1d, 0xff },         /* CONTCFG6: f0 tracking on, the first drive level 0x7f */
	{ 0x1e, 0x59 },         /* CONTCFG7: the second drive level */
	{ 0x20, 0x14 },
	{ 0x22, 0x0f },
	{ 0x2f, 0x46 },         /* the FIFO's thresholds */
	{ 0x36, 0x02 }, { 0x37, 0x02 }, { 0x38, 0x02 },  /* the trigger pins' waveforms (the triggers stay off) */
	{ 0x39, 0x00 }, { 0x3a, 0x00 },  /* ... and off */
	{ 0x46, 0x09 },         /* SYSCTRL4: 24 kHz waveforms, the gain applied as it is */
	{ 0x47, 0x5a },
};
/*
 * ... and the analog ones, behind AW_TMCFG (the boost: skip mode, peak current 3.45 A, peak back, slew).
 * These too are Android's: what the phone's registers hold under Android (they differ from the chip's
 * own after a reset, so Android's driver set them); mainline Linux's aw86927.c sets the same values.
 */
static const uint8_t android_analog[][2] = {
	{ 0x70, 0x0f }, { 0x71, 0x93 }, { 0x72, 0x69 }, { 0x74, 0x89 }, { 0x75, 0x88 },
	{ AW_TRIM_LRA, 0x2c },  /* Android's f0 calibration of this motor (its log: "f0_cali_data = 0x2C") */
};

/* The analog registers opened or closed for writing (AW_TMCFG reads back as 0 either way: what tells is that the writes stick). */
static bool
unlock(bool open)
{
	uint8_t value = open ? 0x7d : 0x00;

	if (broken || !regs_write(AW_TMCFG, &value, 1)) {
		give_up("the analog registers could not be opened");
		return false;
	}
	say("haptic: %#04x <- %#04x (the analog registers %s)\n", AW_TMCFG, value, open ? "opened" : "closed");
	return true;
}

static bool
configure(void)
{
	say("haptic: Android's configuration is written\n");
	for (unsigned i = 0; i < sizeof(android_config) / sizeof(android_config[0]); i++) {
		if (!put(android_config[i][0], android_config[i][1])) {
			return false;
		}
	}
	if (!unlock(true)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(android_analog) / sizeof(android_analog[0]); i++) {
		if (!put(android_analog[i][0], android_analog[i][1])) {
			(void)unlock(false);
			return false;
		}
	}
	return unlock(false) && healthy("after the configuration");
}

static uint32_t states_seen;           /* the GLBRD5 states seen by the last wait, a bit each */

/* until the chip says it is in standby (GLBRD5 / GLB_STATE state 0), at most `ms' */
static bool
wait_standby(unsigned ms)
{
	uint8_t reg = is_aw8624 ? AW8624_REG_GLB_STATE : AW_GLBRD5;

	states_seen = 0;
	for (unsigned waited = 0; waited <= ms; waited += 2) {
		uint8_t state = 0xff;

		if (!get(reg, &state)) {
			return false;
		}
		states_seen |= 1u << (state & 0x0f);
		if ((state & 0x0f) == 0) {
			return true;
		}
		wait_ms(2);
	}
	return false;
}

/* ---- Awinic AW8624 (veux / SM6375) ------------------------------------------------------------------ */

static bool
aw8624_chip_answers(void)
{
	uint8_t id = 0;

	if (!regs_read(AW8624_REG_ID, &id, 1)) {
		return false;
	}
	say("haptic: the chip at %#x is %#04x%s\n", AW_ADDRESS, id,
	    id == AW8624_CHIPID ? ", an AW8624" : ": NOT THE AW8624 EXPECTED");
	return id == AW8624_CHIPID;
}

static void
aw8624_show_registers(void)
{
	static const uint8_t regs[] = {
		AW8624_REG_ID, AW8624_REG_SYSST, AW8624_REG_SYSINT, AW8624_REG_SYSINTM,
		AW8624_REG_SYSCTRL, AW8624_REG_GO, AW8624_REG_DATCTRL, AW8624_REG_GLB_STATE,
		AW8624_REG_CONT_CTRL, AW8624_REG_F_PRE_H, AW8624_REG_F_PRE_L,
		AW8624_REG_DRV_LVL, AW8624_REG_DRV_LVL_OV,
	};
	char line[200];
	size_t at = 0;

	for (unsigned i = 0; i < sizeof(regs); i++) {
		uint8_t v = 0;
		bool ok = regs_read(regs[i], &v, 1);

		at += (size_t)snprintf(line + at, sizeof(line) - at, ok ? " %02x=%02x" : " %02x=?", regs[i], v);
	}
	say("haptic: AW8624 registers:%s\n", line);
}

static bool
aw8624_configure(void)
{
	say("haptic: AW8624 CONT configuration (f0_pre=205.0 Hz -> %#06x, drv_lvl=%#04x)\n",
	    AW8624_VEUX_F0_PRE_REG, AW8624_VEUX_DRV_LVL);
	/* Standby, CONT mode selected (bit 3:2 = 2, bit 0 = 1 standby) */
	if (!put(AW8624_REG_SYSCTRL, 0x09) ||
	    !put(AW8624_REG_SYSINTM, 0x7f) ||
	    !put(AW8624_REG_F_PRE_H, (uint8_t)(AW8624_VEUX_F0_PRE_REG >> 8)) ||
	    !put(AW8624_REG_F_PRE_L, (uint8_t)(AW8624_VEUX_F0_PRE_REG & 0xff)) ||
	    !put(AW8624_REG_DATCTRL, 0x20) ||       /* LPF enable */
	    !put(AW8624_REG_CONT_CTRL, 0x81) ||     /* ZC_DETEC_EN | WAIT_1PERIOD | BY_GO | OPEN_PLAYBACK | AUTO_BRK_EN */
	    !put(AW8624_REG_TIME_NZC, 0x1f) ||
	    !put(AW8624_REG_DRV_LVL, AW8624_VEUX_DRV_LVL) ||
	    !put(AW8624_REG_DRV_LVL_OV, AW8624_VEUX_DRV_LVL)) {
		return false;
	}
	return healthy("after AW8624 configuration");
}

static bool
aw8624_cont_start(uint8_t drv_lvl)
{
	uint8_t go = 0x01;

	if (drv_lvl == 0) {
		drv_lvl = 1;
	}
	if (drv_lvl > AW8624_VEUX_DRV_LVL) {
		drv_lvl = AW8624_VEUX_DRV_LVL;
	}
	if (!put(AW8624_REG_DRV_LVL, drv_lvl) ||
	    !put(AW8624_REG_DRV_LVL_OV, drv_lvl) ||
	    !put(AW8624_REG_SYSCTRL, 0x08)) {       /* CONT mode + ACTIVE */
		return false;
	}
	if (!regs_write(AW8624_REG_GO, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

static bool
aw8624_cont_stop(void)
{
	uint8_t stop = 0x00;

	if (!regs_write(AW8624_REG_GO, &stop, 1) || !wait_standby(50) || !put(AW8624_REG_SYSCTRL, 0x09)) {
		give_up("it does not stop");
		return false;
	}
	return true;
}

static bool
aw8624_play_effect(void)
{
	say("haptic: AW8624 short click (25 ms) + medium buzz (150 ms) at drv_lvl=%#04x\n", AW8624_VEUX_DRV_LVL);
	if (!aw8624_cont_start(AW8624_VEUX_DRV_LVL)) {
		return false;
	}
	wait_ms(25);
	if (!aw8624_cont_stop()) {
		return false;
	}
	wait_ms(150);
	if (!aw8624_cont_start(AW8624_VEUX_DRV_LVL)) {
		return false;
	}
	wait_ms(150);
	if (!aw8624_cont_stop()) {
		return false;
	}
	say("haptic: AW8624 test playback done (states=%#x)\n", states_seen);
	return healthy("after playing");
}

/*
 * Android's waveforms into the chip's RAM: the file is a checksum (16 bits, of all that follows), the
 * address the RAM's contents begin at (0x0800), and those contents -- a version byte, the start and end
 * address of each waveform, the waveforms. Written through the data port with the address counting up,
 * then read back the same way and compared.
 */
static bool
load_waveforms(void)
{
	uint64_t size = 0;
	const uint8_t *file = hakios_image_file("fw", "haptic_ram.bin", &size, NULL);
	uint32_t sum = 0, base, length;
	uint8_t address[2], back[64];

	if (file == NULL || size < 8) {
		say("haptic: no haptic_ram.bin in fw/ of the small image (fw-haptic/ when it is built)\n");
		return false;
	}
	for (uint64_t i = 2; i < size; i++) {
		sum += file[i];
	}
	if ((sum & 0xffff) != (uint32_t)(file[0] << 8 | file[1])) {
		say("haptic: haptic_ram.bin does not add up (%#x, it says %#x): not loaded\n", sum & 0xffff, file[0] << 8 | file[1]);
		return false;
	}
	base = (uint32_t)(file[2] << 8 | file[3]);
	length = (uint32_t)size - 4;
	say("haptic: Android's waveforms: %u bytes from %#x on, %u waveforms\n", length, base, (unsigned)(((file[5] << 8 | file[6]) -
	    base - 1) / 4));
	if (!wait_standby(250) || !put(AW_SYSCTRL3, (uint8_t)(android_regs[AW_SYSCTRL3] | 0x04))) {
		give_up("the RAM could not be opened");
		return false;
	}
	address[0] = (uint8_t)(base >> 8);
	address[1] = (uint8_t)base;
	if (!put(AW_BASEADDRH, address[0]) || !put(AW_BASEADDRL, address[1]) || !regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set");
		return false;
	}
	for (uint32_t at = 0; at < length; at += 32) {
		unsigned n = length - at < 32 ? length - at : 32;

		if (!regs_write(AW_RAMDATA, file + 4 + at, n)) {
			give_up("the RAM could not be written");
			return false;
		}
	}
	if (!regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set again");
		return false;
	}
	for (uint32_t at = 0; at < length; at += sizeof(back)) {
		unsigned n = length - at < sizeof(back) ? length - at : sizeof(back);

		if (!regs_read(AW_RAMDATA, back, n) || memcmp(back, file + 4 + at, n) != 0) {
			say("haptic: the RAM reads back differently at %#x\n", base + at);
			give_up("the waveforms did not load");
			return false;
		}
	}
	if (!put(AW_SYSCTRL3, android_regs[AW_SYSCTRL3])) {
		return false;
	}
	say("haptic: Android's waveforms are in the chip's RAM and read back as written\n");
	return healthy("after the waveforms");
}

/* One waveform played once (Android's effect `effect' - 1), stopped at HAPTIC_MAX_MS at the latest. */
static bool
play_effect(unsigned effect)
{
	uint64_t began = mach_absolute_time(), ended;
	bool done;

	say("haptic: waveform %u is played once, at max gain 0xff\n", effect);
	if (!wait_standby(250) || !put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)effect) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, 0x00) || !put(AW_PLAYCFG2, 0xff) || !healthy("before playing")) {
		return false;
	}
	{
		uint8_t go = 0x01;

		if (!regs_write(AW_PLAYCFG4, &go, 1)) {
			give_up("the start was not acknowledged");
			return false;
		}
	}
	wait_ms(2);
	done = wait_standby(HAPTIC_MAX_MS);
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ended);
	if (!done) {
		uint8_t stop = 0x02;

		say("haptic: STILL PLAYING after %u ms: stopped\n", HAPTIC_MAX_MS);
		(void)regs_write(AW_PLAYCFG4, &stop, 1);
		if (!wait_standby(50)) {
			give_up("it does not stop");
			return false;
		}
	}
	say("haptic: the waveform has played: back in standby after %llu ms (states seen meanwhile: %#x, a bit each; 0 is "
	    "standby)\n", ended / NSEC_PER_MSEC, states_seen);
	/* Also test CONT mode buzz for 250 ms at max gain 0xff so the motor is unmistakably felt */
	if (wait_standby(100) && put(AW_PLAYCFG3, 0x06) && put(AW_PLAYCFG2, 0xff)) {
		uint8_t go = 0x01, stop = 0x02;

		if (regs_write(AW_PLAYCFG4, &go, 1)) {
			wait_ms(250);
			(void)regs_write(AW_PLAYCFG4, &stop, 1);
			(void)wait_standby(100);
			say("haptic: CONT 250ms buzz done (states=%#x)\n", states_seen);
		}
	}
	return healthy("after playing");
}

/* ---- haptic=5: the motor for Darwin ------------------------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: samples no larger are silence */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               8000            /* how long Darwin's waveform is listened to before a tap: its loudness */
#define FOLLOW_US               20000           /* how often a vibration's strength follows Darwin's */

#define TOLD_EVENTS             24              /* the first so many taps and vibrations are each said */

static volatile uint64_t heard_us;              /* when the last write that was not silence came */
static volatile uint64_t quiet_us;              /* when the last write that was silence came */
static volatile uint64_t onset_us;              /* when Darwin's last waveform began: the first write not silence after a pause */
static volatile uint32_t heard_peak;            /* the largest sample of that waveform, or since the service last looked */
static uint64_t written_frames;
static unsigned taps, loops, capped;            /* what has been played, for the run's end */

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();

			if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
				onset_us = now;
				heard_peak = 0;
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
		} else {
			quiet_us = now_us();
		}
	}
	return error;
}

/*
 * A test's stand-in for Darwin's waveform (hakios.mic.c, mic_tap=1: the microphone hears the motor): as if
 * a write of this loudness (of 32767) had just come, or silence for 0. The service plays it with all its
 * own limits, as it plays Darwin's.
 */
void
hakios_haptic_pretend(uint32_t peak)
{
	uint64_t now = now_us();

	if (peak <= SILENT_BELOW) {
		quiet_us = now;
		return;
	}
	if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
		onset_us = now;
		heard_peak = 0;
	}
	heard_us = now;
	if (peak > heard_peak) {
		heard_peak = peak;
	}
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* Start a waveform without waiting for it: once, or (`forever') until stopped. */
static bool
start_waveform(unsigned waveform, bool forever, uint8_t gain)
{
	uint8_t go = 0x01;

	if (is_aw8624) {
		if (!aw8624_cont_start(gain)) {
			return false;
		}
		if (!forever) {
			/* Short crisp LRA tap pulse in CONT mode */
			wait_ms(18);
			return aw8624_cont_stop();
		}
		return true;
	}
	if (!put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)waveform) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, forever ? 0xf0 : 0x00) || !put(AW_PLAYCFG2, gain)) {
		return false;
	}
	if (!regs_write(AW_PLAYCFG4, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

static bool
stop_waveform(void)
{
	uint8_t stop = 0x02;

	if (is_aw8624) {
		return aw8624_cont_stop();
	}
	if (!regs_write(AW_PLAYCFG4, &stop, 1) || !wait_standby(50)) {
		give_up("it does not stop");
		return false;
	}
	return true;
}

/* the chip's state (GLBRD5 / GLB_STATE: 0 standby, non-zero while playing), 0xff if it cannot be read */
static unsigned
chip_state(void)
{
	uint8_t state = 0xff;

	return get(is_aw8624 ? AW8624_REG_GLB_STATE : AW_GLBRD5, &state) ? state & 0x0f : 0xff;
}

/*
 * How strong to play what Darwin plays. Darwin drives its Taptic Engine with waveforms far under full
 * scale for most feedbacks (a tap's peak anywhere from 1000 to 33000 of 32768, a vibration's
 * about 17000), and followed in proportion (gain = Android's * peak / full scale) most of them came
 * out at a tenth of Android's gain or less: not felt at all. Android plays its own clicks and
 * vibrations at its gain, 0x80 (AW86927) or 0x6a (AW8624 on veux). So: Android's gain from a third
 * of full scale up, and below that down to five eighths of it for the softest -- never above Android's.
 */
static uint8_t
gain_for(uint32_t peak)
{
	uint32_t top = is_aw8624 ? AW8624_VEUX_DRV_LVL : android_regs[AW_PLAYCFG2];
	uint32_t low = top * 5 / 8, third = 32767 / 3;

	return (uint8_t)(peak >= third ? top : low + (top - low) * peak / third);
}

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, followed = 0;
	uint8_t playing_gain = 0;
	unsigned follows = 0;                   /* how often the vibration playing now has changed strength */
	static int major = -1;                  /* made once: after a restart of the chip Darwin still has it open */
	static bool made;

	if (!made) {
		major = cdevsw_add(-1, &haptic_cdevsw);
	}
	if (!made && (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL)) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	made = true;
	say("haptic: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends\n");
	{
		static uint32_t drop;           /* boot-arg haptic_drop=N, a test: given up on after N taps, once, to see it come back */
		static bool asked;

		if (!asked) {
			asked = true;
			PE_parse_boot_argn("haptic_drop", &drop, sizeof(drop));
		}
		drop_at = drop;
		drop = 0;
	}
	while (!broken) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		uint8_t gain = gain_for(peak);

		switch (state) {
		case IDLE:
		case TAP:
			/*
			 * A waveform of Darwin's that has begun (after a pause: a tap of a series is a tap of its own) is
			 * a tap -- once its first milliseconds are heard: a waveform begins softly, and they say how
			 * loud it is; one that goes on without a pause, a vibration.
			 */
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US) {
				uint64_t began = onset_us;

				if (state == TAP && !wait_standby(0) && !stop_waveform()) {
					break;
				}
				if (!start_waveform(2, false, gain ? gain : 1)) {
					break;
				}
				state = TAP;
				since = now;
				tap_onset = began;
				taps++;
				if (drop_at != 0 && taps >= drop_at) {
					give_up("haptic_drop: a test");
					break;
				}
				if (taps + loops <= TOLD_EVENTS) {
					wait_ms(4);
					say("haptic: tap %u: Darwin's waveform peaks at %u of 32768: Android's waveform 2 at gain %#04x; the "
					    "chip's state %u\n", taps, peak, gain ? gain : 1, chip_state());
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				if (stop_waveform() && start_waveform(1, true, gain ? gain : 1)) {
					state = LOOP;
					since = followed = now;
					playing_gain = gain ? gain : 1;
					follows = 0;
					loops++;
					heard_peak = 0;
					if (taps + loops <= TOLD_EVENTS) {
						wait_ms(4);
						say("haptic: vibration %u: Darwin goes on playing (peak %u): Android's waveform 1 over and over at "
						    "gain %#04x, %u ms at most; the chip's state %u\n", loops, peak, gain ? gain : 1,
						    HAPTIC_MAX_MS, chip_state());
					}
				}
			} else if (!active && now - since > TAP_US) {
				state = wait_standby(0) || stop_waveform() ? IDLE : state;
			}
			break;
		case LOOP:
			/* as strong as Darwin's waveform is now (Android's gain at full scale, never more) */
			if (active && now - followed >= FOLLOW_US) {
				followed = now;
				heard_peak = 0;
				if (peak != 0 && (gain > playing_gain + 8 || gain + 8 < playing_gain)) {
					if (!put(is_aw8624 ? AW8624_REG_DRV_LVL : AW_PLAYCFG2, gain)) {
						break;
					}
					playing_gain = gain;
					follows++;
				}
			}
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since > HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + HAPTIC_MAX_MS * 1000ull;
				}
				if (stop_waveform()) {
					state = rest_until > now ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms (its strength changed %u times, last to gain %#04x); "
						    "the chip is in standby\n", loops, cut ? "CUT at the limit" : "Darwin stopped, and so does the motor",
						    (now - since) / 1000, follows, playing_gain);
					}
				}
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (state != IDLE && state != REST && now - last_look > 50000) {
			last_look = now;
			if (!healthy("while playing")) {
				break;
			}
		}
		wait_ms(4);
	}
	say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
	    HAPTIC_MAX_MS);
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool loaded = false, answered = false;

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	say("haptic: level %u: %s\n", level, level == 1 ? "a look, reading only" : level == 2 ? "the reset released, registers read" :
	    level == 3 ? "the chip configured and its waveforms loaded, nothing played" : level == 4 ? "one effect played" :
	    "the motor for Darwin");
	show_pins();
	if (is_aw8624) {
		bus_sda = pin_sda;
		bus_scl = pin_scl;
		if (level >= 2) {
			/*
			 * AW8624 hardware reset (active-low RSTN on GPIO 2):
			 * pull LOW >= 1 ms (5 ms), then HIGH, wait >= 2 ms (10 ms) before I2C.
			 */
			say("haptic: AW8624 reset sequence: gpio%u LOW 5 ms then HIGH (10 ms settle)\n", pin_reset);
			reset_pin(false);
			wait_ms(5);
			reset_pin(true);
			wait_ms(10);
			say("haptic: gpio%u reads %u after AW8624 reset sequence (cfg=%#x io=%#x)\n",
			    pin_reset, level_of(pin_reset), rd(GPIO_CFG(pin_reset)), rd(GPIO_IO(pin_reset)));
		}
		answered = aw8624_chip_answers();
		if (!answered) {
			say("haptic: AW8624 at %#x did not answer on gpio%u/%u (reset gpio%u reads %u)\n",
			    AW_ADDRESS, bus_sda, bus_scl, pin_reset, level_of(pin_reset));
			if (released) {
				give_up("the chip does not answer");
			}
		} else {
			aw8624_show_registers();
			loaded = level >= 3 && aw8624_configure();
			if (loaded && level == 4) {
				(void)aw8624_play_effect();
			} else if (level == 5 && !broken && loaded) {
				serve();
				/*
				 * Given up on for a transfer that went wrong (the gauge is on the same two wires): the chip, in reset since, is
				 * started and set up again after a second. Not after a fault it reported, and not for ever: after ten in a row
				 * every ten seconds, a hundred in all. One that worked for a minute before it failed is the first again:
				 * counted over the whole run, a phone in use came to ten within minutes and then felt of nothing.
				 */
				for (unsigned again = 1; broken && !faulted && !leaving && again <= 100; again++) {
					wait_ms(again < 10 ? 1000 : 10000);
					if (leaving) {
						break;
					}
					broken = false;
					reset_pin(true);
					wait_ms(10);
					say("haptic: the chip is started again (%u)\n", again);
					if (aw8624_chip_answers() && aw8624_configure()) {
						uint64_t began = mach_absolute_time(), ns;

						serve();
						absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
						if (ns > 60 * NSEC_PER_SEC) {
							again = 0;
						}
					} else if (!broken) {
						give_up("it does not come back");
					}
				}
			}
		}
		say("haptic: done\n");
		thread_terminate(current_thread());
	}

	if (level >= 2) {
		/* Power on the LDO regulator before pulling reset high */
		haptic_power_on_pmic();
		release_and_look(1);
		output_selftest();

		/*
		 * AW86927 reset sequence (Android aw86927 driver: haptic_hv_hw_reset()):
		 *   1. Drive GPIO89 LOW for 5 ms  (hold chip in reset)
		 *   2. Drive GPIO89 HIGH           (release reset)
		 *   3. Wait ≥1 ms for chip to boot (Android uses 1 ms; we use 15 ms to be safe)
		 * Without the LOW phase the chip may boot into an indeterminate state.
		 */
		say("haptic: AW86927 reset sequence: gpio89 LOW 5 ms then HIGH (Android hw_reset sequence)\n");
		reset_pin(false);       /* LOW: assert reset */
		wait_ms(5);
		reset_pin(true);        /* HIGH: release reset */
		wait_ms(15);            /* ≥1 ms required; 15 ms to be safe */
		say("haptic: gpio89 reads %u after AW86927 reset sequence (cfg=%#x io=%#x)\n",
		    level_of(PIN_RESET), rd(GPIO_CFG(PIN_RESET)), rd(GPIO_IO(PIN_RESET)));

		/* Try scanning both buses: qupv3_se8 (GPIO 19/20) and qupv3_se10 (GPIO 4/5) */
		say("haptic: checking I2C response on default bus (GPIO 19 SDA, GPIO 20 SCL)...\n");

		/* Survey buses */
		scan_bus(19, 20);
		scan_bus(20, 19);
		scan_bus(27, 28);
		scan_bus(4, 5);

		bus_sda = PIN_SDA;
		bus_scl = PIN_SCL;
		answered = chip_answers();
		if (!answered) {
			bus_sda = 4;
			bus_scl = 5;
			answered = chip_answers();
			if (!answered) {
				bus_sda = 27;
				bus_scl = 28;
				answered = chip_answers();
				if (!answered) {
					bus_sda = PIN_SDA;
					bus_scl = PIN_SCL;
				}
			}
		}
	} else {
		answered = chip_answers();
	}
	if (!answered) {
		say("haptic: (gpio%u reads %u while driven high: %s)\n", pin_reset, level_of(pin_reset),
		    level_of(pin_reset) ? "the reset line is out: the bus or the chip's supply is the trouble" :
					  "the line is held down: the chip is in reset or not powered");
		/* Don't give up if level_of(PIN_RESET) == 0: let's test if we can talk anyway */
		if (released) {
			give_up("the chip does not answer");
		}
	} else {
		show_registers();
		/* (kept apart from `level == 4' so that level 5 can tell that the waveforms are really in the RAM) */
		loaded = level >= 3 && configure() && load_waveforms();
		if (loaded && level == 4) {
			uint32_t effect = 1;

			PE_parse_boot_argn("haptic_effect", &effect, sizeof(effect));
			if (effect < 1 || effect > 10) {
				effect = 1;     /* (the short ones only) */
			}
			(void)play_effect(effect);
		} else if (level == 5 && !broken && loaded) {
			/* (not started when the waveforms did not load: it would play whatever the RAM held) */
			serve();
		} else if (level == 5 && !broken) {
			give_up("the waveforms are not loaded");
		}
	}
	say("haptic: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_init(void)
{
	uint32_t aw8624 = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("haptic", &level, sizeof(level)) || level == 0) {
		return;
	}
	/* haptic=11..15 is compact shorthand for AW8624 levels 1..5 (keeps cmdline within 440 chars) */
	if (level >= 11 && level <= 15) {
		level -= 10;
		aw8624 = 1;
	}
	if (level > 5) {
		level = 5;
	}
	if ((PE_parse_boot_argn("haptic_aw8624", &aw8624, sizeof(aw8624)) && aw8624 != 0) || aw8624 != 0) {
		is_aw8624 = true;
		pin_sda = AW8624_PIN_SDA;
		pin_scl = AW8624_PIN_SCL;
		pin_reset = AW8624_PIN_RESET;
		pin_int = AW8624_PIN_INT;
		bus_sda = pin_sda;
		bus_scl = pin_scl;
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the chip back into reset, if it was let out. */
void
hakios_haptic_quiesce(void)
{
	if (released && tlmm != 0) {
		leaving = true;
		reset_pin(false);
		if (level == 5) {
			say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames Darwin "
			    "wrote; the chip is held in reset\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
	}
}
