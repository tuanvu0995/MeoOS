/* HID boot keyboard and mouse state -> the events that virtio-input delivers (Linux evdev codes), put into the
 * same ring with vinput_put(). For the drivers of real keyboards and mice (USB, Bluetooth): one press and one
 * release per key, left and right modifiers as separate keys, no repeat and no character translation. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* The USB keyboards that are attached and listened to: their driver (drivers/usb/usb_hid.c) adds 1 for one that
 * it takes and -1 for one that left or was given up after endpoint failures. Any task, no lock. */
void hidinput_keyboards_change(int by);
unsigned hidinput_keyboards(void);

/* report: the 8 bytes of a boot keyboard report. last: the previous one, updated here. Releasing everything
 * (a device that goes away) is a report of zeros. */
void hidinput_keyboard(uint8_t last[8], const uint8_t report[8]);
/* The same with another code for some keys: map returns the code for a key (usage: its HID usage, key: its usual
 * code) that goes down or up, and must return for a release the code it gave for the press. */
typedef uint16_t (*hidinput_map_fn)(void *arg, uint8_t usage, uint16_t key, bool down);
void hidinput_keyboard_map(uint8_t last[8], const uint8_t report[8], hidinput_map_fn map, void *arg);
/* buttons: bit 0 left, 1 right, 2 middle. last: the previous buttons, updated here. */
void hidinput_mouse(uint8_t *last, uint8_t buttons, int dx, int dy, int wheel);
