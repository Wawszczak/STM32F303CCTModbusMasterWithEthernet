# Modbus Master with Ethernet and MQTT Client

This project implements a Modbus Master with Ethernet connectivity using the STM32F303CCT microcontroller and the KSZ8851 Ethernet driver. It acts as an MQTT client, converting MQTT messages into Modbus requests and monitoring changes in Modbus read values. When a change is detected, the system publishes an MQTT message to the broker.

## Features
- **Microcontroller**: STM32F303CCT
- **Ethernet Driver**: KSZ8851
- **MQTT Client**: Converts MQTT messages into Modbus requests.
- **Modbus Master**: Tracks changes in Modbus read values and publishes updates to the MQTT broker.
- **Real-Time Operation**: Utilizes FreeRTOS for task scheduling and efficient resource management.
- **Lightweight TCP/IP Stack**: Integrated with LwIP for Ethernet communication.

## Applications
- Industrial automation
- IoT gateways
- Remote monitoring and control systems

## Dependencies
- STM32 HAL Drivers
- FreeRTOS
- LwIP
- KSZ8851 Ethernet driver

## Getting Started
1. Clone the repository.
2. Configure the project using STM32CubeMX or the provided `.ioc` file.
3. Build the project using your preferred IDE (e.g., STM32CubeIDE).
4. Flash the firmware onto the STM32F303CCT microcontroller.
5. Connect the KSZ8851 Ethernet module and configure the MQTT broker settings.