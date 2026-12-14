# Menedżer bramek (kontener `gwman`)

Jeden kontener do zarządzania bramkami Modbus RTU → MQTT: serwer TFTP, odbiornik syslog
i panel WWW. Zastępuje ręczne przygotowywanie plików `.cfg`, osobny kontener TFTP
i ręczne pisanie konfiguracji openHAB.

## Co robi

| # | Funkcja | Jak | Stan |
|---|---|---|---|
| 1 | Wykrywanie gołej bramki | Bramka po DHCP prosi przez TFTP o `<MAC>.cfg`. dnsmasq (tylko TFTP) loguje każde żądanie, syslog-ng przekazuje je do panelu; brak pliku = goła bramka z przyciskiem „Configure” | pierwsza wersja |
| 2 | Kreator części global | Broker, prefiks, magistrala (prędkość, parzystość, przerwy, timeout), syslog → zapis `<MAC>.cfg` w katalogu TFTP | pierwsza wersja |
| 3 | Wykrywanie slave'ów | Skan adresów 1–247 przez `cmd/read` (MQTT) | do zrobienia; wymaga zmiany firmware (konfig bez linii `slave=`) |
| 4 | Kreator rejestrów | Biblioteka profili urządzeń (MR-DI4, MR-RO-4, panele…) + ręczna edycja linii `slave=` | do zrobienia |
| 5 | Aktualizacja firmware | Wgranie `.fw` do panelu → leży w katalogu TFTP → `cmd/update` → śledzenie odpowiedzi i powrotu | do zrobienia (komenda w firmware jest) |
| 6 | Logi | syslog-ng (UDP 514): pliki dzienne na wolumenie, podgląd na żywo i historia w panelu, retencja, opcjonalne przekazywanie na centralny syslog (ustawienie w panelu → `forward.conf` + reload) | pierwsza wersja |
| 7 | Parametry runtime | IP, MAC, wersja, przyczyna restartu, czas pracy, statystyki magistrali | częściowo (z logów); pełne wymaga tematu `<prefix>/info` w firmware |
| 8 | Konfiguracja openHAB | Things/Items przez REST API openHAB | do zrobienia |

## Plan rozwoju (2026-12-13)

Kolejność wynika z zależności: walidacja jest podstawą każdego zapisu `.cfg`, obciążenie
magistral potrzebuje tylko parsera i sysloga, lista
urządzeń z `info` jest potrzebna do wykrywania kolizji linii, a generator openHAB korzysta
z nazw linii i profili urządzeń. Każdy etap kończy się testami (`manager/.venv`, pytest)
i sprawdzeniem w kontenerze.

### Etap 1. Walidacja configu zgodna z firmware (`gwman/cfgfile.py`)

Dziś panel przepuszcza pliki, które firmware odrzuci albo po cichu przytnie. Brakuje sprawdzeń
z `config_parser.h` / `device_config.h`:

- `reg_count` 1–8 (`MODBUS_MAX_REGS`) dla każdej linii `slave=`, także FC1/FC2;
- typy 32-bitowe tylko z FC3/FC4 i przy parzystej liczbie rejestrów; `deadband` tylko FC3/FC4;
- `interval` w formacie firmware (`250`, `250ms`, `5s`, `2min`, `20Hz`; 10 ms – 1 h), także `modbus_poll_interval`;
- `mqtt_broker` wymagany; co najmniej jedna linia `slave=` (dopóki firmware tego wymaga, patrz „Potrzebne zmiany w firmware” pkt 1);
- rozmiar pliku liczony tak, jak leży na TFTP (z CRLF, jeśli plik ma CRLF), limit 2048 B;
- nieznane klucze: ostrzeżenie zamiast cichego przepuszczenia (literówka `modbus_timout_ms` daje dziś domyślne 500 ms).

Testy: przypadki graniczne każdego limitu, istniejące konfigi F2/DI jako wzór poprawnego pliku
(przepisane do testów z fikcyjnymi adresami).

### Etap 2. Obciążenie magistral i planowanie rozkładu urządzeń (`gwman/busload.py`)

Liczy się z samego `.cfg` i sysloga, bez zmian w firmware. Dlatego stoi zaraz po walidacji,
która dostarcza parser i limity.

**Model** (sprawdzony na płytce 2: 5× MR-DI-4 co 100 ms, model 89%, pomiar ok. 85%):

- czas transakcji = (8 B zapytania + odpowiedź) × bity na znak / baud + czas odpowiedzi urządzenia
  + max(`modbus_poll_delay_ms`, t3,5); odpowiedź FC3/FC4 to 5 + 2n B, FC1/FC2 5 + ⌈n/8⌉ B;
  bity na znak 10 dla 8N1, 11 z parzystością albo 2 bitami stopu; t3,5 = max(3,5 znaku, 1,75 ms);
- obciążenie = Σ (czas transakcji / okres linii) × 100%. Okres z linii `slave=`, potem
  `modbus_poll_interval`, potem domyślne 1 s firmware; `modbus_poll_delay_ms` domyślnie 5 ms;
- czas odpowiedzi urządzenia domyślnie 6 ms (F&F MR-*, SDM-16RO, z odczytów `cmd/read`).
  Dla innych urządzeń ustawiany per slave (np. falowniki 20–100 ms, do zmierzenia), a po etapie 5
  także w profilu urządzenia;
- progi: do 80% OK, 80–90% ostrzeżenie, powyżej 90% błąd; do tego limity firmware 64 linie
  i 2048 B. Limit rozmiaru jest parametrem, bo może zniknąć (parsowanie strumieniowe,
  `roadmapa.md` pkt 7).

**Funkcje:**

1. **Obciążenie każdej bramki** z jej `.cfg`, z rozbiciem na urządzenia (slave id): linie,
   zapytania/s, udział w %. Na liście bramek i na stronie bramki.
2. **Porównanie z pomiarem:** z linii logu `[MB] Stats <n> s: <x> polls/s (ok …, timeout …, …),
   slots missed …` panel pokazuje zapytania/s, timeouty i pominięte sloty obok wyniku modelu.
   Model liczy też oczekiwane zapytania/s, więc widać, czy magistrala nadąża.
3. **Tryb planowania:** szkic na kopii configów, bez zapisu na TFTP. Urządzenie (slave id ze
   wszystkimi swoimi liniami) przenosi się między magistralami, a wynik dla każdej magistrali
   przelicza się od razu: %, liczba linii, rozmiar pliku. Urządzenie ma swoją prędkość
   (np. klimat 19200, strych 9600): przeniesienie na magistralę o innej prędkości lub parzystości
   jest zablokowane, a przeniesienie na adres zajęty na docelowej magistrali też.
   Szkic zapisuje się w `/data/plans/`, a wynikowe configi można pobrać. Przycisk „zastosuj”,
   który zapisuje je na TFTP (przez walidację z etapu 1 i przenosiny linii z etapu 4), dochodzi
   razem z etapem 4.

Testy na danych syntetycznych. Wyniki dla dwóch istniejących configów domowych (F1 57,6%,
F2 29,4%) sprawdzone ręcznie poza repo: model daje dokładnie te liczby.

### Etap 3. Lista urządzeń i `<prefix>/info`

- Subskrypcja `<prefix>/info` (retained JSON od firmware; format ustala sesja firmware).
  Parser tolerancyjny: brakujące pola nie psują listy, nieznane trafiają do `extra`.
- Kolumny listy: **linia** (prefiks), MAC, stan online/offline, wersja firmware, IP, ostatni kontakt.
  Wersja i IP z `info`, a gdy go nie ma (stary firmware, np. F1), z sysloga jak dziś.
- Bramka, która ma `info`, a nie ma `<MAC>.cfg`, i odwrotnie: osobny stan, żeby było widać rozjazd.

Testy: fałszywy klient MQTT podaje `status` i `info`, sprawdzamy rejestr i stronę główną.

### Etap 4. Przypisanie linii do urządzenia

**Linia** to wartość `mqtt_topic_prefix`, np. `modbus/F2`. openHAB zna tylko linię, więc wymiana
płytki nie wymaga w nim zmian. Plik na TFTP nadal nazywa się `<MAC>.cfg`.

- Strona „Linie”: lista linii z configów, przy każdej MAC, stan i wersja urządzenia.
- **„Przenieś linię na MAC”:** `<stary MAC>.cfg` → `<nowy MAC>.cfg`. Stary plik zostaje jako
  `<stary MAC>.cfg.moved` (TFTP go nie poda), więc stara płytka po restarcie jest „gołą” bramką
  i nie publikuje pod tą samą linią. Kopia `.bak` docelowego pliku, jeśli istniał.
- **„Kopiuj linię na MAC”:** do testów na stole; od razu ostrzeżenie o kolizji.
- **Ostrzeżenie o kolizji** w dwóch miejscach:
  - statycznie: dwa pliki `.cfg` z tym samym prefiksem (także przy zapisie w kreatorze i edytorze);
  - na żywo: `info` z tym samym prefiksem od dwóch różnych MAC.
- Kreator nowej bramki proponuje prefiks `<topic_root>/<nazwa linii>` zamiast MAC.
- Uwaga do opisu w panelu: `<prefix>/status` jest retained i wspólny. Ostatnia wiadomość LWT starej
  płytki może nadpisać `online` nowej, dlatego przenosiny najlepiej robić przy wyłączonej starej płytce.

Testy: przeniesienie, kopia, kolizja statyczna i na żywo, odmowa przy złym MAC lub istniejącym
pliku bez potwierdzenia.

### Etap 5. Skan slave'ów i kreator rejestrów

- **Skan:** `cmd/read <id>,3,0,1` po kolei dla zakresu adresów (domyślnie 1–247, można zawęzić),
  jeden na raz (firmware odrzuca drugie zapytanie w trakcie). Wynik: `ok` lub `exception` oznacza,
  że urządzenie jest; `timeout` oznacza, że go nie ma. Postęp na żywo, przerwanie skanu.
  Na działającej linii skan dokłada się do odpytywania, więc panel pokazuje szacowany czas.
- **Profile urządzeń** (`gwman/profiles/*.json`, w repo tylko ogólne dane producenta):
  MR-DI-4, MR-RO-4, SDM-16RO, ogólny „holding / input / coil”. Profil podaje linie `slave=`
  (np. stan wyjść co 2 s, liczniki `int32_swap` co 30 s) i opisy kanałów dla generatora openHAB.
- **Kreator:** wybór profilu dla wykrytego adresu → podgląd linii `slave=` i zajętości limitów
  (64 linie, 2048 B) → zapis przez walidację z etapu 1.
- **Zapis (`cmd/write`):** wyłącznie osobny formularz z oknem potwierdzenia, które pokazuje
  slave, funkcję, adres i wartość; profile oznaczają rejestry wyjść (np. przekaźniki MR-RO-4)
  dodatkowym ostrzeżeniem. Skan i kreator nigdy nie wysyłają `cmd/write`.

Testy: fałszywa bramka MQTT odpowiadająca na `cmd/read`; test, że skan i kreator nie publikują
na `cmd/write`; test, że zapis bez potwierdzenia jest odrzucany.

### Etap 6. Aktualizacja firmware

- Wgranie `.fw` przez panel do `/data/tftp/` ze sprawdzeniem nagłówka obrazu (`fw_image.h`:
  znacznik, rozmiar, CRC), lista plików `.fw` z wersją.
- Wybór bramek → `cmd/update <plik>.fw`, kolejno, nie wszystkie naraz. Śledzenie `reply/update`,
  potem powrotu (`status online` i nowa wersja w `info` lub w logu `[BOOT] Firmware:`).
- Bramki bez OTA (stary firmware, np. F1): przycisk wyłączony z informacją, że trzeba ST-LINK.

Testy: odrzucenie złego pliku, przebieg z fałszywą bramką (ok, błąd CRC, brak powrotu w czasie).

### Etap 7. Generowanie konfiguracji openHAB

Uogólnienie `gen_f2.py` / `gen_di.py`, napisane od nowa w `gwman/openhab.py`:

- **Things:** z configu linii i profili powstaje plik Generic MQTT: jedna rzecz na slave,
  `availabilityTopic=<prefix>/status`, kanały `<prefix>/<slave>/<table>/<reg>`; wyjścia z
  `commandTopic=.../set`, wejścia jako `contact`. Identyfikatory od nazwy linii, nie od MAC.
- **Przepięcie itemów:** użytkownik wgrywa swoje `.things` / `.items`. Panel dopasowuje kanały
  `modbus:data:…` po (host starej bramki, slave, tabela, rejestr), podmienia je na kanały MQTT
  z zachowaniem nazw itemów i komentuje stare mostki Modbus TCP. Wynik do pobrania z raportem:
  co przepięto, czego nie znaleziono.
- **Prywatność:** pliki domowe (adresy, nazwy pokoi) leżą tylko na wolumenie `/data/openhab/`,
  nigdy w repo. Testy na fikcyjnych plikach.
- Później: zakładanie Things przez REST API openHAB (token z logowania).

### Co wymaga innych sesji

- `<prefix>/info` w firmware (etap 3, 4, 6) i konfig bez linii `slave=` (etap 5 na gołej bramce).
- Sprawdzenie w kontenerze z prawdziwą bramką wymaga hosta w sieci IoT (dziś maszyna wirtualna
  do budowania nie jest w tej sieci).

## Architektura

- **Gotowe pakiety Debiana pod supervisorem.** Aktualizacja kontenera to zwykłe przebudowanie obrazu, a poprawki bezpieczeństwa przychodzą z dystrybucji:
  - `dnsmasq` z wyłączonym DNS i DHCP: TFTP na UDP 69, tylko odczyt z `/data/tftp`, loguje każdy transfer. tftpd-hpa z Debiana trixie (5.2+20240610) w trybie standalone odrzucał każde żądanie (`socket: Address family not supported`);
  - `syslog-ng`: UDP 514, zapis plików, przekazywanie dalej; zdarzenia idą też do panelu jako JSON na `127.0.0.1:5515`;
  - `supervisor`: uruchamia i pilnuje wszystkich trzech procesów.
- **Własny kod (`gwman`, Python):** tylko panel WWW (FastAPI, HTTP 8080), klient MQTT (paho) i generowanie plików konfiguracyjnych.
- **Wolumen `/data`, czyli wszystko, co trwałe:**

  | Ścieżka | Zawartość |
  |---|---|
  | `/data/tftp/` | pliki `.cfg` i `.fw` serwowane bramkom |
  | `/data/logs/<host>/<RRRR-MM-DD>.log` | logi bramek |
  | `/data/syslog-ng/forward.conf` | przekazywanie na centralny syslog (pisze panel) |
| `/data/settings.json` | ustawienia systemu: syslog forward, retencja, broker MQTT, openHAB |
  | `/data/gateways.json` | rejestr bramek: MAC, nazwa, IP, stan, wersja |
  | `/data/secret.key` | klucz do podpisu ciasteczek sesji |

- **Sieć: kontener musi działać w trybie `host`.** TFTP odpowiada z nowego, losowego portu UDP, więc mapowanie samego portu 69 przez Dockera nie wystarczy. Tak samo działa dotychczasowy kontener TFTP.

### Logowanie do panelu

Panel nie ma własnych kont. Dostawca logowania jest wybierany zmiennymi środowiskowymi
w manifeście IoT Edge:

- **`GWMAN_AUTH=openhab`.** Logowanie kontem openHAB przez jego OAuth2, czyli to samo, czego używa UI openHAB. Wymagana jest rola `administrator`. Uzyskany token służy też do zakładania Things i Items przez REST API, więc nie trzeba osobnego tokenu API.
- **`GWMAN_AUTH=oidc`.** Dowolny dostawca OpenID Connect, np. Azure Entra ID. Dostęp można ograniczyć do grupy lub roli (`GWMAN_OIDC_REQUIRE`). Do REST API openHAB trzeba wtedy osobnego tokenu w ustawieniach.
- **`GWMAN_AUTH=none`.** Tylko do testów w zaufanej sieci.

### Zmienne środowiskowe

| Zmienna | Znaczenie |
|---|---|
| `GWMAN_DATA` | katalog danych (domyślnie `/data`) |
| `GWMAN_HTTP_PORT` | port panelu (8080) |
| `GWMAN_SYSLOG_PORT` | 514 (TFTP zawsze 69) |
| `GWMAN_PUBLIC_URL` | adres panelu widziany z przeglądarki, potrzebny do przekierowań logowania |
| `GWMAN_AUTH` | `openhab` / `oidc` / `none` |
| `GWMAN_OPENHAB_URL` | np. `http://192.0.2.10:8080` |
| `GWMAN_OIDC_ISSUER`, `GWMAN_OIDC_CLIENT_ID`, `GWMAN_OIDC_CLIENT_SECRET`, `GWMAN_OIDC_REQUIRE` | logowanie OIDC; `REQUIRE` w postaci `claim=wartość`, np. `groups=<id grupy>` |

Sekrety, czyli `CLIENT_SECRET` i hasło MQTT, trafiają do zmiennych środowiskowych
albo do ustawień na wolumenie. Nigdy nie trafiają do repozytorium.

## Potrzebne zmiany w firmware

1. **Konfig bez linii `slave=`.** Dziś brak slave'ów to błąd konfigu i bramka restartuje się w kółko. Po kreatorze global bramka ma się połączyć z MQTT i czekać, żeby dało się skanować magistralę.
2. **Temat `<prefix>/info` (retained, JSON) po połączeniu:**
   - wersja, MAC, IP, maska, brama;
   - serwer TFTP, nazwa pliku konfigu;
   - przyczyna restartu;
   - wolny heap.
3. **Okresowe statystyki magistrali w JSON** (`<prefix>/stats`), obok linii w logu.
4. **Opcjonalnie szybki skan w firmware** (`cmd/scan`). Skan przez `cmd/read` zajmuje ok. 247 × ~60 ms ≈ 15–25 s na jedną prędkość magistrali.

## Stan pierwszej wersji (2026-12-12)

- **Zrobione:**
  - obraz: Dockerfile, supervisor, konfiguracja syslog-ng i tftpd-hpa;
  - panel: lista bramek, wykrywanie gołych, kreator części global, edycja pliku `.cfg` (z kopią `.bak`), restart bramki, odczyt rejestrów, log na żywo i historia, ustawienia (forward, retencja, MQTT);
  - logowanie: openHAB OAuth2 i OIDC.
- **Testy:** `pytest` daje 10 zaliczonych.
- **Sprawdzone lokalnie:** panel uruchomiony na laptopie z prawdziwym brokerem. Płytka 2 widoczna jako online, odczyt `111,3,16,4` przez panel działa. Zdarzenia syslog-ng i tftpd były symulowane.
- **Sprawdzone w kontenerze** (obraz zbudowany na maszynie wirtualnej z Ubuntu 24.04 i Docker 29, sieć hosta):
  - wszystkie trzy procesy działają pod supervisorem;
  - TFTP: plik 110 KB pobrany w 0,04 s z poprawną sumą MD5; brakujący `.cfg` daje błąd 1; `../` jest blokowane;
  - goła bramka pojawia się w panelu jako „new, no config”;
  - logi RFC 5424 trafiają do plików dziennych, a z nich do panelu (wersja, przyczyna restartu, ostrzeżenia);
  - ustawienie forwardera w panelu zapisuje `forward.conf`, przeładowuje syslog-ng, a log dociera na port centralnego serwera.
- **Niesprawdzone:**
  - prawdziwa bramka w kontenerze, bo maszyna wirtualna nie jest w sieci IoT;
  - logowanie przez openHAB i Entra ID;
  - wdrożenie przez IoT Edge.

## Publikacja obrazu na Docker Hub

Raspberry Pi ma procesor ARM, a maszyna wirtualna do budowania jest x86_64. Obraz buduje się więc
jako wieloarchitekturowy (buildx + QEMU). Na Pi sprawdź architekturę poleceniem `uname -m`:
`aarch64` to `linux/arm64`, `armv7l` to `linux/arm/v7`.

Jednorazowo na maszynie budującej:

```
sudo apt install -y docker-buildx
docker run --privileged --rm tonistiigi/binfmt --install arm64,arm
docker buildx create --name multi --use
docker login                      # login i token dostępu z Docker Hub, wpisujesz sam
```

Każde wydanie, w katalogu `manager/`:

```
docker buildx build --platform linux/amd64,linux/arm64,linux/arm/v7 \
  -t <konto>/gwman:0.1.0 -t <konto>/gwman:latest --push .
```

## Wdrożenie przez IoT Edge (zamiast kontenera TFTP)

**Moduł:** obraz `<konto>/gwman:0.1.0`. Lepiej podawać konkretną wersję niż `latest`: IoT Edge nie pobiera ponownie obrazu o tym samym tagu.

**Opcje utworzenia kontenera (createOptions):**

```json
{
  "HostConfig": {
    "NetworkMode": "host",
    "Binds": ["/iotedgestorage/gwman:/data"]
  }
}
```

**Zmienne środowiskowe modułu:**

| Zmienna | Przykład |
|---|---|
| `GWMAN_AUTH` | `openhab` (na pierwsze uruchomienie może być `none`) |
| `GWMAN_OPENHAB_URL` | `http://<openHAB>:8080` |
| `GWMAN_PUBLIC_URL` | `http://<IP Pi>:8090` |
| `GWMAN_HTTP_PORT` | `8090`, jeśli 8080 jest zajęty, np. przez openHAB |
| `GWMAN_SYSLOG_PORT` | `514`, inny tylko przy konflikcie |

**Kolizje portów na tym samym Pi.** Kontener działa w sieci hosta, więc porty UDP 69 i 514 oraz port panelu muszą być wolne:
- stary kontener TFTP trzeba usunąć z wdrożenia;
- dotychczasowy kontener syslog-ng zajmuje UDP 514 (o ile działa na tym samym Pi). Wtedy albo:
  - wyłączasz go i włączasz w panelu przekazywanie na centralny serwer, albo
  - zostawiasz go i ustawiasz `GWMAN_SYSLOG_PORT` na inny port, a bramkom podajesz `syslog_server=<IP>:<port>`.

**Adres.** Jeśli stary kontener TFTP miał własny adres (np. .194 przez macvlan), w trybie hosta kontener ma adres Pi. Wtedy trzeba zmienić opcję DHCP 66 w Unifi. Opcję 7 (syslog) też, jeśli logi mają iść do tego kontenera.

**Pliki konfiguracyjne.** Dotychczasowe pliki `<MAC>.cfg` i `.fw` kopiujesz do `/iotedgestorage/gwman/tftp/`. Bramki pojawią się w panelu przy najbliższym starcie.

## Rozwój lokalny

```powershell
cd manager
.venv\Scripts\python -m pytest
.venv\Scripts\python -m gwman --data .\devdata --http-port 8099 --auth none
```
