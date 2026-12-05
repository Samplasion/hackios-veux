/*
 * The touch screen of the Redmi Note 11 Pro 5G / POCO X4 Pro 5G (veux, SM6375 "blair"): a Goodix
 * GT9896 at I2C address 0x5d on the SoC's serial engine 8 (i2c@4c88000, function qup12 on GPIO 19
 * data and 20 clock, pull-ups). The other lines, from Mu-Silicium's veux.dts (another unit's tree;
 * check them against your own phone's):
 *
 *   reset      GPIO 21           interrupt  GPIO 22 (low when the chip has a report)
 *   avdd       GPIO 51 (switch)  dvdd       GPIO 44 (switch)
 *   range      panel-max-x 8640, panel-max-y 19200 (eight times 1080x2400)
 *
 * The bus is the one malmo's motor driver drives by hand (drivers/haptic/hakios.haptic.c): the same
 * SoC, the same pins. The I2C code here is that driver's, with 16-bit register addresses.
 *
 * The chip's protocol ("Yellowstone", not Goodix's "Berlin" of hakios.goodix.c) is the one
 * dipa-studio/ios-sweet's patches 0060/0062 read from the same chip on the Redmi Note 10 Pro
 * (sweet; MIT, Copyright (c) 2026 dipa-studio):
 *
 *   0x4022     product ID and firmware version
 *   0x4180     the event header, 8 bytes: [0] bit 7 a touch report, bit 6 a request of the firmware's;
 *              [2] & 15 the number of contacts; the last two bytes a big-endian sum of the others
 *   0x4188     the contacts, 8 bytes each: [0] >> 4 the id, x and y big-endian at 2 and 4, then
 *              a two-byte sum over them all
 *   ack        {0x41, 0x80, 0x00} written: the event status back to zero
 *
 * Only with boot-arg veux_touch=N:
 *
 *   veux_touch=1   a look: the pins as the bootloader left them, then the chip's ID and the event
 *                  header read as it is. If the chip does not answer, its two supplies are switched
 *                  on, its reset pulsed (low 10 ms, high, 150 ms), and it is read again. Writes go
 *                  to the six GPIOs' registers only: nothing is written to the chip, and nothing to
 *                  any storage.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t thread);

static int say(const char *format, ...) __printflike(1, 2);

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
	printf("%s", line);
	return length;
}

static uint32_t level;
static vm_offset_t tlmm;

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
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               0x00500000UL      /* blair's pinctrl, as in hakios.haptic.c */
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_PULL_UP             3
#define CFG_OUTPUT              (1u << 9)

#define PIN_SDA                 19
#define PIN_SCL                 20
#define PIN_RESET               21
#define PIN_INT                 22
#define PIN_DVDD                44
#define PIN_AVDD                51

static void
show_pins(const char *when)
{
	static const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { PIN_SDA, "I2C data" }, { PIN_SCL, "I2C clock" }, { PIN_RESET, "reset" }, { PIN_INT, "interrupt" },
		     { PIN_DVDD, "dvdd switch" }, { PIN_AVDD, "avdd switch" } };

	say("gt9896: pins %s\n", when);
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("gt9896:   gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what,
		    (cfg >> 2) & 15, cfg & 3, (((cfg >> 6) & 7) + 1) * 2,
		    (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

/* a plain GPIO driven to `high' (function 0, no pull, 2 mA) */
static void
drive(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
	wr(GPIO_CFG(pin), CFG_OUTPUT);
}

/* ---- I2C by hand (hakios.haptic.c) ------------------------------------------------------------------ */

static void
half_bit(void)
{
	spin_us(5);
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

static void
i2c_start(void)
{
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, true);
	half_bit();
}

static bool
i2c_bit(bool out)
{
	bool in;

	line(PIN_SDA, out);
	half_bit();
	line(PIN_SCL, true);
	for (unsigned stretched = 0; !level_of(PIN_SCL) && stretched < 100; stretched++) {
		half_bit();
	}
	half_bit();
	in = level_of(PIN_SDA);
	line(PIN_SCL, false);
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

static bool
bus_take(void)
{
	taken_cfg[0] = rd(GPIO_CFG(PIN_SDA));
	taken_cfg[1] = rd(GPIO_CFG(PIN_SCL));
	taken_io[0] = rd(GPIO_IO(PIN_SDA));
	taken_io[1] = rd(GPIO_IO(PIN_SCL));
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	if (!level_of(PIN_SDA) || !level_of(PIN_SCL)) {
		wr(GPIO_IO(PIN_SDA), taken_io[0] & 2);
		wr(GPIO_IO(PIN_SCL), taken_io[1] & 2);
		wr(GPIO_CFG(PIN_SDA), taken_cfg[0]);
		wr(GPIO_CFG(PIN_SCL), taken_cfg[1]);
		say("gt9896: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", PIN_SDA,
		    level_of(PIN_SDA), PIN_SCL, level_of(PIN_SCL));
		return false;
	}
	return true;
}

static void
bus_give_back(void)
{
	wr(GPIO_IO(PIN_SDA), taken_io[0] & 2);
	wr(GPIO_IO(PIN_SCL), taken_io[1] & 2);
	wr(GPIO_CFG(PIN_SDA), taken_cfg[0]);
	wr(GPIO_CFG(PIN_SCL), taken_cfg[1]);
}

#define GT_ADDRESS              0x5d

/* `count' bytes from the 16-bit register `reg' on: the register's address written, then read */
static bool
regs_read(uint16_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(GT_ADDRESS << 1) && i2c_write((uint8_t)(reg >> 8)) && i2c_write((uint8_t)reg);
	if (answered) {
		i2c_start();
		answered = i2c_write(GT_ADDRESS << 1 | 1);
	}
	for (unsigned i = 0; answered && i < count; i++) {
		values[i] = i2c_read(i + 1 < count);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define GT_REG_ID               0x4022
#define GT_REG_EVENT            0x4180

static bool
look(const char *when)
{
	uint8_t id[8] = { 0 }, event[8] = { 0 };

	if (!regs_read(GT_REG_ID, id, sizeof(id))) {
		say("gt9896: %s: nobody answers at 0x%02x\n", when, GT_ADDRESS);
		return false;
	}
	say("gt9896: %s: ID %02x %02x %02x %02x %02x %02x %02x %02x\n", when, id[0], id[1], id[2], id[3], id[4], id[5],
	    id[6], id[7]);
	if (regs_read(GT_REG_EVENT, event, sizeof(event))) {
		unsigned sum = 0;

		for (unsigned i = 0; i < 6; i++) {
			sum += event[i];
		}
		say("gt9896: %s: event header %02x %02x %02x %02x %02x %02x %02x %02x (sum %s)\n", when, event[0], event[1],
		    event[2], event[3], event[4], event[5], event[6], event[7],
		    (sum & 0xffff) == ((unsigned)event[6] << 8 | event[7]) ? "good" : "bad");
	}
	return true;
}

static void
gt9896_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	say("gt9896: level %u: a look, writing nothing to the chip\n", level);
	show_pins("as the bootloader left them");
	if (!look("as found")) {
		say("gt9896: avdd (gpio%u) and dvdd (gpio%u) on, reset (gpio%u) low 10 ms, then high\n", PIN_AVDD, PIN_DVDD,
		    PIN_RESET);
		drive(PIN_RESET, false);
		drive(PIN_AVDD, true);
		wait_ms(5);
		drive(PIN_DVDD, true);
		wait_ms(10);
		drive(PIN_RESET, true);
		wait_ms(150);
		show_pins("after power and reset");
		look("after power and reset");
	}
	say("gt9896: done\n");
	thread_terminate(current_thread());
}

void
hakios_gt9896_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("veux_touch", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 1) {
		level = 1;
	}
	if (kernel_thread_start(gt9896_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
