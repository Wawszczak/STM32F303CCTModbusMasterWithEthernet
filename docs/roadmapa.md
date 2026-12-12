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

## Otwarte sprawy z uruchomienia F1

- Moduł MR-RO-4 108 nie odpowiada (0 B). Firmware odpytuje go co 10 s i sam wróci do normalnej pracy po naprawie.
- Na brokerze zostały zachowane (retained) tematy z konfigów testowych (slave'y 110–114, 129, 130). Trzeba je wyczyścić.
- Do zrobienia: scenariusz HIL dla watchdoga.
