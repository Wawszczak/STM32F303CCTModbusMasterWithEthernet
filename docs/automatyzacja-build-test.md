# Koncepcja automatyzacji: build → flash → test (HIL)

Projekt: `ModbusMasterWithEthernet` (STM32F303CCT6 + KSZ8851SNL, FreeRTOS, LwIP, MQTT, Modbus RTU)
Status: propozycja, wersja 0.1, 2026-12-10
Klasyfikacja: wewnętrzna. Dokument nie zawiera danych klientów ani poświadczeń.

---

## 1. Cel

Dziś każdą iterację robisz ręcznie: kompilacja w CubeIDE, wgranie, obserwacja logu i Wiresharka, analiza.
Cel: zamknięta pętla, którą Claude prowadzi sam:

```
zmiana kodu → build (CLI) → testy na PC (bez sprzętu) → flash (SWD) → testy HIL → analiza logu UART + pcap → poprawka
```

Ty zatwierdzasz tylko wynik (diff + raport testów), a nie każdy krok.

## 2. Stan obecny (zbadany 2026-12-10)

| Element | Stan |
|---|---|
| Toolchain | GCC 14.3 i make z CubeIDE (`C:\ST\STM32CubeIDE_1.11.0\...\plugins`), nie ma ich w PATH |
| Build z CLI | **działa**: `make -j8 all` w `ModbusMasterWithEthernet/Debug`, czysty build ok. 50 s, 0 ostrzeżeń |
| Rozmiar | flash 144 KB / 256 KB, RAM 39 KB / 40 KB (bss 38.9 KB, mały zapas) |
| Odtwarzalność | `Debug/makefile` generuje CubeIDE i jest w `.gitignore`. Świeży klon nie zbuduje się bez IDE |
| Flash | `STM32_Programmer_CLI` jest (CubeIDE i osobna instalacja); `flash_and_label.py` już wykonuje UID → MAC → build → flash |
| Log | `printf` na USART2 115200 (PA2/PA3, złącze USB płytki), boot: `[BOOT] RST: ...` |
| Watchdogi | IWDG + SP706 (PB5 toggle co 100 ms w pętli głównej) |
| Sprzęt w tej chwili | ST-Link niepodłączony, port Ethernet `Realtek PCIe GbE` rozłączony |
| Repo | brak zdalnego repozytorium (tylko lokalny `master`) |

## 3. Architektura rozwiązania

### 3.1 Warstwa 1: build (każda zmiana, ~5–50 s)

1. **Skrypt `tools/build.ps1`**: sam znajduje najnowszy toolchain w katalogu CubeIDE, uruchamia `make -j`, parsuje ostrzeżenia, wypisuje `size` i zapas RAM/flash. Build przyrostowy trwa kilka sekund.
2. **Flagi jakości**: `-Wall -Wextra -Werror` dla `Core/` (bez HAL/LwIP/FreeRTOS); `-fstack-usage` daje pliki `.su` do kontroli stosów tasków.
3. **Docelowo CMake + Ninja**: CubeMX/CubeIDE generuje projekt CMake. Build jest wtedy niezależny od workspace'u Eclipse i działa na każdym PC oraz w CI. `.cproject` zostaje tylko do debugowania w IDE.
   Wariant przejściowy: headless build CubeIDE (`stm32cubeidec.exe -application org.eclipse.cdt.managedbuilder.core.headlessbuild -import ... -build ModbusMasterWithEthernet/Debug`).

### 3.2 Warstwa 2: testy na PC, bez sprzętu (każda zmiana, < 10 s)

Kompilacja wybranych modułów `gcc`-iem hosta + framework Unity (jeden plik C):

| Moduł | Co testujemy |
|---|---|
| `config_parser.c` | poprawne i uszkodzone pliki `<MAC>.cfg`, limity slave'ów, puste linie, CRLF |
| `dhcp_options.c` | opcje 66/67 (TFTP server/bootfile), 57 |
| `Modbus.c` | CRC16, budowa ramek FC03/FC06/FC16, parsowanie odpowiedzi i wyjątków, timeouty |
| `ksz8851.c` | **mock rejestrów KSZ8851 (model kolejki RX z RXQCR START/RELEASE)**: wykrywa błędy klasy „RELEASE po dobrej ramce” z commita `e853ce2` bez sprzętu |
| `mac_from_uid` | ten sam algorytm co w `flash_and_label.py` (spójność etykiet) |

Do tego `cppcheck` na `Core/` oraz analiza `.su` (stos taska vs `NET_TASK_STACK`).

### 3.3 Warstwa 3: HIL, stanowisko testowe (każda zmiana sterownika/sieci, ~2–3 min)

```
        PC (Windows, runner testów: Python + pytest)
   ┌───────────────┬──────────────────┬──────────────────┐
   │ USB: ST-Link  │ USB: UART debug  │ Ethernet (Realtek)│ USB-RS485
   │  flash/reset  │  log 115200      │  sieć testowa     │  Modbus slave sim
   └──────┬────────┴────────┬─────────┴─────────┬────────┘
          └─────────── płytka USR-DR302 (F303 + KSZ8851) ────────┘
```

Usługi uruchamiane przez runner na izolowanym porcie Ethernet (statyczny IP PC, np. 192.168.77.1/24):

| Usługa | Implementacja | Uwagi |
|---|---|---|
| DHCP z opcjami 66/67 | Python (`scapy` lub własny serwer) albo `dnsmasq` | pełna kontrola: opóźnienia, NAK, brak odpowiedzi |
| TFTP | Python `tftpy` | plik `<MAC>.cfg` generowany per test, zgodnie z zasadą „żadnej konfiguracji na sztywno w firmware” |
| MQTT broker | `mosquitto` lub `amqtt` (Python) | subskrypcja `#`, rejestr publikacji |
| Modbus RTU slave | `pymodbus` + adapter USB-RS485 na USART1 | zmiana rejestru → oczekiwana publikacja MQTT |
| Przechwytywanie | `dumpcap`/`tshark` | pcap z każdego przebiegu dołączany do raportu |

Sterowanie płytką: `STM32_Programmer_CLI -c port=SWD -w <elf> -v -rst`, reset przez `-hardRst`.

### 3.4 Scenariusze HIL (kolejność = kolejność doprowadzania firmware'u do działania)

| ID | Test | Kryterium zaliczenia |
|---|---|---|
| H0 | Boot | `[BOOT]` w logu w < 2 s, brak resetu IWDG/SP706 przez 120 s |
| H1 | Link | autonegocjacja, link up w logu, PC widzi link |
| H2 | DHCP | DISCOVER → OFFER → REQUEST → ACK, IP przypisany w < 10 s, poprawny MAC z UID |
| H3 | ARP/ICMP | odpowiedź na ARP; ping 1000× (różne rozmiary 64–1472 B), strata < 0,1 %, brak resetu |
| H4 | RX pod obciążeniem | burst broadcastów i unicastów (scapy) przy jednoczesnym pingu: **brak gubienia co drugiej ramki**, brak zawieszenia RX (sprawdza IER mask/unmask) |
| H5 | TFTP | pobranie `<MAC>.cfg`, sparsowana konfiguracja widoczna w logu; brak pliku → retry i czytelny błąd |
| H6 | MQTT | połączenie z brokerem z konfiguracji, reconnect po restarcie brokera < 10 s |
| H7 | Modbus → MQTT | zmiana rejestru w symulatorze → publikacja na właściwym topicu w < 1 s |
| H8 | MQTT → Modbus | publikacja komendy → zapis FC06/FC16 w symulatorze |
| H9 | Odporność | odłączenie linku (`Disable-NetAdapter`, wymaga admina, lub przekaźnik USB), DHCP lease renew, uszkodzony cfg |
| H10 | Soak | 12 h: ruch tła + Modbus polling, zero resetów, stabilna sterta (log `xPortGetFreeHeapSize`) |

Każdy test zwraca: PASS/FAIL, log UART, pcap, czas trwania. Raport w `test-results/<data>/report.md` (poza gitem).

### 3.5 Pętla agenta (jak Claude doprowadza firmware do działania)

1. Uruchamia warstwę 1 i 2. Jeśli FAIL, poprawia kod i powtarza.
2. Flash + HIL od najniższego niezaliczonego testu (H0 → H10).
3. Przy FAIL analizuje log UART i pcap (tshark → tekst), stawia hipotezę i wprowadza jedną poprawkę.
4. Każda zaliczona warstwa to osobny commit z raportem (bez zmian w już zaliczonych testach = brak regresji).
5. Zmiany w `.ioc`/pinout, w zasilaniu i w option bytes **zawsze z Twoją akceptacją**.

## 4. Co jest potrzebne od Ciebie

| # | Potrzeba | Dlaczego |
|---|---|---|
| 1 | Stałe podłączenie: ST-Link (SWD), USB-UART debug, kabel Ethernet płytka ↔ port Realtek | bez tego pętla HIL nie działa |
| 2 | Decyzja o sieci testowej: izolowany port PC (zalecane) czy sieć labowa z UCG Ultra i serwerem TFTP na Pi | izolowana sieć = powtarzalne testy i pełna kontrola nad DHCP/TFTP |
| 3 | Instalacja (admin): Wireshark/`dumpcap` (Npcap), `mosquitto`, statyczny IP i reguła firewall dla portu Realtek | DHCP/TFTP/MQTT nasłuchują na tym porcie |
| 4 | Adapter USB-RS485 do USART1 | testy H7/H8 |
| 5 | Opcjonalnie: przekaźnik USB na zasilanie płytki | twardy power-cycle (test SP706, POR) |

## 5. Plan wdrożenia

| Etap | Zakres | Wymaga sprzętu |
|---|---|---|
| E1 | `tools/build.ps1`, flagi ostrzeżeń, raport rozmiaru | nie |
| E2 | testy hosta (Unity) + mock KSZ8851 | nie |
| E3 | migracja do CMake (odtwarzalny build bez IDE) | nie |
| E4 | runner HIL (pytest): flash, UART, DHCP/TFTP, tshark; testy H0–H5 | tak |
| E5 | MQTT + Modbus sim; H6–H8 | tak + RS485 |
| E6 | H9–H10, nocny soak; opcjonalnie self-hosted CI | tak |

## 5a. Stan realizacji (2026-12-10)

**E1: zrobione.** `tools\build.ps1`: build przyrostowy ok. 2–16 s, raport FLASH/RAM, lint `-Wall -Wextra -Wshadow -Wformat=2` dla `Core/` (0 ostrzeżeń), przełącznik `-Strict`.

**E2: zrobione.** `tools\test.ps1` uruchamia `tests/host` w WSL (gcc + ASan/UBSan, każdy test w osobnym procesie z limitem 5 s). 44 testy, ok. 4 s.

| Plik testów | Liczba | Zakres |
|---|---|---|
| `test_config_parser.c` | 11 | format pliku `<MAC>.cfg`, walidacja slave'ów |
| `test_modbus.c` | 16 | CRC, ramki FC01/03/05/06/15/16, walidacja odpowiedzi |
| `test_dhcp_options.c` | 5 | opcje 66/67 |
| `test_ksz8851.c` + `ksz_mock.c` | 12 | model kolejek RX/TX KSZ8851 wg przewodnika Micrela |

Błędy wykryte przez testy i poprawione (wszystkie **do potwierdzenia na sprzęcie** w H3/H4):

| Moduł | Błąd | Skutek |
|---|---|---|
| `ksz8851.c` | brak RXQCR.ADRFE (auto-dequeue) przy jednoczesnym braku RELEASE po dobrej ramce (commit `e853ce2`) | ta sama ramka dostarczana wielokrotnie, kolejka RX stoi |
| `ksz8851.c` | RXFCTR czytany bez świeżo skasowanego RXIS, a `ksz_process_isr` kasował RXIS | nieskończona pętla RELEASE/retry na pustej kolejce (reset przez IWDG) |
| `ksz8851.c` | długość ramki zawierała 4 bajty CRC | „złe rozmiary odbieranych ramek” |
| `ksz8851.c` | sprawdzany tylko bit RXFV, bez bitów błędów (0x3C17) | ramki z błędem CRC/runt trafiały do lwIP |
| `ethernetif_ksz8851.c` | `ksz_irq_unmask()` za nieskończoną pętlą (nieosiągalne) | przerwania KSZ wyłączone na stałe, odbiór tylko co 10 ms |
| `config_parser.c` | akceptował funkcje zapisu 5/6/15/16 i `start_reg` poza 0..65535; spacja przed `=` psuła klucz | zapisy śmieciowych wartości na magistralę RS-485 (NULL jako bufor zapisu) |
| `Modbus.c` | brak kontroli adresu slave'a, kodu funkcji i długości ramki | odpowiedź innego slave'a publikowana jako dane; odczyt poza buforem |
| `Modbus.c` | `Packet.data` 8-bitowe | FC05 „ON” wysyłane jako OFF, FC06 obcinał wartości > 255 (ścieżka zapisu jeszcze nieużywana) |
| `Modbus.c` | liczba bajtów dla 9–15 cewek (FC01/02/15) | błędna ramka/odrzucona odpowiedź (obecnie poza limitem 8 rejestrów) |

Uwagi otwarte (nie poprawione):
- `device_config.h`: `DEFAULT_TFTP_SERVER_IP "192.0.2.10"` to adres zaszyty w firmware jako fallback, gdy brak opcji 66 DHCP. Jest to sprzeczne z zasadą „cała konfiguracja z TFTP/DHCP”. Do decyzji: usunąć fallback czy zostawić.
- `ModbusTask.c`: odpowiedź wyjątku (5 B) jest raportowana jako timeout, bo `HAL_UART_Receive` czeka na pełną długość.
- `ksz_tx_frame`: brak sprawdzenia wolnego miejsca w TXQ (TXMIR, krok 1 przewodnika).
- RAM 95 %: 8 KB CCMRAM jest nieużywane i można tam przenieść np. stosy tasków.

## 6. Ryzyka

- **RAM**: 39 KB z 40 KB. Dodanie logów lub buforów do testów może przepełnić pamięć, dlatego logi testowe tylko w buildzie `Debug`.
- **Wspólny USART2**: log debug i RS-485 na tym samym peripheralu (reinit w `main.c`). Modbus jest już na USART1, ale warto to potwierdzić na schemacie.
- **Uprawnienia Windows**: serwer DHCP (port 67), Npcap i wyłączanie adaptera wymagają admina, więc trzeba je skonfigurować jednorazowo.
