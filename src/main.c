/*
 * ats25-scan: small scan firmware for the ATS25 max-Decoder II (ESP32 + Si4732).
 *
 * Runs from the app1 slot; H-RADIO stays in app0.  No Bluetooth and no NVS
 * access, so H-RADIO's settings, Wi-Fi data and licence are not touched.  Wi-Fi
 * runs with NVS storage disabled; SSID/password come from a 4 KB block at the
 * end of the app1 slot (written by tools/ats25.py wifi).
 *
 * Control: line commands on UART0 (USB, CH340) at 115200 baud, or over Wi-Fi
 * on TCP port 2525.  Type "help".  Also over HTTP on port 80: a control page,
 * /set?f=..&mode=..&bw=..&att=..&lna=..&vol=..&bfo=.., /status (JSON) and
 * /cmd?c=<line command>.  Status screen on the ILI9341; holding the encoder
 * switch for 2 s boots back into H-RADIO.
 *
 * SSB (LSB/USB) needs the Si473x SSB patch, which is not part of this
 * project: tools/get-ssb-patch.sh puts it in src/ssb_patch.h before the build.
 * Without that file the firmware builds without SSB.
 *
 * Pins (H-RADIO setting.ini defaults): I2C SDA 21, SCL 22, Si4732 reset 12,
 * LNA 26, Hi-Z 25, audio mute 27, display backlight 14, encoder switch 33.
 * Si4732 at I2C 0x63.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/uart.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_spiffs.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <errno.h>
#include "display.h"
#include "audio.h"

#if __has_include("ssb_patch.h")
#define PROGMEM
#include "ssb_patch.h"
#define HAVE_SSB 1
#else
#define HAVE_SSB 0
#endif

#define VERSION   "0.9"

#define PIN_SDA   21
#define PIN_SCL   22
#define PIN_RST   12
#define PIN_BL    14
#define BL_ON     0              /* backlight is active low (measured 2026-12-13) */
#define BL_OFF    1
#define PIN_HIZ   25
#define PIN_LNA   26
#define PIN_ENC_SW 33             /* encoder push switch, active low */

#define SI_ADDR   0x63
#define I2C_PORT  I2C_NUM_0
#define UART      UART_NUM_0

/* Si473x commands (AN332) */
#define CMD_POWER_UP        0x01
#define CMD_GET_REV         0x10
#define CMD_POWER_DOWN      0x11
#define CMD_SET_PROPERTY    0x12
#define CMD_GET_INT_STATUS  0x14
#define CMD_FM_TUNE_FREQ    0x20
#define CMD_FM_TUNE_STATUS  0x22
#define CMD_FM_RSQ_STATUS   0x23
#define CMD_FM_RDS_STATUS   0x24
#define CMD_AM_TUNE_FREQ    0x40
#define CMD_AM_TUNE_STATUS  0x42
#define CMD_AM_RSQ_STATUS   0x43

enum mode { MODE_OFF, MODE_FM, MODE_AM, MODE_LSB, MODE_USB };
#define AMLIKE(m) ((m) >= MODE_AM)      /* AM receiver: AM, LSB, USB */
#define SSB(m)    ((m) >= MODE_LSB)
static const char *const mode_name[] = { "off", "fm", "am", "lsb", "usb" };
static enum mode mode = MODE_OFF;
static unsigned cur_freq;               /* FM: 10 kHz units, AM/SSB: kHz */
static int volume = 40;

/* Receiver settings, kept across mode changes.  -1 = chip/firmware default. */
static int bw_am = -1, bw_fm = -1, bw_ssb = 1; /* filter indexes, see bw_tab */
static int att = -1;                    /* AGC: -1 automatic, else attenuation index */
static int lna = -1;                    /* GPIO26: -1 automatic (on for AM/SSB) */
static int bfo;                         /* SSB fine tuning in Hz */
/* SSB_BFO property = BFO_SIGN * bfo, so that frequency = tuned kHz + bfo Hz */
#define BFO_SIGN (-1)   /* measured: property +200 lowers the received frequency by 200 Hz */
static char ip_str[16] = "";            /* Wi-Fi address, empty when not connected */
static int wifi_on;

/* ---------------------------------------------------------------- I2C */

static int si_write(const uint8_t *d, size_t n)
{
	return i2c_master_write_to_device(I2C_PORT, SI_ADDR, d, n, pdMS_TO_TICKS(50)) == ESP_OK ? 0 : -1;
}

static int si_read(uint8_t *d, size_t n)
{
	return i2c_master_read_from_device(I2C_PORT, SI_ADDR, d, n, pdMS_TO_TICKS(50)) == ESP_OK ? 0 : -1;
}

/* Wait for CTS; returns the status byte or -1 on timeout. */
static int si_wait_cts(int ms)
{
	uint8_t s;

	for (int i = 0; i <= ms; i++) {
		if (si_read(&s, 1) == 0 && (s & 0x80))
			return s;
		vTaskDelay(1);
	}
	return -1;
}

/* Send a command and read rn response bytes (rn may be 0). */
static int si_cmd(const uint8_t *cmd, size_t n, uint8_t *resp, size_t rn, int ms)
{
	uint8_t st;

	if (si_wait_cts(200) < 0)
		return -1;
	if (si_write(cmd, n) < 0)
		return -2;
	if (si_wait_cts(ms) < 0)
		return -3;
	if (rn == 0) {
		resp = &st;
		rn = 1;
	}
	if (si_read(resp, rn) < 0)
		return -4;
	if (resp[0] & 0x40)
		return -5;              /* ERR bit */
	return 0;
}

static int si_set_prop(uint16_t prop, uint16_t val)
{
	uint8_t c[6] = { CMD_SET_PROPERTY, 0, prop >> 8, prop & 0xff, val >> 8, val & 0xff };
	int r = si_cmd(c, 6, NULL, 0, 50);

	vTaskDelay(pdMS_TO_TICKS(10));
	return r;
}

static void si_reset(void)
{
	gpio_set_level(PIN_RST, 0);
	vTaskDelay(pdMS_TO_TICKS(20));
	gpio_set_level(PIN_RST, 1);
	vTaskDelay(pdMS_TO_TICKS(20));
}

/*
 * Filters.  AM: AM_CHANNEL_FILTER (0x3102) index; FM: FM_CHANNEL_FILTER
 * (0x1102) index, 0 = automatic; SSB: AUDIOBW field of SSB_MODE (0x0101).
 * Bandwidths in 0.1 kHz.
 */
static const int bw_am_tab[] = { 60, 40, 30, 20, 10, 18, 25 };
static const int bw_fm_tab[] = { 0, 1100, 840, 600, 400 };
static const int bw_ssb_tab[] = { 12, 22, 30, 40, 5, 10 };

static int bw_get(void)
{
	return mode == MODE_FM ? bw_fm : SSB(mode) ? bw_ssb : bw_am;
}

/* Bandwidth of the current setting in 0.1 kHz; 0 = automatic/default. */
static int bw_value(void)
{
	int i = bw_get();

	if (i < 0)
		return 0;
	return mode == MODE_FM ? bw_fm_tab[i] : SSB(mode) ? bw_ssb_tab[i] : bw_am_tab[i];
}

/* SSB_MODE: AUDIOBW, SBCUTFLT (1 = 300 Hz high-pass; must be 0 below 2 kHz),
 * AVCEN, DSP_AFCDIS (as PU2CLR's library). */
static uint16_t ssb_mode_prop(void)
{
	int narrow = bw_ssb_tab[bw_ssb] < 20;

	return bw_ssb | (narrow ? 0 : 0x10) | 0x1000 | 0x8000;
}

static void apply_bw(void)
{
	if (mode == MODE_FM)
		si_set_prop(0x1102, bw_fm < 0 ? 0 : bw_fm);
	else if (SSB(mode))
		si_set_prop(0x0101, ssb_mode_prop());
	else if (bw_am >= 0)
		si_set_prop(0x3102, 0x0100 | bw_am);    /* AMPLFLT: power line noise filter on */
}

/* AGC on, or off with a fixed attenuation (FM 0-26, AM/SSB 0-37). */
static void apply_att(void)
{
	uint8_t c[3] = { mode == MODE_FM ? 0x28 : 0x48, att >= 0, att >= 0 ? att : 0 };

	si_cmd(c, 3, NULL, 0, 50);
}

static void apply_lna(void)
{
	gpio_set_level(PIN_LNA, lna >= 0 ? lna : AMLIKE(mode));
}

/*
 * Load the SSB patch (sequence as PU2CLR's SI4735 library: query the library
 * id, power up in patch mode, send the patch in 8-byte commands).
 */
static int si_load_ssb(void)
{
#if HAVE_SSB
	uint8_t q[3] = { CMD_POWER_UP, 0x1F, 0x05 }, r[8];
	uint8_t p[3] = { CMD_POWER_UP, 0x31, 0x05 };
	int i;

	si_reset();
	for (i = 0; i < 10 && si_cmd(q, 3, r, 8, 500) < 0; i++)
		vTaskDelay(pdMS_TO_TICKS(10));
	if (i == 10)
		return -20;
	vTaskDelay(pdMS_TO_TICKS(3));
	if (si_cmd(p, 3, NULL, 0, 500) < 0)
		return -21;
	vTaskDelay(pdMS_TO_TICKS(50));
	for (size_t o = 0; o < sizeof ssb_patch_content; o += 8)
		if (si_cmd(ssb_patch_content + o, 8, NULL, 0, 100) < 0)
			return -22;
	return 0;
#else
	return -30;                             /* built without src/ssb_patch.h */
#endif
}

static int si_power_up(enum mode m)
{
	/* ARG1: XOSCEN (32.768 kHz crystal) | FUNC (0 = FM, 1 = AM); ARG2: analog audio out */
	uint8_t c[3] = { CMD_POWER_UP, (uint8_t)(0x10 | (AMLIKE(m) ? 1 : 0)), 0x05 };
	int r;

	if (mode != MODE_OFF) {
		uint8_t d = CMD_POWER_DOWN;
		si_cmd(&d, 1, NULL, 0, 200);
	}
	if (SSB(m)) {
		r = si_load_ssb();
		if (r < 0) {
			mode = MODE_OFF;
			return r;
		}
	} else {
		si_reset();
	}
	r = si_cmd(c, 3, NULL, 0, 1500);
	if (r == -5 && SSB(m))
		r = 0;          /* after the patch POWER_UP sets ERR but the patched receiver runs */
	if (r < 0) {
		mode = MODE_OFF;
		return r;
	}
	vTaskDelay(pdMS_TO_TICKS(600));         /* crystal start-up */
	mode = m;

	if (m == MODE_FM) {
		si_set_prop(0x1100, 1);          /* FM_DEEMPHASIS: 50 us (Europe) */
		si_set_prop(0x1500, 0x0001);     /* FM_RDS_INT_SOURCE: RDSRECV */
		si_set_prop(0x1501, 1);          /* FM_RDS_INT_FIFO_COUNT */
		si_set_prop(0x1502, 0xAA01);     /* FM_RDS_CONFIG: enable, block error thresholds 2 */
	} else if (SSB(m)) {
		si_set_prop(0x0100, (uint16_t)(int16_t)(BFO_SIGN * bfo));   /* SSB_BFO */
	} else {
		si_set_prop(0x3302, 0);          /* AM_SOFT_MUTE_MAX_ATTENUATION: off */
	}
	apply_bw();
	si_set_prop(0x4000, volume);             /* RX_VOLUME */
	si_set_prop(0x4001, 0);                  /* RX_HARD_MUTE: off */

	/* Antenna routing, measured 2026-12-13 (max-Decoder II):
	 *   FM: Si4732 GPO1 high and GPIO25 high (RSSI ~15 -> ~45);
	 *   AM: GPO1 low and GPIO25 low (otherwise RSSI 0 on LW/MW/SW).
	 * GPIO26 (LNA) high adds ~8-10 dB RSSI on AM; off for FM. */
	int am = AMLIKE(m);
	uint8_t ctl[2] = { 0x80, 0x02 };                        /* GPIO_CTL: GPO1 output */
	uint8_t set[2] = { 0x81, am ? 0x00 : 0x02 };            /* GPIO_SET: GPO1 level */

	gpio_set_level(PIN_HIZ, !am);
	apply_lna();
	si_cmd(ctl, 2, NULL, 0, 50);
	si_cmd(set, 2, NULL, 0, 50);
	if (att >= 0)
		apply_att();
	return 0;
}

/* Wait for STC (seek/tune complete). */
static int si_wait_stc(int ms)
{
	uint8_t c = CMD_GET_INT_STATUS, s;

	for (int i = 0; i <= ms; i += 2) {
		if (si_cmd(&c, 1, &s, 1, 20) == 0 && (s & 0x01))
			return 0;
		vTaskDelay(pdMS_TO_TICKS(2));
	}
	return -1;
}

static int si_tune(unsigned f)
{
	uint8_t r[8];
	int e;

	if (mode == MODE_FM) {
		if (f < 6400 || f > 10800)
			return -10;
		uint8_t c[5] = { CMD_FM_TUNE_FREQ, 0, f >> 8, f & 0xff, 0 };
		e = si_cmd(c, 5, NULL, 0, 50);
	} else if (AMLIKE(mode)) {
		if (f < 149 || f > 30000)
			return -10;
		/* ARG1 for SSB: USBLSB (bits 6-7: 1 = LSB, 2 = USB) | FAST */
		uint8_t a1 = mode == MODE_LSB ? 0x41 : mode == MODE_USB ? 0x81 : 0;
		uint8_t c[6] = { CMD_AM_TUNE_FREQ, a1, f >> 8, f & 0xff, 0, 1 };  /* antcap 1, as H-RADIO */
		e = si_cmd(c, 6, NULL, 0, 50);
	} else {
		return -11;
	}
	if (e < 0)
		return e;
	if (si_wait_stc(1000) < 0)
		return -12;
	/* clear STC */
	uint8_t ts[2] = { mode == MODE_FM ? CMD_FM_TUNE_STATUS : CMD_AM_TUNE_STATUS, 0x01 };
	si_cmd(ts, 2, r, 8, 50);
	cur_freq = f;
	return 0;
}

struct rsq { int rssi, snr, mult, stereo, offset; };

static int si_rsq(struct rsq *q)
{
	uint8_t r[8];

	memset(q, 0, sizeof *q);
	if (mode == MODE_FM) {
		uint8_t c[2] = { CMD_FM_RSQ_STATUS, 0x01 };
		if (si_cmd(c, 2, r, 8, 50) < 0)
			return -1;
		q->stereo = (r[3] & 0x80) ? 1 : 0;
		q->rssi = r[4];
		q->snr = r[5];
		q->mult = r[6];
		q->offset = (int8_t)r[7];
	} else if (AMLIKE(mode)) {
		uint8_t c[2] = { CMD_AM_RSQ_STATUS, 0x01 };
		if (si_cmd(c, 2, r, 6, 50) < 0)
			return -1;
		q->rssi = r[4];
		q->snr = r[5];
	} else {
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- output */

static void status_freq(void);
static double bat_volt(void);
static int standby;
static int n_presets;
static void status_signal(int rssi, int snr);

/* Where replies go: -1 = UART, -2 = nowhere, otherwise a client socket. */
static int sink_fd = -1;

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 3)
		n = sizeof buf - 3;
	buf[n++] = '\r';
	buf[n++] = '\n';
	if (sink_fd >= 0)
		send(sink_fd, buf, n, 0);
	else if (sink_fd == -2)
		return;                 /* HTTP /set: answers go in the JSON */
	else
		uart_write_bytes(UART, buf, n);
}

static void print_q(void)
{
	struct rsq q;

	if (si_rsq(&q) < 0) {
		out("ERR rsq");
		return;
	}
	if (mode == MODE_FM)
		out("Q %u %d %d %d %d %d", cur_freq, q.rssi, q.snr, q.mult, q.stereo, q.offset);
	else
		out("Q %u %d %d", cur_freq, q.rssi, q.snr);
	status_freq();
	status_signal(q.rssi, q.snr);
}

/* Abort a long operation when a byte arrives from whoever sent the command. */
static int aborted(void)
{
	size_t n = 0;
	uint8_t b;

	if (sink_fd == -2)
		return 0;
	if (sink_fd >= 0) {
		char tmp[16];
		int r = recv(sink_fd, tmp, sizeof tmp, MSG_DONTWAIT);

		if (r >= 0)
			return 1;               /* data, or the client closed */
		return errno != EAGAIN && errno != EWOULDBLOCK;   /* dead connection */
	}
	uart_get_buffered_data_len(UART, &n);
	if (n) {
		while (uart_read_bytes(UART, &b, 1, 0) > 0)
			;
		return 1;
	}
	return 0;
}

/* ---------------------------------------------------------------- screen */

/*
 * Status screen.  Rows: 0 version, 1 Wi-Fi, 2 client, 3 frequency,
 * 4 signal, 5 activity, 7-8 how to go back to H-RADIO.
 */
static SemaphoreHandle_t disp_lock;

static void row(int r, uint16_t fg, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void row(int r, uint16_t fg, const char *fmt, ...)
{
	char s[48];
	va_list ap;

	if (!disp_lock)
		return;
	va_start(ap, fmt);
	vsnprintf(s, sizeof s, fmt, ap);
	va_end(ap);
	xSemaphoreTake(disp_lock, portMAX_DELAY);
	disp_line(r, s, fg, COL_BG);
	xSemaphoreGive(disp_lock);
}

static void status_screen(void)
{
	disp_lock = xSemaphoreCreateMutex();
	disp_init();
	disp_fill(0, 0, DISP_W, 36, COL_TITLE);
	disp_text(16, 2, "SCAN-FIRMWARE", COL_TEXT, COL_TITLE, 2);
	row(0, COL_DIM, "ats25-scan " VERSION ", H-RADIO staat ernaast");
	row(1, COL_TEXT, "Wi-Fi: verbinden...");
	row(2, COL_TEXT, "Besturing: geen verbinding");
	row(7, COL_YELLOW, "Draaiknop 2 s indrukken:");
	row(8, COL_YELLOW, "terug naar H-RADIO");
}

static void status_client(int on)
{
	row(2, on ? COL_GREEN : COL_TEXT, "Besturing: %s", on ? "verbonden" : "geen verbinding");
}

static void status_freq(void)
{
	if (mode == MODE_FM)
		row(3, COL_TEXT, "FM  %u.%02u MHz", cur_freq / 100, cur_freq % 100);
	else if (SSB(mode))
		row(3, COL_TEXT, "%s %u.%02u kHz  bw %d.%d", mode == MODE_LSB ? "LSB" : "USB",
		    (cur_freq * 1000 + bfo) / 1000, (cur_freq * 1000 + bfo) % 1000 / 10,
		    bw_value() / 10, bw_value() % 10);
	else if (mode == MODE_AM)
		row(3, COL_TEXT, "AM  %u kHz  bw %d.%d", cur_freq, bw_value() / 10, bw_value() % 10);
}

void audio_status(int on, int pin, int rate)
{
	if (on)
		row(9, COL_GREEN, "Audio-stream: pin %d, %d Hz", pin, rate);
	else
		row(9, COL_DIM, "%s", "");
}

static void status_signal(int rssi, int snr)
{
	row(4, COL_TEXT, "RSSI %d dBuV   SNR %d dB", rssi, snr);
}

/* ---------------------------------------------------------------- RDS */

static void cmd_rds(int ms)
{
	char ps[9] = "????????";
	unsigned seen = 0, pi = 0, pty = 0;
	TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(ms);

	if (mode != MODE_FM) {
		out("ERR not in FM");
		return;
	}
	while (xTaskGetTickCount() < end && seen != 0xf) {
		uint8_t c[2] = { CMD_FM_RDS_STATUS, 0x01 }, r[13];

		if (aborted())
			break;
		if (si_cmd(c, 2, r, 13, 50) < 0 || r[3] == 0) {
			vTaskDelay(pdMS_TO_TICKS(20));
			continue;
		}
		unsigned a = r[4] << 8 | r[5], b = r[6] << 8 | r[7], d = r[10] << 8 | r[11];
		unsigned ble = r[12], blea = ble >> 6, bleb = (ble >> 4) & 3, bled = ble & 3;

		if (blea <= 1)
			pi = a;
		if (bleb > 1)
			continue;
		pty = (b >> 5) & 0x1f;
		if ((b >> 12) == 0 && bled <= 1) {       /* group 0A/0B: programme service name */
			unsigned i = b & 3;
			char c1 = d >> 8, c2 = d & 0xff;

			ps[i * 2] = isprint((unsigned char)c1) ? c1 : ' ';
			ps[i * 2 + 1] = isprint((unsigned char)c2) ? c2 : ' ';
			seen |= 1u << i;
		}
	}
	out("RDS %u %04X %u %d \"%s\"", cur_freq, pi, pty, seen == 0xf, ps);
	row(5, COL_GREEN, "RDS: %s", ps);
}

/* ---------------------------------------------------------------- scan */

static void cmd_scan(unsigned from, unsigned to, unsigned step, int dwell)
{
	unsigned n = 0;
	struct rsq q;

	if (mode == MODE_OFF || step == 0 || from > to) {
		out("ERR scan args");
		return;
	}
	si_set_prop(0x4001, 3);                  /* mute during the scan */
	if (mode == MODE_FM)
		row(5, COL_YELLOW, "Scan %u.%02u - %u.%02u MHz", from / 100, from % 100, to / 100, to % 100);
	else
		row(5, COL_YELLOW, "Scan %u - %u kHz", from, to);
	for (unsigned f = from; f <= to; f += step) {
		if (aborted()) {
			out("ABORT %u", f);
			break;
		}
		if (si_tune(f) < 0) {
			out("ERR tune %u", f);
			continue;
		}
		vTaskDelay(pdMS_TO_TICKS(dwell));
		if (si_rsq(&q) < 0)
			continue;
		if (mode == MODE_FM)
			out("S %u %d %d %d %d %d", f, q.rssi, q.snr, q.mult, q.stereo, q.offset);
		else
			out("S %u %d %d", f, q.rssi, q.snr);
		if (n % 10 == 0) {
			status_freq();
			status_signal(q.rssi, q.snr);
		}
		n++;
	}
	si_set_prop(0x4001, 0);
	row(5, COL_DIM, "Scan klaar: %u stappen", n);
	out("END %u", n);
}

/* ---------------------------------------------------------------- misc */

static void cmd_info(void)
{
	uint8_t c = CMD_GET_REV, r[9];
	const esp_partition_t *run = esp_ota_get_running_partition();

	out("INFO ats25-scan " VERSION " partition=%s@0x%06lx", run ? run->label : "?",
	    run ? (unsigned long)run->address : 0ul);
	if (mode != MODE_OFF && si_cmd(&c, 1, r, 9, 50) == 0)
		out("INFO si473%d fw=%c.%c comp=%c.%c rev=%c", r[1] % 10, r[2], r[3], r[6], r[7], r[8]);
	out("INFO wifi=%s ip=%s", wifi_on ? "on" : "off", ip_str[0] ? ip_str : "-");
	out("INFO bat=%.2f standby=%d presets=%d", bat_volt(), standby, n_presets);
	out("INFO mode=%s freq=%u vol=%d bfo=%d bw=%d att=%d lna=%d ssb=%s", mode_name[mode], cur_freq,
	    volume, bfo, bw_value(), att, lna, HAVE_SSB ? "yes" : "no");
}

static void cmd_i2cscan(void)
{
	char line[200];
	int n = snprintf(line, sizeof line, "I2C");

	for (int a = 0x08; a < 0x78; a++) {
		i2c_cmd_handle_t h = i2c_cmd_link_create();

		i2c_master_start(h);
		i2c_master_write_byte(h, (a << 1) | I2C_MASTER_WRITE, true);
		i2c_master_stop(h);
		if (i2c_master_cmd_begin(I2C_PORT, h, pdMS_TO_TICKS(20)) == ESP_OK && n < (int)sizeof line - 6)
			n += snprintf(line + n, sizeof line - n, " 0x%02x", a);
		i2c_cmd_link_delete(h);
	}
	out("%s", line);
}

/* Only pins that are safe to drive on this board. */
static int pin_ok(int p)
{
	static const int ok[] = { 13, 25, 26, 27, PIN_BL };

	for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
		if (ok[i] == p)
			return 1;
	return 0;
}

static void cmd_pin(int p, const char *v)
{
	if (!pin_ok(p)) {
		out("ERR pin %d not allowed", p);
		return;
	}
	if (v[0] == 'z') {
		gpio_reset_pin(p);
		gpio_set_direction(p, GPIO_MODE_INPUT);
		out("OK pin %d input level=%d", p, gpio_get_level(p));
		return;
	}
	gpio_reset_pin(p);
	gpio_set_direction(p, GPIO_MODE_OUTPUT);
	gpio_set_level(p, v[0] == '1');
	out("OK pin %d=%d", p, v[0] == '1');
}

/* raw <nresp> <hex byte>...: send a Si473x command and dump the response */
static void cmd_raw(int argc, char **argv)
{
	uint8_t c[8], r[16];
	int n = 0, rn = atoi(argv[1]);
	char line[80];
	int len;

	if (rn < 1 || rn > 16) {
		out("ERR raw nresp 1-16");
		return;
	}
	for (int i = 2; i < argc && n < 8; i++)
		c[n++] = strtoul(argv[i], NULL, 16);
	int e = si_cmd(c, n, r, rn, 100);
	len = snprintf(line, sizeof line, "RAW %d", e);
	for (int i = 0; i < rn; i++)
		len += snprintf(line + len, sizeof line - len, " %02x", r[i]);
	out("%s", line);
}

/* Select app0 (H-RADIO) for the next boot; 0 on success. */
static int select_hradio(void)
{
	const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
							    ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);

	if (!p || esp_ota_set_boot_partition(p) != ESP_OK)
		return -1;
	if (disp_lock) {
		xSemaphoreTake(disp_lock, portMAX_DELAY);
		disp_fill(0, DISP_TOP, DISP_W, DISP_H - DISP_TOP, COL_BG);
		xSemaphoreGive(disp_lock);
	}
	row(3, COL_YELLOW, "Terug naar H-RADIO ...");
	return 0;
}

static void cmd_hradio(void)
{
	if (select_hradio() < 0) {
		out("ERR cannot select app0");
		return;
	}
	out("OK rebooting into H-RADIO");
	vTaskDelay(pdMS_TO_TICKS(200));
	esp_restart();
}

/* ---------------------------------------------------------------- settings */

/*
 * Shared by the line commands and the HTTP interface.  Each returns NULL on
 * success or an error text.
 */

/* Switch mode; keeps the frequency when it fits the new mode. */
static const char *do_mode(enum mode m)
{
	static char err[40];
	enum mode old = mode;
	unsigned f = cur_freq;
	int r;

	if (m == mode)
		return NULL;
	if (SSB(m) && !HAVE_SSB)
		return "no SSB patch in this build";
	r = si_power_up(m);
	if (r < 0) {
		snprintf(err, sizeof err, "power up %d", r);
		return err;
	}
	if (m == MODE_FM)
		f = old == MODE_FM ? f : 10000;
	else if (!AMLIKE(old))
		f = SSB(m) ? 7100 : 999;
	si_tune(f);
	status_freq();
	return NULL;
}

static void set_bfo(int hz)
{
	if (hz > 16000)
		hz = 16000;
	if (hz < -16000)
		hz = -16000;
	bfo = hz;
	if (SSB(mode))
		si_set_prop(0x0100, (uint16_t)(int16_t)(BFO_SIGN * bfo));
}

/*
 * Tune to a frequency in kHz (FM: 64000-108000, or MHz below 200).  Switches
 * between FM and AM when needed; in SSB the part below 1 kHz goes to the BFO.
 */
static const char *do_tune(double khz)
{
	const char *e;

	if (khz > 0 && khz < 200)
		khz *= 1000;                    /* MHz */
	if (khz >= 64000 && khz <= 108000) {
		if (mode != MODE_FM && (e = do_mode(MODE_FM)))
			return e;
		return si_tune((unsigned)(khz / 10 + 0.5)) < 0 ? "tune failed" : NULL;
	}
	if (khz < 149 || khz > 30000)
		return "frequency out of range (149-30000 kHz, 64-108 MHz)";
	if (!AMLIKE(mode) && (e = do_mode(MODE_AM)))
		return e;
	if (SSB(mode)) {
		unsigned k = (unsigned)khz;

		if (si_tune(k) < 0)
			return "tune failed";
		set_bfo((int)((khz - k) * 1000 + 0.5));
		return NULL;
	}
	return si_tune((unsigned)(khz + 0.5)) < 0 ? "tune failed" : NULL;
}

/* Bandwidth in kHz (nearest filter), or "auto"/"default". */
static const char *do_bw(const char *v)
{
	const int *tab = mode == MODE_FM ? bw_fm_tab : SSB(mode) ? bw_ssb_tab : bw_am_tab;
	int n = mode == MODE_FM ? 5 : SSB(mode) ? 6 : 7, best = 0;
	int want = (int)(strtod(v, NULL) * 10 + 0.5);

	if (mode == MODE_OFF)
		return "radio off";
	if (!isdigit((unsigned char)v[0])) {
		if (mode == MODE_FM)
			bw_fm = 0;
		else if (SSB(mode))
			bw_ssb = 1;
		else
			bw_am = 1;              /* 4 kHz */
	} else {
		for (int i = 1; i < n; i++)
			if (abs(tab[i] - want) < abs(tab[best] - want))
				best = i;
		if (mode == MODE_FM)
			bw_fm = want ? best : 0;
		else if (SSB(mode))
			bw_ssb = best;
		else
			bw_am = best;
	}
	apply_bw();
	status_freq();
	return NULL;
}

/* "auto" for AGC, or a fixed attenuation 0 (max gain) .. 26 (FM) / 37 (AM). */
static const char *do_att(const char *v)
{
	if (!isdigit((unsigned char)v[0])) {
		att = -1;
	} else {
		int a = atoi(v), max = mode == MODE_FM ? 26 : 37;

		att = a > max ? max : a;
	}
	apply_att();
	return NULL;
}

static const char *do_lna(const char *v)
{
	lna = isdigit((unsigned char)v[0]) ? (v[0] != '0') : -1;
	apply_lna();
	return NULL;
}

static void do_vol(int v)
{
	volume = v < 0 ? 0 : v > 63 ? 63 : v;
	si_set_prop(0x4000, volume);
}

/* Current frequency in kHz, BFO included. */
static double cur_khz(void)
{
	if (mode == MODE_FM)
		return cur_freq * 10.0;
	return cur_freq + (SSB(mode) ? bfo / 1000.0 : 0);
}

/* ---------------------------------------------------------------- battery */

/*
 * Battery on GPIO35 and charger input on GPIO36, both through a voltage
 * divider (H-RADIO's batteryInfoPin / batteryChargePin).
 */
#define PIN_BAT  35
#define PIN_CHG  36
#define BAT_DIV  2.0                    /* divider ratio */

static double bat_volt(void)
{
	int mv = audio_pin_mv(PIN_BAT);

	return mv < 0 ? 0 : mv * BAT_DIV / 1000.0;
}

static double chg_volt(void)
{
	int mv = audio_pin_mv(PIN_CHG);

	return mv < 0 ? 0 : mv * BAT_DIV / 1000.0;
}

/* Rough Li-ion charge in %, from the resting voltage (3.3 V empty, 4.15 V full). */
static int bat_percent(double v)
{
	static const double tab[] = { 3.30, 3.50, 3.62, 3.70, 3.75, 3.80, 3.86, 3.92, 3.98, 4.06, 4.15 };

	if (v <= tab[0])
		return 0;
	for (int i = 1; i < 11; i++)
		if (v < tab[i])
			return (int)((i - 1) * 10 + (v - tab[i - 1]) / (tab[i] - tab[i - 1]) * 10);
	return 100;
}

/* ---------------------------------------------------------------- presets */

/*
 * H-RADIO's preset list (/preset.csv in its SPIFFS partition), read once at
 * start-up.  The partition is mounted, read and unmounted; nothing is written.
 * Lines: "frequency,name,city,modulation"; FM in MHz, the rest in kHz.
 */
#define MAX_PRESETS 100

struct preset {
	char name[28];
	enum mode m;
	double khz;
};
static struct preset presets[MAX_PRESETS];
static int n_presets;

static void load_presets(void)
{
	const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
							    ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
	esp_vfs_spiffs_conf_t c = { .base_path = "/h", .max_files = 2, .format_if_mount_failed = false };
	char line[96];
	FILE *f;

	if (!p)
		return;
	c.partition_label = p->label;
	if (esp_vfs_spiffs_register(&c) != ESP_OK)
		return;
	f = fopen("/h/preset.csv", "r");
	while (f && n_presets < MAX_PRESETS && fgets(line, sizeof line, f)) {
		char *fld[4] = { 0 }, *s = line;
		int n = 0;

		for (char *t; n < 4 && (t = strsep(&s, ",")); n++) {
			while (*t == ' ')
				t++;
			t[strcspn(t, "\r\n")] = 0;
			fld[n] = t;
		}
		if (n < 2 || !isdigit((unsigned char)fld[0][0]))
			continue;
		struct preset *q = &presets[n_presets];
		const char *mod = n >= 4 ? fld[3] : "";

		q->khz = strtod(fld[0], NULL);
		q->m = !strcasecmp(mod, "FM") ? MODE_FM : !strcasecmp(mod, "LSB") ? MODE_LSB :
		       !strcasecmp(mod, "USB") ? MODE_USB : MODE_AM;
		if (q->m == MODE_FM && q->khz < 200)
			q->khz *= 1000;
		snprintf(q->name, sizeof q->name, "%s", fld[1]);
		for (char *t = q->name; *t; t++)
			if (*t == '"' || *t == '\\' || (unsigned char)*t < ' ')
				*t = '_';                       /* keep the JSON valid */
		n_presets++;
	}
	if (f)
		fclose(f);
	esp_vfs_spiffs_unregister(c.partition_label);
}

/* Preset by number (1-based) or name (case-insensitive); NULL if not found. */
static const struct preset *find_preset(const char *s)
{
	char *end;
	long i = strtol(s, &end, 10);

	if (*s && !*end)
		return i >= 1 && i <= n_presets ? &presets[i - 1] : NULL;
	for (int k = 0; k < n_presets; k++)
		if (!strcasecmp(presets[k].name, s))
			return &presets[k];
	return NULL;
}

/* Name of the preset on the current frequency, or "". */
static const char *cur_preset(void)
{
	double k = cur_khz();

	for (int i = 0; i < n_presets; i++)
		if ((presets[i].m == MODE_FM) == (mode == MODE_FM) &&
		    presets[i].khz > k - 0.05 && presets[i].khz < k + 0.05)
			return presets[i].name;
	return "";
}

static const char *do_preset(const char *s)
{
	const struct preset *p = find_preset(s);
	const char *e;

	if (!p)
		return "no such preset";
	if (p->m != mode && p->m != MODE_FM && (e = do_mode(p->m)))
		return e;
	return do_tune(p->khz);
}

/* ---------------------------------------------------------------- power */

/*
 * Standby: receiver, LNA, display and backlight off; Wi-Fi stays on, so the
 * radio can be woken over the network (any tuning command, /wake) or with a
 * short press on the encoder.
 * Sleep: as standby, then ESP32 deep sleep; only the encoder switch wakes it
 * (the ESP32 then restarts into this firmware).  The power switch stays the
 * only real "off": the board has no power latch.
 */
static int standby;
static enum mode saved_mode = MODE_FM;
static unsigned saved_freq = 10000;

static void receiver_off(void)
{
	uint8_t d = CMD_POWER_DOWN;

	if (mode != MODE_OFF) {
		saved_mode = mode;
		saved_freq = cur_freq;
		si_cmd(&d, 1, NULL, 0, 200);
	}
	mode = MODE_OFF;
	gpio_set_level(PIN_RST, 0);             /* Si4732 held in reset: lowest current */
	gpio_set_level(PIN_LNA, 0);
	if (disp_lock) {
		xSemaphoreTake(disp_lock, portMAX_DELAY);
		disp_power(0);
		xSemaphoreGive(disp_lock);
	}
	gpio_set_level(PIN_BL, BL_OFF);
}

static void do_standby(void)
{
	if (standby)
		return;
	receiver_off();
	standby = 1;
	if (wifi_on)
		esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
}

static const char *do_wake(void)
{
	int r;

	if (!standby)
		return NULL;
	standby = 0;
	if (wifi_on)
		esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
	gpio_set_level(PIN_RST, 1);
	if (disp_lock) {
		xSemaphoreTake(disp_lock, portMAX_DELAY);
		disp_power(1);
		xSemaphoreGive(disp_lock);
	}
	gpio_set_level(PIN_BL, BL_ON);
	row(6, COL_TEXT, "%s", "");
	r = si_power_up(saved_mode);
	if (r < 0)
		return "power up failed";
	si_tune(saved_freq);
	status_freq();
	return NULL;
}

/* Kept in RTC memory through deep sleep: the receiver comes back as it was. */
struct sleep_state {
	uint32_t magic;
	int mode, freq, bfo, volume, bw_am, bw_fm, bw_ssb, att, lna;
};
#define SLEEP_MAGIC 0x41323553          /* "A25S" */
static RTC_DATA_ATTR struct sleep_state rtc_state;

static void do_sleep(void)
{
	static const int hold[] = { PIN_RST, PIN_BL, PIN_LNA, PIN_HIZ };  /* held low; backlight held off */

	int on = mode != MODE_OFF || standby;

	receiver_off();                         /* also stores the current mode/frequency */
	if (on)
		rtc_state = (struct sleep_state){ SLEEP_MAGIC, saved_mode, (int)saved_freq, bfo, volume,
						  bw_am, bw_fm, bw_ssb, att, lna };
	if (wifi_on)
		esp_wifi_stop();
	while (gpio_get_level(PIN_ENC_SW) == 0)  /* wait until the knob is released */
		vTaskDelay(pdMS_TO_TICKS(50));
	vTaskDelay(pdMS_TO_TICKS(200));
	/* These are RTC pads: in deep sleep only the RTC domain can hold them
	 * (gpio_hold_en left the backlight floating, and it came on). */
	for (size_t i = 0; i < sizeof hold / sizeof hold[0]; i++) {
		rtc_gpio_init(hold[i]);
		rtc_gpio_set_direction(hold[i], RTC_GPIO_MODE_OUTPUT_ONLY);
		int lvl = hold[i] == PIN_BL ? BL_OFF : 0;

		if (lvl)
			rtc_gpio_pullup_en(hold[i]);
		else
			rtc_gpio_pulldown_en(hold[i]);
		rtc_gpio_set_level(hold[i], lvl);
		rtc_gpio_hold_en(hold[i]);
	}
	esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
	rtc_gpio_pullup_en(PIN_ENC_SW);
	esp_sleep_enable_ext0_wakeup(PIN_ENC_SW, 0);
	esp_deep_sleep_start();
}

static void help(void)
{
	out("HELP fm | am | lsb | usb     power up in FM, AM or SSB mode (SSB: %s)", HAVE_SSB ? "yes" : "not in this build");
	out("HELP t <f>                   tune (FM: 10 kHz units, 10210 = 102.1 MHz; AM: kHz)");
	out("HELP f <kHz|MHz>             tune, switching FM/AM as needed (SSB: 7074.5 = +500 Hz BFO)");
	out("HELP bw <kHz|auto> | att <0-37|auto> | lna <0|1|auto> | bfo <Hz>");
	out("HELP q                       signal quality: Q freq rssi snr [mult stereo offset]");
	out("HELP scan <from> <to> <step> [dwell_ms]   S lines, then END n (any key aborts)");
	out("HELP rds [ms]                RDS freq PI PTY complete \"PS\"");
	out("HELP vol <0-63> | mute <0|1> | pin <n> <0|1|z> | i2cscan | info");
	out("HELP wifi off|on|ps0-2      Wi-Fi off/on, power save mode");
	out("HELP raw <nresp> <hex..>     raw Si4732 command");
	out("HELP audio [32|39] [ms]      measure the audio input (raw ADC min/max/mean)");
	out("HELP                         stream: http://<ip>:8000/ (WAV, ?pin=&rate=&gain=)");
	out("HELP                         web control: http://<ip>/  (/set?f=&mode=&bw=&att=&lna=&vol=&bfo=)");
	out("HELP presets | p <n|name>     H-RADIO preset list / tune a preset");
	out("HELP bat                     battery and charger voltage");
	out("HELP standby | wake | sleep  standby (Wi-Fi on), wake up, deep sleep (knob wakes)");
	out("HELP hradio                  switch back to H-RADIO (app0) and reboot");
}

static void handle(char *line)
{
	char *argv[12];
	int argc = 0;

	for (char *t = strtok(line, " \t"); t && argc < 12; t = strtok(NULL, " \t"))
		argv[argc++] = t;
	if (argc == 0)
		return;

	const char *c = argv[0];
	static const char *const passive[] = { "help", "info", "bat", "presets", "standby", "sleep",
					       "wake", "hradio", "wifi", "i2cscan", NULL };
	int pas = 0;

	for (int i = 0; passive[i]; i++)
		pas |= !strcmp(c, passive[i]);
	if (standby && !pas)
		do_wake();              /* any radio command ends standby */

	if (!strcmp(c, "help")) {
		help();
	} else if (!strcmp(c, "info")) {
		cmd_info();
	} else if (!strcmp(c, "fm") || !strcmp(c, "am") || !strcmp(c, "lsb") || !strcmp(c, "usb")) {
		enum mode m = c[0] == 'f' ? MODE_FM : c[0] == 'a' ? MODE_AM : c[0] == 'l' ? MODE_LSB : MODE_USB;
		const char *e;

		e = do_mode(m);                 /* no-op when already in that mode */
		if (e)
			out("ERR %s", e);
		else
			out("OK %s", c);
	} else if (!strcmp(c, "f") && argc >= 2) {
		const char *e = do_tune(strtod(argv[1], NULL));

		if (e)
			out("ERR %s", e);
		else
			print_q();
	} else if (!strcmp(c, "bw") && argc >= 2) {
		const char *e = do_bw(argv[1]);

		if (e)
			out("ERR %s", e);
		else
			out("OK bw %d.%d", bw_value() / 10, bw_value() % 10);
	} else if (!strcmp(c, "att") && argc >= 2) {
		do_att(argv[1]);
		out("OK att %d", att);
	} else if (!strcmp(c, "lna") && argc >= 2) {
		do_lna(argv[1]);
		out("OK lna %d", lna);
	} else if (!strcmp(c, "bfo") && argc >= 2) {
		set_bfo(atoi(argv[1]));
		status_freq();
		out("OK bfo %d", bfo);
	} else if (!strcmp(c, "t") && argc >= 2) {
		int r = si_tune(strtoul(argv[1], NULL, 10));

		if (r < 0)
			out("ERR tune %d", r);
		else
			print_q();
	} else if (!strcmp(c, "q")) {
		print_q();
	} else if (!strcmp(c, "scan") && argc >= 4) {
		cmd_scan(strtoul(argv[1], NULL, 10), strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10),
			 argc >= 5 ? atoi(argv[4]) : (mode == MODE_FM ? 40 : 250));
	} else if (!strcmp(c, "rds")) {
		cmd_rds(argc >= 2 ? atoi(argv[1]) : 3000);
	} else if (!strcmp(c, "vol") && argc >= 2) {
		do_vol(atoi(argv[1]));
		out("OK vol %d", volume);
	} else if (!strcmp(c, "mute") && argc >= 2) {
		si_set_prop(0x4001, argv[1][0] == '1' ? 3 : 0);
		out("OK mute %c", argv[1][0]);
	} else if (!strcmp(c, "pin") && argc >= 3) {
		cmd_pin(atoi(argv[1]), argv[2]);
	} else if (!strcmp(c, "i2cscan")) {
		cmd_i2cscan();
	} else if (!strcmp(c, "raw") && argc >= 3) {
		cmd_raw(argc, argv);
	} else if (!strcmp(c, "wifi") && argc >= 2 && wifi_on) {
		/* wifi off|on|ps0|ps1|ps2: stop/start the radio, or set power save */
		if (!strcmp(argv[1], "off"))
			out("OK wifi off %d", esp_wifi_stop());
		else if (!strcmp(argv[1], "on"))
			out("OK wifi on %d", esp_wifi_start());
		else if (!strncmp(argv[1], "ps", 2))
			out("OK wifi ps %d", esp_wifi_set_ps((wifi_ps_type_t)atoi(argv[1] + 2)));
		else
			out("ERR wifi off|on|ps0|ps1|ps2");
	} else if (!strcmp(c, "audio")) {
		struct audio_stats st;
		int pin = argc >= 2 ? atoi(argv[1]) : 32, ms = argc >= 3 ? atoi(argv[2]) : 500;
		int r = (pin == 32 || pin == 39) ? audio_measure(pin, ms > 0 && ms <= 5000 ? ms : 500, &st) : -1;

		if (r == -2)
			out("ERR audio busy (stream running)");
		else if (r < 0)
			out("ERR audio pin 32 or 39");
		else
			out("AUDIO pin %d n %d rate %d min %d max %d mean %d p-p %d", pin, st.n, st.rate,
			    st.min, st.max, st.mean, st.max - st.min);
	} else if (!strcmp(c, "presets")) {
		for (int i = 0; i < n_presets; i++)
			out("PRESET %d %s %.3f %s", i + 1, mode_name[presets[i].m], presets[i].khz, presets[i].name);
		out("OK %d presets", n_presets);
	} else if (!strcmp(c, "p") && argc >= 2) {
		char name[64] = "";

		for (int i = 1; i < argc; i++)          /* names may contain spaces */
			snprintf(name + strlen(name), sizeof name - strlen(name), "%s%s", i > 1 ? " " : "", argv[i]);
		const char *e = do_preset(name);

		if (e)
			out("ERR %s", e);
		else
			print_q();
	} else if (!strcmp(c, "bat")) {
		double v = bat_volt();

		out("OK bat %.2f V %d%% charger %.2f V (pin %d mV)", v, bat_percent(v), chg_volt(),
		    audio_pin_mv(PIN_BAT));
	} else if (!strcmp(c, "standby")) {
		do_standby();
		out("OK standby");
	} else if (!strcmp(c, "wake")) {
		const char *e = do_wake();

		if (e)
			out("ERR %s", e);
		else
			out("OK wake");
	} else if (!strcmp(c, "sleep")) {
		out("OK sleep: press the knob to wake up");
		vTaskDelay(pdMS_TO_TICKS(300));
		do_sleep();
	} else if (!strcmp(c, "hradio")) {
		cmd_hradio();
	} else {
		out("ERR unknown command (try help)");
	}
}

/* ---------------------------------------------------------------- Wi-Fi */

/*
 * Wi-Fi settings live in the last 4 KB of our own app1 slot (written by
 * "ats25.py wifi"), never in NVS.  The Wi-Fi driver runs with NVS disabled
 * and PHY calibration is not stored (sdkconfig.defaults).
 */
#define WCFG_OFFSET 0x1DF000
#define TCP_PORT    2525

struct wcfg {
	char magic[4];                  /* "A25W" */
	char ssid[33];
	char pass[65];
};

static SemaphoreHandle_t lock;

static void handle_from(char *line, int fd)
{
	xSemaphoreTake(lock, portMAX_DELAY);
	sink_fd = fd;
	handle(line);
	sink_fd = -1;
	xSemaphoreGive(lock);
}

static void uart_puts(const char *s)
{
	uart_write_bytes(UART, s, strlen(s));
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
		esp_wifi_connect();
	} else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
		ip_str[0] = 0;
		row(1, COL_TEXT, "Wi-Fi: verbinden...");
		vTaskDelay(pdMS_TO_TICKS(2000));
		esp_wifi_connect();
	} else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
		ip_event_got_ip_t *e = data;
		char msg[64];

		snprintf(ip_str, sizeof ip_str, IPSTR, IP2STR(&e->ip_info.ip));
		snprintf(msg, sizeof msg, "INFO wifi ip=%s port=%d\r\n", ip_str, TCP_PORT);
		uart_puts(msg);
		row(1, COL_GREEN, "Wi-Fi: %s poort %d", ip_str, TCP_PORT);
	}
}

/* Encoder switch held for 2 s: back to H-RADIO. */
static void button_task(void *arg)
{
	int held = 0;

	gpio_reset_pin(PIN_ENC_SW);
	gpio_set_direction(PIN_ENC_SW, GPIO_MODE_INPUT);
	gpio_set_pull_mode(PIN_ENC_SW, GPIO_PULLUP_ONLY);
	while (gpio_get_level(PIN_ENC_SW) == 0)  /* ignore a press held at power-on */
		vTaskDelay(pdMS_TO_TICKS(50));
	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(50));
		if (gpio_get_level(PIN_ENC_SW) != 0) {
			if (held && standby) {          /* short press: wake from standby */
				xSemaphoreTake(lock, portMAX_DELAY);
				do_wake();
				xSemaphoreGive(lock);
			} else if (held) {
				row(6, COL_TEXT, "%s", "");
			}
			held = 0;
			continue;
		}
		if (++held == 6)
			row(6, COL_YELLOW, "Blijf indrukken ...");
		if (held >= 40) {
			uart_puts("INFO button: back to H-RADIO\r\n");
			if (select_hradio() == 0) {
				vTaskDelay(pdMS_TO_TICKS(500));
				esp_restart();
			}
			row(6, COL_RED, "Fout: kan H-RADIO niet kiezen");
			held = 0;
		}
	}
}

/*
 * One client at a time, but a new connection always takes over: a client
 * that vanished without closing (Wi-Fi drop, unplugged laptop) can never block
 * the port.  Dead peers are also found by TCP keepalive and an idle timeout.
 */
#define TCP_IDLE_S 600

static void tcp_setup_client(int fd)
{
	int on = 1, idle = 20, intvl = 5, cnt = 3;

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
	send(fd, "READY ats25-scan " VERSION "\r\n", strlen("READY ats25-scan " VERSION "\r\n"), 0);
}

static void tcp_task(void *arg)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(TCP_PORT),
				  .sin_addr.s_addr = htonl(INADDR_ANY) };
	int ls = socket(AF_INET, SOCK_STREAM, 0), on = 1, fd = -1, len = 0;
	char line[128];
	TickType_t last = 0;

	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	bind(ls, (struct sockaddr *)&sa, sizeof sa);
	listen(ls, 2);
	for (;;) {
		fd_set rd;
		struct timeval tv = { .tv_sec = 5 };
		int maxfd = ls;

		FD_ZERO(&rd);
		FD_SET(ls, &rd);
		if (fd >= 0) {
			FD_SET(fd, &rd);
			if (fd > maxfd)
				maxfd = fd;
		}
		if (select(maxfd + 1, &rd, NULL, NULL, &tv) < 0) {
			vTaskDelay(pdMS_TO_TICKS(100));
			continue;
		}
		if (FD_ISSET(ls, &rd)) {
			int nfd = accept(ls, NULL, NULL);

			if (nfd >= 0) {
				if (fd >= 0) {
					send(fd, "ERR taken over by a new connection\r\n", 36, 0);
					close(fd);
				}
				fd = nfd;
				len = 0;
				last = xTaskGetTickCount();
				tcp_setup_client(fd);
				status_client(1);
			}
		}
		if (fd >= 0 && FD_ISSET(fd, &rd)) {
			char buf[64];
			int n = recv(fd, buf, sizeof buf, 0);

			if (n <= 0) {
				close(fd);
				fd = -1;
				status_client(0);
				continue;
			}
			last = xTaskGetTickCount();
			for (int i = 0; i < n; i++) {
				char b = buf[i];

				if (b == '\r' || b == '\n') {
					line[len] = 0;
					if (len)
						handle_from(line, fd);
					len = 0;
				} else if (len < (int)sizeof line - 1) {
					line[len++] = b;
				}
			}
		}
		if (fd >= 0 && xTaskGetTickCount() - last > pdMS_TO_TICKS(TCP_IDLE_S * 1000)) {
			close(fd);
			fd = -1;
			status_client(0);
		}
	}
}

/* ---------------------------------------------------------------- HTTP control */

/*
 * Port 80 (H-RADIO is not running, so the port is free):
 *   /                 control page
 *   /status           JSON
 *   /set?...          f (kHz, or MHz below 200), mode (fm|am|lsb|usb),
 *                     bw (kHz|auto), att (0-37|auto), lna (0|1|auto),
 *                     vol (0-63), mute (0|1), bfo (Hz); answers with /status
 *   /cmd?c=...        any line command, plain text answer
 */
#define WEB_PORT 80

static const char web_page[] =
"<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width'>"
"<title>ATS25</title><style>"
"body{font-family:sans-serif;background:#002;color:#fff;max-width:660px;margin:auto;padding:8px}"
"button,input,select{font-size:1.05em;margin:2px;padding:4px 8px}"
"#fr{font-size:2.2em;font-weight:bold;color:#ff8}#q{color:#8f8}.on{background:#48f;color:#fff}"
"a{color:#8cf}fieldset{border:1px solid #446;margin:8px 0}"
"</style></head><body><h2>ATS25 max-Decoder</h2>"
"<div id=fr>-</div><div id=q>-</div><div id=bt>-</div>"
"<fieldset><legend>Presets (H-RADIO)</legend><select id=pr onchange=\"if(this.value)s({p:this.value})\">"
"<option value=''>kies een zender</select></fieldset>"
"<fieldset><legend>Frequentie</legend><input id=f size=10 placeholder='kHz of MHz'>"
"<button onclick=\"s({f:g('f').value})\">Afstemmen</button><br>"
"<button onclick=st(-1)>&laquo;</button> stap <select id=sp>"
"<option value=0.01>10 Hz<option value=0.1>100 Hz<option value=1 selected>1 kHz<option value=5>5 kHz"
"<option value=9>9 kHz<option value=10>10 kHz<option value=100>100 kHz</select>"
"<button onclick=st(1)>&raquo;</button></fieldset>"
"<fieldset><legend>Modulatie</legend><span id=md></span></fieldset>"
"<fieldset><legend>Ontvangst</legend>Bandbreedte <select id=bw onchange=\"s({bw:this.value})\"></select> "
"Versterking <select id=att onchange=\"s({att:this.value})\"></select> "
"<label><input type=checkbox id=lna onchange=\"s({lna:this.checked?1:0})\">LNA</label><br>"
"Volume <input type=range id=vol min=0 max=63 onchange=\"s({vol:this.value})\"> "
"BFO <input id=bfo type=number step=10 size=6 onchange=\"s({bfo:this.value})\"> Hz</fieldset>"
"<fieldset><legend>Luisteren</legend><audio id=au controls preload=none></audio></fieldset>"
"<fieldset><legend>Aan/uit</legend><button onclick=\"c('/wake')\">Aan</button>"
"<button onclick=\"c('/standby')\">Stand-by</button>"
"<button onclick=\"if(confirm('Slapen: alleen de draaiknop maakt de radio weer wakker. Doorgaan?'))"
"fetch('/sleep').then(function(){g('fr').textContent='slaapt'})\">Slapen</button>"
"<br><small>Stand-by: wifi blijft aan, wakker maken via deze pagina of de knop. "
"Slapen: zuiniger, alleen de draaiknop maakt wakker.</small></fieldset>"
"<p><small>URL: /set?f=6070&amp;mode=am&amp;bw=4&amp;att=auto&amp;lna=1&amp;vol=40 &middot; "
"/set?p=CRI-RU-6040 &middot; /presets &middot; /status &middot; /standby &middot; /wake &middot; /sleep &middot; "
"/cmd?c=help</small></p>"
"<script>"
"var S={},B={fm:['auto',110,84,60,40],am:[1,1.8,2,2.5,3,4,6],lsb:[0.5,1,1.2,2.2,3,4]};B.usb=B.lsb;"
"function g(i){return document.getElementById(i)}"
"function show(j){S=j;var m=j.mode;"
"g('bt').textContent='Accu '+j.bat.toFixed(2)+' V (ca. '+j.bat_pct+'%)'+"
"(j.standby?'  \\u2013 STAND-BY':'');g('pr').value=j.preset||'';if(j.standby){g('fr').textContent='stand-by';"
"g('q').textContent='';return}"
"g('fr').textContent=m=='fm'?(j.khz/1000).toFixed(2)+' MHz':(m=='lsb'||m=='usb'?j.khz.toFixed(2):j.khz)+' kHz';"
"g('q').textContent=m.toUpperCase()+'  RSSI '+j.rssi+' dB\\u00b5V  SNR '+j.snr+' dB'+(j.stereo?'  stereo':'')+(j.err?'  FOUT: '+j.err:'');"
"var h='';['fm','am','lsb','usb'].forEach(function(x){h+='<button class='+(x==m?'on':'')+' onclick=\"s({mode:\\''+x+'\\'})\"'+"
"((x=='lsb'||x=='usb')&&!j.ssb?' disabled':'')+'>'+x.toUpperCase()+'</button>'});g('md').innerHTML=h;"
"var b=g('bw'),o='';(B[m]||[]).forEach(function(x){o+='<option'+(x==j.bw||(x=='auto'&&!j.bw)?' selected':'')+'>'+x})"
";if(b.dataset.m!=m||document.activeElement!=b){b.innerHTML=o;b.dataset.m=m}"
"var a=g('att');if(document.activeElement!=a){o='<option>auto';for(var i=0;i<=(m=='fm'?26:37);i++)"
"o+='<option'+(i==j.att?' selected':'')+'>'+i;a.innerHTML=o}"
"g('lna').checked=j.lna_on;if(document.activeElement!=g('vol'))g('vol').value=j.vol;"
"if(document.activeElement!=g('bfo'))g('bfo').value=j.bfo;g('bfo').disabled=!(m=='lsb'||m=='usb')}"
"function s(p){var q=Object.keys(p).map(function(k){return k+'='+encodeURIComponent(p[k])}).join('&');"
"fetch('/set?'+q).then(function(r){return r.json()}).then(show)}"
"function st(d){var k=+g('sp').value;s({f:(Math.round((S.khz+d*k)*1000)/1000).toString()})}"
"function c(u){fetch(u).then(function(r){return r.json()}).then(show)}"
"fetch('/presets').then(function(r){return r.json()}).then(function(l){var o=\"<option value=''>kies een zender\";"
"l.forEach(function(p){o+='<option value=\"'+p.name+'\">'+p.n+'. '+p.name})"
";g('pr').innerHTML=o});"
"function poll(){fetch('/status').then(function(r){return r.json()}).then(show)}"
"g('au').src='http://'+location.hostname+':8000/audio.wav';poll();setInterval(poll,2000);"
"</script></body></html>";

static int web_status(char *buf, int n, const char *err)
{
	struct rsq q = { 0 };

	double bv = bat_volt();

	if (mode != MODE_OFF)
		si_rsq(&q);
	return snprintf(buf, n, "{\"mode\":\"%s\",\"khz\":%.3f,\"rssi\":%d,\"snr\":%d,\"stereo\":%d,"
			"\"bw\":%g,\"att\":%d,\"lna\":%d,\"lna_on\":%d,\"vol\":%d,\"bfo\":%d,\"ssb\":%d,"
			"\"preset\":\"%s\",\"standby\":%d,\"bat\":%.2f,\"bat_pct\":%d,\"charger\":%.2f%s%s%s}",
			mode_name[mode], mode == MODE_OFF ? (saved_mode == MODE_FM ? saved_freq * 10.0 : (double)saved_freq) : cur_khz(), q.rssi, q.snr, q.stereo,
			bw_value() / 10.0, att, lna, lna >= 0 ? lna : AMLIKE(mode), volume, bfo, HAVE_SSB,
			mode == MODE_OFF ? "" : cur_preset(), standby, bv, bat_percent(bv), chg_volt(),
			err ? ",\"err\":\"" : "", err ? err : "", err ? "\"" : "");
}

/* Value of key in a query string ("a=1&b=2"), URL-decoded into v; 1 if found. */
static int web_arg(const char *q, const char *key, char *v, int n)
{
	int kl = strlen(key);

	for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
		if (strncmp(p, key, kl) || p[kl] != '=')
			continue;
		p += kl + 1;
		int i = 0;

		while (*p && *p != '&' && i < n - 1) {
			if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
				char h[3] = { p[1], p[2], 0 };

				v[i++] = (char)strtol(h, NULL, 16);
				p += 3;
			} else {
				v[i++] = *p == '+' ? ' ' : *p;
				p++;
			}
		}
		v[i] = 0;
		return 1;
	}
	return 0;
}

static const char *web_set(const char *q)
{
	char v[40];
	const char *e = NULL;

	if (q && *q && standby && (e = do_wake()))
		return e;
	if (web_arg(q, "p", v, sizeof v) && (e = do_preset(v)))
		return e;
	if (web_arg(q, "mode", v, sizeof v)) {
		static const char *const m[] = { "fm", "am", "lsb", "usb" };
		int i;

		for (i = 0; i < 4 && strcasecmp(v, m[i]); i++)
			;
		if (i == 4)
			return "mode: fm, am, lsb or usb";
		if ((e = do_mode((enum mode)(MODE_FM + i))))
			return e;
	}
	if (web_arg(q, "f", v, sizeof v) && (e = do_tune(strtod(v, NULL))))
		return e;
	if (web_arg(q, "bfo", v, sizeof v))
		set_bfo(atoi(v));
	if (web_arg(q, "bw", v, sizeof v) && (e = do_bw(v)))
		return e;
	if (web_arg(q, "att", v, sizeof v))
		do_att(v);
	if (web_arg(q, "lna", v, sizeof v))
		do_lna(v);
	if (web_arg(q, "vol", v, sizeof v))
		do_vol(atoi(v));
	if (web_arg(q, "mute", v, sizeof v))
		si_set_prop(0x4001, v[0] == '1' ? 3 : 0);
	status_freq();
	return NULL;
}

static void web_send(int fd, const char *type, const char *body, int len)
{
	char h[200];
	int n = snprintf(h, sizeof h, "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
			 "Access-Control-Allow-Origin: *\r\nCache-Control: no-cache\r\n\r\n", type, len);

	send(fd, h, n, 0);
	for (int o = 0; o < len; ) {
		int r = send(fd, body + o, len - o > 1024 ? 1024 : len - o, 0);

		if (r <= 0)
			break;
		o += r;
	}
}

static void web_task(void *arg)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(WEB_PORT),
				  .sin_addr.s_addr = htonl(INADDR_ANY) };
	int ls = socket(AF_INET, SOCK_STREAM, 0), on = 1;
	static char req[768], body[512];

	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	bind(ls, (struct sockaddr *)&sa, sizeof sa);
	listen(ls, 4);
	for (;;) {
		int fd = accept(ls, NULL, NULL), len = 0;
		struct timeval tv = { .tv_sec = 3 };

		if (fd < 0)
			continue;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		while (len < (int)sizeof req - 1) {
			int r = recv(fd, req + len, sizeof req - 1 - len, 0);

			if (r <= 0)
				break;
			len += r;
			req[len] = 0;
			if (strstr(req, "\r\n\r\n"))
				break;
		}
		req[len] = 0;
		char *path = strncmp(req, "GET ", 4) ? NULL : req + 4, *sp, *q;

		if (path && (sp = strchr(path, ' ')))
			*sp = 0;
		q = path ? strchr(path, '?') : NULL;
		if (q)
			*q++ = 0;
		if (!path) {
			send(fd, "HTTP/1.0 405 GET only\r\n\r\n", 25, 0);
		} else if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
			web_send(fd, "text/html; charset=utf-8", web_page, sizeof web_page - 1);
		} else if (!strcmp(path, "/presets")) {
			int o = 0;
			static char pj[MAX_PRESETS * 72 + 8];

			o += snprintf(pj + o, sizeof pj - o, "[");
			for (int i = 0; i < n_presets && o < (int)sizeof pj - 80; i++)
				o += snprintf(pj + o, sizeof pj - o, "%s{\"n\":%d,\"name\":\"%s\",\"mode\":\"%s\",\"khz\":%.3f}",
					      i ? "," : "", i + 1, presets[i].name, mode_name[presets[i].m], presets[i].khz);
			o += snprintf(pj + o, sizeof pj - o, "]");
			web_send(fd, "application/json", pj, o);
		} else if (!strcmp(path, "/sleep")) {
			static const char msg[] = "{\"sleep\":1,\"wake\":\"press the knob\"}";

			web_send(fd, "application/json", msg, sizeof msg - 1);
			close(fd);
			vTaskDelay(pdMS_TO_TICKS(300));
			xSemaphoreTake(lock, portMAX_DELAY);
			do_sleep();
		} else if (!strcmp(path, "/standby") || !strcmp(path, "/wake")) {
			const char *e = NULL;

			xSemaphoreTake(lock, portMAX_DELAY);
			sink_fd = -2;
			if (path[1] == 's')
				do_standby();
			else
				e = do_wake();
			int n = web_status(body, sizeof body, e);
			sink_fd = -1;
			xSemaphoreGive(lock);
			web_send(fd, "application/json", body, n);
		} else if (!strcmp(path, "/status") || !strcmp(path, "/set") || !strcmp(path, "/tune")) {
			const char *e = NULL;

			xSemaphoreTake(lock, portMAX_DELAY);
			sink_fd = -2;
			if (path[1] != 's' || path[2] == 'e')
				e = web_set(q);
			int n = web_status(body, sizeof body, e);
			sink_fd = -1;
			xSemaphoreGive(lock);
			web_send(fd, "application/json", body, n);
		} else if (!strcmp(path, "/cmd") && web_arg(q, "c", body, sizeof body)) {
			send(fd, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
			     strlen("HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nAccess-Control-Allow-Origin: *\r\n\r\n"), 0);
			handle_from(body, fd);
		} else {
			send(fd, "HTTP/1.0 404 Not Found\r\n\r\n", 26, 0);
		}
		close(fd);
	}
}

static void wifi_start(void)
{
	const esp_partition_t *run = esp_ota_get_running_partition();
	struct wcfg cfg;
	wifi_config_t wc = { 0 };

	if (!run || run->size < WCFG_OFFSET + sizeof cfg ||
	    esp_partition_read(run, WCFG_OFFSET, &cfg, sizeof cfg) != ESP_OK ||
	    memcmp(cfg.magic, "A25W", 4) != 0) {
		uart_puts("INFO wifi not configured (ats25.py wifi)\r\n");
		row(1, COL_RED, "Wi-Fi: niet ingesteld (alleen USB)");
		return;
	}
	cfg.ssid[32] = cfg.pass[64] = 0;

	esp_netif_init();
	esp_event_loop_create_default();
	esp_netif_t *nif = esp_netif_create_default_wifi_sta();
	esp_netif_set_hostname(nif, "ats25-scan");

	wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
	ic.nvs_enable = 0;                       /* never touch H-RADIO's NVS */
	if (esp_wifi_init(&ic) != ESP_OK) {
		uart_puts("ERR wifi init\r\n");
		return;
	}
	esp_wifi_set_storage(WIFI_STORAGE_RAM);
	esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
	esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
	memcpy(wc.sta.ssid, cfg.ssid, strlen(cfg.ssid));
	memcpy(wc.sta.password, cfg.pass, strlen(cfg.pass));
	esp_wifi_set_mode(WIFI_MODE_STA);
	esp_wifi_set_config(WIFI_IF_STA, &wc);
	esp_wifi_start();
	wifi_on = 1;
	xTaskCreate(tcp_task, "tcp", 6144, NULL, 5, NULL);
	xTaskCreate(web_task, "web", 6144, NULL, 5, NULL);
	audio_init(1);
}

void app_main(void)
{
	uart_config_t uc = {
		.baud_rate = 115200,
		.data_bits = UART_DATA_8_BITS,
		.parity = UART_PARITY_DISABLE,
		.stop_bits = UART_STOP_BITS_1,
		.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
		.source_clk = UART_SCLK_DEFAULT,
	};
	i2c_config_t ic = {
		.mode = I2C_MODE_MASTER,
		.sda_io_num = PIN_SDA,
		.scl_io_num = PIN_SCL,
		.sda_pullup_en = GPIO_PULLUP_ENABLE,
		.scl_pullup_en = GPIO_PULLUP_ENABLE,
		.master.clk_speed = 100000,
	};
	char line[128];
	int len = 0;

	/* pins held low during deep sleep stay latched until released */
	static const int held[] = { PIN_RST, PIN_BL, PIN_LNA, PIN_HIZ };

	for (size_t i = 0; i < sizeof held / sizeof held[0]; i++) {
		rtc_gpio_hold_dis(held[i]);
		rtc_gpio_deinit(held[i]);
	}
	if (rtc_gpio_is_valid_gpio(PIN_ENC_SW))
		rtc_gpio_deinit(PIN_ENC_SW);

	uart_driver_install(UART, 1024, 2048, 0, NULL, 0);
	uart_param_config(UART, &uc);

	gpio_reset_pin(PIN_RST);
	gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_RST, 1);
	gpio_reset_pin(PIN_BL);                  /* status screen: backlight on */
	gpio_set_direction(PIN_BL, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_BL, BL_ON);
	status_screen();

	i2c_param_config(I2C_PORT, &ic);
	i2c_driver_install(I2C_PORT, I2C_MODE_MASTER, 0, 0, 0);

	/* GPIO 25 high connects the antenna to the FM input (measured: RSSI ~15 -> ~45);
	 * GPIO 26 (LNA) off. */
	gpio_reset_pin(PIN_HIZ);
	gpio_set_direction(PIN_HIZ, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_HIZ, 1);
	gpio_reset_pin(PIN_LNA);
	gpio_set_direction(PIN_LNA, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_LNA, 0);

	out("READY ats25-scan " VERSION " (help for commands)");
	enum mode m0 = MODE_FM;
	unsigned f0 = 10000;

	if ((esp_sleep_get_wakeup_causes() & BIT(ESP_SLEEP_WAKEUP_EXT0)) && rtc_state.magic == SLEEP_MAGIC &&
	    rtc_state.mode >= MODE_FM && rtc_state.mode <= MODE_USB && (HAVE_SSB || rtc_state.mode < MODE_LSB)) {
		m0 = rtc_state.mode;            /* woken by the knob: back to the last station */
		f0 = rtc_state.freq;
		bfo = rtc_state.bfo;
		volume = rtc_state.volume;
		bw_am = rtc_state.bw_am;
		bw_fm = rtc_state.bw_fm;
		bw_ssb = rtc_state.bw_ssb;
		att = rtc_state.att;
		lna = rtc_state.lna;
	}
	rtc_state.magic = 0;
	if (si_power_up(m0) == 0) {
		si_tune(f0);
		out("OK %s %u", mode_name[m0], f0);
	} else {
		out("ERR Si4732 does not answer");
	}
	lock = xSemaphoreCreateMutex();
	load_presets();
	out("INFO %d presets from H-RADIO", n_presets);
	wifi_start();
	if (!wifi_on)
		audio_init(0);              /* "audio" command still works over USB */
	xTaskCreate(button_task, "button", 3072, NULL, 4, NULL);
	status_freq();

	for (;;) {
		uint8_t b;

		if (uart_read_bytes(UART, &b, 1, pdMS_TO_TICKS(100)) <= 0)
			continue;
		if (b == '\r' || b == '\n') {
			line[len] = 0;
			if (len)
				handle_from(line, -1);
			len = 0;
		} else if (len < (int)sizeof line - 1) {
			line[len++] = b;
		}
	}
}
