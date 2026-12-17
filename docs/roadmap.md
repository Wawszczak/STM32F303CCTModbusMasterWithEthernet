# Roadmap: from a working gateway to a product

Status on 2026-12-12: the first production bus (9 modules, 46 lines) runs over MQTT. Everything on it can be changed without a firmware change: the TFTP config sets the bus, the intervals, the value types and the writes. Details are in [build-and-test-automation.md](build-and-test-automation.md), sections 5b–5g.

The device goes back into the automation cabinet. From now on, every access over ST-LINK or UART means a trip to the cabinet. Hence the goals below.

## Constraints that shape every goal

- **Flash 256 KB, firmware 169 KB at -O0, 104 KB at -Os.** At -Os two copies of the application fit (see Goal 1). A flash page is 2 KB. **2026-12-17:** the application slot is 124 KB; the image is 97.9 KB (77%) after crash codes replaced the assert texts (build-and-test-automation.md, section 5j).
- **RAM 40 KB, 94.4% used (2026-12-17). CCM 8 KB, 96.6% used (no DMA).** Every new feature needs a RAM budget before implementation. Next step for RAM: measure the stacks of the tcpip and `net` tasks (4 KB each, sized without measuring) and the peak use of the lwIP pools, then trim them. TLS (mbedTLS: several tens of KB of RAM) is practically unrealistic on this processor.
- **SP706 watchdog: PB5 must be toggled at intervals under 1.5 s**, also in the bootloader and during flash erase and write.
- **The MQTT broker and TFTP have no authentication today.** Anyone on the IoT network can send a command. The gateways sit in their own VLAN; a password without TLS would travel in plain text anyway (Goal 4, decision of 2026-12-18).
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

**Status 2026-12-12: done: syslog (default; server from the config or from DHCP option 7), `<prefix>/log` (optional, `mqtt_log=1`) and `<prefix>/cmd/reboot`** (section 5h).

**Status 2026-12-17: statistics done** as `<prefix>/stats` (JSON, retained, every `stats_interval_s`; section 5h): the numbers of the `[MB] Stats` log line plus uptime and the FreeRTOS heap. Totals for the bus, not per slave: per-slave failures stay in the log. Flash +592 B, RAM +64 B. Config reload without a restart remains.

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
  - ~~MQTT user and password in the config~~: dropped (decision of 2026-12-18). Without TLS the password travels in plain text twice, in the TFTP file and in the MQTT CONNECT, so it protects nothing; the gateways sit in their own VLAN instead. Worth revisiting only together with TLS, which does not fit in this MCU's RAM;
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
   - **Status 2026-12-14: done together with item 2,** host tests and build ready; checked on board 2 on 2026-12-14 (`tools\hil.ps1 run boot lwt`: 13/13, a late `offline` answered with `online` after 0.06 s). Items 1 and 2 together: flash +816 B, RAM +16 B. The fix also covers the LWT of our own previous connection, which the broker sends after a reconnect.
2. **`<prefix>/info` (retained).** Published after every connection: MAC, firmware version (from the `.fw` header via `fwi_running_version`, "ST-LINK" if it is missing), IP and config file name. This shows which unit serves the line.
   - Format: short JSON, e.g. `{"mac":"02-2B-00-24-00-03","fw":"…","ip":"…","cfg":"…"}`.
   - Cost: flash about 0.3 KB, RAM up to 0.1 KB (payload buffer, static or on the tcpip thread stack).
   - **Status 2026-12-14: done** (buffer on the tcpip thread stack). Checked on board 2 on 2026-12-14: the HIL scenario `boot` sees `<prefix>/info` with MAC, firmware, IP and config name.
3. **More bits per line for FC1/FC2.** Today the `MODBUS_MAX_REGS`=8 limit also applies to coils. Thessla needs blocks of 11 and 12 bits.
   - Bits packed into the existing `values[8]`/`published[8]` of the line (128 bits of space), so the telemetry arrays do not grow. The limit is 32 bits per line, i.e. the width of the `ValMask` mask.
   - To rework: `confirm[]` in `ModbusTask.c` (today 1 byte = 8 bits per line). At 32 bits this costs +192 B RAM. A variant with no RAM cost: move it into free space in `TelemLine`, but then the limit is 24 bits.
   - Cost: flash about 0.3–0.5 KB, RAM 0–192 B.
   - **Status 2026-12-14: done on branch `fw-backlog-3-5`.**
     - FC1/FC2: `reg_count` 1–32 (`MODBUS_MAX_BITS`); FC3/FC4 unchanged, 1–8.
     - Bits kept packed, 16 per word, in the existing `values[]`/`published[]`; `ModbusTask` no longer unpacks them into `regs[]`.
     - `confirm[]` has 32 bits per line and lives in CCM (freed by item 7A), so the limit is the full 32 bits, no 24-bit variant.
     - The deadband does not apply to bit lines in telemetry either (the parser zeroes it as before).
     - Budget: flash +204 B, RAM −64 B, CCM +256 B.
4. **Types `float32` and `float32_swap`** in `slave=` lines (`config_parser.c`, `MbValueType` in `device_config.h`, formatting in `telemetry.c`). The Sinexel does not work, so this item is not urgent.
   - No `printf("%f")`: newlib-nano with `_printf_float` is 8–12 KB, and flash has about 12 KB free. Own formatting: 3 decimal places, no trailing zeros, `nan`, `inf`/`-inf`. For |x| ≥ 1e9, exponential notation (`1.235e12`). `TELEM_PAYLOAD_MAX` grows from 12 to 16 B.
   - Deadband for float: in value units, with decimal notation allowed in the config (`0.5`, `100`). Stored in the existing `uint16_t` field as bfloat16, i.e. the upper 16 bits of float32 (about 3 significant digits, same range as float). The field and the structure do not grow. Comparison `|cur − pub| ≥ deadband`. A change from or to NaN is always published.
   - Cost: flash about 0.8–1 KB (formatting and a decimal number parser, no `strtof`), RAM about 4 B. There is an FPU, so float operations are cheap.
   - **Status 2026-12-14: done on branch `fw-backlog-3-5`.** On hardware there is nothing to check until a device with float shows up; on board 2 it is enough to check that nothing broke.
     - Types `float32` and `float32_swap`, format and deadband as above; `telem_format_float()` in `telemetry.c`.
     - The image has no `_printf_float` and no double arithmetic (checked in the `.elf`).
     - A `/set` write to a float line is rejected as for other 32-bit types.
     - Budget: flash +860 B, RAM +8 B (payload buffer 12 → 16 B).
     - The manager knows only types up to `int32_swap` today; to add in the manager thread.
5. **Investigate a register pool** instead of a fixed 8 per line (`TelemLine` in `telemetry.c`: 40 B × 64 lines = 2.5 KB). The aim is fewer requests for inverters (blocks of about 40–60 registers, 9600 baud, slow responses).
   - Idea: a shared pool of about 500 registers (value and last published, 4 B per register) plus one "to send" bitmap for the whole pool. A line holds only an offset into the pool. The sum of registers from all lines cannot exceed the pool; the parser checks this.
   - RAM budget: roughly the same as today (space moved, not added).
   - To check before deciding:
     - The `tx_frame`/`rx_frame` frame buffers are 64 B each, which today gives at most 29 registers per request. 60 registers is a 125 B response.
     - `regs[]` on the Modbus task stack, i.e. in CCM that is 96.6% used: it must move to RAM or be decoded directly from the frame.
     - `confirm[]` and 32-bit masks.
   - Cost: flash about 0.5–1 KB, RAM about 0 B net plus about 0.2 KB of frame buffers. The outcome is a decision note; implementation only after approval.
   - **Result of the study (2026-12-14, on the build with items 3 and 4).** Recommendation: build the pool, but for a different reason than the 64-line limit.
     - **Why.** The attic has two inverters that openHAB reads today in blocks: Growatt input 43 + holding 45, Solax input 53 + holding 59, 200 registers in total. At 8 registers per line that is 27 lines and 27 requests per cycle; with the pool, 4. At 9600 baud one request costs about 13.5 ms of frames regardless of length, plus the inverter response time L and the 10 ms gap. Data is 2.1 ms per register, about 0.42 s per cycle.
       - L = 50 ms: a 2.4 s cycle today against 0.7 s with the pool. Read every 5 s, that is 48% of the bus against 14%.
       - L = 20 ms: 1.6 s against 0.6 s, i.e. 32% against 12%.
       - Time is left for the Thessla every 1 s. The model in the bus plan (25–63%) is exactly the variant with lines of 8.
     - **What the pool does not give.** It does not solve the 64-line limit on F2: MR-RO-4 lines differ in type (`16,1` uint16 and `18,6` int32_swap) or poll interval, so they cannot be merged. The earlier sentence in item 7 that the pool would help is out of date.
     - **How much space.** Actual use in slots (a register or 16 bits): F1 about 154, F2 about 206, attic about 210–260. A pool of 384 slots leaves about 50% headroom.
     - **Memory budget (from the `.map`).** Today `s_lines` takes 2560 B of RAM and `confirm[]` 256 B of CCM. A pool of 384 slots:
       - values and last published: 1536 B;
       - "to send" and "confirm after write" bitmaps: 2 × 48 B;
       - line start in the pool: 128 B; "was read" flags: 8 B;
       - about 1.77 KB in total, i.e. **RAM about −0.8 KB, CCM −256 B**. A pool of 512 slots would come to about −0.3 KB.
     - **Line length.** FC3/FC4 up to 60 registers (125 B response); FC1/FC2 up to 32 bits as today. `rx_frame` grows from 64 to 128 B on the Modbus task stack (CCM, 1536 B). `modbus_task` has a 344 B frame today (`.su`); the depth of printf calls was not measured.
       - Hence decoding straight from the frame into the pool, without `regs[]` on the stack: the stack grows by only 64 B.
       - Before the change, add the stack headroom (`uxTaskGetStackHighWaterMark`) to the "[MB] Stats" line and measure it on board 2.
     - **What changes in the code.** A large part of `telemetry.c` and the read path in `ModbusTask.c`:
       - `ValMask` and `confirm[]` give way to pool bitmaps;
       - the publish round-robin walks the pool index;
       - the parser checks the sum of slots; a sum that is too large rejects the whole config, like too many lines;
       - `cmd/write` and the schedule unchanged;
       - the `TELEM_LOCK` hold while copying 60 registers is about 20 µs.
     - **Cost and risk.** Flash about 0.6–1 KB. Medium risk, because the rework touches the core of publishing. The existing 26 telemetry tests help; tests for the pool, a long line and pool overflow have to be added. On hardware a read of a block of about 60 registers is needed: MR-DI-4/MR-RO-4 do not have one, so the full test only on the attic inverter.
     - **Rejected:** raising `MODBUS_MAX_REGS` without a pool. 60 registers × 4 B × 64 lines is about 15 KB of RAM.
     - **Decision (2026-12-14):** the concept is accepted, on the condition that it is tested very thoroughly, on hardware too. Order: stack measurement first, then the pool.
     - **Status 2026-12-16: done** (firmware `26-12-16.11-54`).
       - Limits: FC3/FC4 up to 60 registers per line (`MODBUS_MAX_REGS`), FC1/FC2 up to 32 bits as before; all lines together at most 384 slots (`MODBUS_POOL_SLOTS`), one slot per register, coil or input. The parser refuses a config over that as a whole. The manager checks the same limits and shows "slots N/384".
       - Code: `telemetry.c` keeps values and last published values in one pool with "to publish" and "confirm after write" bitmaps; `confirm[]` in `ModbusTask.c` is gone (`telem_confirm_after_read()`); `rx_frame` 128 B, the decoded reply in static RAM. Coils take a whole slot each (simpler than 16 per slot; still fits, since the plans read panels with FC3).
       - Budget: RAM 39,272 → 38,600 B, CCM 8,168 → 7,912 B, flash +512 B; `modbus_task` frame 344 → 392 B, stack free on board 2 668 B (was 716 B).
       - Host tests: 9 new (60-register reply, 60-register lines incl. `int32_swap`, a full pool of 64 × 6, lines that do not fit, mixed line types side by side, confirm after write, a short reply, the 384 limit in the parser). 7 deliberate faults in the pool were all caught except one that changes nothing (coil lines are always 16-bit).
       - Hardware, board 1 (46 F1 lines, `int32_swap` counters, coils): all retained values match a direct `cmd/read`, except counters read every 30 s that moved in between.
       - Hardware, board 2: a full pool of 64 lines × 6 registers, and 28 lines with 16-register blocks and all four 32-bit types (384 slots): every one of 384 and 352 values matched a direct read; 0 errors, 0 missed slots, the whole boot log arrived.
       - **The MR-DI-4 modules answer at most 16 registers per request**; 20–60 get exception 02, which the firmware logs and survives.
       - Hardware, board 2 with a Modbus slave simulator on a USB-RS485 adapter on the same bus (address 201, 115200, next to the touch panels; 2026-12-16):
         - Five 60-register lines (uint16, uint32, int32_swap, uint32_swap, int16 on FC4, then float32 on FC4), 32 coils and 32 discrete inputs, 384 slots: all 274 values matched the simulator, and 244 again with the float32 lines.
         - Changes at the edges of the blocks (registers 59/60, the low word of the last uint32, the last of 32 bits) were published within 1 s, and nothing else was.
         - float32: a decimal deadband (2.5) holds back a change of 1.25, passes 2.75, and counts from the last published value; NaN, ±inf, `1.5e12`, `1e-4` and -0 (published as `0`) are formatted right.
         - Writes over MQTT (FC6, FC5) reached the simulator and were confirmed by the read after them; a write to one register of a 32-bit value is refused ("part of a 32-bit value").
         - With the bus overloaded (105 % by the manager's model) the "Bus overloaded" warning appears and the panels keep working.
         - Touch panels 111, 131, 147, 148 on the same bus: every press and every tap, the shortest about 90 ms, was published; 0 errors during the test.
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
   - **Status 2026-12-14: variant A done,** host tests and build ready; checked on board 2 (HIL `boot lwt`, 397 B config streamed and parsed).
     - `config_stream_begin/feed/end` in `config_parser.c`; `config_parse()` stays for tests and tools.
     - `CONFIG_FILE_MAX` is now 8192 B: only a sanity limit, it costs no RAM.
     - Budget: CCM 96.6% → 71.6% (−2048 B), flash +132 B, RAM unchanged.
     - Along the way, a fix in `tftp_client.c`: a block that arrived after a timeout released the transfer state a second time.
     - The manager (`manager/`, `docs/manager.md`) checks the 2048 B limit today; after flashing this firmware it can be raised to 8192 B.
   - **64-line limit:** each extra line costs about 60 B of RAM (`TelemLine`, `ModbusSlaveConfig`, schedule, counters), so raising the limit does not fit. The register pool (item 5) will not help here: MR-RO-4 lines cannot be merged because they differ in type (see the study result in item 5).

Rationale for the order: 1 and 2 are cheap and needed before switching to prefixes with the line name. 7 (variant A) is worth doing right after them, before commissioning F2, because F2 has only about 100–150 B of headroom. 3 unblocks the Thessla. 4 waits until a device with float shows up. 5 is the investigation with the highest RAM risk.

## Open issues from F1 commissioning

- ~~MR-RO-4 module 108 does not respond (0 B).~~ Repaired (2026-12-18).
- Retained topics from test configs (slaves 110–114, 129, 130) remain on the broker. They need to be cleared.
- To do: a HIL scenario for the watchdog.
