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
| E4 | runner HIL (`tools/hil`, sekcja 5c): flash, reset, watchdog, UART, mirror + tshark, MQTT; H0–H6 na realnej sieci | tak (gotowe do uruchomienia) |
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

**Limity konfiguracji** (`device_config.h`, `config_parser.c`): do 48 linii `slave=` (MODBUS_MAX_SLAVES; do 2026-12-11 było 16), każda czyta do 8 kolejnych rejestrów (MODBUS_MAX_REGS) albo, od 2026-12-14, do 32 cewek lub wejść dyskretnych (MODBUS_MAX_BITS; wcześniej też 8). To razem **maks. 384 rejestry**. Ten sam adres slave'a może wystąpić w kilku liniach, z różnymi zakresami. Plik konfiguracyjny może mieć do 2048 B (CONFIG_FILE_MAX; od 2026-12-14 8192 B, bo plik jest parsowany w trakcie pobierania, zob. `docs/roadmapa.md`, backlog firmware, punkt 7). Większy plik, więcej niż 48 linii `slave=` albo linia dłuższa niż 127 znaków to błąd w logu UART. Przy dwóch pierwszych urządzenie się restartuje, a za długa linia jest pomijana. Wcześniej plik powyżej 1024 B był po cichu obcinany. Tabela poniżej liczy jeszcze dla 16 linii.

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
- Nowe klucze w pliku konfiguracyjnym (wartość błędna lub poza zakresem zostaje zalogowana, przyjmowany jest domyślny): `modbus_poll_delay_ms` (2–60000, domyślnie 5), `modbus_timeout_ms` (10–5000, domyślnie 500), `mqtt_qos` (0/1, domyślnie 1), `mqtt_retain` (0/1, domyślnie 1).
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

## 5c. Testy sprzętowe na realnej sieci (`tools/hil`, 2026-12-11)

Zamiast izolowanej sieci z sekcji 3.3 testy działają w prawdziwej domowej sieci IoT:

- **Płytka i port lustrzany:** płytka jest w podsieci IoT, a przełącznik kopiuje (port mirroring) jej port na kartę Ethernet laptopa. Kopiowany jest tylko ruch z tej podsieci. Karta laptopa na tym porcie tylko odbiera i nie potrzebuje adresu IP.
- **Broker MQTT:** laptop łączy się z nim przez Wi-Fi, które jest routowane do sieci IoT.
- **Serwery:** DHCP, TFTP i broker są produkcyjne, nie symulowane.

Ustawienie `device_subnet` w `config.json` sprawdza, czy adres z DHCP leży w podsieci IoT. Z nagrania `dump7` wynika podsieć 192.0.2.192/26: płytka .237, serwer DHCP/TFTP .194.

```
 laptop ── USB: ST-LINK (SWD + NRST)    → flash, reset, odczyt UID, halt
        ── USB: USB-UART (USART2 PA2)   → log [BOOT]/[NET]/[KSZ]/[CFG]/[MQTT]/[MB], znaczniki czasu
        ── Ethernet: port mirror        → dumpcap (filtr: MAC płytki, ARP, DHCP) → tshark
        ── Wi-Fi → router → sieć IoT    → subskrypcja <prefix>/# na brokerze (paho-mqtt)
```

**Python:** skrypt używa własnego środowiska `tools/hil/.venv` (Python 3.14, `pyserial`, `paho-mqtt`). Inne instalacje Pythona na laptopie nie są używane ani modyfikowane. `tools\hil.ps1` tworzy to środowisko przy pierwszym uruchomieniu.

**Użycie:**

| Polecenie | Co robi |
|---|---|
| `tools\hil.ps1 detect` | pokazuje, co jest podłączone: ST-LINK, port COM, karta do nagrywania i jej łącze, plik ELF |
| `tools\hil.ps1 run` | flash i weryfikacja, potem start aż do połączenia z MQTT; sprawdzenie brokera i nagrania z portu lustrzanego |
| `tools\hil.ps1 run boot resets:20 watchdog soak:30` | pełny przebieg |
| `tools\hil.ps1 run --no-flash soak:600` | długi test na firmware, który już jest na płytce |
| `tools\hil.ps1 analyze dump7.pcapng -v` | analiza istniejącego nagrania |

Lokalne ustawienia trzymamy w `tools/hil/config.json`: kopia `config.example.json`, poza gitem. Port COM, karta i MAC są wykrywane automatycznie. MAC jest liczony z UID odczytanego przez SWD, tak samo jak w `mac_from_uid()`. Do podania zostaje tylko `mqtt_broker`.

Wyniki trafiają do `tools/hil/results/<data>/` (poza gitem): `report.txt`, `uart.log`, `capture.pcapng`, `pcap_summary.txt`, `mqtt.log` i kopia ELF.

**Reset i watchdog SP706:**

- **Flashowanie** łączy się z resetem (`mode=UR`, linia NRST z ST-LINK). Rdzeń zatrzymuje się, zanim firmware skonfiguruje PB5. Wejście WDI pływa, więc SP706 jest nieaktywny przez całe programowanie. Jeśli NRST nie jest podłączone, skrypt raz przełącza się na `mode=NORMAL` (reset systemowy przez SWD) i zapisuje to w raporcie.
- **Zwykły reset** to `-rst` (reset systemowy). Firmware sam resetuje KSZ8851.
- **Scenariusz `watchdog`** zatrzymuje rdzeń bez resetu (`-halt`, `mode=HOTPLUG`) i ma dwa etapy:
  1. IWDG działa. Oczekiwany reset po ok. 0,4 s, w logu `RST: IWDG`. W STM32 reset wewnętrzny też ściąga NRST, więc obok IWDG pojawia się flaga `PIN`.
  2. IWDG zamrożony bitem `DBGMCU_APB1_FZ.DBG_IWDG_STOP`. Działa już tylko SP706: oczekiwany reset po ok. 1,6 s, w logu sama flaga `RST: PIN`. Bit kasuje dopiero reset po włączeniu zasilania. Bez zatrzymanego debuggera nic nie zmienia.
- **Zimny start** (flaga POR) wymaga sterowanego zasilania. Na razie go nie ma.

**Sprawdzane kryteria (scenariusze H0–H6 z sekcji 3.4 na realnej sieci):**

- **Log UART:** kolejne etapy z limitami czasu:
  - `[BOOT] RST:` do 5 s,
  - `[KSZ] CIDER=0x887x` do 5 s,
  - `[KSZ] SPI clock` do 5 s,
  - `[NET] DHCP bound` do 40 s,
  - `[CFG] Loaded` do 30 s,
  - `[MQTT] Connected` do 20 s.
- **Brak błędów krytycznych w logu:** `[ASSERT]`, `[OVERFLOW]`, `HardFault`, `Halting`, `resetting`.
- **Broker:** `<prefix>/status = online` i co najmniej jedna wartość `<prefix>/<slave>/<tabela>/<rejestr>` w ciągu 30 s.
- **Nagranie z portu lustrzanego:**
  - DHCP przypisuje adres;
  - TFTP pobiera plik bez błędu;
  - `CONNACK rc=0`;
  - każde zapytanie ARP o nasz adres dostaje odpowiedź w < 50 ms;
  - brak retransmisji TCP z płytki.
- **Soak:** brak restartów i rozłączeń MQTT. Raport liczy timeouty i wyjątki Modbus, błędy SPI KSZ i ponowne wysyłki MQTT, a także liczbę wartości na sekundę i liczbę tematów.

**Sprawdzone bez sprzętu:**

- **Analiza nagrań:** analizator `tshark` poprawnie czyta stare nagrania `dump5/7/8/9.pcapng`. Widać w nich znany błąd odbioru sprzed poprawki RELEASE (e853ce2): odpowiedzi ARP spóźnione o 0,5–5,6 s albo ich brak (0/39 w dump8) oraz powtarzany blok 1 TFTP. Kryterium „ARP < 50 ms” wykryłoby ten błąd automatycznie.
- **Scenariusze:** logika była sprawdzona na symulowanej płytce (`loop://` zamiast portu COM, sztuczny ST-LINK). Obejmowało to start, 3 resety, oba etapy watchdoga i wykrycie komunikatu `resetting`.
- **Nadal niesprawdzone (wymaga sprzętu):**
  - czy `STM32_Programmer_CLI -halt` zostawia rdzeń zatrzymany po rozłączeniu,
  - podłączenie NRST,
  - realne czasy,
  - subskrypcja na prawdziwym brokerze.

## 5d. Magistrala i częstotliwość odpytywania w konfiguracji TFTP (2026-12-11)

**Skąd ta zmiana:** pierwszy test na płytce pokazał, że magistrala była odpytywana bez przerwy. Gdy kończyła się jedna wymiana, firmware po 5 ms wysyłał następne zapytanie, czyli ok. 100 razy na sekundę przy jednym slavie. Prędkość 115200 8N1 była wpisana na stałe w kodzie.

**Teraz** ustawienia magistrali i częstotliwość odpytywania każdej linii `slave=` pochodzą z pliku `<MAC>.cfg`.

| Klucz | Wartości | Domyślnie |
|---|---|---|
| `modbus_baud` | 1200, 2400, 4800, 9600, 14400, 19200, 38400, 57600, 115200, 230400 | 115200 |
| `modbus_parity` | `N`/`E`/`O` (też `none`/`even`/`odd`) | N |
| `modbus_stop_bits` | 1 lub 2 | 1 |
| `modbus_poll_interval` | jak często czytać linię, która nie ma własnej częstotliwości: `250`, `250ms`, `5s`, `2min`, `20Hz`; od 10 ms (100 Hz) do 1 h | 1s |
| `modbus_poll_delay_ms` | minimalna cisza na magistrali między dwoma zapytaniami. Firmware nigdy nie schodzi poniżej odstępu 3,5 znaku wymaganego przez RTU: ok. 4 ms przy 9600 Bd, 1,75 ms powyżej 19200 Bd. | 5 |
| `modbus_timeout_ms` | czas na odpowiedź. Firmware dolicza czas, jaki sama odpowiedź zajmuje na magistrali, co ma znaczenie przy niskich prędkościach. | 500 |
| `slave=id,fc,start,n[,deadband[,interval[,type]]]` | 6. pole to częstotliwość tej linii; puste pole zostawia wartość domyślną. 7. pole to typ wartości (sekcja 5f) | — |

Wartości domyślne magistrali to 115200 8N1, tak jak dotąd. Dzięki temu działające instalacje nie wymagają zmian. Sama specyfikacja Modbus przyjmuje jako domyślne 19200 8E1.

Przykład:

```
modbus_baud=19200
modbus_parity=E
modbus_poll_interval=5s        # domyślnie: raz na 5 s
slave=110,3,16,4,,20Hz         # licznik energii: 20 razy na sekundę, bez deadbandu
slave=12,4,0,2,10,1s           # temperatury: co sekundę, publikacja przy zmianie >= 10
slave=30,1,0,8                 # wejścia cyfrowe: co 5 s (wartość domyślna)
```

**Harmonogram** (`Core/Src/poll_sched.c`, testy w `tests/host/test_poll_sched.c`) wybiera spośród linii, których termin minął, tę najbardziej spóźnioną:

- Gdy nic nie jest do odczytu, zadanie śpi i magistrala jest cicha.
- Linie trzymają stały rytm: wolna odpowiedź nie przesuwa kolejnych terminów.
- Gdy suma żądanych częstotliwości przekracza możliwości magistrali, linie dzielą ją po równo (round-robin). Zaległe odczyty przepadają, zamiast odczytywać tę samą linię kilka razy z rzędu. Co 10 s w logu pojawia się `[MB] Bus overloaded: N poll slots missed`.
- Przy odczycie co 50 ms brakujący slave dawałby 20 linii błędów na sekundę. Dlatego w logu jest tylko pierwszy błąd, potem co setny i informacja o powrocie: `[MB] Slave 110 answering again after N failures`.
- Przy starcie log wypisuje magistralę i plan:
  ```
  [MB] polling 1 slave line(s), bus 115200 8N1
  [MB]   line 0: slave 110 fc3 reg 16 x4 every 1000 ms
  ```

**Wydajność (zmierzona na MR-DI-4, 115200 Bd, 4 rejestry):** jedna wymiana trwa ok. 7 ms: 1,8 ms transmisji na linii i ok. 5 ms odpowiedzi urządzenia. Do tego dochodzi cisza między zapytaniami (`modbus_poll_delay_ms`). Firmware odmierza ją licznikiem cykli procesora od końca odpowiedzi, więc nie dokłada zaokrąglenia do ticka.

| `modbus_poll_delay_ms` | Wynik na 7 × MR-DI-4 |
|---|---|
| 5 | timeout na mniej więcej co 7. zapytaniu: MR-DI-4 nie odbiera zapytania wysłanego 5 ms po odpowiedzi innego urządzenia |
| 10 | 0 timeoutów w 15 000 zapytań |
| 20 | 0 timeoutów, ale tylko ok. 35 zapytań/s |

**Zasada dla MR-DI-4:** najwyżej 5 urządzeń po 10 Hz na jedną magistralę, przerwa 10 ms, timeout 100 ms. Daje to 50 zapytań/s przy ok. 85 % zajętości magistrali. HIL (5 min): 50 zapytań/s, 0 timeoutów, 0 pominiętych odczytów.

**Diagnostyka w logu:**
- Co 10 s: `[MB] 10 s: N polls/s (ok A, timeout B, uart err C, bad D), slots missed E`. `slots missed` > 0 oznacza, że magistrala nie nadąża za skonfigurowanymi częstotliwościami.
- Przy błędzie: ile bajtów odpowiedzi przyszło, poprzednie urządzenie, cisza przed zapytaniem, flagi błędów USART (1 parzystość, 2 szum, 4 ramka, 8 przepełnienie) i czas od końca nadawania.

**Blokady newlib (`STM32_THREAD_SAFE_STRATEGY=1`, `Core/ThreadSafe/stm32_lock_user.h`):** strategia 2 z CubeIDE blokowała `printf` przez `__disable_irq()` na czas całej linii logu (ok. 9 ms przy 115200 Bd). Przerwanie USART1 nie zdążało odczytać bajtów i przy każdym starcie pierwsze zapytanie kończyło się przepełnieniem (`usart err 0x8`). Teraz w zadaniu blokada wstrzymuje tylko przełączanie zadań (`vTaskSuspendAll`), a przerwania działają. `tools/build.ps1` przenosi tę definicję z `.cproject` do makefile'i w `Debug/` i wtedy robi czysty build.

**Wynik na płytce** (HIL, 2026-12-11):
- Slave 110 jest odczytywany raz na sekundę, a test daje PASS 11/11.
- Zadanie Modbus zużywa szczytowo 732 B z 1536 B stosu (pomiar przez SWD: wzorzec 0xA5 nadpisany w stosie w CCMRAM).
- Jednorazowy `UART error` przy pierwszym zapytaniu po starcie był przepełnieniem USART przez blokadę `printf` (opis wyżej). Po poprawce: 6 startów, 9000/9000 poprawnych odpowiedzi.

## 5e. Zapisy: MQTT → Modbus (2026-12-11)

**Temat komendy** to temat wartości z dopisanym `/set`:
```
<prefix>/<slave>/<tabela>/<rejestr>/set      payload: wartość
```

| Tabela | Funkcja Modbus | Przyjmowane wartości |
|---|---|---|
| `coil` | FC5 (force single coil) | `0`/`1`, `ON`/`OFF`, `true`/`false`, `OPEN`/`CLOSED` |
| `holding` | FC6 (preset single register) | `0`–`65535`, `-32768`–`-1` (int16), `ON`/`OFF` = 1/0, `12.0` = 12 |
| `discrete`, `input` | — | tylko do odczytu, komenda odrzucona |

**Zasady:**
- Zapisać można tylko rejestr, który czyta któraś linia `slave=`: cewki z linii FC1, rejestry holding z linii FC3. Literówka w openHAB nie trafi więc w przypadkowy rejestr.
- Zapis czeka w kolejce (8 komend) i wychodzi przed najbliższym odczytem, najwyżej jeden slot magistrali później. Przy 10 ms przerwy to ok. 20 ms.
- Przy timeoucie albo błędzie UART zapis jest powtarzany, łącznie najwyżej 3 próby. Wyjątek od urządzenia (np. kod 2: niedozwolony adres) kończy zapis bez powtórek.
- Po udanym zapisie linia z tym rejestrem jest od razu odczytywana. Rejestr jest publikowany nawet bez zmiany wartości, więc openHAB dostaje stan potwierdzony przez urządzenie.
- Po nieudanym zapisie firmware publikuje ponownie bieżącą wartość. openHAB cofa wtedy stan, który założył po wysłaniu komendy (autoupdate).
- **Komendy nie mogą być retained.** Komenda zachowana na brokerze, którą broker odtwarza po (ponownej) subskrypcji, jest ignorowana z wpisem w logu. Inaczej przekaźnik przełączałby się po każdym zaniku zasilania. Uwaga: komenda opublikowana jako retained, gdy urządzenie jest połączone, dociera bez flagi retain i **zostaje wykonana**. Tak działa MQTT 3.1.1.
- Subskrypcja `<prefix>/+/+/+/set` z QoS 1, więc broker przechowuje komendy przy krótkich przerwach w połączeniu TCP.

**Log:**
```
[MQTT] Subscribed to commands: modbus/0219002a0001/+/+/+/set
[MB] Write slave 20 coil 0 = 1: OK
[MB] Write slave 110 holding 16 = 1: exception 2 (slave refused)
[MQTT] Command modbus/.../110/holding/25/set rejected: register not read by any slave= line
[MQTT] Ignoring retained command modbus/.../110/holding/25/set -- publish commands with retain off
[MB] 10 s: 50 polls/s (...), slots missed 0, writes ok 1 failed 0
```

**openHAB (Generic MQTT Thing) zamiast bindingu Modbus TCP.** Nazwy Itemów zostają, przepina się tylko kanały:
```
Thing mqtt:topic:f1_110 "MR-DI-4 110" (mqtt:broker:home) [
    availabilityTopic="modbus/0219002a0001/status", payloadAvailable="online", payloadNotAvailable="offline" ] {
  Channels:
    Type contact : di1    [ stateTopic="modbus/0219002a0001/110/holding/16", on="1", off="0" ]
    Type switch  : relay1 [ stateTopic="modbus/0219002a0001/20/coil/0",
                            commandTopic="modbus/0219002a0001/20/coil/0/set", on="1", off="0" ]
    Type number  : setp   [ stateTopic="modbus/0219002a0001/20/holding/100",
                            commandTopic="modbus/0219002a0001/20/holding/100/set" ]
}
```
Kanały MQTT w openHAB domyślnie publikują komendy z `retained=false`. Nie należy tego zmieniać.

**Test na płytce (HIL, 2026-12-11):**
- Subskrypcja działa.
- Komendy do rejestru spoza konfiguracji, do tabeli `input`, z wartością `abc` i z wartością `70000` są odrzucane bez wysyłania czegokolwiek na magistralę.
- Komenda retained odtworzona po restarcie jest ignorowana.
- Zapis FC6 do MR-DI-4 (slave 110, rejestr 16) urządzenie odrzuciło wyjątkiem 2. Ścieżka wyjątku działa.
- Odczyty bez zmian: 50 zapytań/s, 0 pominiętych.
- **Nie sprawdzone na sprzęcie:** udany zapis z odczytem potwierdzającym. Potrzebne jest urządzenie z wyjściami (np. moduł przekaźników).

## 5f. Typy wartości: int16 i liczby 32-bit (2026-12-11)

Liczniki MR-RO-4 (liczba włączeń, czas włączenia) to liczby 32-bit zapisane w dwóch rejestrach. 7. pole linii `slave=` mówi, jak publikować rejestry tej linii. Nazwy typów są takie jak w bindingu Modbus openHAB, więc można je przepisać z `readValueType`:

| Typ | Rejestrów na wartość | Kolejność słów | Payload |
|---|---|---|---|
| `uint16` (domyślny) | 1 | — | 0…65535 |
| `int16` | 1 | — | −32768…32767 |
| `uint32` / `int32` | 2 | starsze słowo w pierwszym rejestrze | 0…4294967295 / ze znakiem |
| `uint32_swap` / `int32_swap` | 2 | młodsze słowo w pierwszym rejestrze | jw. |
| `float32` / `float32_swap` (od 2026-12-14) | 2 | starsze / młodsze słowo w pierwszym rejestrze | do 3 miejsc po przecinku bez końcowych zer (`21.5`, `-0.125`); od 1e9 w górę i poniżej 0,001 notacja wykładnicza (`1.235e12`); `nan`, `inf`, `-inf` |

- Typy działają tylko dla FC3/FC4. Cewki i wejścia dyskretne są bitami.
- Dla typów 32-bit liczba rejestrów musi być parzysta. Każda wartość ma jeden temat, nazwany numerem jej pierwszego rejestru.
- Strefa nieczułości dla typów 32-bit jest liczona na całej wartości 32-bit. Zmiana dowolnego z dwóch słów wysyła wartość ponownie.
- Dla `float32` strefa nieczułości jest w jednostkach wartości i może być ułamkiem, np. `slave=30,4,0,4,0.5,,float32`. Firmware trzyma ją z dokładnością ok. 3 cyfr znaczących (bfloat16). Zmiana na NaN albo z NaN jest zawsze publikowana.
- Rejestrów czytanych tylko jako część wartości 32-bit nie da się zapisać: komenda `/set` jest odrzucana z komunikatem „register is part of a 32-bit value”. Rejestr czytany też przez linię 16-bit da się zapisać.

Przykład dla jednego przekaźnika MR-RO-4 (stan w rejestrze 16, liczniki w 18–23):

```
slave=101,3,16,1,,2s                 # stan przekaźnika: zapisywalny, odczyt co 2 s
slave=101,3,18,6,,30s,int32_swap     # liczniki -> .../101/holding/18, 20, 22
```

**Pamięć:** po zmianie RAM 37,2 KB / 40 KB (90,8 %), CCMRAM 7,9 KB / 8 KB (96,6 %). Bufor pliku konfiguracyjnego (2 KB) jest w CCM. Sterta FreeRTOS ma po starcie ok. 1,1 KB wolnego (najmniej 928 B), więc nie mogła pożyczyć tego bufora.

**Testy:**
- Host: 11 nowych przypadków (limit linii, typy, za długa linia, kolejność słów, znak, strefa nieczułości 32-bit, blokada zapisu). Wszystkie przechodzą.
- HIL boot + soak 1 min z dotychczasowym konfigiem (5 linii): 3000/3000 odczytów OK, 0 restartów.
- HIL z konfigiem testowym `tools/hil/configs/hil-48-lines-all-types.cfg`: 48 linii, wszystkie typy, same odczyty z MR-DI-4 110–114. Po wgraniu na serwer z końcami linii CRLF plik ma 2000 B, czyli blisko limitu 2048 B. W docelowych konfigach komentarze trzeba pisać krótko.
  - Pierwszy przebieg: 3346/3346 odczytów OK, ale **15 pominiętych slotów co 10 s**, choć magistrala była zajęta w ok. 50%. Przyczyna: 43 linie z odstępem 10 s były na termin w tej samej chwili. Ich seria (ok. 730 ms) wstrzymywała linie wejść 200 ms.
  - Poprawka w `poll_sched.c`: linie z tym samym odstępem są przy starcie rozkładane równo w ramach odstępu, najdłużej w ciągu 10 s (SCHED_SPREAD_MAX). Stały rytm odpytywania utrzymuje potem te przesunięcia.
  - Po poprawce: boot + soak 2 min PASS 16/16, 29 zapytań/s, 3518/3518 OK, 0 pominiętych slotów, 0 restartów.
  - Wszystkie wejścia MR-DI-4 miały wartość 0, więc na sprzęcie nie widać różnicy między typami. Formatowanie typów sprawdzają testy hosta.

## 5g. Pierwsza produkcyjna magistrala: cewki FC1 i ciche urządzenia (2026-12-12)

Płytka zastąpiła bramkę Modbus TCP na magistrali z 9 modułami: 2× MR-DI-4, 5× MR-RO-4, 2× SDM-16RO. Konfig ma 46 linii przy 115200 8N1. Wyszły dwa problemy, których nie pokazała magistrala testowa.

**1. Linia FC1/FC2 z wieloma cewkami publikowała cały bajt pod pierwszą cewką.**
- Objaw: `modbus_processReply` (jak biblioteka ModbusMaster) pakuje cewki po 16 w jeden rejestr, a telemetria i zapisy traktują każdą wartość jako jedną cewkę. Linia `slave=102,1,824,8` po włączeniu cewki 828 publikowała `102/coil/824 = 16`, a `828` zostawało 0. Odczyt zwrotny zapisu nie potwierdzał więc stanu.
- Linie z `count=1` działały, bo bit 0 to po prostu 0/1.
- Poprawka: `modbus_unpackBits()` w `Modbus.c`. `ModbusTask.c` rozpakowuje odpowiedź FC1/FC2 na jedną wartość 0/1 na cewkę przed `telem_update`.
- Testy: `fc01_eight_coils_unpacked_one_per_value` (dokładnie ta ramka z magistrali) i `unpack_bits_across_words`.
- Na płytce: zapis `102/coil/828/set` 1, a potem 0. Zapis OK, stan `828 = 1` wrócił po 246 ms, `0` po 91 ms.

**2. Moduł, który nie odpowiada, zajmował magistralę.**
- Objaw: dwa MR-RO-4 nie odpowiadały wcale (0 B). Każde zapytanie czekało pełny timeout, ok. 104 ms przy `modbus_timeout_ms=100`. 16 linii zajmowało ok. 40% czasu magistrali. Wynik: 40–47 timeoutów i 73–93 pominięte sloty na 10 s oraz komunikat „Bus overloaded”.
- Poprawka w `poll_sched`:
  - `sched_result()` liczy kolejne zapytania bez żadnego bajtu odpowiedzi.
  - Po `SCHED_SILENT_AFTER` = 3 takich zapytaniach linia jest odpytywana nie częściej niż co `SCHED_SILENT_RETRY` = 10 s. Linie, które i tak mają dłuższy odstęp, zostają przy swoim.
  - Pierwsza odpowiedź przywraca normalny odstęp. Wyjątek, szum albo urwana ramka liczą się jako odpowiedź, bo urządzenie wtedy żyje.
  - UART pokazuje `[MB] Slave N fcF reg R silent (3 polls without a reply)`. Raport co 10 s ma pole `silent lines N`.
- Testy: `dead_slaves_back_off_and_free_the_bus` (dokładnie ten układ 46 linii), `answer_restores_the_period`, `silent_reported_once_and_any_reply_counts`.
- Na płytce z tym samym konfigiem (`modbus_timeout_ms=100`): 8–16 timeoutów i 14–20 pominiętych slotów na 10 s, `silent lines 16`.

**Wniosek dla konfigów:** zapytanie do martwego urządzenia musi trwać krócej niż najkrótszy odstęp odpytywania. Inaczej szybkie linie tracą slot przy każdej takiej próbie. Przy liniach co 100 ms trzeba więc dać `modbus_timeout_ms=50`. Moduły F&F i Aspar odpowiadają w kilka ms: całe zapytanie trwa ok. 17 ms razem z 10 ms przerwy. Symulacja z martwymi modułami i timeoutem 50 ms daje 0 pominiętych slotów. Na płytce (46 linii, timeout 50 ms, jeden moduł martwy): martwe zapytanie trwa 53–54 ms, 4–8 timeoutów na 10 s, 0 pominiętych slotów po pierwszych 10 s (2 w pierwszych 10 s, zanim linie przeszły w tryb rzadkiego odpytywania), 30–33 zapytania/s.

Build: FLASH 162 116 B (61.8%), RAM 37 232 B (90.9%), CCMRAM 7 912 B.

## 5h. Narzędzia administratora przez MQTT i build -Os (2026-12-12)

**Nowe funkcje** (`diag.c`, `logbuf.c`, testy `test_diag.c`, `test_logbuf.c`):

| Temat | Treść | Działanie |
|---|---|---|
| `<prefix>/cmd/read` | `slave,fc,adres[,liczba]`, fc 1–4 | odczyt dowolnego rejestru, także spoza konfigu; do 16 rejestrów albo 64 cewek |
| `<prefix>/cmd/write` | `slave,fc,adres,wartość`, fc 5 (cewka 0/1) albo 6 (rejestr 0–65535 lub −32768..−1) | zapis dowolnego rejestru, także spoza konfigu (np. ustawienie adresu i prędkości nowego modułu); jedna próba bez powtórzeń; odpowiedź na `reply/write` (`ok`, `exception` z kodem, `timeout`, `bad request`) |
| `<prefix>/reply/read` | JSON | `{"req":"103,3,16,4","result":"ok","values":[0,0,0,0],"ms":7}`; inne wyniki: `timeout` (z liczbą bajtów), `exception` (z kodem), `bad request` (z opisem) |
| `<prefix>/cmd/reboot` | dokładnie `reboot` | publikuje `offline`, restart, ponowne pobranie konfigu z TFTP |
| `<prefix>/log` | linie logu | kopia wyjścia UART z czasem od startu `[s.ms]`, QoS 0; **tylko z `mqtt_log=1`** (od 12.12 domyślnie wyłączone, zob. niżej) |

- **Polecenia bez retain:** polecenie odtworzone przez broker z retain jest ignorowane.
- **Odczyty pojedynczo:** naraz tylko jeden; drugi, wysłany przed odpowiedzią na pierwszy, jest odrzucany i zapisany w logu.
- **Kolejność na magistrali:** odczyt idzie po zapisach i przed kolejnym zaplanowanym odczytem; nie zmienia telemetrii ani statystyk.
- **Bufor logu (1 KB RAM):** gdy jest pełny, linie przepadają w całości, a później pojawia się linia z liczbą utraconych bajtów.

**Log przez syslog (domyślnie, decyzja z 2026-12-12).** MQTT ma obsługiwać telemetrię i polecenia, więc kopia logu na MQTT jest tylko na żądanie (`mqtt_log=1`). Domyślnie log idzie po UDP do sysloga (`netlog.c`, testy `test_netlog.c`).

- **Ramka:** RFC 5424, jedna linia na datagram, facility local0.
  - Severity: warning dla linii o błędach (`fail`, `error`, `(n in a row)`, `overloaded`, `silent (`, `lost`, `rejected`, `dropped`, `halting`), dla pozostałych info. Linia statystyk `[MB] Stats <n> s:` jest zawsze info. Jej okres ustawia `stats_interval_s` (10–3600 s, domyślnie 60; wcześniej było na sztywno 10 s). Liczniki ramek `[ETH] t=… RX#/TX#` zostają na UART i nie idą do sysloga.
  - HOSTNAME to `stm32-<MAC>`, APP-NAME to `modbus-gw`.
  - Urządzenie nie zna czasu, więc TIMESTAMP to `-` i czas nadaje serwer. W treści zostaje czas od startu.
- **Adres serwera, w tej kolejności:**
  1. `syslog_server=<ip>[:port]` w konfigu (port domyślnie 514);
  2. **opcja DHCP 7 (Log Server)**: lwIP prosi o nią w liście parametrów, a pierwszy adres jest używany;
  3. brak: log tylko na UART.
- **Wyłączenie:** `syslog_server=off` wyłącza syslog nawet wtedy, gdy DHCP podaje serwer.
- **Brak sysloga i MQTT:** bufor logu jest wtedy wyłączony i nie zajmuje cykli.
- **Niezależność od MQTT:** syslog nie czeka na połączenie z brokerem. Jeśli MQTT chwilowo nie przyjmie fragmentu logu, ten fragment idzie tylko do sysloga.
- **Log startu (poprawka 2026-12-12 wieczorem).** Wcześniej z pierwszych ok. 4 KB logu do sysloga docierała jedna linia i `[LOG] … bytes lost`. Były dwie przyczyny:
  1. **Wysyłka przed odpowiedzią ARP.** lwIP trzyma jeden pakiet na niepełny wpis ARP, więc z całej paczki zostawała ostatnia linia. To samo działo się po każdym wygaśnięciu wpisu ARP. Teraz linie czekają w buforze, aż adres MAC serwera (albo bramy) będzie znany. Zapytanie ARP idzie najwyżej raz na sekundę.
  2. **Za późny start sysloga.** Ruszał dopiero po konfigu, a w czasie pobierania konfigu nikt nie opróżniał bufora. Teraz syslog startuje zaraz po DHCP, jeśli jest opcja 7, a konfig może go potem przestawić albo wyłączyć. Dodatkowo timer lwIP opróżnia bufor co 50 ms.
  - Wynik na płytce 2 (porównanie UART z przechwyconym ruchem UDP 514): wszystkie linie startu docierają, łącznie z `[BOOT] RST`, `[BOOT] Firmware` i `[CFG] Loaded`.
  - Przy bardzo długim czekaniu na DHCP (moduł 1 czekał 40 s) linie `DHCP wait` mogą nadal przepełnić 1 KB. Wtedy giną właśnie one, a reszta startu dochodzi.

**Odbiór na serwerze: syslog-ng w kontenerze na 192.0.2.20** (UDP 514). Oba konfigi (F1 i moduł paneli) mają `syslog_server=192.0.2.20`. Docelowo można zamiast tego ustawić w DHCP (Unifi) opcję 7 na ten adres, a wtedy urządzenia nie potrzebują wpisu w konfigu.

Przykładowa konfiguracja, plik na urządzenie i dzień:

```
source s_modbus_gw { network(transport("udp") port(514) flags(syslog-protocol) keep-hostname(yes)); };
filter f_modbus_gw { program("modbus-gw"); };
destination d_modbus_gw {
  file("/var/log/modbus-gw/${HOST}/${YEAR}-${MONTH}-${DAY}.log"
       template("${ISODATE} ${LEVEL} ${MSG}\n") create-dirs(yes) dir-perm(0750) perm(0640));
};
log { source(s_modbus_gw); filter(f_modbus_gw); destination(d_modbus_gw); };
```

- **Port 514 już zajęty:** jeśli kontener ma już źródło na UDP 514, nie dodajemy drugiego. Wystarczą filtr, destination i `log` z istniejącym źródłem. Źródło musi rozumieć RFC 5424: `flags(syslog-protocol)` albo `default-network-drivers()`.
- **Nazwa hosta:** `keep-hostname(yes)` zostawia nazwę `stm32-<MAC>` z ramki zamiast adresu IP nadawcy.
- **Przechowywanie:** syslog-ng nie rotuje plików, więc stare dni usuwa np. dzienny `find /var/log/modbus-gw -name '*.log' -mtime +90 -delete`.
- **Dostęp:** w logach są stany czujek obecności, więc katalog powinien być dostępny tylko dla administratora.
- **Test łączności (2026-12-12), wynik:** z laptopa wysłane dwie ramki w formacie urządzenia. Obie dotarły w tej samej sekundzie.
  - syslog-ng rozpoznał format (`MSGFORMAT=rfc5424`, `PROGRAM=modbus-gw`), a treść z czasem od startu jest cała.
  - Kontener nie ma `keep-hostname(yes)`, więc pliki są nazwane od nadawcy (`<host>-messages.log`, `<host>-messages-kv.log`).
  - Obie linie miały ten sam znacznik czasu i zapisały się w odwrotnej kolejności. W UDP to możliwe, a o kolejności i tak rozstrzyga czas od startu na początku linii.
  - Poziomu (severity) nie ma w obecnych szablonach. Żeby go widzieć, trzeba dodać `${LEVEL}` do szablonu.
- **Konfiguracja wdrożona tego samego dnia:**
  - istniejące źródło `s_network_udp` dostało `keep-hostname(yes)`;
  - dodane `f_modbus_gw`, `d_modbus_gw` i `log` z `flags(final)`, umieszczony przed ogólnym `log`;
  - kasowanie starszych niż 90 dni: cron na hoście, `/iotedgestorage/syslog-ng/log/modbus-gw`.
- **Ponowny test 17:07:** w pliku `modbus-gw/stm32-TEST000000/2026-12-12.log` jest `<ISO czas> info|warning <treść>`, a poziomy się zgadzają.

**Poprawka sterownika Ethernet (2026-12-12).** Przy każdym starcie, zaraz po połączeniu z MQTT, w logu pojawiało się `Assertion "pbuf_free: p->ref > 0"`. Widać je w logach HIL od 11.12.
- Przyczyna: `low_level_output` scalał łańcuch pbufów przez `pbuf_coalesce`, a ta funkcja zwalnia oryginał. Oryginał należy jednak do wywołującego: TCP trzyma segment do retransmisji.
- Skutek: segment był zwalniany o raz za dużo, a jego pamięć wracała do puli, choć TCP nadal jej używał.
- Poprawka: teraz łańcuch jest kopiowany przez `pbuf_clone`, a oryginał zostaje nietknięty.
- Sprawdzenie na F1 (-Os): 3 starty bez asercji, magistrala 30 odpytań/s, test poleceń admin 15/15. Jedyny FAIL to test logu na MQTT, który jest teraz domyślnie wyłączony.

**MR-DI-4 potrzebują przerwy ≥ 10 ms (płytka 2, 2026-12-12).** Przy `modbus_poll_delay_ms=5` około 18% zapytań do MR-DI-4 zostawało bez odpowiedzi (0 bajtów, bez błędów UART), za każdym razem przy zapytaniu wysłanym 5 ms po poprzedniej odpowiedzi.
- Skutek: 228 pominiętych slotów na minutę, a moduły na przemian wypadały do odczytu co 10 s i wracały.
- Przy 10 ms: 2 × 60 s po 3000 odpowiedzi, 0 timeoutów, 0 pominiętych slotów, 50 odpytań/s.
- Przy okazji pierwszy test `cmd/reboot` na sprzęcie: płytka zrestartowała się, pobrała konfig na nowo i wróciła.

**Optymalizacja** (ten sam kod, flash = text + data):

| | -O0 (Debug) | -Og | -O1 | -O2 | -Os |
|---|---|---|---|---|---|
| Flash | 168,8 KB | 118,7 KB | 116,5 KB | 118,8 KB | **103,9 KB** |

- **RAM bez zmian:** 39,1 KB statycznie (95,4%).
- **Stos zadania Modbus:** największa ramka 440 B przy -O0, 344 B przy -Os.
- **Przegląd kodu pod kątem -Os:**
  - flagi współdzielone z przerwaniami są `volatile`;
  - brak opóźnień robionych pustą pętlą;
  - odstępy RS-485 liczy sprzęt (DE w USART) albo licznik DWT, więc nie zależą od szybkości kodu.
- **Build -Os:** kopia makefile z `Debug` z `-Os` w katalogu `ModbusMasterWithEthernet/BuildOs`, tymczasowo, przed zmianą konfiguracji CubeIDE.

**F1 na -Os** (wgrane 2026-12-12):
- **Praca magistrali:** jak przy -O0. 30 zapytań/s, timeouty tylko od 108 (4–8 na 10 s, nadal milczy), 0 pominiętych slotów po pierwszych 10 s, 0 błędów UART.
- **Test funkcji** (`f1_admin.py`, tylko odczyty): wszystkie punkty PASS.
  - Odczyty 101–106 są zgodne z telemetrią i trwają 1–8 ms na magistrali, a 56–250 ms w obie strony przez MQTT.
  - Nieobecny slave daje timeout po 53 ms, a nieistniejący rejestr wyjątek 2.
  - Działa odrzucanie błędnych, nakładających się i nieznanych poleceń.
- **Do sprawdzenia:** restart przez MQTT nie był jeszcze testowany na sprzęcie (`f1_admin.py --reboot`).

## 5i. Aktualizacja firmware przez sieć (2026-12-12)

**Podział flash (`Core/Inc/fw_image.h`, strona 2 KB):**

| Adres | Rozmiar | Zawartość |
|---|---|---|
| 0x08000000 | 4 KB | bootloader (`bootloader/boot.c`, 1,8 KB): kopiuje pobrany obraz i uruchamia aplikację |
| 0x08001000 | 124 KB | slot A: działająca aplikacja (linker `STM32F303CCTX_FLASH.ld`, `VECT_TAB_OFFSET 0x1000`) |
| 0x08020000 | 124 KB | slot B: pierwsza strona to nagłówek, potem obraz do 122 KB |
| 0x0803F000 | 4 KB | wolne |

**Build:**
- Aplikacja mieści się tylko w `-Os`, więc `.cproject` ma teraz `-Os` także w konfiguracji Debug. `build.ps1` poprawia starsze makefile'e z `-O0`.
- Build tworzy obok ELF-a pliki `.bin` i `.fw`. Plik `.fw` robi `tools/mkfw.py`: 64 B nagłówka (magic, długość, CRC32 obrazu, wersja z `git describe`, CRC nagłówka) i obraz.
- `mkfw.py` odrzuca obraz zlinkowany pod 0x08000000. Urządzenie też.
- Bootloader buduje `tools/build-boot.ps1` do `bootloader/build/boot.elf`.

**Pierwsze wgranie przez ST-LINK** (raz na płytkę; potem wystarczy sieć):
```
STM32_Programmer_CLI -c port=SWD mode=UR -e all -w bootloader\build\boot.elf -v -w ModbusMasterWithEthernet\Debug\ModbusMasterWithEthernet.elf -v -rst
```
- **Uwaga:** płytka ze starym układem (aplikacja od 0x08000000, bez bootloadera) nie zaktualizuje się przez sieć. Tak jest dziś z modułem 1 na F1. Trzeba ją raz wgrać tym poleceniem.
- Sam ELF aplikacji, wgrany przez ST-LINK albo z CubeIDE, nie rusza bootloadera. CubeIDE trzeba tylko pilnować, żeby nie robiło mass erase. Jeśli zrobi, płytka zostaje bez bootloadera i wtedy trzeba wgrać go ponownie.

**Aktualizacja:**
1. Wrzuć `<nazwa>.fw` na serwer TFTP, ten sam, z którego urządzenie bierze konfig.
2. Wyślij `mosquitto_pub -t <prefix>/cmd/update -m <nazwa>.fw`. Nazwa: litery, cyfry, `.`, `_`, `-`, końcówka `.fw`, najwyżej 47 znaków.
3. Odpowiedź przychodzi na `<prefix>/reply/update`, np. `{"file":"…","result":"ok","version":"…","bytes":…,"ms":…}` albo `"result":"error"` z powodem. Możliwe powody to brak pliku na serwerze TFTP, błąd CRC i obraz zlinkowany pod zły adres.
4. Po `ok` urządzenie zgłasza status `offline` i się restartuje. Bootloader instaluje obraz w ok. 6 s, z miganiem zielonej diody.
5. Po starcie w logu jest linia `[BOOT] Firmware: <wersja>`. Wersja `not from an update (ST-LINK)` oznacza obraz wgrany inaczej niż przez aktualizację.

**Bezpieczeństwo działania:**
- **Pobieranie:** nagłówek jest sprawdzany, zanim cokolwiek zostanie skasowane. Wektory sprawdzane są po pierwszych 8 bajtach obrazu, CRC po zapisie, z odczytu flash.
- **Nagłówek w slocie B** zapisywany jest na końcu, a magic na samym końcu. Przerwane pobieranie nie zostawia więc niczego do instalacji i działa stara wersja.
- **Bootloader** sprawdza CRC slotu B jeszcze raz, kopiuje, sprawdza CRC slotu A i dopiero wtedy oznacza nagłówek jako zainstalowany. Reset w trakcie powtarza kopiowanie.
- **SP706** jest karmiony między krokami. W bootloaderze nie ma przerwań, sieci ani zmiennych w RAM.
- **Testy hosta** (`test_fw_image.c`): symulowany flash z regułami STM32F3, w tym zaniki zasilania w każdym momencie pobierania (co 13 operacji) i kopiowania (co 97 operacji), uszkodzone, ucięte i źle zlinkowane pliki oraz zużyty slot A. Opcjonalnie `test_fw_image <plik.fw>` sprawdza prawdziwy plik.

**Sprawdzenie na płytce 2 (2026-12-12):**
- Bootloader i aplikacja z nowego adresu wystartowały: MQTT działa, panele odpytywane.
- Obraz wpisany do slotu B przez ST-LINK został zainstalowany przy starcie, a wersja się zmieniła.
- Reset po 2,5 s instalacji: przy następnym starcie instalacja zaczęła się od nowa i zakończyła poprawnie.
- `cmd/update` ze złą nazwą zwraca `bad request`, a brakujący plik zwraca błąd TFTP. Płytka pracuje dalej, odczyty działają.
- **Pełna aktualizacja przez sieć** (`cmd/update modbus-gw-ota-test-2.fw` z serwera TFTP .194):
  - pobranie i sprawdzenie 110 KB w 3,9 s, odpowiedź `ok` z wersją;
  - instalacja przez bootloader w 6,1 s, a po ok. 19 s od polecenia status `online` i wersja `ota-test-2`;
  - przerwa w odpytywaniu ok. 14 s: 1 s na pożegnanie, 6 s instalacji i 6,4 s startu, w tym 3 s autonegocjacji Ethernetu i DHCP.
- **Log aktualizacji w syslogu.** Linie aplikacji sprzed restartu (`[FW] Update …`, `[TFTP] Fetched …`) i cały start po instalacji docierają do sysloga. Sam bootloader nie ma sieci, więc jego linie (`Installing update …`) są tylko na UART. Zostawia jednak wynik w rejestrze zapasowym RTC (BKP0R, przeżywa reset, nie przeżywa zaniku zasilania). Nowa aplikacja zapisuje go do logu jako `[BOOT] Bootloader installed the update from slot B` albo jako komunikat o odrzuconym lub nieudanym obrazie, a potem rejestr czyści. Sprawdzone na płytce 2: linia jest w syslogu tylko po instalacji, po zwykłym resecie jej nie ma.
- **Odpytywanie w czasie pobierania** trwa, ale kasowanie stron flash wstrzymuje procesor na dziesiątki ms. Na płytce 2 w ciągu 4 s pobierania było 6 błędów UART i 1 timeout przy 200 odpytaniach. Zapisy wyjść w tym oknie mogą wymagać ponowienia. Jeśli to będzie przeszkadzać, można wstrzymywać Modbus na czas pobierania.

**Ograniczenia:**
- Brak podpisu obrazu (roadmapa, cel 1).
- Brak powrotu do poprzedniej wersji.
- `system_stm32f3xx.c` i skrypt linkera mają zmiany poza blokami USER CODE. Regeneracja projektu w CubeMX może je nadpisać i wtedy aplikacja przestanie startować za bootloaderem. Po każdej regeneracji trzeba sprawdzić `VECT_TAB_OFFSET` i `ORIGIN` w skrypcie linkera.

## 6. Ryzyka

- **RAM**: 39 KB z 40 KB. Dodanie logów lub buforów do testów może przepełnić pamięć, dlatego logi testowe tylko w buildzie `Debug`.
- **Wspólny USART2**: log debug i RS-485 na tym samym peripheralu (reinit w `main.c`). Modbus jest już na USART1, ale warto to potwierdzić na schemacie.
- **Uprawnienia Windows**: serwer DHCP (port 67), Npcap i wyłączanie adaptera wymagają admina, więc trzeba je skonfigurować jednorazowo.
