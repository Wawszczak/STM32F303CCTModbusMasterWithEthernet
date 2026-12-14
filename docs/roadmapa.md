# Roadmapa: od działającej bramki do produktu

Stan na 2026-12-12: pierwsza produkcyjna magistrala (9 modułów, 46 linii) działa przez MQTT. Wszystko na niej da się zmienić bez zmiany firmware: magistralę, odstępy, typy wartości i zapisy ustawia konfig z TFTP. Szczegóły są w [automatyzacja-build-test.md](automatyzacja-build-test.md), sekcje 5b–5g.

Urządzenie wraca do szafy z automatyką. Od tej chwili każdy dostęp przez ST-LINK albo UART oznacza wizytę przy szafie. Stąd poniższe cele.

## Ograniczenia, które kształtują każdy cel

- **Flash 256 KB, firmware 169 KB przy -O0, 104 KB przy -Os.** Przy -Os dwie kopie aplikacji się mieszczą (zob. cel 1). Strona flash ma 2 KB.
- **RAM 40 KB, zajęte 95.4% (po dodaniu logu i diagnostyki). CCM 8 KB, zajęte 96.6% (bez DMA).** Każda nowa funkcja potrzebuje bilansu RAM przed implementacją. TLS (mbedTLS: kilkadziesiąt KB RAM) jest na tym procesorze praktycznie nierealne.
- **Watchdog SP706: PB5 trzeba przełączać co mniej niż 1.5 s** także w bootloaderze, podczas kasowania i zapisu flash.
- **Broker MQTT i TFTP są dziś bez uwierzytelniania.** Każdy w sieci IoT może wysłać polecenie. To akceptowalne w domu, ale nie w produkcie. Przy zdalnym wgrywaniu firmware to już realne ryzyko.
- **Konfiguracja tylko z pliku TFTP, nic nie jest wpisane na stałe w firmware.**

## Cel 1: zdalne wgrywanie firmware

**Stan 2026-12-12: zrobione** (szczegóły w `docs/automatyzacja-build-test.md`, sekcja 5i). Zrealizowany jest inny wariant niż pierwotnie proponowany bootloader z własnym stosem sieciowym. Przejście na `-Os` zmniejszyło aplikację do ok. 110 KB, więc zmieściło się pobieranie do zapasowej połowy flash:

- 4 KB bootloadera bez sieci, który tylko kopiuje i uruchamia;
- 124 KB na działającą aplikację (slot A);
- 124 KB na pobrany obraz (slot B).

**Przebieg aktualizacji:**
1. Polecenie `<prefix>/cmd/update <plik>.fw`.
2. Aplikacja pobiera plik przez TFTP do slotu B i sprawdza go. Odpytywanie w tym czasie trwa dalej.
3. Restart. Bootloader kopiuje obraz do slotu A, sprawdza CRC i uruchamia nową wersję. Przerwa w odpytywaniu trwa ok. 6 s instalacji plus zwykły start.
4. Zanik zasilania w dowolnym momencie powtarza kopiowanie przy następnym starcie. Uszkodzony obraz nigdy nie jest kopiowany.

**Co jest odłożone:**
- **Podpis obrazu (Ed25519).** Na razie wystarcza CRC. Do zrobienia przed produktem: każdy, kto może publikować na brokerze i ma plik na serwerze TFTP, może wgrać firmware.
- **Powrót do poprzedniej wersji.** Kopiowanie nadpisuje slot A. Jeśli nowa wersja nie wstaje, ratunkiem jest ST-LINK. Pomogłaby zamiana slotów zamiast kopiowania, z potwierdzeniem przez aplikację.
- **Aktualizacja samego bootloadera.** Na razie tylko przez ST-LINK.
- **Rezerwa flash.** Zostało ok. 12 KB do limitu 122 KB obrazu. Większe funkcje będą wymagały odchudzenia albo zmiany podziału flash.

## Cel 2: dowolne zapytanie do dowolnego slave'a (diagnostyka)

**Stan 2026-12-12: odczyty (FC1–4) zrobione** jako `<prefix>/cmd/read` → `<prefix>/reply/read` (opis w [automatyzacja-build-test.md](automatyzacja-build-test.md), sekcja 5h). Zostały zapisy poza konfigiem i skan adresów.

Do uruchamiania magistrali, szukania usterek (np. moduł 108, który nie odpowiada) i testów nowych urządzeń przed wpisaniem ich do konfigu.

**Propozycja:**
- **Zapytanie:** `<prefix>/diag/req`, np. `108,3,16,4` (id, funkcja, rejestr, liczba).
- **Odpowiedź:** `<prefix>/diag/resp` z wartościami albo z wyjątkiem lub timeoutem, plus czasem odpowiedzi. Bez retain.
- **Kolejność na magistrali:** zapytanie czeka w kolejce tak jak zapisy i wchodzi między zwykłe odczyty, więc nie zaburza harmonogramu.
- **Odczyty (FC1–4):** zawsze dozwolone.
- **Zapisy (FC5/6/15/16) poza skonfigurowanymi rejestrami:** tylko gdy konfig ma np. `diag_write=1`. Domyślnie są wyłączone, bo obecna zasada „zapis tylko do skonfigurowanego rejestru” chroni przed literówką w openHAB.
- **Skan adresów 1–247:** krótki timeout i wynik w postaci listy adresów, które odpowiedziały. Przydaje się przy uruchamianiu nowej magistrali.
- **Limit częstotliwości:** żeby diagnostyka nie zablokowała magistrali.

## Cel 3: zdalny dostęp administratora (logi, stan, konfiguracja)

openHAB jest dla domowników. Administrator potrzebuje osobnego narzędzia.

**Stan 2026-12-12: zrobione: syslog (domyślny; serwer z konfigu albo z DHCP opcja 7), `<prefix>/log` (opcjonalnie, `mqtt_log=1`) i `<prefix>/cmd/reboot`** (sekcja 5h). Zostały statystyki.

**Po stronie urządzenia:**
- **Logi przez sieć:** syslog po UDP (RFC 5424, nie zależy od brokera), opcjonalnie też `<prefix>/log`. Potrzebny filtr poziomu i mały bufor kołowy. Dziś logi są tylko na UART.
- **Statystyki co 10–60 s w `<prefix>/stats`:**
  - zapytania/s, timeouty na slave, ciche linie, pominięte sloty;
  - wolny heap, czas pracy, przyczyna ostatniego resetu;
  - wersja firmware, IP, nazwa pliku konfigu.
- **Polecenia administracyjne:** restart (`<prefix>/cmd/reboot`) i ponowne wczytanie konfigu bez restartu.

**Program administracyjny** (osobny od openHAB, np. na tym samym serwerze co TFTP):
- **Inwentarz urządzeń:** po MAC, z informacją o tym, czy są online, wersją firmware, magistralą i statystykami.
- **Logi na żywo i ich historia.**
- **Edytor konfigu:**
  - sprawdzanie tym samym parserem co firmware (`config_parser.c` skompilowany jako narzędzie hosta, prototyp już był użyty przy F1);
  - symulacja obciążenia magistrali (harmonogram `poll_sched.c`);
  - zapis na TFTP i restart urządzenia.
- **Historia zmian konfiguracji:** katalog pod kontrolą wersji, z możliwością wycofania.
- **Generator plików openHAB** (rzeczy MQTT i przepięcie elementów) z konfigu urządzenia, czyli uogólniony skrypt użyty przy F1.
- **Wdrażanie firmware:** jedno urządzenie naraz, z potwierdzeniem, że wróciło online (cel 1).
- **Interfejs diagnostyki** z celu 2.
- **Dostęp tylko dla administratora** (uwierzytelnianie). Bez danych osobowych.

## Cel 4: gotowy produkt

- **Wydanie open source:**
  - licencja (`LICENSE`);
  - usunięcie domowych wartości domyślnych, np. `DEFAULT_TFTP_SERVER_IP`;
  - bez dokumentacji producentów w repozytorium.
- **Bezpieczeństwo:**
  - użytkownik i hasło MQTT w konfigu (dziś broker jest bez uwierzytelniania);
  - uwaga: plik TFTP przechowuje je otwartym tekstem;
  - podpisany firmware;
  - zapisy diagnostyczne domyślnie wyłączone.
- **Wersjonowanie i dystrybucja:**
  - numer wersji w firmware;
  - build i testy hosta w CI;
  - wydania z gotowym obrazem dla bootloadera.
- **Dokumentacja użytkownika:**
  - montaż, okablowanie RS-485 i terminacja;
  - opis wszystkich kluczy konfigu;
  - przykłady dla openHAB i Home Assistant.
- **Sprzęt:**
  - opis rewizji płytki i obudowy (szyna DIN);
  - zasilanie;
  - dostęp do SWD bez demontażu, jako ostateczność.

## Proponowana kolejność

1. **Cel 2 (diagnostyka) oraz restart i statystyki z celu 3.** Najmniej RAM i flash, od razu pomaga przy module 108. Daje też wgląd w urządzenie bez UART.
2. **Logi przez sieć (syslog).**
3. **Cel 1 (bootloader).** Największa zmiana, wymaga przesunięcia aplikacji i jednego wgrania przez ST-LINK, najlepiej jeszcze przed zamknięciem szafy albo przy najbliższej okazji.
4. **Program administracyjny,** budowany stopniowo na tym, co udostępnią punkty 1–3.
5. **Elementy produktowe z celu 4,** w miarę postępu.

Do czasu bootloadera każda aktualizacja firmware wymaga podejścia do szafy z ST-LINK. Dobrze więc zostawić złącze SWD dostępne.

## Firmware: backlog poprawek bramki (stan 2026-12-13)

Punkt wyjścia: build 16d861e, flash 111,5 KB z 124 KB slotu (ok. 12 KB wolne do limitu 122 KB obrazu), RAM 98,5% z 40 KB (ok. 600 B wolne), CCM 96,6%. Każdy punkt robimy osobno, z testami hosta, czystym buildem i sprawdzeniem na płytce 2. Koszty poniżej to szacunki przed implementacją.

**Kolejność:**

1. **Wyścig LWT przy wspólnym prefiksie.** Planujemy prefiks z nazwą linii (`mqtt_topic_prefix=modbus/F2`) zamiast MAC. Po podmianie urządzenia LWT „offline” starej płytki przychodzi ok. 90 s później (1,5 × keepalive) i nadpisuje „online” nowej.
   - Poprawka: subskrybujemy własny `<prefix>/status`. Gdy przyjdzie „offline”, a jesteśmy połączeni, od razu publikujemy „online” (retained).
   - Nie reagujemy na własne „offline” wysyłane przed restartem (`cmd/reboot`, `cmd/update`).
   - Koszt: flash ok. 0,3 KB, RAM ok. 0 B (temat `gStatusTopic` już jest), jedno dodatkowe miejsce na subskrypcję.
   - **Stan 2026-12-14: zrobione razem z punktem 2,** testy hosta i build gotowe, czeka na sprawdzenie na płytce 2 (`tools\hil.ps1 run boot lwt`). Punkty 1 i 2 razem: flash +816 B, RAM +16 B. Poprawka obejmuje też LWT naszego własnego poprzedniego połączenia, który broker wysyła po ponownym połączeniu.
2. **`<prefix>/info` (retained).** Publikowane po każdym połączeniu: MAC, wersja firmware (z nagłówka `.fw` przez `fwi_running_version`, „ST-LINK”, jeśli go brak), IP i nazwa pliku konfigu. Wtedy widać, który egzemplarz obsługuje linię.
   - Format: krótki JSON, np. `{"mac":"02-2B-00-24-00-03","fw":"…","ip":"…","cfg":"…"}`.
   - Koszt: flash ok. 0,3 KB, RAM do 0,1 KB (bufor treści, statyczny albo na stosie wątku tcpip).
   - **Stan 2026-12-14: zrobione** (bufor na stosie wątku tcpip). Czeka na sprawdzenie na płytce 2: scenariusz HIL `boot` sprawdza teraz także `<prefix>/info`.
3. **Więcej bitów na linię dla FC1/FC2.** Dziś limit `MODBUS_MAX_REGS`=8 dotyczy też cewek. Thessla potrzebuje bloków 11 i 12 bitów.
   - Bity pakowane w istniejących `values[8]`/`published[8]` linii (128 bitów miejsca), więc tablice telemetrii nie rosną. Limit to 32 bity na linię, czyli szerokość maski `ValMask`.
   - Do przebudowy: `confirm[]` w `ModbusTask.c` (dziś 1 bajt = 8 bitów na linię). Przy 32 bitach kosztuje to +192 B RAM. Wariant bez kosztu RAM: przenieść go do wolnego miejsca w `TelemLine`, ale wtedy limit to 24 bity.
   - Koszt: flash ok. 0,3–0,5 KB, RAM 0–192 B.
   - **Stan 2026-12-14: zrobione na branchu `fw-backlog-3-5`,** testy hosta i build gotowe, czeka na sprawdzenie na płytce 2.
     - FC1/FC2: `reg_count` 1–32 (`MODBUS_MAX_BITS`); FC3/FC4 bez zmian, 1–8.
     - Bity trzymane spakowane, 16 na słowo, w istniejących `values[]`/`published[]`; `ModbusTask` nie rozpakowuje ich już do `regs[]`.
     - `confirm[]` ma 32 bity na linię i leży w CCM (zwolnionym przez punkt 7A), więc limit to pełne 32 bity, bez wariantu 24-bitowego.
     - Deadband nie dotyczy linii bitowych także w telemetrii (parser zeruje go jak dotąd).
     - Bilans: flash +204 B, RAM −64 B, CCM +256 B.
     - Manager (`docs/manager.md`, walidacja configu) nadal zakłada 1–8 także dla FC1/FC2; do zmiany w wątku managera.
4. **Typy `float32` i `float32_swap`** w liniach `slave=` (`config_parser.c`, `MbValueType` w `device_config.h`, formatowanie w `telemetry.c`). Sinexel nie działa, więc punkt nie jest pilny.
   - Bez `printf("%f")`: newlib-nano z `_printf_float` to 8–12 KB, a flash ma ok. 12 KB wolnego. Własne formatowanie: 3 cyfry po przecinku, bez zbędnych zer, `nan`, `inf`/`-inf`. Dla |x| ≥ 1e9 notacja wykładnicza (`1.235e12`). `TELEM_PAYLOAD_MAX` rośnie z 12 do 16 B.
   - Deadband dla float: w jednostkach wartości, w konfigu dozwolony zapis dziesiętny (`0.5`, `100`). Przechowywany w obecnym polu `uint16_t` jako bfloat16, czyli górne 16 bitów float32 (ok. 3 cyfry znaczące, zakres jak float). Pole i struktura nie rosną. Porównanie `|cur − pub| ≥ deadband`. Zmiana z NaN lub na NaN zawsze jest publikowana.
   - Koszt: flash ok. 0,8–1 KB (formatowanie i parser liczby dziesiętnej, bez `strtof`), RAM ok. 4 B. FPU jest, więc działania na float są tanie.
   - **Stan 2026-12-14: zrobione na branchu `fw-backlog-3-5`,** testy hosta i build gotowe. Na sprzęcie nie ma czego sprawdzić, dopóki nie pojawi się urządzenie z float; na płytce 2 wystarczy sprawdzić, że nic się nie zepsuło.
     - Typy `float32` i `float32_swap`, format i deadband jak wyżej; `telem_format_float()` w `telemetry.c`.
     - Obraz nie ma `_printf_float` ani arytmetyki double (sprawdzone w `.elf`).
     - Zapis `/set` do linii float jest odrzucany jak dla innych typów 32-bit.
     - Bilans: flash +860 B, RAM +8 B (bufor treści 12 → 16 B).
     - Manager zna dziś tylko typy do `int32_swap`; do dodania w wątku managera.
5. **Zbadać pulę rejestrów** zamiast stałych 8 na linię (`TelemLine` w `telemetry.c`: 40 B × 64 linie = 2,5 KB). Chodzi o to, żeby falowniki (bloki ok. 40–60 rejestrów, 9600 bodów, wolne odpowiedzi) robiły mniej zapytań.
   - Pomysł: wspólna pula ok. 500 rejestrów (wartość i ostatnio opublikowana, 4 B na rejestr) plus jedna mapa bitów „do wysłania” dla całej puli. Linia ma tylko przesunięcie w puli. Suma rejestrów ze wszystkich linii nie może przekroczyć puli; parser to sprawdza.
   - Bilans RAM: z grubsza tyle samo co dziś (przesunięcie miejsca, nie przyrost).
   - Do sprawdzenia przed decyzją:
     - Bufory ramek `tx_frame`/`rx_frame` mają po 64 B, co daje dziś maks. 29 rejestrów na zapytanie. 60 rejestrów to odpowiedź 125 B.
     - `regs[]` na stosie zadania Modbus, czyli w CCM zajętym w 96,6%: trzeba je przenieść do RAM albo dekodować wprost z ramki.
     - `confirm[]` i maski 32-bitowe.
   - Koszt: flash ok. 0,5–1 KB, RAM ok. 0 B netto plus ok. 0,2 KB buforów ramek. Wynikiem jest notatka z decyzją, implementacja dopiero po akceptacji.
   - **Wynik badania (2026-12-14, na buildzie z punktami 3 i 4).** Zalecenie: zrobić pulę, ale z innego powodu niż limit 64 linii.
     - **Po co.** Strych ma dwa falowniki czytane dziś przez openHAB blokami: Growatt input 43 + holding 45, Solax input 53 + holding 59, razem 200 rejestrów. Przy 8 rejestrach na linię to 27 linii i 27 zapytań na cykl, z pulą 4. Przy 9600 bodach jedno zapytanie kosztuje niezależnie od długości ok. 13,5 ms ramek, plus czas reakcji falownika L i 10 ms przerwy. Dane to 2,1 ms na rejestr, czyli ok. 0,42 s na cykl.
       - L = 50 ms: cykl 2,4 s dziś wobec 0,7 s z pulą. Przy odczycie co 5 s to 48% magistrali wobec 14%.
       - L = 20 ms: 1,6 s wobec 0,6 s, czyli 32% wobec 12%.
       - Zostaje czas na Thesslę co 1 s. Model w planie magistral (25–63%) to właśnie wariant z liniami po 8.
     - **Czego pula nie da.** Nie rozwiązuje limitu 64 linii na F2: linie MR-RO-4 różnią się typem (`16,1` uint16 i `18,6` int32_swap) albo odstępem odczytu, więc nie da się ich połączyć. Wcześniejsze zdanie w punkcie 7, że pula w tym pomoże, jest nieaktualne.
     - **Ile miejsca.** Rzeczywiste zużycie w slotach (rejestr albo 16 bitów): F1 ok. 154, F2 ok. 206, strych ok. 210–260. Pula 384 slotów ma zapas ok. 50%.
     - **Bilans pamięci (z `.map`).** Dziś `s_lines` zajmuje 2560 B RAM, a `confirm[]` 256 B CCM. Pula 384 slotów:
       - wartości i ostatnio opublikowane: 1536 B;
       - mapy bitów „do wysłania” i „potwierdź po zapisie”: 2 × 48 B;
       - początek linii w puli: 128 B; flagi „był odczyt”: 8 B;
       - razem ok. 1,77 KB, czyli **RAM ok. −0,8 KB, CCM −256 B**. Pula 512 slotów wyszłaby ok. −0,3 KB.
     - **Długość linii.** FC3/FC4 do 60 rejestrów (odpowiedź 125 B); FC1/FC2 jak dziś do 32 bitów. `rx_frame` rośnie z 64 do 128 B na stosie zadania Modbus (CCM, 1536 B). `modbus_task` ma dziś ramkę 344 B (`.su`); głębokości wywołań printf nie zmierzono.
       - Dlatego dekodowanie wprost z ramki do puli, bez `regs[]` na stosie: stos rośnie tylko o 64 B.
       - Przed zmianą warto dodać do linii „[MB] Stats” zapas stosu (`uxTaskGetStackHighWaterMark`) i zmierzyć go na płytce 2.
     - **Co się zmienia w kodzie.** Duża część `telemetry.c` i ścieżka odczytu w `ModbusTask.c`:
       - `ValMask` i `confirm[]` znikają na rzecz map bitów puli;
       - round-robin publikowania idzie po indeksie puli;
       - parser sprawdza sumę slotów; za duża suma odrzuca cały config, jak za dużo linii;
       - `cmd/write` i harmonogram bez zmian;
       - blokada `TELEM_LOCK` przy kopiowaniu 60 rejestrów trwa ok. 20 µs.
     - **Koszt i ryzyko.** Flash ok. 0,6–1 KB. Ryzyko średnie, bo przebudowa dotyczy serca publikowania. Pomagają istniejące 26 testów telemetrii; trzeba dodać testy puli, długiej linii i przepełnienia puli. Na sprzęcie potrzebny odczyt bloku ok. 60 rejestrów: MR-DI-4/MR-RO-4 tego nie mają, więc pełny test dopiero na falowniku na strychu.
     - **Odrzucone:** podniesienie `MODBUS_MAX_REGS` bez puli. 60 rejestrów × 4 B × 64 linie to ok. 15 KB RAM.
     - **Decyzja:** czeka na akceptację. Pilne dopiero przed uruchomieniem bramki „strych”. Proponowana kolejność: najpierw pomiar stosu (mała zmiana), potem pula.
6. **`modbus_timeout_ms` dla wolnych falowników: sprawdzone, bez zmian w kodzie.**
   - Zakres to 10–5000 ms (domyślnie 500), więc 300 ms jest dozwolone.
   - Do limitu firmware sam dolicza czas przesyłu zapytania i odpowiedzi przy danej prędkości: 125 B przy 9600 bodach to ok. 130 ms.
   - Przerwa w środku odpowiedzi nie przerywa odbioru, bo `transact()` zbiera dalej do pełnej długości.
   - Ograniczenie: timeout jest jeden na całą magistralę. Moduł, który milknie, kosztuje wtedy 300 ms na zapytanie, dopóki nie zadziała wycofanie cichych linii. Timeout per linia byłby osobną funkcją, na razie niepotrzebną.
7. **Zapas na rozmiar configu.** Według planu magistral config F2 ma 60–62 linie `slave=` i ok. 1900–1950 B przy limicie `CONFIG_FILE_MAX` 2048 B. Wersja z `migracja-F2` ma 1900 B, w tym 176 B komentarzy. Jest też blisko limitu 64 linii.
   - Typowy wzór dla MR-RO-4 to 8 linii: 4 × (`slave=120,3,16,1` + `slave=120,3,18,6,,30s,int32_swap`). Najwięcej miejsca zajmują powtarzane `,,30s,int32_swap`.
   - Bufor `cfg_buf[2048]` leży w CCM (wolne ok. 280 B), jest używany tylko przy starcie, a potem zajmuje miejsce na stałe.
   - **Wariant A, zalecany: parsowanie strumieniowe.** Config jest czytany blok po bloku przez istniejące `tftp_client_stream()` (to samo, co pobiera `.fw`) i parsowany linia po linii, z buforem jednej linii (ok. 100 B).
     - Limit rozmiaru pliku znika, zostaje tylko limit 64 linii.
     - Zwalnia ok. 1,9 KB CCM, co przyda się też przy punkcie 5.
     - Zasada „za duży albo uszkodzony config jest odrzucany w całości, a nie ucinany” zostaje: wynik trafia do `gConfig` dopiero po odebraniu całego pliku. Hostowe narzędzie walidacji dostaje ten sam parser.
     - Koszt: flash ok. 0,3–0,5 KB, RAM/CCM ok. −1,9 KB.
   - **Wariant B: większy limit (4096 B).** +2 KB RAM lub CCM, a tyle nie ma (RAM ok. 600 B, CCM ok. 280 B wolne). Wykonalny tylko po współdzieleniu bufora z innym, używanym dopiero po starcie. Ryzykowne, niezalecane.
   - **Wariant C: krótsza składnia.** Domyślne wartości dla grupy, np. `slave_defaults=,30s,int32_swap` działające na kolejne linie `slave=` aż do następnej takiej linii. Dla F2 to ok. 15 B mniej na każdej linii 32-bitowej, czyli ok. 0,45 KB.
     - Koszt: flash ok. 0,2 KB, RAM 0.
     - Wada: znaczenie linii zależy od kolejności w pliku.
     - Nie rozwiązuje limitu 64 linii.
   - **Doraźnie, bez zmiany firmware:** bez komentarzy w pliku na urządzeniu (−176 B dla F2). Generator może trzymać komentarze w osobnym pliku.
   - **Stan 2026-12-14: wariant A zrobiony,** testy hosta i build gotowe, czeka na sprawdzenie na płytce 2.
     - `config_stream_begin/feed/end` w `config_parser.c`; `config_parse()` zostaje dla testów i narzędzi.
     - `CONFIG_FILE_MAX` to teraz 8192 B: tylko limit rozsądku, nie kosztuje RAM.
     - Bilans: CCM 96,6% → 71,6% (−2048 B), flash +132 B, RAM bez zmian.
     - Przy okazji poprawka w `tftp_client.c`: blok, który przyszedł po timeoucie, zwalniał stan transferu drugi raz.
     - Manager (`manager/`, `docs/manager.md`) sprawdza dziś limit 2048 B; po wgraniu tego firmware można go podnieść do 8192 B.
   - **Limit 64 linii:** każda linia więcej to ok. 60 B RAM (`TelemLine`, `ModbusSlaveConfig`, harmonogram, liczniki), więc podniesienie limitu się nie mieści. Pula rejestrów (punkt 5) tu nie pomoże: linii MR-RO-4 nie da się łączyć, bo różnią się typem (zob. wynik badania w punkcie 5).

Uzasadnienie kolejności: 1 i 2 są tanie i potrzebne przed przejściem na prefiksy z nazwą linii. 7 (wariant A) warto zrobić zaraz po nich, przed uruchomieniem F2, bo F2 ma tylko ok. 100–150 B zapasu. 3 odblokowuje Thesslę. 4 czeka, aż pojawi się urządzenie z float. 5 to badanie z największym ryzykiem dla RAM.

## Otwarte sprawy z uruchomienia F1

- Moduł MR-RO-4 108 nie odpowiada (0 B). Firmware odpytuje go co 10 s i sam wróci do normalnej pracy po naprawie.
- Na brokerze zostały zachowane (retained) tematy z konfigów testowych (slave'y 110–114, 129, 130). Trzeba je wyczyścić.
- Do zrobienia: scenariusz HIL dla watchdoga.
