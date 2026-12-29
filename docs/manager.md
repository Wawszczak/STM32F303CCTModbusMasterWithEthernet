# Gateway manager (`gwman` container)

One container to manage Modbus RTU → MQTT gateways: a TFTP server, a syslog receiver
and a web panel. It replaces hand-made `.cfg` files, the separate TFTP container
and hand-written openHAB configuration.

## What it does

| # | Function | How | Status |
|---|---|---|---|
| 1 | Bare gateway detection | After DHCP, the gateway requests `<MAC>.cfg` over TFTP. dnsmasq (TFTP only) logs every request, syslog-ng passes it to the panel; no file = bare gateway with a "Configure" button | first version |
| 2 | Global section wizard | Broker, prefix, bus (speed, parity, gaps, timeout), syslog → writes `<MAC>.cfg` to the TFTP directory | first version |
| 3 | Slave discovery | Scan of addresses 1–247 via `cmd/read` (MQTT) | to do; needs a firmware change (config without `slave=` lines) |
| 4 | Register wizard | Library of device profiles (MR-DI4, MR-RO-4, panels…) + manual editing of `slave=` lines | to do |
| 5 | Firmware update | Upload `.fw` to the panel → it is placed in the TFTP directory → `cmd/update` → tracking of the reply and the return | done (2026-12-15, Firmware page) |
| 6 | Logs | syslog-ng (UDP 514): daily files on the volume, live view and history in the panel, retention, optional forwarding to a central syslog (setting in the panel → `forward.conf` + reload) | first version |
| 7 | Runtime parameters | IP, MAC, version, reset cause, uptime, bus statistics | partial (from logs); full needs the `<prefix>/info` topic in firmware |
| 8 | openHAB configuration | Things/Items via the openHAB REST API | to do |

## Development plan (2026-12-13)

The order follows the dependencies: validation is the basis of every `.cfg` write, bus
load needs only the parser and syslog, the device
list from `info` is needed to detect line collisions, and the openHAB generator uses
line names and device profiles. Each stage ends with tests (`manager/.venv`, pytest)
and a check in the container.

### Stage 1. Config validation matching the firmware (`gwman/cfgfile.py`)

Today the panel lets through files that the firmware will reject or silently truncate. These checks
from `config_parser.h` / `device_config.h` are missing:

- `reg_count` 1–60 for FC3/FC4 (`MODBUS_MAX_REGS`), 1–32 for FC1/FC2 (`MODBUS_MAX_BITS`); before the
  register pool firmware: 1–8 for every line (the panel warns about longer lines, on the gateway page only
  when the gateway reports a version older than the build-time ones, `YY-MM-DD.HH-MM`);
- the register pool: the counts of all accepted `slave=` lines add up to at most 384 (`MODBUS_POOL_SLOTS`),
  else the firmware refuses the whole file; the load bar shows `slots N/384`;
- types `uint16`, `int16`, `uint32`, `int32`, `uint32_swap`, `int32_swap`, `float32`, `float32_swap`;
  32-bit types only with FC3/FC4 and an even number of registers; `deadband` only FC3/FC4, a whole
  number 0–65535, on `float32` lines any non-negative decimal (`0.5`);
- `interval` in the firmware format (`250`, `250ms`, `5s`, `2min`, `20Hz`; 10 ms – 1 h), `modbus_poll_interval` included;
- the 8th `slave=` field, mode: `report` (default, not written), `restore` or `restore:<hex mask>` (bit 0 = first
  value; not 0, no bit past the count); only FC1, or FC3 with a 16-bit type, and at most 32 values.
  `modbus_restore_delay_ms` 50–10000 (default 250);
- `mqtt_broker` required; at least one `slave=` line (as long as the firmware requires it, see "Required firmware changes" item 1);
- file size counted as it is stored on TFTP (with CRLF, if the file has CRLF), limit 8192 B (2048 B before streamed parsing);
- unknown keys: a warning instead of silently passing them (the typo `modbus_timout_ms` gives the default 500 ms today).

Tests: edge cases of every limit, the existing F2/DI configs as a model of a valid file
(rewritten for the tests with fictional addresses).

**Status (2026-12-14): done, tests in `tests/test_cfgfile.py`.** The gateway page shows a
"Config check" card (errors and warnings). The panel reads and writes the file as bytes, so it keeps the line
endings (CRLF) and counts the real size. Not verified in the container.

### Stage 2. Bus load and device layout planning (`gwman/busload.py`)

It is computed from the `.cfg` and syslog alone, with no firmware changes. That is why it comes right after validation,
which provides the parser and the limits.

**Model** (verified on board 2: 5× MR-DI-4 every 100 ms, model 89%, measured approx. 85%):

- transaction time = (8 B request + response) × bits per character / baud + device response time
  + max(`modbus_poll_delay_ms`, t3.5); an FC3/FC4 response is 5 + 2n B, FC1/FC2 5 + ⌈n/8⌉ B;
  bits per character 10 for 8N1, 11 with parity or 2 stop bits; t3.5 = max(3.5 characters, 1.75 ms);
- load = Σ (transaction time / line period) × 100%. The period comes from the `slave=` line, then
  `modbus_poll_interval`, then the firmware default of 1 s; `modbus_poll_delay_ms` defaults to 5 ms;
- device response time defaults to 6 ms (F&F MR-*, SDM-16RO, from `cmd/read` readings).
  For other devices it is set per slave (e.g. inverters 20–100 ms, to be measured), and after stage 5
  also in the device profile;
- thresholds: up to 80% OK, 80–90% warning, above 90% error; plus the firmware limits of 64 lines
  and 2048 B. The size limit is a parameter, because it may go away (streaming parsing,
  `roadmap.md` item 7).

**Functions:**

1. **Load of each gateway** from its `.cfg`, broken down by device (slave id): lines,
   requests/s, share in %. On the gateway list and on the gateway page.
2. **Comparison with measurement:** from the log line `[MB] Stats <n> s: <x> polls/s (ok …, timeout …, …),
   slots missed …` the panel shows requests/s, timeouts and missed slots next to the model result.
   The model also computes the expected requests/s, so you can see whether the bus keeps up.
   Newer firmware also publishes the report as retained JSON on `<prefix>/stats` (with uptime, free heap
   and the Modbus task stack); the panel prefers it to the log line and shows uptime and memory on the gateway page.
   Firmware from 2026-12-27 on also counts `noisy`: transactions in which the receiver saw noise, good
   replies too. The dashboard, the gateway page and the plan show it; from 1% of the transactions the
   bus gets a warning to check its wiring. It does not count as a failed poll. Older firmware: not shown.
3. **Planning mode:** a draft on a copy of the configs, with no write to TFTP. A device (slave id with
   all its lines) is moved between buses, and the result for each bus
   is recomputed at once: %, number of lines, file size. A device has its own speed
   (e.g. climate 19200, attic 9600): moving it to a bus with a different speed or parity
   is blocked, and so is moving it to an address already taken on the target bus.
   The draft is saved in `/data/plans/`, and the resulting configs can be downloaded. An "apply" button
   that writes them to TFTP (through the validation from stage 1 and the line moves from stage 4) comes
   together with stage 4.

Tests on synthetic data. Results for two existing home configs (F1 57.6%,
F2 29.4%) checked by hand outside the repo: the model gives exactly these numbers.

**Status (2026-12-14): functions 1–3 done, tests in `tests/test_busload.py` and `tests/test_web.py`.**
- **Gateway page:** "Bus load" card with a per-device breakdown, a settable response time and the last `[MB] Stats` line.
- **Gateway list:** a load column.
- **Planning:** "Bus plans" page; the default response time is set in "Settings".
- **Skipped lines:** the model does not count lines that the firmware will skip.
- **Not verified:** in the container and with a real Stats log.

**UI fixes after a click-through (2026-12-14)**, from parts of stages 4 and 5 (tests in `tests/test_web.py` and `tests/test_lines.py`):
- **Home page:** a dashboard instead of a table: tiles (gateways online, most loaded bus,
  devices and polls/s, MQTT status), gateway cards with a load bar, a "Needs attention" list
  (line collisions, new and offline gateways, load, timeouts from Stats) and the latest warnings from the logs.
- **Gateway settings** visible on its page, with an "Edit" button.
- **Device type** per slave (`gwman/profiles/*.json`: generic, MR-DI-4, MR-RO-4, SDM-16RO,
  only general manufacturer data). Chosen in the "Bus load" table and saved in the settings
  (`device_types`). It gives the response time for the model, ready registers to read and output marking on write.
- **Read:** a form with a choice of slave (for now from the config's `slave=` lines plus "other…";
  after the scan from stage 5 from the list of discovered ones), device type or custom fields, function from a list,
  address and count (limit 16 registers or 64 bits). The result as a table: decimal, hex, signed.
- **Write (`cmd/write`):** a separate form (FC5 coil ON/OFF, FC6 register). The confirmation dialog
  shows the slave, function, address and value, and for outputs from the profile an extra warning.
  The server sends the write only with a `confirm` field exactly equal to the request.
- **Line assignment:** a "Line" card on the gateway page (move or copy of another
  gateway's line, `<old MAC>.cfg.moved`, `.bak`, collision warning). On a plan the
  "Assign to gateway" button writes the bus as `<MAC>.cfg` of the chosen gateway. The gateway takes
  the bus name.
- Links to CSS and JS carry a file version, so the browser does not keep an old script.
- **Bus status on the dashboard** is based on reality, not on the model
  (`busload.health()`, from the last `[MB] Stats` line):
  - the main indicator is the share of failed polls (timeout + uart err + bad);
  - next to it: the number of silenced lines (`silent lines` from Stats, and in older firmware from the
    `[MB] Slave N … silent` and `answering again` lines in the log, with a list of which ones), missed slots
    and the real bus utilisation. Utilisation counts good polls at the average time
    from the model, and failed ones at the full timeout; a marker on the bar shows the model value;
  - level: error on a silenced line, ≥1% errors or utilisation >90%; warning on
    any error, missed slot or utilisation >80%; without a Stats line "no Stats yet".
- **Plan editing:** at each bus "Add a device": address and device type, whose profile
  gives the `slave=` lines (MR-DI-4 inputs every 100 ms, MR-RO-4 states every 2 s, SDM-16RO outputs every 2 s),
  or one line typed by hand. Plus a ✕ button that removes a device and "Edit config"
  with the full text of the bus config (checked as if by the gateway). Everything goes into the plan's journal.
- **Removing a gateway** (2026-12-25): the link at the bottom of its page takes it off the list and its
  config off TFTP (kept beside as `<MAC>.cfg.removed`, which no gateway asks for). Refused while the
  gateway is online, because it would start without a config next time.
- **Assigning a bus of a plan** (2026-12-28): the gateway list shows name, line and MAC, and nothing is
  chosen for a new bus. A bus whose line another gateway runs online is refused. A bus without
  devices has no button, because the firmware refuses such a config; the page says so.
- **Changing the topic prefix** (2026-12-28): the gateway reads its file only at start, so until then the
  panel talks to it (restart, read, write, update, status) under the prefix it runs with, and its page
  says so. That prefix is taken from MQTT: "online" together with an `<prefix>/info` that names the
  gateway; what stays retained under an old prefix does not count. Names, device types and reply
  times move to the new prefix without overwriting what is there; when another config file still has
  the old prefix, they are copied. Entries left under a prefix that no config has any more (changed by
  an older panel or by hand) can be taken over under "Bus load" on the gateway page.
- **Gateways added later** (2026-12-25): a plan is a copy made when it was created. Gateways with a
  config that are not in it are listed at the top, each with an "Add" button. When a gateway's MAC
  changes and its config file is renamed, the plan's bus follows it by the topic prefix.
- **Bus settings page** (2026-12-16): "Add a bus" at the top of the plan and "Bus settings" at each bus
  open one page with every global key of the config, grouped MQTT / Log / Modbus (`gwman/busform.py`).
  Each key is either "default: <firmware value>" (not written to the file) or "set" with a value;
  the value field is greyed out unless "set" is chosen. `syslog_server` has "from DHCP (option 7)" instead.
  A new bus starts with the manager's broker and syslog address and a topic prefix made from its name.
- **Devices in a plan** (2026-12-16): the bus card only shows its devices: slave address, name, type,
  lines, load and reply time, with three icons: ✎ edit, ⇄ move (a popup with the target bus; buses of
  another speed are greyed out) and ✕ remove. Every change is made on the device's page: name, address,
  type, reply time and every `slave=` line (function, address, count, deadband, period, data type,
  comment), with an empty row to add one.
- **Outputs after a power loss** (2026-12-29): a relay module that lost its power comes back with its outputs in
  its own default state. For each line of outputs the device page offers "report only" (default) or "restore",
  with a tick per output to leave some alone. The choice appears only on lines that show outputs of the device
  type (`outputs` of the profile: MR-RO-4, SDM-16RO).
  - Restoring puts back the last state the gateway knows, on and off, one output after another. It works only
    while the gateway keeps running: after its own restart the first read counts as the wanted state, so a power
    cut that also restarts the gateway restores nothing.
  - Do not use it for gates, door strikes, blinds and other pulse outputs, nor for anything that must not start
    by itself when the power returns. The page says so.
  - Older firmware skips a line with the 8th field, so the panel does not write such a config to a gateway whose
    firmware is older than `RESTORE_SINCE` in `gwman/cfgfile.py` (config text, bus of a plan, line of another
    gateway), nor does it install an older firmware on a gateway that uses it. A plan may hold it: it is a draft.
    With an unknown version it writes and warns. While `RESTORE_SINCE` is empty, every known version is refused.
  - The gateway page shows `restored` from `<prefix>/stats`; `restore_held` (lines whose restoring is on hold after
    too many tries) goes to "Needs attention". Firmware that does not send them: not shown.
  - The register form has the modules' own settings to read: MR-RO-4 state memory (518/534/550/566, 1 = on) and time
    since power-on (1024–1025), SDM-16RO default state (12) and watchdog (8). Not checked on a module from the panel.
- **Names and types** are kept per slave: in the settings for a gateway (`<prefix>:<slave>`, also editable
  on the gateway page) and in the plan for its buses. A new plan copies them from the gateways, a move
  takes them along, and assigning a bus hands them to the gateway.
- A bus that came from a gateway links to the gateway's page (in the card's title), where it is restarted
  after assigning.
- **Not verified:** read and write with a real gateway.
- **Verified in the container (2026-12-14, commit 7fe36f1):**
  - image `gwman:test` built on an Ubuntu 24.04 virtual machine (Docker 29.1.3);
  - the container ran on a bridge network next to the production `gwman` (host network), so its ports would not collide, with synthetic data;
  - result:
    - supervisor starts three processes;
    - TFTP: `test.fw` (110 KB) arrives identical; a missing `.cfg` and a path with `../` are rejected;
    - a request for a missing config adds a "bare" gateway;
    - syslog lines (RFC 5424) go to the daily files and to the panel: version, reset cause, Stats with 0.83% errors, silenced line `2 fc3 reg 16`;
    - healthcheck "healthy";
  - after the test the container and data were removed, the `gwman:test` image stays.

### Stage 3. Device list and `<prefix>/info`

- Subscription to `<prefix>/info` (retained JSON from the firmware; the format is decided by the firmware session).
  Tolerant parser: missing fields do not break the list, unknown ones go to `extra`.
- List columns: **line** (prefix), MAC, online/offline state, firmware version, IP, last contact.
  Version and IP from `info`, and when it is missing (old firmware, e.g. F1), from syslog as today.
- A gateway that has `info` but no `<MAC>.cfg`, and the other way round: a separate state, so the mismatch is visible.

Tests: a fake MQTT client provides `status` and `info`, we check the registry and the home page.

### Stage 4. Assigning a line to a device

A **line** is the value of `mqtt_topic_prefix`, e.g. `modbus/F2`. openHAB knows only the line, so replacing
a board needs no changes there. The file on TFTP is still named `<MAC>.cfg`.

- "Lines" page: a list of lines from the configs, each with the device's MAC, state and version.
- **"Move line to MAC":** `<old MAC>.cfg` → `<new MAC>.cfg`. The old file stays as
  `<old MAC>.cfg.moved` (TFTP will not serve it), so after a restart the old board is a "bare" gateway
  and does not publish under the same line. A `.bak` copy of the target file, if it existed.
- **"Copy line to MAC":** for bench tests; a collision warning right away.
- **Collision warning** in two places:
  - static: two `.cfg` files with the same prefix (also when saving in the wizard and the editor);
  - live: `info` with the same prefix from two different MACs.
- The new gateway wizard suggests the prefix `<topic_root>/<line name>` instead of the MAC.
- Note for the description in the panel: `<prefix>/status` is retained and shared. The last LWT message of the old
  board can overwrite `online` of the new one, so moves are best done with the old board switched off.

Tests: move, copy, static and live collision, refusal on a wrong MAC or an existing
file without confirmation.

### Stage 5. Slave scan and register wizard

- **Scan:** `cmd/read <id>,3,0,1` in turn for a range of addresses (default 1–247, can be narrowed),
  one at a time (the firmware rejects a second request while one is in progress). Result: `ok` or `exception` means
  the device is there; `timeout` means it is not. Live progress, scan can be aborted.
  On a working line the scan adds to the polling, so the panel shows an estimated time.
- **Device profiles** (`gwman/profiles/*.json`, only general manufacturer data in the repo):
  MR-DI-4, MR-RO-4, SDM-16RO, a generic "holding / input / coil". A profile gives the `slave=` lines
  (e.g. output state every 2 s, `int32_swap` counters every 30 s) and channel descriptions for the openHAB generator.
- **Wizard:** choice of a profile for a discovered address → preview of the `slave=` lines and limit usage
  (64 lines, 2048 B) → write through the validation from stage 1.
- **Write (`cmd/write`):** only a separate form with a confirmation dialog that shows
  the slave, function, address and value; profiles mark output registers (e.g. MR-RO-4 relays)
  with an extra warning. The scan and the wizard never send `cmd/write`.

Tests: a fake MQTT gateway answering `cmd/read`; a test that the scan and the wizard do not publish
to `cmd/write`; a test that a write without confirmation is rejected.

### Stage 6. Firmware update

- Upload of `.fw` through the panel to `/data/tftp/` with a check of the image header (`fw_image.h`:
  marker, size, CRC), a list of `.fw` files with their version.
- Choice of gateways → `cmd/update <file>.fw`, one after another, not all at once. Tracking of `reply/update`,
  then of the return (`status online` and the new version in `info` or in the `[BOOT] Firmware:` log).
- Gateways without OTA (old firmware, e.g. F1): the button is disabled with a note that ST-LINK is needed.

Tests: rejection of a bad file, a run with a fake gateway (ok, CRC error, no return in time).

**Done (2026-12-15), `gwman/firmware.py`, page *Firmware*:**

- Upload: the file is checked exactly like `fw_image.c` checks it (magic, format, header CRC, size,
  image CRC, vectors linked for 0x08001000) and stored in the TFTP directory only if it passes. The
  name must be what `cmd/update` accepts (letters, digits, `.`, `_`, `-`, ending in `.fw`, at most
  47 characters). A file with the same name and other contents is refused: delete it first.
- Update run: choose a file and gateways, type the file name to confirm. Gateways go one at a time:
  `cmd/update` → `reply/update` (up to 180 s for the TFTP fetch) → wait up to 150 s for the boot log
  `<prefix>/info` with the new version (sent on every MQTT connect; older firmware: the boot log `[BOOT] Firmware: <version>`). A gateway that already runs the version is skipped.
  The first failure (error reply, no reply, restart with the old version, no return) stops the run;
  *Stop after this gateway* ends it after the current one. Progress refreshes on the page every 2 s
  (`GET /api/firmware/run`).
- Old firmware without OTA cannot be told apart in advance (both report a version string), so it is not
  greyed out: it shows up as *no answer* with a hint, and the run stops there. Flash it with ST-LINK once.
- Without `<prefix>/info` (old firmware) the return is detected from syslog, so such a gateway must send its log to this container
  (`syslog_server=` or DHCP option 7).

### Stage 7. Generating openHAB configuration

A generalisation of `gen_f2.py` / `gen_di.py`, rewritten from scratch in `gwman/openhab.py`:

- **Things:** a Generic MQTT file is built from the line's config and the profiles: one thing per slave,
  `availabilityTopic=<prefix>/status`, channels `<prefix>/<slave>/<table>/<reg>`; outputs with
  `commandTopic=.../set`, inputs as `contact`. Identifiers come from the line name, not from the MAC.
- **Re-linking items:** the user uploads their `.things` / `.items`. The panel matches the
  `modbus:data:…` channels by (old gateway host, slave, table, register), replaces them with MQTT channels
  while keeping the item names, and comments out the old Modbus TCP bridges. The result is downloadable with a report:
  what was re-linked, what was not found.
- **Privacy:** home files (addresses, room names) are kept only on the `/data/openhab/` volume,
  never in the repo. Tests on fictional files.
- Later: creating Things through the openHAB REST API (token from the login).

### What needs other sessions

- `<prefix>/info` in the firmware (stages 3, 4, 6) and a config without `slave=` lines (stage 5 on a bare gateway).
- A check in the container with a real gateway needs a host on the IoT network (today the build virtual machine
  is not on that network).

## Architecture

- **Ready-made Debian packages under supervisor.** Updating the container is a plain image rebuild, and security fixes come from the distribution:
  - `dnsmasq` with DNS and DHCP disabled: TFTP on UDP 69, read-only from `/data/tftp`, logs every transfer. tftpd-hpa from Debian trixie (5.2+20240610) in standalone mode rejected every request (`socket: Address family not supported`);
  - `syslog-ng`: UDP 514, writing files, forwarding; events also go to the panel as JSON on `127.0.0.1:5515`;
  - `supervisor`: starts and watches all three processes.
- **Own code (`gwman`, Python):** only the web panel (FastAPI, HTTP 8080), the MQTT client (paho) and generating configuration files.
- **The `/data` volume, i.e. everything persistent:**

  | Path | Contents |
  |---|---|
  | `/data/tftp/` | `.cfg` and `.fw` files served to gateways |
  | `/data/logs/<host>/<YYYY-MM-DD>.log` | gateway logs |
  | `/data/syslog-ng/forward.conf` | forwarding to a central syslog (written by the panel) |
| `/data/settings.json` | system settings: syslog forward, retention, MQTT broker, openHAB |
  | `/data/gateways.json` | gateway registry: MAC, name, IP, state, version |
  | `/data/secret.key` | key for signing session cookies |

- **Network: the container must run in `host` mode.** TFTP replies from a new, random UDP port, so mapping only port 69 through Docker is not enough. The previous TFTP container works the same way.

### Panel login

The panel has no accounts of its own. The login provider is chosen with environment variables
in the IoT Edge manifest:

- **`GWMAN_AUTH=openhab`.** Login with an openHAB account through its OAuth2, i.e. the same one the openHAB UI uses. The `administrator` role is required. The token obtained is also used to create Things and Items through the REST API, so no separate API token is needed.
  openHAB releases from October 2026 on send the browser back only to their own origin, or to another HTTPS site after the user types its host name; a panel on plain HTTP at another address gets `unauthorized_client`. Serve the panel under a path of openHAB's own HTTPS address instead (see [Behind Traefik](#behind-traefik-https-next-to-openhab)).
  **Login from the openHAB session.** On openHAB's origin the panel first tries the openHAB UI session of the same browser: its page reads the UI's refresh token (`openhab.ui:refreshToken` in `localStorage`) and sends it to the panel, which refreshes it at openHAB together with the UI's session cookie (`X-OPENHAB-SESSIONID`, which openHAB requires for such a session). Someone logged in to openHAB as an administrator is let in without a second login; logging out in openHAB ends the session and the panel's next token refresh with it. Without a UI session, or if openHAB refuses it, the normal openHAB login follows. The storage key is the UI's internal detail: if a later openHAB release changes it, only this shortcut stops working.
- **`GWMAN_AUTH=oidc`.** Any OpenID Connect provider, e.g. Azure Entra ID. Access can be limited to a group or role (`GWMAN_OIDC_REQUIRE`). The openHAB REST API then needs a separate token in the settings.
- **`GWMAN_AUTH=none`.** Only for tests on a trusted network.

### Environment variables

| Variable | Meaning |
|---|---|
| `GWMAN_DATA` | data directory (default `/data`) |
| `GWMAN_HTTP_PORT` | panel port (8080) |
| `GWMAN_SYSLOG_PORT` | 514 (TFTP always 69) |
| `GWMAN_PUBLIC_URL` | panel address as seen from the browser, needed for login redirects |
| `GWMAN_BASE_PATH` | path prefix behind a reverse proxy, e.g. `/gwman`; empty = the panel at the root |
| `GWMAN_AUTH` | `openhab` / `oidc` / `none` |
| `GWMAN_OPENHAB_URL` | e.g. `http://192.0.2.10:8080` |
| `GWMAN_OIDC_ISSUER`, `GWMAN_OIDC_CLIENT_ID`, `GWMAN_OIDC_CLIENT_SECRET`, `GWMAN_OIDC_REQUIRE` | OIDC login; `REQUIRE` in the form `claim=value`, e.g. `groups=<group id>` |

Secrets, i.e. `CLIENT_SECRET` and the MQTT password, go into environment variables
or into the settings on the volume. They never go into the repository.

## Required firmware changes

1. **Config without `slave=` lines.** Today no slaves is a config error and the gateway restarts in a loop. After the global wizard the gateway should connect to MQTT and wait, so the bus can be scanned.
2. **Topic `<prefix>/info` (retained, JSON) after connecting:**
   - version, MAC, IP, netmask, default gateway;
   - TFTP server, config file name;
   - reset cause;
   - free heap.
3. **Periodic bus statistics in JSON** (`<prefix>/stats`), next to the line in the log.
4. **Optionally a fast scan in firmware** (`cmd/scan`). A scan via `cmd/read` takes approx. 247 × ~60 ms ≈ 15–25 s per bus speed.

## Status of the first version (2026-12-12)

- **Done:**
  - image: Dockerfile, supervisor, syslog-ng and tftpd-hpa configuration;
  - panel: gateway list, bare gateway detection, global section wizard, `.cfg` file editing (with a `.bak` copy), gateway restart, register read, live log and history, settings (forward, retention, MQTT);
  - login: openHAB OAuth2 and OIDC.
- **Tests:** `pytest` gives 10 passed.
- **Verified locally:** panel run on a laptop with a real broker. Board 2 visible as online, reading `111,3,16,4` through the panel works. syslog-ng and tftpd events were simulated.
- **Verified in the container** (image built on an Ubuntu 24.04 virtual machine with Docker 29, host network):
  - all three processes run under supervisor;
  - TFTP: a 110 KB file downloaded in 0.04 s with a correct MD5 sum; a missing `.cfg` gives error 1; `../` is blocked;
  - a bare gateway appears in the panel as "new, no config";
  - RFC 5424 logs go to the daily files, and from them to the panel (version, reset cause, warnings);
  - setting the forwarder in the panel writes `forward.conf`, reloads syslog-ng, and the log reaches the central server's port.
- **Not verified:**
  - a real gateway in the container, because the virtual machine is not on the IoT network;
  - login through openHAB and Entra ID;
  - deployment through IoT Edge.

## Publishing the image to Docker Hub

The Raspberry Pi has an ARM processor, and the build virtual machine is x86_64. So the image is built
as multi-architecture (buildx + QEMU). On the Pi, check the architecture with `uname -m`:
`aarch64` is `linux/arm64`, `armv7l` is `linux/arm/v7`.

Once, on the build machine:

```
sudo apt install -y docker-buildx
docker run --privileged --rm tonistiigi/binfmt --install arm64,arm
docker buildx create --name multi --use
docker login                      # Docker Hub login and access token, you type them yourself
```

Every release, in the `manager/` directory:

```
docker buildx build --platform linux/amd64,linux/arm64,linux/arm/v7 \
  -t <account>/gwman:0.1.0 -t <account>/gwman:latest --push .
```

## Deployment through IoT Edge (instead of the TFTP container)

**Module:** image `<account>/gwman:0.1.0`. A specific version is better than `latest`: IoT Edge does not pull an image with the same tag again.

**Container create options (createOptions):**

```json
{
  "HostConfig": {
    "NetworkMode": "host",
    "Binds": ["/iotedgestorage/gwman:/data"]
  }
}
```

**Module environment variables:**

| Variable | Example |
|---|---|
| `GWMAN_AUTH` | `openhab` (can be `none` for the first start) |
| `GWMAN_OPENHAB_URL` | `http://<openHAB>:8080` |
| `GWMAN_PUBLIC_URL` | `http://<IP Pi>:8090` |
| `GWMAN_HTTP_PORT` | `8090`, if 8080 is taken, e.g. by openHAB |
| `GWMAN_SYSLOG_PORT` | `514`, different only on a conflict |

**Port collisions on the same Pi.** The container runs on the host network, so UDP ports 69 and 514 and the panel port must be free:
- the old TFTP container must be removed from the deployment;
- the existing syslog-ng container takes UDP 514 (if it runs on the same Pi). Then either:
  - you switch it off and enable forwarding to the central server in the panel, or
  - you keep it and set `GWMAN_SYSLOG_PORT` to a different port, and give the gateways `syslog_server=<IP>:<port>`.

**Address.** If the old TFTP container had its own address (e.g. .194 via macvlan), in host mode the container has the Pi's address. Then DHCP option 66 in Unifi must be changed. Option 7 (syslog) too, if the logs should go to this container.

**Configuration files.** Copy the existing `<MAC>.cfg` and `.fw` files to `/iotedgestorage/gwman/tftp/`. The gateways will appear in the panel at their next start.

## Behind Traefik (HTTPS, next to openHAB)

openHAB and the panel share one HTTPS address: `https://openhab.example.com/` is openHAB,
`https://openhab.example.com/gwman/` the panel. Being on openHAB's own origin is what lets the
openHAB login send the browser back to the panel without a prompt.

**Panel.** Module environment variables:

| Variable | Value |
|---|---|
| `GWMAN_BASE_PATH` | `/gwman` |
| `GWMAN_PUBLIC_URL` | `https://openhab.example.com/gwman` |
| `GWMAN_OPENHAB_URL` | an address of openHAB the container can reach (also `https://openhab.example.com`) |
| `GWMAN_AUTH` | `openhab` |

The panel takes the prefix off itself, so the proxy must not strip it (it may, both work).
Requests without the prefix are still served, e.g. `http://<panel IP>:8080/` on the local network.

**Certificate: Let's Encrypt with a DNS-01 challenge in Azure DNS.** The challenge only writes a
temporary `TXT _acme-challenge` record into the public zone; no address of the house goes there and
nothing has to be reachable from the internet.

1. A service principal limited to the zone:
   ```
   az ad sp create-for-rbac --name traefik-dns --role "DNS Zone Contributor" \
     --scopes /subscriptions/<subscription>/resourceGroups/<group>/providers/Microsoft.Network/dnszones/example.com
   ```
   It prints `appId`, `password` and `tenant`. Keep them in the module's environment, never in a repository.
2. The certificate is issued for the host names in the routers' `Host()` rules. Every certificate is
   published in Certificate Transparency logs, so those names become public (their addresses do not).
   A wildcard certificate (`*.example.com`) hides them, if that matters.

**Split DNS.** The `A` record `openhab.example.com` → the private address of Traefik is entered only in the
local DNS (e.g. a local DNS record in the UniFi controller), not in the Azure zone. Outside the house the name
does not resolve; the certificate is valid anyway, because DNS-01 does not need the `A` record.

**Traefik static configuration** (`traefik.yml`):

```yaml
entryPoints:
  web:
    address: ":80"
    http:
      redirections:
        entryPoint: { to: websecure, scheme: https }
  websecure:
    address: ":443"
providers:
  file: { filename: /etc/traefik/dynamic.yml, watch: true }
certificatesResolvers:
  le:
    acme:
      email: you@example.com
      storage: /data/acme.json
      dnsChallenge: { provider: azuredns }
```

Environment of the Traefik module: `AZURE_CLIENT_ID`, `AZURE_CLIENT_SECRET`, `AZURE_TENANT_ID`,
`AZURE_SUBSCRIPTION_ID`, `AZURE_RESOURCE_GROUP` (the zone's group). `/data` must be a volume, so the
certificate survives a restart (Let's Encrypt limits how often it is issued).

**Dynamic configuration** (`dynamic.yml`):

```yaml
http:
  routers:
    openhab:
      rule: Host(`openhab.example.com`)
      entryPoints: [websecure]
      service: openhab
      tls: { certResolver: le }
    gwman:
      rule: Host(`openhab.example.com`) && PathPrefix(`/gwman`)
      entryPoints: [websecure]
      service: gwman
      tls: { certResolver: le }
  services:
    openhab:
      loadBalancer: { servers: [{ url: "http://openhab:8080" }] }      # module name on azure-iot-edge
    gwman:
      loadBalancer: { servers: [{ url: "http://192.0.2.21:8080" }] }
```

The longer rule wins, so `/gwman` goes to the panel and everything else to openHAB. Traefik sends
`X-Forwarded-Host` and `X-Forwarded-Proto`; openHAB uses them to see that the panel is on its own origin.

**Networks.** The house network and the IoT network stay apart: the Pi, Traefik and openHAB live in the
main LAN, the IoT VLAN holds only what talks to the gateways (the panel with TFTP and syslog, the gateways).
- Traefik runs on the IoT Edge bridge network (`azure-iot-edge`), like openHAB, with ports 80 and 443
  published on the Pi. The `A` record points to the Pi's address.
- openHAB is reached by its module name on that network, `http://openhab:8080`; its own published ports
  are then no longer needed from the outside.
- The panel is on the macvlan network in the IoT VLAN, e.g. `http://192.0.2.21:8080`. Traffic from the
  bridge leaves through the Pi's main address and the router forwards it into the IoT VLAN. This works because
  the Pi has no address of its own in the IoT VLAN: a macvlan container cannot reach its host only through
  the same parent interface.
- The router's rules between the VLANs must allow the Pi → panel (TCP 8080) and the panel → the Pi
  (MQTT broker, HTTPS for `GWMAN_OPENHAB_URL`).

## Local development

```powershell
cd manager
.venv\Scripts\python -m pytest
.venv\Scripts\python -m gwman --data .\devdata --http-port 8099 --auth none
```
