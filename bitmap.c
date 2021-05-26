/* Copyright (c) 2019 SkyLabs d.o.o. <info@skylabs.si> */

#include "bitmap.h"

/* convenient bitmap functions, optimized for 8-bit MCU */

static const uint8_t masks[] = {1, 2, 4, 8, 16, 32, 64, 128};

void bitmap_fill(uint8_t *bitmap, uint8_t bit_count)
{
	uint8_t tmp;

	tmp = bit_count / 8;
	while (tmp) {
		*bitmap++ = 0xff;
		--tmp;
	}

	tmp = bit_count % 8;
	if (tmp)
		*bitmap = masks[tmp] - 1;
}

void bitmap_clr_bit(uint8_t *bitmap, uint8_t position)
{
	bitmap[position / 8] &= ~masks[position % 8];
}

void bitmap_set_bit(uint8_t *bitmap, uint8_t position)
{
	bitmap[position / 8] |= masks[position % 8];
}

uint8_t bitmap_get_bit(uint8_t *bitmap, uint8_t position)
{
	return bitmap[position / 8] & masks[position % 8];
}

static uint8_t bitmap_check(uint8_t *bitmap, uint8_t bit_count, uint8_t val)
{
	uint8_t tmp, mask;

	tmp = bit_count / 8;
	while (tmp--)
		if (*bitmap++ != val)
			return 0;

	tmp = bit_count % 8;
	mask = masks[tmp] - 1;

	return (*bitmap & mask) == (val & mask);
}

uint8_t bitmap_check_full(uint8_t *bitmap, uint8_t bit_count)
{
	return bitmap_check(bitmap, bit_count, 0xff);
}

uint8_t bitmap_check_empty(uint8_t *bitmap, uint8_t bit_count)
{
	return bitmap_check(bitmap, bit_count, 0x00);
}

uint8_t bitmap_validate(uint8_t *bitmap, uint8_t length, uint8_t bit_count)
{
	uint8_t tmp, i;

	/* check if bitmap is too short */
	if (length < (bit_count + 7) / 8)
		return 0;

	tmp = bit_count % 8;
	i = bit_count / 8;

	/* check if bits higher than bit count are set */
	if (tmp) {
		if (bitmap[i] & ~(masks[tmp] - 1))
			return 0;
		++i;
	}

	/* If bitmap is longer than it needs to be, higher bytes have to be 0. */
	while (i < length) {
		if (bitmap[i])
			return 0;
		i++;
	}

	return 1;
}
