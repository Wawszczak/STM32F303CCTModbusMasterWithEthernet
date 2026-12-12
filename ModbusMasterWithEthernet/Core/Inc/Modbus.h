/*
 * Modbus.h — Modbus RTU master, pure protocol logic (no HAL dependencies)
 * Copied from ArduinoBoardSTM32F030CCT6/Drivers/Modbus/Modbus.h
 */
#pragma once
#include <stdint.h>

#define COIL_OFF                    0x0000
#define COIL_ON                     0xFF00
#define READ_COIL_STATUS            1
#define READ_INPUT_STATUS           2
#define READ_HOLDING_REGISTERS      3
#define READ_INPUT_REGISTERS        4
#define FORCE_SINGLE_COIL           5
#define PRESET_SINGLE_REGISTER      6
#define FORCE_MULTIPLE_COILS        15
#define PRESET_MULTIPLE_REGISTERS   16

typedef struct {
    uint8_t  id;
    uint8_t  function;
    uint16_t address;
    uint16_t data;      /* read: quantity; FC05/06: value; FC15/16: quantity */
    uint16_t requests;
    uint16_t successful_requests;
    uint16_t failed_requests;
    uint16_t exception_errors;
    uint8_t  retries;
    uint8_t  connection;
} Packet;

void    modbus_constructPacket(Packet *packet, uint8_t id, uint8_t function,
                               uint16_t address, uint16_t data);
uint8_t modbus_constructRawFrame(uint8_t *frame, Packet *packet, uint16_t *writeRegisters);
void    modbus_processReply(uint8_t *frame, uint8_t frameLength, Packet *packet,
                            uint16_t *readRegisters);
/* FC01/FC02 replies come out of modbus_processReply packed 16 coils per
 * register (bit 0 of word 0 = first coil). Spread n of them to one 0/1 value
 * each, as the rest of the firmware (telemetry, writes) indexes coils. */
void    modbus_unpackBits(const uint16_t *packed, uint16_t *out, uint8_t n);
