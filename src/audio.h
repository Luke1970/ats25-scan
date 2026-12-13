#pragma once

struct audio_stats {
	int n;          /* samples */
	int rate;       /* measured samples per second */
	int min, max, mean;     /* raw 12-bit ADC values */
};

void audio_init(int with_http);
/* Sample a pin for ms milliseconds; 0 ok, -1 error, -2 busy (stream running). */
int audio_measure(int gpio, int ms, struct audio_stats *st);
/* Calibrated voltage on an ADC1 pin in mV (last value while streaming), -1 on error. */
int audio_pin_mv(int gpio);
/* Implemented in main.c: stream started/stopped. */
void audio_status(int on, int pin, int rate);
