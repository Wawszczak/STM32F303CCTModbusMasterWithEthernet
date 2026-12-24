/*
 * Host tests for Core/Inc/mac_uid.h: MAC address from the MCU's unique ID.
 * tools/test_mac_uid.py checks the Python copies against the same vectors.
 */
#include "test.h"
#include "mac_uid.h"
#include <string.h>

static void check(uint32_t w0, uint32_t w1, uint32_t w2, const uint8_t want[6])
{
    const uint32_t w[3] = {w0, w1, w2};
    uint8_t uid[12], mac[6];
    for (unsigned i = 0; i < 12u; i++) uid[i] = (uint8_t)(w[i / 4u] >> (8u * (i % 4u)));
    mac_from_uid(uid, mac);
    CHECK_MEM(mac, want, 6);
}

static void known_vectors(void)
{
    check(0x0024002Bu, 0x4E585303u, 0x20353033u, (const uint8_t[]){0x02, 0x4D, 0x42, 0xC6, 0xD2, 0xE9});
    check(0x00290018u, 0x4E585301u, 0x20353033u, (const uint8_t[]){0x02, 0x4D, 0x42, 0xAA, 0xBA, 0xD0});
    check(0x00000000u, 0x00000000u, 0x00000000u, (const uint8_t[]){0x02, 0x4D, 0x42, 0xD5, 0xC6, 0x6F});
}

static void prefix_is_locally_administered_unicast(void)
{
    CHECK_EQ(MAC_PREFIX_0 & 0x03u, 0x02u);
}

static void every_uid_word_counts(void)
{
    uint8_t uid[12] = {0}, a[6], b[6];
    mac_from_uid(uid, a);
    for (unsigned i = 0; i < 12u; i++) {
        uid[i] = 1;
        mac_from_uid(uid, b);
        CHECK(memcmp(a, b, 6) != 0);
        uid[i] = 0;
    }
}

int main(void)
{
    RUN(known_vectors);
    RUN(prefix_is_locally_administered_unicast);
    RUN(every_uid_word_counts);
    TEST_MAIN_END();
}
