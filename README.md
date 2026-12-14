# Modbus RTU → MQTT gateway (STM32F303 + KSZ8851)

Firmware and tools for a small Ethernet gateway that polls Modbus RTU devices on an
RS-485 bus and publishes their values over MQTT, plus a container that runs the
gateways' TFTP config server, syslog and a web panel.

- **Firmware** (`ModbusMasterWithEthernet/`): STM32F303CCT6, KSZ8851 Ethernet over SPI,
  FreeRTOS, LwIP. Up to 64 `slave=` lines per gateway; values on
  `<prefix>/<slave>/<table>/<register>`, writes on `.../set`, admin commands
  (`cmd/read`, `cmd/write`, `cmd/reboot`, `cmd/update`) and firmware updates over the network.
- **Configuration only from TFTP**: each gateway fetches `<MAC>.cfg` from the TFTP server
  given by DHCP option 66. Nothing about the installation is built into the firmware.
- **Bootloader** (`bootloader/`): copies a downloaded, CRC-checked image into place.
- **gwman** (`manager/`): Docker image with TFTP (dnsmasq), syslog (syslog-ng) and a web
  panel: gateway dashboard, config editor and checks matching the firmware, RS-485 bus load
  model and bus planning, register read and (confirmed) write, line assignment.
- **Tests** (`tests/host/`): host unit tests and a network timing simulation;
  `tools/hil/`: hardware-in-the-loop scenarios.

Detailed documentation is in [`docs/`](docs/):
[build and test automation](docs/build-and-test-automation.md),
[gateway manager](docs/manager.md), [roadmap](docs/roadmap.md).
The original Polish versions (frozen on 2026-12-14) are kept in [`docs/pl/`](docs/pl/).

## Building

- Firmware: STM32CubeIDE project in `ModbusMasterWithEthernet/` (GCC for Arm).
- Host tests: `tools/test.ps1` (runs `tests/host` under WSL with gcc, ASan and UBSan).
- gwman: `docker build -t gwman manager/`, or multi-arch with `docker buildx`
  (see [docs/manager.md](docs/manager.md)). Python tests: `pytest` in `manager/`.

## License

Copyright © 2026 Stanisław Wawszczak.

This project is **dual-licensed**:

1. **GNU General Public License v3.0** ([LICENSE](LICENSE)). You may use, study, change and
   share it under the GPL: anything you distribute that is based on it must also be
   released under the GPL, with its source.
2. **Commercial license.** To use this code in a product without the GPL's obligations
   (for example closed-source firmware or devices), contact the author for a commercial
   license: wawszczak@gmail.com.

Third-party components keep their own licenses, which are compatible with the GPL v3:

| Component | Location | License |
|---|---|---|
| LwIP | `ModbusMasterWithEthernet/Middlewares/Third_Party/LwIP/` | BSD-3-Clause (`COPYING`) |
| FreeRTOS kernel | `ModbusMasterWithEthernet/Middlewares/Third_Party/FreeRTOS/` | MIT |
| STM32F3 HAL | `ModbusMasterWithEthernet/Drivers/STM32F3xx_HAL_Driver/` | BSD-3-Clause |
| CMSIS, CMSIS device files | `ModbusMasterWithEthernet/Drivers/CMSIS/` | Apache-2.0 |

The dual license covers only the author's own code; it does not change the terms of
these components.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md): commits must be signed, and contributions are
accepted under terms that keep the dual license possible.
