/* Copyright (c) 2019 SkyLabs d.o.o. <info@skylabs.si> */
#ifndef BITMAP_H_
#define BITMAP_H_

#include <stdint.h>

void bitmap_fill(uint8_t *bitmap, uint8_t bit_count);
void bitmap_clr_bit(uint8_t *bitmap, uint8_t position);
void bitmap_set_bit(uint8_t *bitmap, uint8_t position);
uint8_t bitmap_get_bit(uint8_t *bitmap, uint8_t position);
uint8_t bitmap_check_full(uint8_t *bitmap, uint8_t bit_count);
uint8_t bitmap_check_empty(uint8_t *bitmap, uint8_t bit_count);
uint8_t bitmap_validate(uint8_t *bitmap, uint8_t length, uint8_t bit_count);

#endif
