/*
 * Modbus.c — Modbus RTU master, pure protocol logic (no HAL dependencies)
 * Copied verbatim from ArduinoBoardSTM32F030CCT6/Drivers/Modbus/Modbus.c
 */
#include "Modbus.h"

#define MAX_RETRIES 255

static uint8_t  construct_F15(uint8_t *frame, Packet *packet, uint16_t *writeRegisters);
static uint8_t  construct_F16(uint8_t *frame, Packet *packet, uint16_t *writeRegisters);
static void     process_F1_F2(uint8_t *frame, uint8_t frameLength, Packet *packet, uint16_t *readRegisters);
static void     process_F3_F4(uint8_t *frame, uint8_t frameLength, Packet *packet, uint16_t *readRegisters);
static void     process_F5_F6_F15_F16(uint8_t *frame, uint8_t frameLength, Packet *packet, uint16_t *readRegisters);
static void     processError(Packet *packet);
static void     processSuccess(Packet *packet);
static uint16_t calculateCRC(uint8_t *frame, uint8_t bufferSize);

void modbus_constructPacket(Packet *packet, uint8_t id, uint8_t function,
                            uint16_t address, uint8_t data) {
    packet->id         = id;
    packet->function   = function;
    packet->address    = address;
    packet->data       = data;
    packet->connection = 1;
}

uint8_t modbus_constructRawFrame(uint8_t *frame, Packet *packet, uint16_t *writeRegisters) {
    packet->requests++;
    frame[0] = packet->id;
    frame[1] = packet->function;
    frame[2] = packet->address >> 8;
    frame[3] = packet->address & 0xFF;

    if (packet->function == FORCE_SINGLE_COIL || packet->function == PRESET_SINGLE_REGISTER)
        packet->data = (uint8_t)*writeRegisters;

    frame[4] = packet->data >> 8;
    frame[5] = packet->data & 0xFF;

    uint8_t frameSize = 8;
    if (packet->function == PRESET_MULTIPLE_REGISTERS)
        frameSize = construct_F16(frame, packet, writeRegisters);
    if (packet->function == FORCE_MULTIPLE_COILS)
        frameSize = construct_F15(frame, packet, writeRegisters);

    uint16_t crc16 = calculateCRC(frame, (uint8_t)(frameSize - 2));
    frame[frameSize - 2] = (uint8_t)(crc16 >> 8);
    frame[frameSize - 1] = (uint8_t)(crc16 & 0xFF);
    return frameSize;
}

void modbus_processReply(uint8_t *frame, uint8_t frameLength, Packet *packet,
                         uint16_t *readRegisters) {
    uint16_t received_crc   = (uint16_t)((frame[frameLength - 2] << 8) | frame[frameLength - 1]);
    uint16_t calculated_crc = calculateCRC(frame, (uint8_t)(frameLength - 2));

    if (calculated_crc != received_crc) { processError(packet); return; }

    if ((frame[1] & 0x80) == 0x80) {
        packet->exception_errors++;
        processError(packet);
        return;
    }

    switch (frame[1]) {
        case READ_COIL_STATUS:
        case READ_INPUT_STATUS:
            process_F1_F2(frame, frameLength, packet, readRegisters);
            break;
        case READ_INPUT_REGISTERS:
        case READ_HOLDING_REGISTERS:
            process_F3_F4(frame, frameLength, packet, readRegisters);
            break;
        case FORCE_SINGLE_COIL:
        case PRESET_SINGLE_REGISTER:
        case FORCE_MULTIPLE_COILS:
        case PRESET_MULTIPLE_REGISTERS:
            process_F5_F6_F15_F16(frame, frameLength, packet, readRegisters);
            break;
        default:
            processError(packet);
            break;
    }
}

static uint8_t construct_F15(uint8_t *frame, Packet *packet, uint16_t *writeRegisters) {
    uint8_t no_of_registers = packet->data / 16;
    uint8_t no_of_bytes     = (uint8_t)(no_of_registers * 2);
    if (packet->data % 16 > 0) { no_of_registers++; no_of_bytes++; }

    frame[6] = no_of_bytes;
    uint8_t  bytes_processed = 0;
    uint8_t  index = 7;
    uint16_t temp;
    for (uint8_t i = 0; i < no_of_registers; i++) {
        temp = writeRegisters[i];
        frame[index] = (uint8_t)(temp & 0xFF);
        bytes_processed++;
        if (bytes_processed < no_of_bytes) {
            frame[index + 1] = (uint8_t)(temp >> 8);
            bytes_processed++;
            index += 2;
        }
    }
    return (uint8_t)(9 + no_of_bytes);
}

static uint8_t construct_F16(uint8_t *frame, Packet *packet, uint16_t *writeRegisters) {
    uint8_t  no_of_bytes     = (uint8_t)(packet->data * 2);
    uint8_t  no_of_registers = packet->data;
    frame[6] = no_of_bytes;
    uint8_t  index = 7;
    uint16_t temp;
    for (uint8_t i = 0; i < no_of_registers; i++) {
        temp = writeRegisters[i];
        frame[index++] = (uint8_t)(temp >> 8);
        frame[index++] = (uint8_t)(temp & 0xFF);
    }
    return (uint8_t)(9 + no_of_bytes);
}

static void process_F1_F2(uint8_t *frame, uint8_t frameLength, Packet *packet,
                          uint16_t *readRegisters) {
    (void)frameLength;
    uint8_t no_of_registers = packet->data / 16;
    uint8_t number_of_bytes = (uint8_t)(no_of_registers * 2);
    if (packet->data % 16 > 0) { no_of_registers++; number_of_bytes++; }

    if (frame[2] != number_of_bytes) { processError(packet); return; }

    uint8_t  bytes_processed = 0;
    uint8_t  index = 3;
    uint16_t temp;
    for (uint8_t i = 0; i < no_of_registers; i++) {
        temp = frame[index];
        bytes_processed++;
        if (bytes_processed < number_of_bytes) {
            temp = (uint16_t)((frame[index + 1] << 8) | temp);
            bytes_processed++;
            index += 2;
        }
        readRegisters[i] = temp;
    }
    processSuccess(packet);
}

static void process_F3_F4(uint8_t *frame, uint8_t frameLength, Packet *packet,
                          uint16_t *readRegisters) {
    (void)frameLength;
    if (frame[2] != (packet->data * 2)) { processError(packet); return; }
    uint8_t index = 3;
    for (uint8_t i = 0; i < packet->data; i++) {
        readRegisters[i] = (uint16_t)((frame[index] << 8) | frame[index + 1]);
        index += 2;
    }
    processSuccess(packet);
}

static void process_F5_F6_F15_F16(uint8_t *frame, uint8_t frameLength, Packet *packet,
                                   uint16_t *readRegisters) {
    (void)frameLength; (void)readRegisters;
    uint16_t received_address = (uint16_t)((frame[2] << 8) | frame[3]);
    uint16_t received_data    = (uint16_t)((frame[4] << 8) | frame[5]);
    if (received_address == packet->address && received_data == packet->data)
        processSuccess(packet);
    else
        processError(packet);
}

static void processError(Packet *packet) {
    packet->retries++;
    packet->failed_requests++;
    if (packet->retries == MAX_RETRIES) {
        packet->connection = 0;
        packet->retries    = 0;
    }
}

static void processSuccess(Packet *packet) {
    packet->successful_requests++;
    packet->retries = 0;
}

static uint16_t calculateCRC(uint8_t *frame, uint8_t bufferSize) {
    uint16_t temp  = 0xFFFF;
    uint16_t temp2, flag;
    for (uint8_t i = 0; i < bufferSize; i++) {
        temp ^= frame[i];
        for (uint8_t j = 1; j <= 8; j++) {
            flag  = temp & 0x0001;
            temp >>= 1;
            if (flag) temp ^= 0xA001;
        }
    }
    temp2 = (uint16_t)(temp >> 8);
    temp  = (uint16_t)((temp << 8) | temp2);
    return temp & 0xFFFF;
}
