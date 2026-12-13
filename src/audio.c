/*
 * Audio over Wi-Fi: the receiver's audio is sampled with ADC1 in continuous
 * (DMA) mode and served as a WAV stream over HTTP.
 *
 *   http://<radio>:8000/            small page with an audio player
 *   http://<radio>:8000/audio.wav   the stream; options ?pin=32|39&rate=10000|20000&gain=1-64
 *
 * H-RADIO's pin list has audioInputPin 32 and decoderPin 39 (both ADC1).
 * The ESP32's lowest DMA sample rate is 20 kHz; rate=10000 averages pairs.
 * One listener at a time; a new listener takes over.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_adc/adc_continuous.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "audio.h"

#define HTTP_PORT   8000
#define ADC_RATE    20000
#define FRAME_BYTES 512                         /* 256 samples per DMA frame */

static adc_continuous_handle_t adc;
static SemaphoreHandle_t adc_lock;

static int adc_open(int gpio)
{
	adc_unit_t unit;
	adc_channel_t ch;
	adc_continuous_handle_cfg_t hc = {
		.max_store_buf_size = 8192, .conv_frame_size = FRAME_BYTES, .flags.flush_pool = 1,
	};
	adc_digi_pattern_config_t pat = { 0 };
	adc_continuous_config_t cfg = { 0 };

	if (adc_continuous_io_to_channel(gpio, &unit, &ch) != ESP_OK || unit != ADC_UNIT_1)
		return -1;
	if (adc_continuous_new_handle(&hc, &adc) != ESP_OK)
		return -1;
	pat.atten = ADC_ATTEN_DB_12;
	pat.channel = ch;
	pat.unit = ADC_UNIT_1;
	pat.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;
	cfg.pattern_num = 1;
	cfg.adc_pattern = &pat;
	cfg.sample_freq_hz = ADC_RATE;
	cfg.conv_mode = ADC_CONV_SINGLE_UNIT_1;
	if (adc_continuous_config(adc, &cfg) != ESP_OK || adc_continuous_start(adc) != ESP_OK) {
		adc_continuous_deinit(adc);
		adc = NULL;
		return -1;
	}
	return 0;
}

static void adc_close(void)
{
	if (adc) {
		adc_continuous_stop(adc);
		adc_continuous_deinit(adc);
		adc = NULL;
	}
}

/* Up to 256 raw 12-bit samples; returns the count (0 on timeout). */
static int adc_get(uint16_t *out, int timeout_ms)
{
	static uint8_t raw[FRAME_BYTES];
	static adc_continuous_data_t p[FRAME_BYTES / SOC_ADC_DIGI_RESULT_BYTES];
	uint32_t got = 0, n = 0;
	int k = 0;

	if (adc_continuous_read(adc, raw, sizeof raw, &got, timeout_ms) != ESP_OK)
		return 0;
	if (adc_continuous_parse_data(adc, raw, got, p, &n) != ESP_OK)
		return 0;
	for (uint32_t i = 0; i < n; i++)
		if (p[i].valid)
			out[k++] = (uint16_t)p[i].raw_data;
	return k;
}

int audio_measure(int gpio, int ms, struct audio_stats *st)
{
	static uint16_t buf[256];
	int64_t t0, sum = 0;

	if (!adc_lock || xSemaphoreTake(adc_lock, 0) != pdTRUE)
		return -2;                      /* busy streaming */
	if (adc_open(gpio) < 0) {
		xSemaphoreGive(adc_lock);
		return -1;
	}
	memset(st, 0, sizeof *st);
	st->min = 4095;
	adc_get(buf, 100);                      /* drop the first frame */
	t0 = esp_timer_get_time();
	while (esp_timer_get_time() - t0 < (int64_t)ms * 1000) {
		int n = adc_get(buf, 100);

		for (int i = 0; i < n; i++) {
			if (buf[i] < st->min)
				st->min = buf[i];
			if (buf[i] > st->max)
				st->max = buf[i];
			sum += buf[i];
		}
		st->n += n;
	}
	st->rate = (int)(st->n * 1000000LL / (esp_timer_get_time() - t0));
	adc_close();
	xSemaphoreGive(adc_lock);
	if (!st->n)
		return -1;
	st->mean = (int)(sum / st->n);
	return 0;
}

/*
 * Voltage on a pin in mV (ADC1 one-shot, averaged, calibrated), or -1.  ADC1
 * is shared with the audio stream: while it runs, the last value is returned.
 */
int audio_pin_mv(int gpio)
{
	static int last = -1;
	adc_oneshot_unit_handle_t u;
	adc_oneshot_unit_init_cfg_t uc = { .unit_id = ADC_UNIT_1 };
	adc_oneshot_chan_cfg_t cc = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
	adc_cali_handle_t cal = NULL;
	adc_cali_line_fitting_config_t lc = { .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12,
					      .bitwidth = ADC_BITWIDTH_DEFAULT };
	adc_unit_t unit;
	adc_channel_t ch;
	int sum = 0, raw, mv;

	if (!adc_lock || xSemaphoreTake(adc_lock, 0) != pdTRUE)
		return last;
	if (adc_oneshot_io_to_channel(gpio, &unit, &ch) != ESP_OK || unit != ADC_UNIT_1 ||
	    adc_oneshot_new_unit(&uc, &u) != ESP_OK) {
		xSemaphoreGive(adc_lock);
		return -1;
	}
	adc_oneshot_config_channel(u, ch, &cc);
	adc_cali_create_scheme_line_fitting(&lc, &cal);
	for (int i = 0; i < 16; i++) {
		adc_oneshot_read(u, ch, &raw);
		sum += raw;
	}
	raw = sum / 16;
	if (!cal || adc_cali_raw_to_voltage(cal, raw, &mv) != ESP_OK)
		mv = raw * 3300 / 4095;
	if (cal)
		adc_cali_delete_scheme_line_fitting(cal);
	adc_oneshot_del_unit(u);
	xSemaphoreGive(adc_lock);
	last = mv;
	return mv;
}

/* ---------------------------------------------------------------- HTTP */

static const char page[] =
	"<!DOCTYPE html><html><head><meta charset=utf-8><title>ATS25 audio</title>"
	"<meta name=viewport content='width=device-width'></head>"
	"<body style='font-family:sans-serif;background:#002;color:#fff'>"
	"<h2>ATS25 scan firmware: audio</h2>"
	"<audio controls autoplay src='/audio.wav'></audio>"
	"<p>Stream: <a style='color:#8cf' href='/audio.wav'>/audio.wav</a> "
	"(options: ?pin=32|39&amp;rate=10000|20000&amp;gain=1-64)</p></body></html>";

static void send_all(int fd, const void *p, int len)
{
	send(fd, p, len, 0);
}

static int qparam(const char *q, const char *key, int def)
{
	const char *p = q ? strstr(q, key) : NULL;

	return p && p[strlen(key)] == '=' ? atoi(p + strlen(key) + 1) : def;
}

static void wav_header(uint8_t *h, int rate)
{
	uint32_t big = 0x7FFFF000;              /* "endless" stream */
	uint32_t v;

	memcpy(h, "RIFF", 4);
	v = big + 36; memcpy(h + 4, &v, 4);
	memcpy(h + 8, "WAVEfmt ", 8);
	v = 16; memcpy(h + 16, &v, 4);
	h[20] = 1; h[21] = 0;                   /* PCM */
	h[22] = 1; h[23] = 0;                   /* mono */
	v = rate; memcpy(h + 24, &v, 4);
	v = rate * 2; memcpy(h + 28, &v, 4);
	h[32] = 2; h[33] = 0;                   /* block align */
	h[34] = 16; h[35] = 0;                  /* bits */
	memcpy(h + 36, "data", 4);
	memcpy(h + 40, &big, 4);
}

static int new_client_waiting(int ls)
{
	fd_set rd;
	struct timeval tv = { 0 };

	FD_ZERO(&rd);
	FD_SET(ls, &rd);
	return select(ls + 1, &rd, NULL, NULL, &tv) > 0;
}

static void stream(int fd, int ls, const char *q)
{
	static uint16_t in[256];
	static int16_t outb[256];
	int pin = qparam(q, "pin", 32), rate = qparam(q, "rate", 10000), gain = qparam(q, "gain", 8);
	char hdr[160];
	uint8_t wav[44];
	float dc = 2048, hp_prev_in = 0, hp_prev_out = 0;
	int odd = 0, acc = 0;

	if (rate != 20000)
		rate = 10000;
	if (gain < 1 || gain > 64)
		gain = 8;
	if (xSemaphoreTake(adc_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
		send_all(fd, "HTTP/1.0 503 Busy\r\n\r\n", 21);
		return;
	}
	if (adc_open(pin) < 0) {
		xSemaphoreGive(adc_lock);
		send_all(fd, "HTTP/1.0 400 Bad pin\r\n\r\n", 24);
		return;
	}
	snprintf(hdr, sizeof hdr, "HTTP/1.0 200 OK\r\nContent-Type: audio/wav\r\n"
		 "Cache-Control: no-cache\r\nConnection: close\r\n\r\n");
	send_all(fd, hdr, strlen(hdr));
	wav_header(wav, rate);
	send_all(fd, wav, sizeof wav);
	esp_wifi_set_ps(WIFI_PS_NONE);
	audio_status(1, pin, rate);
	for (;;) {
		int n = adc_get(in, 200), k = 0;

		for (int i = 0; i < n; i++) {
			int x = in[i];

			if (rate == 10000) {            /* average pairs: 20 -> 10 kHz */
				acc += x;
				if (!(odd ^= 1)) {
					x = acc / 2;
					acc = 0;
				} else {
					continue;
				}
			}
			/* remove DC (one-pole high-pass, ~20 Hz) */
			float xf = (float)x - dc;
			float y = xf - hp_prev_in + 0.988f * hp_prev_out;

			hp_prev_in = xf;
			hp_prev_out = y;
			dc += 0.0005f * xf;
			int s = (int)(y * gain);

			outb[k++] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
		}
		if (k && send(fd, outb, k * 2, 0) <= 0)
			break;
		if (new_client_waiting(ls))
			break;
	}
	adc_close();
	esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
	audio_status(0, pin, rate);
	xSemaphoreGive(adc_lock);
}

static void http_task(void *arg)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(HTTP_PORT),
				  .sin_addr.s_addr = htonl(INADDR_ANY) };
	int ls = socket(AF_INET, SOCK_STREAM, 0), on = 1;

	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	bind(ls, (struct sockaddr *)&sa, sizeof sa);
	listen(ls, 2);
	for (;;) {
		int fd = accept(ls, NULL, NULL), len = 0;
		char req[512];
		struct timeval tv = { .tv_sec = 3 };

		if (fd < 0)
			continue;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		tv.tv_sec = 5;
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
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
		if (!strncmp(req, "GET /audio.wav", 14)) {
			char *e = strchr(req + 4, ' ');

			if (e)
				*e = 0;
			stream(fd, ls, strchr(req, '?'));
		} else if (!strncmp(req, "GET / ", 6) || !strncmp(req, "GET /index.html", 15)) {
			char h[128];

			snprintf(h, sizeof h, "HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n"
				 "Content-Length: %u\r\n\r\n", (unsigned)strlen(page));
			send_all(fd, h, strlen(h));
			send_all(fd, page, strlen(page));
		} else {
			send_all(fd, "HTTP/1.0 404 Not Found\r\n\r\n", 26);
		}
		close(fd);
	}
}

void audio_init(int with_http)
{
	adc_lock = xSemaphoreCreateMutex();
	if (with_http)
		xTaskCreate(http_task, "http", 6144, NULL, 6, NULL);
}
