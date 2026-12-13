/*
 * Minimal ILI9341 driver (320x240 landscape, RGB565) with an 8x16 text font.
 * Pins (H-RADIO defaults): MISO 19, MOSI 23, SCLK 18, CS 15, DC 2, RST 4;
 * touch controller CS 5 is kept high (not used).
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "display.h"
#include "font.h"

#define PIN_MISO  19
#define PIN_MOSI  23
#define PIN_SCLK  18
#define PIN_CS    15
#define PIN_DC     2
#define PIN_RST    4
#define PIN_TCS    5

static spi_device_handle_t dev;
static int ok;

static void send(int dc, const void *data, size_t len)
{
	spi_transaction_t t = { 0 };

	if (!len)
		return;
	gpio_set_level(PIN_DC, dc);
	t.length = len * 8;
	t.tx_buffer = data;
	spi_device_polling_transmit(dev, &t);
}

static void cmd(uint8_t c, const uint8_t *data, size_t len)
{
	send(0, &c, 1);
	send(1, data, len);
}

static void window(int x0, int y0, int x1, int y1)
{
	uint8_t a[4] = { x0 >> 8, x0 & 0xff, x1 >> 8, x1 & 0xff };
	uint8_t b[4] = { y0 >> 8, y0 & 0xff, y1 >> 8, y1 & 0xff };

	cmd(0x2A, a, 4);                /* CASET */
	cmd(0x2B, b, 4);                /* PASET */
	cmd(0x2C, NULL, 0);             /* RAMWR */
}

void disp_fill(int x, int y, int w, int h, uint16_t color)
{
	static uint16_t line[DISP_W];
	uint16_t c = (uint16_t)(color >> 8 | color << 8);

	if (!ok || w <= 0 || h <= 0)
		return;
	for (int i = 0; i < w; i++)
		line[i] = c;
	window(x, y, x + w - 1, y + h - 1);
	for (int r = 0; r < h; r++)
		send(1, line, w * 2);
}

/* Draw text at (x, y) with scale 1 or 2; returns the x after the text. */
int disp_text(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale)
{
	static uint16_t buf[16 * 2 * 8 * 2];
	uint16_t f = (uint16_t)(fg >> 8 | fg << 8), b = (uint16_t)(bg >> 8 | bg << 8);
	int cw = 8 * scale, ch = 16 * scale;

	if (!ok)
		return x;
	for (; *s && x + cw <= DISP_W; s++, x += cw) {
		unsigned c = (unsigned char)*s;
		const uint8_t *g = font8x16[(c >= 32 && c < 127 ? c : '?') - 32];

		for (int r = 0; r < ch; r++)
			for (int col = 0; col < cw; col++)
				buf[r * cw + col] = (g[r / scale] & (0x80 >> (col / scale))) ? f : b;
		window(x, y, x + cw - 1, y + ch - 1);
		send(1, buf, cw * ch * 2);
	}
	return x;
}

/* Text line that clears the rest of the row. */
void disp_line(int row, const char *s, uint16_t fg, uint16_t bg)
{
	int y = DISP_TOP + row * 18;
	int x = disp_text(4, y, s, fg, bg, 1);

	disp_fill(0, y, 4, 16, bg);
	disp_fill(x, y, DISP_W - x, 16, bg);
}

void disp_init(void)
{
	spi_bus_config_t bus = {
		.mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO, .sclk_io_num = PIN_SCLK,
		.quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = DISP_W * 2 * 32,
	};
	spi_device_interface_config_t di = {
		.clock_speed_hz = 26 * 1000 * 1000, .mode = 0, .spics_io_num = PIN_CS, .queue_size = 1,
	};
	static const uint8_t pixfmt = 0x55;          /* 16 bit/pixel */
	static const uint8_t madctl = 0x28;          /* landscape (MV), BGR */

	gpio_reset_pin(PIN_DC);
	gpio_set_direction(PIN_DC, GPIO_MODE_OUTPUT);
	gpio_reset_pin(PIN_RST);
	gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);
	gpio_reset_pin(PIN_TCS);
	gpio_set_direction(PIN_TCS, GPIO_MODE_OUTPUT);
	gpio_set_level(PIN_TCS, 1);

	if (spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK ||
	    spi_bus_add_device(SPI3_HOST, &di, &dev) != ESP_OK)
		return;
	ok = 1;

	gpio_set_level(PIN_RST, 0);
	vTaskDelay(pdMS_TO_TICKS(20));
	gpio_set_level(PIN_RST, 1);
	vTaskDelay(pdMS_TO_TICKS(150));
	cmd(0x01, NULL, 0);                     /* SWRESET */
	vTaskDelay(pdMS_TO_TICKS(150));
	cmd(0x11, NULL, 0);                     /* SLPOUT */
	vTaskDelay(pdMS_TO_TICKS(120));
	cmd(0x3A, &pixfmt, 1);                  /* COLMOD */
	cmd(0x36, &madctl, 1);                  /* MADCTL */
	cmd(0x29, NULL, 0);                     /* DISPON */
	disp_fill(0, 0, DISP_W, DISP_H, COL_BG);
}

/* Display off and into sleep mode (on = 0), or awake and on again. */
void disp_power(int on)
{
	if (!ok)
		return;
	if (on) {
		cmd(0x11, NULL, 0);             /* SLPOUT */
		vTaskDelay(pdMS_TO_TICKS(120));
		cmd(0x29, NULL, 0);             /* DISPON */
	} else {
		cmd(0x28, NULL, 0);             /* DISPOFF */
		cmd(0x10, NULL, 0);             /* SLPIN */
		vTaskDelay(pdMS_TO_TICKS(5));
	}
}
