/*
 * Host tests for Core/Src/Modbus.c (Modbus RTU master frame build / reply parse).
 */
#include "test.h"
#include "Modbus.h"
#include <stdlib.h>

/* Independent reference CRC-16/MODBUS (poly 0xA001 reflected, init 0xFFFF). */
static uint16_t ref_crc(const uint8_t *p, int n)
{
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* Append CRC (low byte first, as on the wire) and return the new length. */
static uint8_t add_crc(uint8_t *f, int n)
{
    uint16_t c = ref_crc(f, n);
    f[n] = (uint8_t)(c & 0xFF);
    f[n + 1] = (uint8_t)(c >> 8);
    return (uint8_t)(n + 2);
}

static void reference_crc_matches_spec_vector(void)
{
    const uint8_t f[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0A};
    CHECK_EQ(ref_crc(f, 6), 0xCDC5);      /* on the wire: C5 CD */
}

static void fc03_request_frame(void)
{
    Packet p = {0};
    uint8_t f[64];
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0x0000, 10);
    uint8_t n = modbus_constructRawFrame(f, &p, NULL);
    const uint8_t exp[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0A, 0xC5, 0xCD};
    CHECK_EQ(n, 8);
    CHECK_MEM(f, exp, 8);
    CHECK_EQ(p.requests, 1);
}

static void fc03_reply_parsed(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 2);
    uint8_t r[16] = {0x01, 0x03, 0x04, 0x00, 0x0A, 0x01, 0x02};
    uint8_t n = add_crc(r, 7);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    CHECK_EQ(p.failed_requests, 0);
    CHECK_EQ(regs[0], 0x000A);
    CHECK_EQ(regs[1], 0x0102);
}

/* An inverter block: 60 registers, a 125 B reply (byte count 120) */
static void fc04_sixty_registers_parsed(void)
{
    Packet p = {0};
    uint16_t regs[61];
    for (int i = 0; i < 61; i++) regs[i] = 0xEEEE;
    modbus_constructPacket(&p, 7, READ_INPUT_REGISTERS, 1000, 60);
    uint8_t r[128] = {0x07, 0x04, 120};
    for (int i = 0; i < 60; i++) { r[3 + 2 * i] = (uint8_t)(0xA0 + i); r[4 + 2 * i] = (uint8_t)i; }
    uint8_t n = add_crc(r, 123);
    CHECK_EQ(n, 125);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    CHECK_EQ(regs[0], 0xA000);
    CHECK_EQ(regs[59], 0xDB3B);
    CHECK_EQ(regs[60], 0xEEEE);                /* nothing written past the 60 */
    uint8_t f[8];
    CHECK_EQ(modbus_constructRawFrame(f, &p, NULL), 8);
    CHECK_EQ(f[5], 60);
}

static void fc01_reply_parsed(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 9, READ_COIL_STATUS, 0, 8);
    uint8_t r[16] = {0x09, 0x01, 0x01, 0xA5};
    uint8_t n = add_crc(r, 4);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    CHECK_EQ(regs[0], 0xA5);
}

/* SDM-16RO on the F1 bus: 8 coils from 824, only coil 828 on -> reply byte 0x10.
 * Each coil must become its own 0/1 value (it used to land in value 0 as 16). */
static void fc01_eight_coils_unpacked_one_per_value(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0}, coils[8];
    modbus_constructPacket(&p, 102, READ_COIL_STATUS, 824, 8);
    uint8_t r[16] = {102, 0x01, 0x01, 0x10};
    uint8_t n = add_crc(r, 4);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    modbus_unpackBits(regs, coils, 8);
    for (int i = 0; i < 8; i++) CHECK_EQ(coils[i], i == 4 ? 1 : 0);
}

static void unpack_bits_across_words(void)
{
    const uint16_t packed[2] = {0x8001, 0x0002};   /* coils 0, 15, 17 */
    uint16_t out[18];
    modbus_unpackBits(packed, out, 18);
    for (int i = 0; i < 18; i++) CHECK_EQ(out[i], (i == 0 || i == 15 || i == 17) ? 1 : 0);
}

/* 9..15 coils need 2 data bytes (ceil(N/8)), not 1 */
static void fc01_nine_coils_two_bytes(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 9, READ_COIL_STATUS, 0, 9);
    uint8_t r[16] = {0x09, 0x01, 0x02, 0xA5, 0x01};
    uint8_t n = add_crc(r, 5);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    CHECK_EQ(regs[0], 0x01A5);
}

/* 32 coils: 4 data bytes, packed into two entries low byte first */
static void fc01_thirty_two_coils_packed_in_two_entries(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 9, READ_COIL_STATUS, 0, 32);
    uint8_t r[16] = {0x09, 0x01, 0x04, 0x11, 0x22, 0x33, 0x84};
    uint8_t n = add_crc(r, 7);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 1);
    CHECK_EQ(regs[0], 0x2211);
    CHECK_EQ(regs[1], 0x8433);
    CHECK_EQ(regs[2], 0);
}

static void fc15_ten_coils_frame(void)
{
    Packet p = {0};
    uint8_t f[64];
    uint16_t w[1] = {0x02CD};                   /* coils 0..9, low byte first */
    modbus_constructPacket(&p, 1, FORCE_MULTIPLE_COILS, 0x0013, 10);
    uint8_t n = modbus_constructRawFrame(f, &p, w);
    uint8_t exp[16] = {0x01, 0x0F, 0x00, 0x13, 0x00, 0x0A, 0x02, 0xCD, 0x02};
    add_crc(exp, 9);
    CHECK_EQ(n, 11);
    CHECK_MEM(f, exp, 11);
}

static void bad_crc_counts_failure(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 1);
    uint8_t r[16] = {0x01, 0x03, 0x02, 0x12, 0x34};
    uint8_t n = add_crc(r, 5);
    r[n - 1] ^= 0xFF;
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 0);
    CHECK_EQ(p.failed_requests, 1);
    CHECK_EQ(regs[0], 0);
}

static void exception_reply_counted(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 1);
    uint8_t r[8] = {0x01, 0x83, 0x02};
    uint8_t n = add_crc(r, 3);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.exception_errors, 1);
    CHECK_EQ(p.failed_requests, 1);
    CHECK_EQ(p.successful_requests, 0);
}

/* On a shared RS-485 bus a late answer from another slave must not be
 * published as this slave's data. */
static void reply_from_other_slave_rejected(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 1);
    uint8_t r[16] = {0x02, 0x03, 0x02, 0x12, 0x34};
    uint8_t n = add_crc(r, 5);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 0);
    CHECK_EQ(p.failed_requests, 1);
    CHECK_EQ(regs[0], 0);
}

static void reply_with_other_function_rejected(void)
{
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 1);
    uint8_t r[16] = {0x01, 0x04, 0x02, 0x12, 0x34};   /* FC04 answer to FC03 */
    uint8_t n = add_crc(r, 5);
    modbus_processReply(r, n, &p, regs);
    CHECK_EQ(p.successful_requests, 0);
    CHECK_EQ(p.failed_requests, 1);
}

/* Run under -fsanitize=address: a too-short frame must not be read out of bounds. */
static void short_frames_rejected_without_overread(void)
{
    for (uint8_t len = 0; len < 5; len++) {
        Packet p = {0};
        uint16_t regs[8] = {0};
        modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 1);
        uint8_t *r = (uint8_t *)malloc(len ? len : 1);
        memset(r, 0x01, len ? len : 1);
        modbus_processReply(r, len, &p, regs);
        CHECK_EQ(p.successful_requests, 0);
        CHECK_EQ(p.failed_requests, 1);
        free(r);
    }
}

static void fc03_byte_count_vs_length_mismatch_rejected(void)
{
    /* byte count says 4 bytes of data but only 2 are present */
    Packet p = {0};
    uint16_t regs[8] = {0};
    modbus_constructPacket(&p, 1, READ_HOLDING_REGISTERS, 0, 2);
    uint8_t *r = (uint8_t *)malloc(7);
    r[0] = 0x01; r[1] = 0x03; r[2] = 0x04; r[3] = 0x12; r[4] = 0x34;
    uint16_t c = ref_crc(r, 5);
    r[5] = (uint8_t)c; r[6] = (uint8_t)(c >> 8);
    modbus_processReply(r, 7, &p, regs);
    CHECK_EQ(p.successful_requests, 0);
    free(r);
}

/* Write path (not wired to MQTT yet, but the API must encode full 16-bit values). */
static void fc06_writes_full_16bit_value(void)
{
    Packet p = {0};
    uint8_t f[64];
    uint16_t w = 0x1234;
    modbus_constructPacket(&p, 1, PRESET_SINGLE_REGISTER, 0x0010, 0);
    uint8_t n = modbus_constructRawFrame(f, &p, &w);
    uint8_t exp[8] = {0x01, 0x06, 0x00, 0x10, 0x12, 0x34};
    add_crc(exp, 6);
    CHECK_EQ(n, 8);
    CHECK_MEM(f, exp, 8);
}

static void fc05_coil_on_encodes_ff00(void)
{
    Packet p = {0};
    uint8_t f[64];
    uint16_t w = COIL_ON;
    modbus_constructPacket(&p, 1, FORCE_SINGLE_COIL, 0x0001, 0);
    uint8_t n = modbus_constructRawFrame(f, &p, &w);
    const uint8_t exp[8] = {0x01, 0x05, 0x00, 0x01, 0xFF, 0x00, 0xDD, 0xFA};
    CHECK_EQ(n, 8);
    CHECK_MEM(f, exp, 8);
}

static void fc06_echo_reply_accepted(void)
{
    Packet p = {0};
    uint8_t f[64];
    uint16_t regs[8] = {0};
    uint16_t w = 0x1234;
    modbus_constructPacket(&p, 1, PRESET_SINGLE_REGISTER, 0x0010, 0);
    uint8_t n = modbus_constructRawFrame(f, &p, &w);
    modbus_processReply(f, n, &p, regs);           /* slave echoes the request */
    CHECK_EQ(p.successful_requests, 1);
}

static void fc16_frame(void)
{
    Packet p = {0};
    uint8_t f[64];
    uint16_t w[2] = {0x000A, 0x0102};
    modbus_constructPacket(&p, 1, PRESET_MULTIPLE_REGISTERS, 0x0001, 2);
    uint8_t n = modbus_constructRawFrame(f, &p, w);
    uint8_t exp[16] = {0x01, 0x10, 0x00, 0x01, 0x00, 0x02, 0x04, 0x00, 0x0A, 0x01, 0x02};
    add_crc(exp, 11);
    CHECK_EQ(n, 13);
    CHECK_MEM(f, exp, 13);
}

int main(void)
{
    RUN(reference_crc_matches_spec_vector);
    RUN(fc03_request_frame);
    RUN(fc03_reply_parsed);
    RUN(fc01_reply_parsed);
    RUN(fc01_nine_coils_two_bytes);
    RUN(fc01_thirty_two_coils_packed_in_two_entries);
    RUN(fc01_eight_coils_unpacked_one_per_value);
    RUN(unpack_bits_across_words);
    RUN(fc15_ten_coils_frame);
    RUN(bad_crc_counts_failure);
    RUN(exception_reply_counted);
    RUN(reply_from_other_slave_rejected);
    RUN(reply_with_other_function_rejected);
    RUN(short_frames_rejected_without_overread);
    RUN(fc03_byte_count_vs_length_mismatch_rejected);
    RUN(fc06_writes_full_16bit_value);
    RUN(fc05_coil_on_encodes_ff00);
    RUN(fc06_echo_reply_accepted);
    RUN(fc16_frame);
    RUN(fc04_sixty_registers_parsed);
    TEST_MAIN_END();
}
