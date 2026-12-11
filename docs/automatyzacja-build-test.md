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

### Symulacja czasowa sieci (`tests/host/netsim.c`)

Prawdziwy kod: sterownik KSZ8851 (na modelu układu), lwIP 2.1.2 z `Middlewares/` (z Twoimi zmianami w `dhcp.c`), `dhcp_options.c` i `lwipopts.h` firmware'u (PBUF_POOL_SIZE 6, TCPIP_MBOX_SIZE 8). Odwzorowane: rx_task/low_level_output z `ethernetif_ksz8851.c`, wątek tcpip, szeregowanie FreeRTOS (rx_task, tcpip i defaultTask mają priorytet 24, NetTask 3, ModbusTask 2).

Założenia czasowe: SPI 4,5 MHz, 2 µs na okno CS, RXQ 12 KB, opóźnienie IRQ 10 µs, poll rx_task co 10 ms, koszt tcpip 30 µs + 20 ns/B na pakiet, linia `printf` 2,17 ms (115200 Bd).

| Scenariusz | Wynik |
|---|---|
| DHCP, szybki serwer | adres po 1,0 s (DISCOVER→ACK ok. 10 ms + kontrola ARP lwIP 500 ms, zaokrąglona do 500-ms timera) |
| serwer odpowiada po 1,5 s | 2,5 s, bez retransmisji |
| serwer wolniejszy niż retransmisja (2,6 s) | 3,5 s, 2× DISCOVER |
| 2 zgubione DISCOVER | 7,0 s (backoff lwIP 2 s + 4 s) |
| zgubiony OFFER | 3,0 s |
| konflikt IP (ktoś odpowiada na sondę ARP) | DECLINE, po 10 s nowy adres .51, razem 11 s |
| szum 100 ramek/s (ARP, GARP, STP, LLDP, IPv6, SSDP, NetBIOS, VLAN, obce unicasty, błędy CRC/runt) | 0 strat, odpowiedź ARP średnio 0,6 ms, maks. 10 ms |
| szum 1000 ramek/s | 0 strat, ARP maks. 7 ms, rx_task zajęty maks. 16 ms |
| burza 8000 ARP/s przez 3 s przy starcie | DHCP i tak po 1,0 s; RXQ gubi nadmiar; NetTask/ModbusTask stoją przez czas burzy |
| przepustowość odbioru (małe ramki) | ok. 4 600 ramek/s przy SPI 4,5 MHz; ok. 12 000 ramek/s przy 18 MHz |

Znalezione i poprawione:
- **`printf` przy każdej odebranej ramce** (2,2 ms aktywnego czekania na UART) ograniczał odbiór do ok. 450 ramek/s. Przy 1000 ramkach/s rx_task nie zwalniał CPU przez cały test (10 s), więc **NetTask i ModbusTask stały całkowicie**, a odpowiedzi ARP dochodziły do 6,6 s. Log RX jest teraz ograniczony jak TX (pierwsze 5 i co setna ramka). Stary wariant zostaje jako scenariusz raportowy.

**Dobór zegara SPI przy starcie** (`ksz8851.c`, `spi_select_clock()`): SPI2 startuje na bezpiecznych 4,5 MHz (/8). Po sprawdzeniu CIDER sterownik robi samotest: 256 razy odczyt CIDER i zapis z odczytem kontrolnym MARL wzorcami bitowymi. Potem podnosi zegar krokami 9 → 18 MHz, każdy krok z samotestem. Przy pierwszym błędzie wraca do ostatniego dobrego zegara. Log: `[KSZ] SPI clock … Hz`. Bity SPI_ERR zgłaszane przez KSZ w ISR są liczone (`ksz_spi_error_count()`) i logowane (pierwsze 5 i co setny). Górny limit ustawia `KSZ_SPI_FASTEST_PRESCALER`. Testy hosta modelują płytkę, która przekłamuje odczyty powyżej danej częstotliwości, i sprawdzają wybór 18, 9 i 4,5 MHz. Na sprzęcie samotest wykrywa tylko błędy, które pojawiają się dość często. Rzadkie przekłamania pokaże dopiero licznik SPI_ERR i długi test HIL.

Otwarte, do decyzji:
- Przy burzy powyżej ok. 4 600 ramek/s rx_task (priorytet 24) nie blokuje się, więc zadania o priorytecie 2–3 (Modbus, MQTT) stoją przez czas burzy. Watchdogi są bezpieczne, bo defaultTask ma ten sam priorytet. Możliwe środki: szybsze SPI (preskaler 2 → 18 MHz, ok. 2,6× większa przepustowość), budżet ramek na jedno obudzenie rx_task z `osDelay(1)`, albo podniesienie priorytetów NetTask/ModbusTask.

Uwagi otwarte (nie poprawione):
- `device_config.h`: `DEFAULT_TFTP_SERVER_IP "192.0.2.10"` to adres zaszyty w firmware jako fallback, gdy brak opcji 66 DHCP. Jest to sprzeczne z zasadą „cała konfiguracja z TFTP/DHCP”. Do decyzji: usunąć fallback czy zostawić.
- ~~`ModbusTask.c`: odpowiedź wyjątku (5 B) jest raportowana jako timeout~~: poprawione w 5b (odbiór z wykrywaniem ciszy na linii).
- `ksz_tx_frame`: brak sprawdzenia wolnego miejsca w TXQ (TXMIR, krok 1 przewodnika).
- RAM 95 %: 8 KB CCMRAM jest nieużywane i można tam przenieść np. stosy tasków.

## 5b. Bilans wydajności Modbus → MQTT (z kodu, 2026-12-11)

Wyliczone z parametrów w kodzie, jeszcze nie zmierzone na sprzęcie. Czas odpowiedzi slave'a (t_s) zależy od urządzenia: przyjęto 3 ms (typowo) i 10 ms (wolne liczniki).

**Limity konfiguracji** (`device_config.h`, `config_parser.c`): do 16 linii `slave=` (MODBUS_MAX_SLAVES), każda czyta do 8 kolejnych rejestrów lub cewek (MODBUS_MAX_REGS). To razem **maks. 128 wartości**. Ten sam adres slave'a może wystąpić w kilku liniach, z różnymi zakresami.

**Czas cyklu RS-485** (USART1 115200 8N1, 86,8 µs/znak; `ModbusTask.c`): jedno odpytanie to zapytanie 8 B (0,7 ms), potem max(2 ms opóźnienia, t_s), potem odpowiedź 5+2N B, potem stałe 10 ms przerwy (MODBUS_POLL_DELAY). Linie są odpytywane po kolei.

| Konfiguracja | Odpytanie | Cykl 16 linii | Odświeżenie wartości | Odczytów/s |
|---|---|---|---|---|
| 16 × 8 rej., t_s 3 ms | 15,5 ms | 248 ms | ok. 4 razy/s | ok. 516 |
| 16 × 8 rej., t_s 10 ms | 22,5 ms | 360 ms | ok. 2,8 razy/s | ok. 355 |
| 16 × 1 rej., t_s 3 ms | 14,3 ms | 229 ms | ok. 4,4 razy/s | ok. 70 |
| każdy niedostępny slave | +500 ms (MODBUS_RX_TIMEOUT) | np. 1 z 16 → ok. 0,74 s | | |

Stała przerwa 10 ms to ok. 2/3 czasu cyklu. Po zmniejszeniu jej do 2 ms (to nadal powyżej wymaganej przerwy 1,75 ms między ramkami) i podniesieniu limitu do 29 rejestrów (tyle mieści 64-bajtowy bufor ramki) wychodzi 8 razy/s przy 16 × 8 albo 5,6 razy/s przy 16 × 29 (464 wartości, ok. 2 600 odczytów/s).

**MQTT: obecnie wąskie gardło**, ok. 10 razy mniej niż daje magistrala.
- Każda zmiana wartości to osobny PUBLISH QoS 1 (temat `prefix/slave/rejestr`, ok. 93 B ramki).
- NetTask opróżnia kolejkę zmian co 100 ms. lwIP pozwala na 4 niepotwierdzone publikacje (MQTT_REQ_MAX_IN_FLIGHT), a potwierdzenia nie zdążą przyjść w trakcie jednej serii, więc z każdej serii przechodzą najwyżej 4. Reszta dostaje ERR_MEM i ginie bez śladu.
- Wynik: maks. ok. **40 zmian/s**, przy ok. 500/s możliwych z Modbusa przy zmiennych wartościach analogowych.

Błędy, które to pogarszały (poprawione, patrz „Stan po poprawkach” niżej):
1. **Wartości startowe giną.** ModbusTask rusza przed połączeniem MQTT i wysyła pierwszy odczyt wszystkich wartości (do 128) do kolejki o długości 32, z timeoutem 0. Nadmiar przepada, ale `prev[]` jest i tak zapisywany, więc niezmieniające się wartości **nigdy nie trafią do brokera**. To samo dzieje się przy każdej utracie połączenia z brokerem.
2. **Wyciek pamięci.** `schedule_publish()` ignoruje wynik `tcpip_callback_with_block(..., 0)`. Gdy kolejka tcpip (8 miejsc, wspólna z ruchem RX) jest pełna, zaalokowany `PubMsg` nie jest zwalniany. Seria ponad 8 zmian powoduje wyciek, po wyczerpaniu sterty FreeRTOS (12 KB) publikacja przestaje działać całkowicie.
3. **Wynik `mqtt_publish()` nie jest sprawdzany**: ERR_MEM oznacza cichą utratę wartości.
4. **Ryzyko przepełnienia odbioru Modbus**: po nadaniu jest `vTaskDelay(2)` przed `HAL_UART_Receive`. Slave, który odpowiada szybciej niż w ok. 2 ms, przepełni rejestr odbiorczy USART (overrun). Wtedy odbiór stoi do timeoutu 500 ms i zapytanie jest zgłaszane jako timeout. Dodatkowo `HAL_UART_Receive` w pętli aktywnego czekania zajmuje procesor przez czas odpowiedzi slave'a (priorytet 2, więc kosztem tylko zadania bezczynności).
5. Czasy `MODBUS_POLL_DELAY` i `MODBUS_RX_TIMEOUT` oraz QoS są wpisane na stałe w kodzie, a zasada projektu mówi, że ustawienia Modbus/MQTT pochodzą z pliku konfiguracyjnego TFTP.

**Stan po poprawkach (2026-12-11):**
- **Format pod openHAB** (`telemetry.c`): jeden temat na rejestr, w treści sama liczba dziesiętna. W openHAB wystarcza kanał Number lub Switch w „Generic MQTT Thing”, bez transformacji.
  - Temat: `<prefix>/<slave>/<tabela>/<rejestr>`, gdzie tabela to `coil` (FC1), `discrete` (FC2), `holding` (FC3) albo `input` (FC4), jak w powiązaniu Modbus w openHAB. Przykład: `plant/dev1/17/input/40001` → `1234`.
  - Dostępność: `<prefix>/status` = `online` po połączeniu, a `offline` publikuje broker (Last Will), gdy urządzenie zniknie. Oba komunikaty są retained.
  - `mqtt_retain` domyślnie 1, więc openHAB po restarcie od razu dostaje ostatnie wartości.
  - Wysyłane są tylko rejestry, które się zmieniły. Po każdym (ponownym) połączeniu z brokerem wysyłany jest pełny stan.
  - **Zmiana dla odbiorców**: dotąd temat `<prefix>/<slave>/<rejestr>`, bez nazwy tabeli.
- Firmware trzyma ostatnią wartość każdego rejestru, a nie kolejkę zmian, więc nic nie przepada przy przepełnieniu. Wartość jest uznana za wysłaną dopiero, gdy klient MQTT przyjmie wiadomość. Wiadomość odrzucona (brak slotu), niepotwierdzona przez brokera (brak PUBACK) albo nadpisana nowszą wartością w trakcie jest wysyłana ponownie. Rejestry są obsługiwane po kolei w kółko, więc żaden nie czeka w nieskończoność.
- Brak `malloc` przy publikacji: wiadomość do wątku tcpip jest przygotowana raz (`tcpip_callbackmsg_new`), co usuwa wyciek pamięci. Kolejne wysyłki ruszają od razu po PUBACK, a nie tylko co 100 ms.
- Odbiór Modbus przez przerwanie (`HAL_UARTEx_ReceiveToIdle_IT`), uzbrojony zaraz po nadaniu, bez `vTaskDelay(2)`, bez aktywnego czekania. Odpowiedź wyjątku (5 B) jest kończona na ciszy linii i logowana jako wyjątek z kodem.
- Nowe klucze w pliku konfiguracyjnym (wartość błędna lub poza zakresem zostaje zalogowana, przyjmowany jest domyślny): `modbus_poll_delay_ms` (2–60000, domyślnie 5), `modbus_timeout_ms` (10–5000, domyślnie 500), `mqtt_qos` (0/1, domyślnie 1), `mqtt_retain` (0/1, domyślnie 0).
- Testy hosta: `test_telemetry.c` (11 przypadków) i 3 nowe przypadki konfiguracji. Odbiór przez przerwanie wymaga sprawdzenia na sprzęcie.

Szacunek po poprawkach (t_s 3 ms, przerwa 5 ms): odpytanie ok. 10,5 ms, cykl 16 × 8 ok. 170 ms, czyli ok. **6 odświeżeń/s**.
- Przy QoS 1 w locie mogą być 4 wiadomości. Przy ok. 10 ms do PUBACK w LAN daje to ok. 400 wiadomości/s, a przy QoS 0 więcej.
- Wartości wolnozmienne (temperatury, stany) mieszczą się z dużym zapasem.
- Gdy wszystkie 128 rejestrów zmienia się w każdym cyklu (ok. 750/s), część zmian pośrednich zostaje pominięta, ale żaden rejestr nie stoi: zawsze wychodzi jego najnowsza wartość.

FLASH 57,2%, RAM 96,4%.

Przykład dla openHAB (plik `.things`):

```
Bridge mqtt:broker:plant "Broker" [ host="192.168.77.1", port=1883 ] {
  Thing topic gw1 "Bramka Modbus 1" [ availabilityTopic="plant/dev1/status",
                                      payloadAvailable="online", payloadNotAvailable="offline" ] {
    Channels:
      Type number : t1   "Temperatura" [ stateTopic="plant/dev1/17/input/40001" ]
      Type switch : pump "Pompa"       [ stateTopic="plant/dev1/1/coil/0", on="1", off="0" ]
  }
}
```

**Pamięć i przepustowość MQTT (2026-12-11, druga runda):**
- Bufor `dummy_tx` (1600 B) przy odczycie FIFO KSZ zastąpiony jednym bajtem. Na czas odczytu kanał TX DMA (DMA1_Channel5) ma wyłączone przesuwanie adresu (MINC), a po odczycie bit jest przywracany, także po błędzie. Mock w testach hosta modeluje ten bit i sprawdza, czy jest poprawnie przełączany.
- Nowa sekcja `.ccmbss` w CCMRAM (makro `CCM_BSS` w `ccmram.h`), zerowana w `Reset_Handler`, bez obrazu we flash. Są w niej: sterta lwIP (`LWIP_RAM_HEAP_POINTER`, powiększona do 4 KB), `gConfig`, bufor pliku konfiguracyjnego (1 KB) i tablica telemetrii. Wszystkie te dane obsługuje tylko procesor, bo DMA nie ma dostępu do CCMRAM. Bufor odbiorczy ramek w rx_task zostaje w zwykłym RAM-ie.
- `build.ps1` raportuje osobno RAM i CCMRAM. Wcześniej narzędzie `size` doliczało CCMRAM do RAM.
- Wynik: RAM **33,1 KB (81%)** zamiast 39,5 KB (96%), CCMRAM 6,1 KB z 8 KB, FLASH 57,3%.
- `MQTT_REQ_MAX_IN_FLIGHT` 4 → 8, czyli dwa razy więcej niepotwierdzonych publikacji QoS 1 naraz.
- **Strefa nieczułości**: opcjonalne 5. pole linii `slave=<id>,<fc>,<start>,<n>,<próg>` (tylko FC3/FC4). Rejestr jest wysyłany, gdy różni się od ostatnio wysłanej wartości o co najmniej próg. Różnica jest liczona modulo 65536, więc działa dla rejestrów ze znakiem i bez znaku. Drobne wahania się nie kumulują, ale wolny dryf w końcu zostanie wysłany. Po każdym (ponownym) połączeniu z brokerem i tak wysyłany jest pełny, aktualny stan.

Nadal otwarte: limit 8 rejestrów na linię (`MODBUS_MAX_REGS`). Podniesienie go do 29 wymaga ok. 0,7 KB RAM więcej, więc najpierw przeniesienia buforów do CCMRAM.

## 6. Ryzyka

- **RAM**: 39 KB z 40 KB. Dodanie logów lub buforów do testów może przepełnić pamięć, dlatego logi testowe tylko w buildzie `Debug`.
- **Wspólny USART2**: log debug i RS-485 na tym samym peripheralu (reinit w `main.c`). Modbus jest już na USART1, ale warto to potwierdzić na schemacie.
- **Uprawnienia Windows**: serwer DHCP (port 67), Npcap i wyłączanie adaptera wymagają admina, więc trzeba je skonfigurować jednorazowo.
