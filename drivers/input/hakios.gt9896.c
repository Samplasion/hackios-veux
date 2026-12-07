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
 *   veux_touch=2   ... and then the reports: the interrupt line looked at every 8 ms (touch_poll_us=N:
 *                  every N microseconds); when it is low, the header and the contacts read, both
 *                  sums checked, and the event status written back to zero (the ack, the only write
 *                  to the chip); every contact logged with its raw id, x and y, nothing posted yet.
 *                  A header with bit 6 (a request of the firmware's) is not acknowledged: nothing
 *                  here can serve one. After 50 reports in a row that fail, the loop gives up.
 *   veux_touch=3   ... and the contacts posted to /dev/hakios-touch (down, move, up), scaled from the
 *                  chip's range to 0..65535: 8640 x 19200 as the device tree says (touch_max_x=,
 *                  touch_max_y= to change it). Only each finger's landing and lifting is logged,
 *                  raw and scaled.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);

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
#define GPIO_INTR_CFG(n)        (tlmm + 0x1000UL * (n) + 8)     /* [0] en, [1] pol, [3:2] dect, [4] raw, [7:5] target */
#define GPIO_INTR_STATUS(n)     (tlmm + 0x1000UL * (n) + 12)    /* bit 0 status (write 0 to clear) */
#define CFG_PULL_UP             3
#define CFG_OUTPUT              (1u << 9)
#define INTR_CFG_ENABLE         (1u << 0)
#define INTR_CFG_RAW_STATUS_EN  (1u << 4)
#define INTR_CFG_TARGET_KPSS    (3u << 5)                       /* SM6375 / blair: APPS/KPSS target */
#define INTR_CFG_LEVEL_LOW_MASKED   (INTR_CFG_RAW_STATUS_EN | INTR_CFG_TARGET_KPSS)
#define INTR_CFG_LEVEL_LOW_ENABLED  (INTR_CFG_ENABLE | INTR_CFG_LEVEL_LOW_MASKED)

#define TLMM_SUMMARY_INTID      (32u + 227u)                    /* SM6375 / blair: GIC_SPI 227 (level-high) */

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

static bool
regs_write(uint16_t reg, const uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(GT_ADDRESS << 1) && i2c_write((uint8_t)(reg >> 8)) && i2c_write((uint8_t)reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_write(values[i]);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define GT_REG_ID               0x4022
#define GT_REG_EVENT            0x4180
#define GT_REG_POINTS           0x4188
#define GT_HEAD_LEN             8
#define GT_POINT_LEN            8
#define GT_MAX_CONTACTS         10
#define GT_PRE_CONTACTS         2       /* header + up to 2 contacts + checksum in one I2C read (26 bytes) */
#define GT_PRE_LEN              (GT_HEAD_LEN + GT_PRE_CONTACTS * GT_POINT_LEN + 2)
#define GT_MAX_REPORT_LEN       (GT_HEAD_LEN + GT_MAX_CONTACTS * GT_POINT_LEN + 2)

static uint32_t poll_us = 8000;
static uint32_t max_x = 8640, max_y = 19200;
static uint32_t irq_enable = 1;
static uint32_t irq_intid = TLMM_SUMMARY_INTID;
static uint32_t irq_pending, irq_fallback, irq_spurious;
static uint64_t irq_count;

static struct {
	bool down, seen;
	uint32_t x, y, raw_x, raw_y;
} contact[GT_MAX_CONTACTS];

static unsigned be16(const uint8_t *p);

/* the report's contacts against the ones down before: landings, moves and lifts posted */
static void
post(const uint8_t *points, unsigned n)
{
	for (unsigned id = 0; id < GT_MAX_CONTACTS; id++) {
		contact[id].seen = false;
	}
	for (unsigned i = 0; i < n; i++) {
		const uint8_t *p = points + i * 8;
		uint32_t id = p[0] >> 4, kind = p[0] & 15, rx = be16(p + 2), ry = be16(p + 4), x, y;

		if (id >= GT_MAX_CONTACTS || kind == 1 || kind == 3) {  /* 1 and 3: a pen (ios-sweet) */
			continue;
		}
		x = rx >= max_x ? 65535 : rx * 65535 / max_x;
		y = ry >= max_y ? 65535 : ry * 65535 / max_y;
		contact[id].seen = true;
		if (!contact[id].down) {
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
			say("gt9896: finger %u down at %u, %u (raw %u, %u of %u x %u)\n", id, x, y, rx, ry, max_x, max_y);
		} else if (contact[id].x != x || contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		contact[id].raw_x = rx;
		contact[id].raw_y = ry;
	}
	for (unsigned id = 0; id < GT_MAX_CONTACTS; id++) {
		if (contact[id].down && !contact[id].seen) {
			hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
			say("gt9896: finger %u up at %u, %u (raw %u, %u)\n", id, contact[id].x, contact[id].y, contact[id].raw_x,
			    contact[id].raw_y);
			contact[id].down = false;
		}
	}
}

static unsigned
be16(const uint8_t *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

/* the last two bytes are the big-endian sum of the ones before */
static bool
sum_good(const uint8_t *buf, unsigned len)
{
	unsigned sum = 0;

	for (unsigned i = 0; i + 2 < len; i++) {
		sum += buf[i];
	}
	return (sum & 0xffff) == be16(buf + len - 2);
}

static bool
ack(void)
{
	static const uint8_t zero = 0;

	return regs_write(GT_REG_EVENT, &zero, 1);
}

/* one report: 1 read and acknowledged, 0 nothing new, -1 bad */
/*
 * A request of the chip's firmware (bit 0x40 of the event header without 0x80), its kind in byte 2.
 * Left unanswered the chip waits for it and sends no more touches (2026-12-05: a whole run without
 * one). So it is acknowledged like a report, and a reset request is met with a reset pulse. A
 * request for its configuration is acknowledged and not served: no configuration is sent to the
 * chip, which keeps the one in its own flash. The kinds, 0x01 configuration and 0x03 reset, are
 * from Linux's goodix_berlin driver family; others are acknowledged and logged.
 */
static unsigned requests;
static bool look(const char *when);

static int
request(const uint8_t *head)
{
	unsigned kind = head[2];

	if (requests++ < 10) {
		say("gt9896: the firmware asks for something: header %02x %02x %02x %02x %02x %02x %02x %02x (kind %#x, %s)%s\n",
		    head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7], kind,
		    kind == 0x01 ? "its configuration: acknowledged, not served" : kind == 0x03 ? "a reset: acknowledged, reset" :
		    "unknown: acknowledged", sum_good(head, 8) ? "" : " (bad sum)");
	}
	ack();
	if (kind == 0x03) {
		drive(PIN_RESET, false);
		wait_ms(10);
		drive(PIN_RESET, true);
		wait_ms(150);
		look("after the reset it asked for");
	}
	return 0;
}

/*
 * Read header + contacts in a single coalesced I2C transaction starting at GT_REG_EVENT (0x4180),
 * as Linux's goodix_berlin driver does. Splitting 0x4180 and 0x4188 into two separate I2C reads
 * doubled bus overhead and caused GT9896 to intermittently return 0x5d (or NACK) on byte 0 of the
 * 0x4188 read while a finger was held still.
 */
static int
one_report(void)
{
	uint8_t buf[GT_MAX_REPORT_LEN];
	const uint8_t *head = buf;
	const uint8_t *points = buf + GT_HEAD_LEN;
	unsigned n;

	if (!regs_read(GT_REG_EVENT, buf, GT_PRE_LEN)) {
		return -1;
	}
	if (!(head[0] & 0x80)) {
		if (head[0] & 0x40) {
			return request(head);
		}
		return 0;
	}
	if (!sum_good(head, GT_HEAD_LEN)) {
		say("gt9896: header %02x %02x %02x %02x %02x %02x %02x %02x: bad sum\n", head[0], head[1], head[2], head[3],
		    head[4], head[5], head[6], head[7]);
		return -1;
	}
	n = head[2] & 15;
	if (n > GT_MAX_CONTACTS) {
		say("gt9896: %u contacts: more than %u\n", n, GT_MAX_CONTACTS);
		ack();
		return -1;
	}
	if (n != 0) {
		unsigned pts_len = n * GT_POINT_LEN + 2;
		bool got = (n <= GT_PRE_CONTACTS) && sum_good(points, pts_len);

		/*
		 * Either more than GT_PRE_CONTACTS fingers are down (need a longer single read from 0x4180),
		 * or the contact checksum failed mid-update: retry as a full coalesced read from 0x4180.
		 */
		for (unsigned tries = 0; tries < 4 && !got; tries++) {
			if (tries != 0 || n <= GT_PRE_CONTACTS) {
				wait_ms(1);
			}
			if (!regs_read(GT_REG_EVENT, buf, GT_HEAD_LEN + pts_len)) {
				continue;
			}
			if (!(head[0] & 0x80) || !sum_good(head, GT_HEAD_LEN)) {
				continue;
			}
			unsigned rn = head[2] & 15;
			if (rn == 0) {
				n = 0;
				got = true;
				break;
			}
			if (rn > GT_MAX_CONTACTS) {
				continue;
			}
			if (rn != n) {
				n = rn;
				pts_len = n * GT_POINT_LEN + 2;
				if (!regs_read(GT_REG_EVENT, buf, GT_HEAD_LEN + pts_len)) {
					continue;
				}
				if (!(head[0] & 0x80) || !sum_good(head, GT_HEAD_LEN) || (head[2] & 15) != n) {
					continue;
				}
			}
			got = sum_good(points, pts_len);
		}
		if (!got) {
			static unsigned dumped;

			say("gt9896: the %u contacts: unreadable or bad sum\n", n);
			if (dumped++ < 12) {
				say("gt9896:   header %02x %02x %02x %02x %02x %02x %02x %02x; points %02x %02x %02x %02x %02x %02x %02x %02x"
				    " sum %02x %02x\n", head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7], points[0],
				    points[1], points[2], points[3], points[4], points[5], points[6], points[7], points[n * 8], points[n * 8 + 1]);
			}
			ack();
			return -1;
		}
	}
	if (!ack()) {
		say("gt9896: the ack was not acknowledged\n");
		return -1;
	}
	if (level >= 3) {
		post(points, n);
		return 1;
	}
	if (n == 0) {
		say("gt9896: all up\n");
	}
	for (unsigned i = 0; i < n; i++) {
		const uint8_t *p = points + i * 8;

		say("gt9896: contact id %u type %u x %u y %u, bytes %02x %02x %02x %02x %02x %02x %02x %02x\n", p[0] >> 4,
		    p[0] & 15, be16(p + 2), be16(p + 4), p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
	}
	return 1;
}

/*
 * TLMM summary interrupt handler (GIC_SPI 227 -> INTID 259, level-high).
 * Masks GPIO 22 in TLMM and clears its status before EOI so the level-triggered summary line
 * drops immediately, then wakes the worker thread. If an unrelated GPIO left enabled by the
 * bootloader holds the shared summary line high, masks the GIC SPI after 8 spurious hits and
 * signals the worker to fall back cleanly to polling.
 */
static void
gt9896_irq(__unused void *context, uint32_t intid)
{
	if (rd(GPIO_INTR_STATUS(PIN_INT)) & 1u) {
		wr(GPIO_INTR_CFG(PIN_INT), INTR_CFG_LEVEL_LOW_MASKED);
		wr(GPIO_INTR_STATUS(PIN_INT), 0);
		os_atomic_store(&irq_spurious, 0, relaxed);
		os_atomic_inc(&irq_count, relaxed);
		os_atomic_store(&irq_pending, 1, release);
		thread_wakeup((event_t)&irq_pending);
		return;
	}
	if (os_atomic_inc(&irq_spurious, relaxed) >= 8) {
		wr(GPIO_INTR_CFG(PIN_INT), INTR_CFG_LEVEL_LOW_MASKED);
		wr(GPIO_INTR_STATUS(PIN_INT), 0);
		gic_v3_spi_mask(intid);
		os_atomic_store(&irq_fallback, 1, release);
		thread_wakeup((event_t)&irq_pending);
	}
}

static void
reports(void)
{
	unsigned bad = 0, good = 0;
	bool irq_active = false;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	PE_parse_boot_argn("touch_max_x", &max_x, sizeof(max_x));
	PE_parse_boot_argn("touch_max_y", &max_y, sizeof(max_y));
	PE_parse_boot_argn("touch_irq", &irq_enable, sizeof(irq_enable));
	PE_parse_boot_argn("touch_irq_intid", &irq_intid, sizeof(irq_intid));
	if (max_x == 0 || max_y == 0) {
		max_x = 8640;
		max_y = 19200;
	}
	if (poll_us < 1000) {
		poll_us = 1000;
	}
	if (irq_enable != 0) {
		wr(GPIO_INTR_CFG(PIN_INT), INTR_CFG_LEVEL_LOW_MASKED);
		wr(GPIO_INTR_STATUS(PIN_INT), 0);
		if (gic_v3_spi_attach(irq_intid, false, gt9896_irq, NULL) == KERN_SUCCESS) {
			irq_active = true;
		} else {
			say("gt9896: failed to attach TLMM IRQ intid %u; falling back to polling\n", irq_intid);
		}
	}
	say("gt9896: level %u: reports, %s (fallback %u us)%s\n", level,
	    irq_active ? "interrupt-driven on gpio22 (coalesced I2C)" : "polled (coalesced I2C)",
	    poll_us, level >= 3 ? ", posted to /dev/hakios-touch" : "");
	for (;;) {
		int last_r = 1;

		if (irq_active && os_atomic_load(&irq_fallback, acquire)) {
			gic_v3_spi_detach(irq_intid);
			irq_active = false;
			say("gt9896: unexpected TLMM summary IRQ (not gpio22); fell back to polling every %u us\n", poll_us);
		}
		while (!level_of(PIN_INT)) {
			last_r = one_report();
			if (last_r < 0) {
				/*
				 * 50 bad reports in a row: the chip reset and the reading goes on. It used to give up here for the
				 * rest of the boot -- touch dead until a restart (2026-12-06, a long press on the lock screen).
				 */
				if (++bad >= 50) {
					say("gt9896: 50 bad reports in a row after %u good ones: the chip reset\n", good);
					drive(PIN_RESET, false);
					wait_ms(10);
					drive(PIN_RESET, true);
					wait_ms(150);
					look("after 50 bad reports");
					bad = 0;
				}
				break;
			} else if (last_r > 0) {
				bad = 0;
				good++;
			} else {
				/* PIN_INT stayed low with no ready report: back off instead of spinning */
				break;
			}
		}
		if (last_r < 0) {
			wait_ms(1);
			continue;
		}
		if (last_r == 0) {
			delay_for_interval(poll_us, NSEC_PER_USEC);
			continue;
		}
		if (irq_active) {
			/*
			 * Until the first real hardware IRQ arrives, keep the watchdog timeout at poll_us (8 ms)
			 * so touch still works even if TLMM summary routing is inactive; once proven, stretch to
			 * 100 ms so the CPU stays idle between touches.
			 */
			uint32_t wait_us = os_atomic_load(&irq_count, relaxed) > 0 ? 100000u : poll_us;

			assert_wait_timeout((event_t)&irq_pending, THREAD_UNINT, wait_us, NSEC_PER_USEC);
			os_atomic_store(&irq_pending, 0, release);
			wr(GPIO_INTR_STATUS(PIN_INT), 0);
			wr(GPIO_INTR_CFG(PIN_INT), INTR_CFG_LEVEL_LOW_ENABLED);
			if (!level_of(PIN_INT) || os_atomic_load(&irq_pending, acquire) || os_atomic_load(&irq_fallback, acquire)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			wr(GPIO_INTR_CFG(PIN_INT), INTR_CFG_LEVEL_LOW_MASKED);
		} else {
			delay_for_interval(poll_us, NSEC_PER_USEC);
		}
	}
}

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
	say("gt9896: level %u: %s\n", level, level == 1 ? "a look, writing nothing to the chip" :
	    level == 2 ? "a look, then the reports, acknowledged and logged" : "the touch screen for /dev/hakios-touch");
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
		if (!look("after power and reset")) {
			say("gt9896: done\n");
			thread_terminate(current_thread());
			return;
		}
	}
	if (level >= 2) {
		reports();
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
	if (level > 3) {
		level = 3;
	}
	if (kernel_thread_start(gt9896_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
