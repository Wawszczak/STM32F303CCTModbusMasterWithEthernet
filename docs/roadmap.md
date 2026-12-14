# Roadmap: from a working gateway to a product

Status on 2026-12-12: the first production bus (9 modules, 46 lines) runs over MQTT. Everything on it can be changed without a firmware change: the TFTP config sets the bus, the intervals, the value types and the writes. Details are in [build-and-test-automation.md](build-and-test-automation.md), sections 5b–5g.

The device goes back into the automation cabinet. From now on, every access over ST-LINK or UART means a trip to the cabinet. Hence the goals below.

## Constraints that shape every goal

- **Flash 256 KB, firmware 169 KB at -O0, 104 KB at -Os.** At -Os two copies of the application fit (see Goal 1). A flash page is 2 KB.
- **RAM 40 KB, 95.4% used (after adding the log and diagnostics). CCM 8 KB, 96.6% used (no DMA).** Every new feature needs a RAM budget before implementation. TLS (mbedTLS: several tens of KB of RAM) is practically unrealistic on this processor.
- **SP706 watchdog: PB5 must be toggled at intervals under 1.5 s**, also in the bootloader and during flash erase and write.
- **The MQTT broker and TFTP have no authentication today.** Anyone on the IoT network can send a command. That is acceptable at home, but not in a product. With remote firmware update it is a real risk.
- **Configuration comes only from the TFTP file; nothing is hardcoded in the firmware.**

## Goal 1: remote firmware update

**Status 2026-12-12: done** (details in `docs/build-and-test-automation.md`, section 5i). The implemented variant differs from the originally proposed bootloader with its own network stack. Switching to `-Os` shrank the application to about 110 KB, so downloading into the spare half of flash became possible:

- a 4 KB bootloader without networking, which only copies and starts;
- 124 KB for the running application (slot A);
- 124 KB for the downloaded image (slot B).

**Update sequence:**
1. Command `<prefix>/cmd/update <file>.fw`.
2. The application downloads the file over TFTP into slot B and checks it. Polling continues meanwhile.
3. Restart. The bootloader copies the image into slot A, checks the CRC and starts the new version. The polling gap is about 6 s of installation plus a normal startup.
4. A power loss at any moment repeats the copy at the next startup. A corrupted image is never copied.

**What is deferred:**
- **Image signature (Ed25519).** CRC is enough for now. To do before the product: anyone who can publish to the broker and has a file on the TFTP server can flash firmware.
- **Rollback to the previous version.** Copying overwrites slot A. If the new version does not come up, ST-LINK is the fallback. Swapping slots instead of copying, with confirmation by the application, would help.
- **Updating the bootloader itself.** Only over ST-LINK for now.
- **Flash headroom.** About 12 KB is left to the 122 KB image limit. Larger features will need slimming down or a change of the flash layout.

## Goal 2: any request to any slave (diagnostics)

**Status 2026-12-12: reads (FC1–4) done** as `<prefix>/cmd/read` → `<prefix>/reply/read` (described in [build-and-test-automation.md](build-and-test-automation.md), section 5h). Writes outside the config and the address scan remain.

For bus commissioning, troubleshooting (e.g. module 108, which does not respond) and testing new devices before adding them to the config.

**Proposal:**
- **Request:** `<prefix>/diag/req`, e.g. `108,3,16,4` (id, function, register, count).
- **Response:** `<prefix>/diag/resp` with the values, or with an exception or timeout, plus the response time. No retain.
- **Order on the bus:** the request waits in the queue like writes do and goes in between regular reads, so it does not disturb the schedule.
- **Reads (FC1–4):** always allowed.
- **Writes (FC5/6/15/16) outside the configured registers:** only when the config has e.g. `diag_write=1`. Off by default, because the current rule "write only to a configured register" protects against a typo in openHAB.
- **Address scan 1–247:** short timeout, and the result is a list of addresses that responded. Useful when commissioning a new bus.
- **Rate limit:** so that diagnostics cannot block the bus.

## Goal 3: remote administrator access (logs, status, configuration)

openHAB is for the household. The administrator needs a separate tool.

**Status 2026-12-12: done: syslog (default; server from the config or from DHCP option 7), `<prefix>/log` (optional, `mqtt_log=1`) and `<prefix>/cmd/reboot`** (section 5h). Statistics remain.

**On the device side:**
- **Logs over the network:** syslog over UDP (RFC 5424, does not depend on the broker), optionally also `<prefix>/log`. A level filter and a small ring buffer are needed. Today logs are only on UART.
- **Statistics every 10–60 s in `<prefix>/stats`:**
  - requests/s, timeouts per slave, silent lines, skipped slots;
  - free heap, uptime, cause of the last reset;
  - firmware version, IP, config file name.
- **Administrative commands:** restart (`<prefix>/cmd/reboot`) and config reload without restart.

**Administration program** (separate from openHAB, e.g. on the same server as TFTP):
- **Device inventory:** by MAC, showing whether each device is online, its firmware version, bus and statistics.
- **Live logs and their history.**
- **Config editor:**
  - validation with the same parser as the firmware (`config_parser.c` compiled as a host tool; a prototype was already used for F1);
  - bus load simulation (the `poll_sched.c` schedule);
  - save to TFTP and restart of the device.
- **Configuration change history:** a directory under version control, with rollback.
- **openHAB file generator** (MQTT things and relinking of items) from the device config, i.e. a generalized version of the script used for F1.
- **Firmware rollout:** one device at a time, with confirmation that it came back online (Goal 1).
- **Diagnostics interface** from Goal 2.
- **Administrator-only access** (authentication). No personal data.

## Goal 4: finished product

- **Open-source release:**
  - license (`LICENSE`);
  - ~~remove home default values, e.g. `DEFAULT_TFTP_SERVER_IP`~~: done, the TFTP server comes only from DHCP option 66;
  - no vendor documentation in the repository.
- **Security:**
  - MQTT user and password in the config (today the broker has no authentication);
  - note: the TFTP file stores them in plain text;
  - signed firmware;
  - diagnostic writes off by default.
- **Versioning and distribution:**
  - version number in the firmware;
  - build and host tests in CI;
  - releases with a ready image for the bootloader.
- **User documentation:**
  - mounting, RS-485 wiring and termination;
  - description of all config keys;
  - examples for openHAB and Home Assistant.
- **Hardware:**
  - description of board revisions and the enclosure (DIN rail);
  - power supply;
  - SWD access without disassembly, as a last resort.

## Proposed order

1. **Goal 2 (diagnostics) plus restart and statistics from Goal 3.** Least RAM and flash, and it helps with module 108 right away. It also gives insight into the device without UART.
2. **Logs over the network (syslog).**
3. **Goal 1 (bootloader).** The biggest change. It requires moving the application and one flash over ST-LINK, ideally before the cabinet is closed or at the next opportunity.
4. **Administration program,** built step by step on what items 1–3 provide.
5. **Product items from Goal 4,** as progress allows.

Until the bootloader exists, every firmware update requires a visit to the cabinet with ST-LINK. So it is good to keep the SWD connector accessible.

## Firmware: gateway fix backlog (status 2026-12-13)

Starting point: build 16d861e, flash 111.5 KB of the 124 KB slot (about 12 KB free to the 122 KB image limit), RAM 98.5% of 40 KB (about 600 B free), CCM 96.6%. Each item is done separately, with host tests, a clean build and a check on board 2. The costs below are estimates before implementation.

**Order:**

1. **LWT race with a shared prefix.** We plan a prefix with the line name (`mqtt_topic_prefix=modbus/F2`) instead of the MAC. After a device swap, the "offline" LWT of the old board arrives about 90 s later (1.5 × keepalive) and overwrites the "online" of the new one.
   - Fix: we subscribe to our own `<prefix>/status`. When "offline" arrives while we are connected, we publish "online" (retained) immediately.
   - We do not react to our own "offline" sent before a restart (`cmd/reboot`, `cmd/update`).
   - Cost: flash about 0.3 KB, RAM about 0 B (the `gStatusTopic` topic already exists), one extra subscription slot.
   - **Status 2026-12-14: done together with item 2,** host tests and build ready, waiting for a check on board 2 (`tools\hil.ps1 run boot lwt`). Items 1 and 2 together: flash +816 B, RAM +16 B. The fix also covers the LWT of our own previous connection, which the broker sends after a reconnect.
2. **`<prefix>/info` (retained).** Published after every connection: MAC, firmware version (from the `.fw` header via `fwi_running_version`, "ST-LINK" if it is missing), IP and config file name. This shows which unit serves the line.
   - Format: short JSON, e.g. `{"mac":"02-2B-00-24-00-03","fw":"…","ip":"…","cfg":"…"}`.
   - Cost: flash about 0.3 KB, RAM up to 0.1 KB (payload buffer, static or on the tcpip thread stack).
   - **Status 2026-12-14: done** (buffer on the tcpip thread stack). Waiting for a check on board 2: the HIL scenario `boot` now also checks `<prefix>/info`.
3. **More bits per line for FC1/FC2.** Today the `MODBUS_MAX_REGS`=8 limit also applies to coils. Thessla needs blocks of 11 and 12 bits.
   - Bits packed into the existing `values[8]`/`published[8]` of the line (128 bits of space), so the telemetry arrays do not grow. The limit is 32 bits per line, i.e. the width of the `ValMask` mask.
   - To rework: `confirm[]` in `ModbusTask.c` (today 1 byte = 8 bits per line). At 32 bits this costs +192 B RAM. A variant with no RAM cost: move it into free space in `TelemLine`, but then the limit is 24 bits.
   - Cost: flash about 0.3–0.5 KB, RAM 0–192 B.
4. **Types `float32` and `float32_swap`** in `slave=` lines (`config_parser.c`, `MbValueType` in `device_config.h`, formatting in `telemetry.c`). The Sinexel does not work, so this item is not urgent.
   - No `printf("%f")`: newlib-nano with `_printf_float` is 8–12 KB, and flash has about 12 KB free. Own formatting: 3 decimal places, no trailing zeros, `nan`, `inf`/`-inf`. For |x| ≥ 1e9, exponential notation (`1.235e12`). `TELEM_PAYLOAD_MAX` grows from 12 to 16 B.
   - Deadband for float: in value units, with decimal notation allowed in the config (`0.5`, `100`). Stored in the existing `uint16_t` field as bfloat16, i.e. the upper 16 bits of float32 (about 3 significant digits, same range as float). The field and the structure do not grow. Comparison `|cur − pub| ≥ deadband`. A change from or to NaN is always published.
   - Cost: flash about 0.8–1 KB (formatting and a decimal number parser, no `strtof`), RAM about 4 B. There is an FPU, so float operations are cheap.
5. **Investigate a register pool** instead of a fixed 8 per line (`TelemLine` in `telemetry.c`: 40 B × 64 lines = 2.5 KB). The aim is fewer requests for inverters (blocks of about 40–60 registers, 9600 baud, slow responses).
   - Idea: a shared pool of about 500 registers (value and last published, 4 B per register) plus one "to send" bitmap for the whole pool. A line holds only an offset into the pool. The sum of registers from all lines cannot exceed the pool; the parser checks this.
   - RAM budget: roughly the same as today (space moved, not added).
   - To check before deciding:
     - The `tx_frame`/`rx_frame` frame buffers are 64 B each, which today gives at most 29 registers per request. 60 registers is a 125 B response.
     - `regs[]` on the Modbus task stack, i.e. in CCM that is 96.6% used: it must move to RAM or be decoded directly from the frame.
     - `confirm[]` and 32-bit masks.
   - Cost: flash about 0.5–1 KB, RAM about 0 B net plus about 0.2 KB of frame buffers. The outcome is a decision note; implementation only after approval.
6. **`modbus_timeout_ms` for slow inverters: checked, no code changes.**
   - The range is 10–5000 ms (default 500), so 300 ms is allowed.
   - The firmware itself adds the request and response transfer time at the given speed to the limit: 125 B at 9600 baud is about 130 ms.
   - A gap in the middle of a response does not abort reception, because `transact()` keeps collecting up to the full length.
   - Limitation: there is one timeout for the whole bus. A module that goes silent then costs 300 ms per request until the silent-line backoff kicks in. A per-line timeout would be a separate feature, not needed for now.
7. **Headroom for config size.** According to the bus plan, the F2 config has 60–62 `slave=` lines and about 1900–1950 B against the `CONFIG_FILE_MAX` limit of 2048 B. The version from `migracja-F2` is 1900 B, including 176 B of comments. It is also close to the 64-line limit.
   - The typical pattern for MR-RO-4 is 8 lines: 4 × (`slave=120,3,16,1` + `slave=120,3,18,6,,30s,int32_swap`). Most of the space goes to the repeated `,,30s,int32_swap`.
   - The `cfg_buf[2048]` buffer sits in CCM (about 280 B free), is used only at startup, and then occupies the space permanently.
   - **Variant A, recommended: streaming parsing.** The config is read block by block via the existing `tftp_client_stream()` (the same one that downloads `.fw`) and parsed line by line, with a single-line buffer (about 100 B).
     - The file size limit goes away; only the 64-line limit remains.
     - Frees about 1.9 KB of CCM, which will also help with item 5.
     - The rule "a config that is too large or corrupted is rejected as a whole, not truncated" stays: the result goes into `gConfig` only after the whole file has been received. The host validation tool gets the same parser.
     - Cost: flash about 0.3–0.5 KB, RAM/CCM about −1.9 KB.
   - **Variant B: a larger limit (4096 B).** +2 KB of RAM or CCM, which is not available (RAM about 600 B, CCM about 280 B free). Feasible only by sharing the buffer with another one that is used only after startup. Risky, not recommended.
   - **Variant C: shorter syntax.** Group defaults, e.g. `slave_defaults=,30s,int32_swap` applying to the following `slave=` lines until the next such line. For F2 this is about 15 B less on every 32-bit line, i.e. about 0.45 KB.
     - Cost: flash about 0.2 KB, RAM 0.
     - Drawback: the meaning of a line depends on its position in the file.
     - Does not solve the 64-line limit.
   - **Stopgap, no firmware change:** no comments in the file on the device (−176 B for F2). The generator can keep comments in a separate file.
   - **Status 2026-12-14: variant A done,** host tests and build ready, waiting for a check on board 2.
     - `config_stream_begin/feed/end` in `config_parser.c`; `config_parse()` stays for tests and tools.
     - `CONFIG_FILE_MAX` is now 8192 B: only a sanity limit, it costs no RAM.
     - Budget: CCM 96.6% → 71.6% (−2048 B), flash +132 B, RAM unchanged.
     - Along the way, a fix in `tftp_client.c`: a block that arrived after a timeout released the transfer state a second time.
     - The manager (`manager/`, `docs/manager.md`) checks the 2048 B limit today; after flashing this firmware it can be raised to 8192 B.
   - **64-line limit:** each extra line costs about 60 B of RAM (`TelemLine`, `ModbusSlaveConfig`, schedule, counters), so raising the limit does not fit. Only the register pool (item 5), which will allow merging lines, will help.

Rationale for the order: 1 and 2 are cheap and needed before switching to prefixes with the line name. 7 (variant A) is worth doing right after them, before commissioning F2, because F2 has only about 100–150 B of headroom. 3 unblocks the Thessla. 4 waits until a device with float shows up. 5 is the investigation with the highest RAM risk.

## Open issues from F1 commissioning

- MR-RO-4 module 108 does not respond (0 B). The firmware polls it every 10 s and will return to normal operation on its own after repair.
- Retained topics from test configs (slaves 110–114, 129, 130) remain on the broker. They need to be cleared.
- To do: a HIL scenario for the watchdog.
