/*
 * mac_uid.h — the device's MAC address, derived from the MCU's unique ID.
 *
 *   02:4D:42:hh:hh:hh
 *
 * 02 = locally administered, unicast: the range for addresses without a
 * vendor prefix (OUI). 4D:42 ("MB") is constant, so all devices share one
 * prefix. hh = the low 24 bits, high byte first, of the CRC-32 (zlib) of all
 * 12 UID bytes in memory order. Two chips can get the same address in theory
 * (1 in 16.7 million per pair): compare the addresses when adding a device.
 *
 * The same calculation is in flash_and_label.py and tools/hil/hillib/stlink.py;
 * test vectors in tests/host/test_mac_uid.c and tools/test_mac_uid.py.
 */
#pragma once
#include <stdint.h>
#include "fw_image.h"

#define MAC_PREFIX_0  0x02u
#define MAC_PREFIX_1  0x4Du
#define MAC_PREFIX_2  0x42u

static inline void mac_from_uid(const uint8_t uid[12], uint8_t mac[6])
{
    uint32_t h = fwi_crc32(0, uid, 12);
    mac[0] = MAC_PREFIX_0;
    mac[1] = MAC_PREFIX_1;
    mac[2] = MAC_PREFIX_2;
    mac[3] = (uint8_t)(h >> 16);
    mac[4] = (uint8_t)(h >> 8);
    mac[5] = (uint8_t)h;
}
