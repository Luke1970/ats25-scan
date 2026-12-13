/*
 * ats25-scan: small scan firmware for the ATS25 max-Decoder II (ESP32 + Si4732).
 *
 * Runs from the app1 slot; H-RADIO stays in app0.  No Bluetooth and no NVS
 * access, so H-RADIO's settings, Wi-Fi data and licence are not touched.  Wi-Fi
 * runs with NVS storage disabled; SSID/password come from a 4 KB block at the
 * end of the app1 slot (written by tools/ats25.py wifi).
 *
 * Control: line commands on UART0 (USB, CH340) at 115200 baud, or over Wi-Fi
 * on TCP port 2525.  Type "help".  Status screen on the ILI9341; holding the
 * encoder switch for 2 s boots back into H-RADIO.
 *
 * Pins (H-RADIO setting.ini defaults): I2C SDA 21, SCL 22, Si4732 reset 12,
 * LNA 26, Hi-Z 25, audio mute 27, display backlight 14, encoder switch 33.
 * Si4732 at I2C 0x63.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <errno.h>
#include "display.h"
#include "audio.h"

#define VERSION   "0.7"

#define PIN_SDA   21
#define PIN_SCL   22
#define PIN_RST   12
#define PIN_BL    14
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

enum mode { MODE_OFF, MODE_FM, MODE_AM };
static enum mode mode = MODE_OFF;
static unsigned cur_freq;               /* FM: 10 kHz units, AM: kHz */
static int volume = 40;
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

static int si_power_up(enum mode m)
{
	/* ARG1: XOSCEN (32.768 kHz crystal) | FUNC (0 = FM, 1 = AM); ARG2: analog audio out */
	uint8_t c[3] = { CMD_POWER_UP, (uint8_t)(0x10 | (m == MODE_AM ? 1 : 0)), 0x05 };
	int r;

	if (mode != MODE_OFF) {
		uint8_t d = CMD_POWER_DOWN;
		si_cmd(&d, 1, NULL, 0, 200);
	}
	si_reset();
	r = si_cmd(c, 3, NULL, 0, 1500);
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
	} else {
		si_set_prop(0x3302, 0);          /* AM_SOFT_MUTE_MAX_ATTENUATION: off */
	}
	si_set_prop(0x4000, volume);             /* RX_VOLUME */
	si_set_prop(0x4001, 0);                  /* RX_HARD_MUTE: off */

	/* Antenna routing, measured 2026-12-13 (max-Decoder II):
	 *   FM: Si4732 GPO1 high and GPIO25 high (RSSI ~15 -> ~45);
	 *   AM: GPO1 low and GPIO25 low (otherwise RSSI 0 on LW/MW/SW).
	 * GPIO26 (LNA) high adds ~8-10 dB RSSI on AM; off for FM. */
	int am = m == MODE_AM;
	uint8_t ctl[2] = { 0x80, 0x02 };                        /* GPIO_CTL: GPO1 output */
	uint8_t set[2] = { 0x81, am ? 0x00 : 0x02 };            /* GPIO_SET: GPO1 level */

	gpio_set_level(PIN_HIZ, !am);
	gpio_set_level(PIN_LNA, am);
	si_cmd(ctl, 2, NULL, 0, 50);
	si_cmd(set, 2, NULL, 0, 50);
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
	} else if (mode == MODE_AM) {
		if (f < 149 || f > 30000)
			return -10;
		uint8_t c[6] = { CMD_AM_TUNE_FREQ, 0, f >> 8, f & 0xff, 0, 1 };  /* antcap 1, as H-RADIO */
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
	} else if (mode == MODE_AM) {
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
static void status_signal(int rssi, int snr);

/* Where replies go: -1 = UART, otherwise the TCP client socket. */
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
	else if (mode == MODE_AM)
		row(3, COL_TEXT, "AM  %u kHz", cur_freq);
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
	out("INFO mode=%s freq=%u vol=%d", mode == MODE_FM ? "FM" : mode == MODE_AM ? "AM" : "OFF",
	    cur_freq, volume);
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

static void help(void)
{
	out("HELP fm | am                 power up in FM or AM mode");
	out("HELP t <f>                   tune (FM: 10 kHz units, 10210 = 102.1 MHz; AM: kHz)");
	out("HELP q                       signal quality: Q freq rssi snr [mult stereo offset]");
	out("HELP scan <from> <to> <step> [dwell_ms]   S lines, then END n (any key aborts)");
	out("HELP rds [ms]                RDS freq PI PTY complete \"PS\"");
	out("HELP vol <0-63> | mute <0|1> | pin <n> <0|1|z> | i2cscan | info");
	out("HELP wifi off|on|ps0-2      Wi-Fi off/on, power save mode");
	out("HELP raw <nresp> <hex..>     raw Si4732 command");
	out("HELP audio [32|39] [ms]      measure the audio input (raw ADC min/max/mean)");
	out("HELP                         stream: http://<ip>:8000/ (WAV, ?pin=&rate=&gain=)");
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

	if (!strcmp(c, "help")) {
		help();
	} else if (!strcmp(c, "info")) {
		cmd_info();
	} else if (!strcmp(c, "fm") || !strcmp(c, "am")) {
		enum mode m = c[0] == 'f' ? MODE_FM : MODE_AM;
		int r = si_power_up(m);

		if (r < 0) {
			out("ERR power up %d", r);
		} else {
			si_tune(m == MODE_FM ? 10000 : 999);
			out("OK %s", c);
		}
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
		volume = atoi(argv[1]) & 63;
		si_set_prop(0x4000, volume);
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
			if (held)
				row(6, COL_TEXT, "%s", "");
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

	uart_driver_install(UART, 1024, 2048, 0, NULL, 0);
	uart_param_config(UART, &uc);

	gpio_reset_pin(PIN_RST);
	gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_RST, 1);
	gpio_reset_pin(PIN_BL);                  /* status screen: backlight on */
	gpio_set_direction(PIN_BL, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_BL, 1);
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
	if (si_power_up(MODE_FM) == 0) {
		si_tune(10000);
		out("OK fm");
	} else {
		out("ERR Si4732 does not answer");
	}
	lock = xSemaphoreCreateMutex();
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
