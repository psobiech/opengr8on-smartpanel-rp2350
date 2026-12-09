# opengr8on-smartpanel-rp2350 — emulator Grenton SMART_PANEL_FM_4

Wersja na ESP32 / ESP32 version: [opengr8on-smartpanel-esp32](https://github.com/psobiech/opengr8on-smartpanel-esp32)

> **Uwaga / Note:** Dokumentacja, opisy protokołów i zachowanie firmware w tym repozytorium mogą
> zawierać błędy, nieścisłości lub domysły. Nie gwarantujemy ich dokładności ani kompletności.
> Oprogramowanie jest dostarczane bez żadnej gwarancji — zob. [Zastrzeżenie prawne](#zastrzeżenie-prawne).
>
> Documentation, protocol descriptions and firmware behaviour in this repository may contain errors,
> inaccuracies, or guesswork. No guarantee of accuracy or completeness is provided. The software
> comes with no warranty — see [Disclaimer](#disclaimer).

Firmware dla płytki **[Waveshare RP2350-Touch-LCD-4](https://www.waveshare.com/wiki/RP2350-Touch-LCD-4)** (dotykowy LCD 480×480, RS485), który na magistrali
TFBUS udaje moduł **Grenton SMART_PANEL_FM_4**. Współpracuje z prawdziwym CLU Grenton oraz z
[opengr8on-clu-esp32](https://github.com/psobiech/opengr8on-clu-esp32). Opis protokołu:
`docs/TFBUS.md` i `docs/TFBUS_SMART_PANEL_FM_4.md` w
[opengr8on-node](https://github.com/psobiech/opengr8on-node).

| Połączony z CLU (przycisk „Rolety” wciśnięty) | Czeka na CLU (bez adresu) |
|---|---|
| ![Panel połączony z CLU](docs/screenshot_online.png) | ![Panel czekający na CLU](docs/screenshot_waiting.png) |

Zrzuty pochodzą z renderera na hoście (`make -C test/host preview`), który używa tego samego kodu UI
(`src/ui.c`) co firmware.

## Projekt

Ekran odwzorowuje panel w nowoczesnej formie:

- **„OLED” 128×64** pośrodku, skalowany 3× z wyglądem matrycy punktowej. CLU rysuje na nim tekst i
  grafikę tak jak na prawdziwym panelu (`PrintText`, `Draw`), fontem bitmapowym 5×7.
- **Cztery ćwiartki dotykowe** (sloty 1–4) zajmują cały ekran, łącznie z obszarem OLED. Każda ma w
  rogu delikatny narożnik, etykietę przycisku (z CLU) i zieloną/czerwoną diodę. Wciśnięta ćwiartka
  podświetla narożnik i poświatę w rogu.
- **Strony**: przesunięcie palcem w lewo/prawo (> 80 px) przełącza stronę; 4 strony × 4 przyciski =
  `PANEL_BUTTON` 1–16. Wskaźnik strony jest nad OLED-em.
- **Pasek stanu** pod OLED-em: połączenie z CLU, adres RS485, temperatura; dopóki CLU nie nada
  adresu — numer seryjny.

Panel, tak jak prawdziwy, nie wysyła zdarzeń przycisków — zgłasza tylko zmiany `Value`
(naciśnięty / puszczony), a zdarzenia (`OnSwitchOn`, `OnSwitchOff`, `OnChange`, `OnClick`,
`OnShortPress`, `OnLongPress`, `OnHold`) wylicza z nich CLU. Tryb przycisku (`Mode`) stosuje panel:
bistabilny przełącza `Value` przy każdym naciśnięciu, zablokowany nic nie zgłasza. Palec, który
przesuwa stronę, puszcza swoje naciśnięcie — dla CLU to zwykłe puszczenie. Każde naciśnięcie daje
krótki klik buzzera (2700 Hz, 30 ms), wyłączany przez `BuzzerValue`. Włączony przycisk bistabilny
świeci zieloną diodą, jeśli CLU nie ustawiło jej koloru (prawdziwe CLU nie wysyła wtedy LED_CMD).

Struktura:

| Katalog | Zawartość |
|---|---|
| `core/` | logika panelu i protokół TFBUS (`panel_core.c`), dekoder PNG ikon (`png_icon.c`), czyste C bez zależności od sprzętu |
| `src/` | firmware: RS485, dotyk, buzzer, temperatura (`main.c`), UI (`ui.c`), wysyłanie obrazu (`scanout.c`), fonty |
| `board/` | definicja płytki i sterowniki LCD/dotyku/IMU skopiowane z demo Waveshare (`board/README.md`) |
| `test/host/` | testy i podgląd UI na PC |
| `tools/` | generator fontów (`gen_font.py`) i plików PNG do testów (`gen_png_fixtures.py`) |
| `external/clu-esp32` | submoduł; testy używają z niego parsera ramek CLU |
| `external/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico` | submoduł; karta SD i FatFS (ikony przycisków) |
| `external/puff` | dekompresor deflate z zlib (dekoder PNG ikon, `core/png_icon.c`) |

## Kompletność

Działa:

| CLU → panel | Odpowiedź panelu |
|---|---|
| RESET (rozgłoszenie) | porzuca swój adres |
| RESET (unicast) | porzuca swój adres, bez ACK |
| SEEK | ACK, jeśli bez adresu |
| DISCOVER `0x08` (rozgłoszenie) | jeśli bez adresu: `AA 00 08 SN(LE) 03 03 04 XOR` po 20–520 albo 625–875 ms (szczelina z SN i numeru próby), gdy magistrala jest wolna; rezygnuje, gdy CLU wcześniej nada ramkę |
| ADDR_ASSIGN(własny SN, a) | przyjmuje adres a, ACK |
| STATUS_POLL | po zmianie `Value` przycisku, zmianie temperatury (o 0,1 °C, nie częściej niż raz na Sensitivity czujnika — ramka `0x16`, domyślnie 1000 ms; prawdziwy panel tak samo próbkuje co Sensitivity) i po nadaniu adresu: ramka stanu `AA 00 0E CH CH VV VV TT TT 00…00 XOR` (13 B danych: maska zmienionych przycisków LE, `Value` przycisków LE, temperatura LE w 0,1 °C, światło = 0, bajt 10 = gest); jedna zmiana przycisku na zapytanie, więc krótkie dotknięcie dociera jako 1, potem 0; po geście ramka z jego flagą (`02` w górę, `04` w dół, `08` w lewo, `10` w prawo — zdarzenia PANEL OnGesture*, sprawdzone na prawdziwym CLU); inaczej samo ACK |
| VERSION_QUERY | brak odpowiedzi (jak prawdziwy panel) |
| LED_CMD `0x18 mask_lo mask_hi cmd` | zielona / czerwona / wył., ShowOK / ShowError migają 2 s |
| TFBUS_CMD `0x31`: `0x0a` PRINT_TEXT, `0x04` ClearScreen, `0x19` DRAW / `0x09` DisplayContent, `0x0f` BEEP | rysowanie do bufora OLED (ClearScreen czyści go, a wyświetlony rysunek także), wyświetlanie, buzzer |
| TFBUS_CMD `0x31 0x00` SwitchOnDisplay | budzi ekran (zob. [Konfiguracja](#konfiguracja)) |
| TFBUS_CMD `0x31`: `0x17` SetNextPage, `0x18` SetPrevPage, `0x10 n` SetPageNr | zmiana strony (z zawijaniem 4 → 1); `0x10 00` z inicjalizacji jest pomijane |
| TFBUS_CMD `0x31 0x16 n` GestureDisplayMode, `0x30` kanał 0 podkomendy 2–5 (ikony gestów) | przy n ≠ 0 gest jest pokazywany na OLED-zie przez 1 s (tekst ikony albo nazwa kierunku; wygląd i czas założone) |
| każda inna ramka unicast | ACK |

Brakuje / nie zostało rozpoznane:

- **Wgrywanie konfiguracji stron i przycisków** (podkomendy `0x30` DISPLAY_BLOCK, `0x31 0x12`,
  `0x31 0x1a`, `0x17`). Strony mają domyślny układ (strona p, slot s → przycisk 4(p−1)+s).
  Teksty stron przychodzą jako `0x31 12 p pole slot tekst…` (PageName: pole 01 slot 00,
  Object_n_Name: pole 04 slot n; sprawdzone na prawdziwym CLU), ale prawdziwy panel ich nie
  pokazał, więc panel je pomija.
  Podkomenda `0x0a` w `0x30` to etykieta przycisku (SetLabel; potwierdzone przechwytem) — widoczna
  tylko w rogu przycisku, nie na OLED-zie. Założenie (z kolejności ramek inicjalizacji,
  niepotwierdzone przechwytem z niepustą ikoną): `0x00` to IconA, `0x01` to IconB — rysowane na
  przycisku, zob. [Ikony przycisków](#ikony-przycisków).
- **Polecenia rysowania** DrawLine (`0x06 [x y xe ye kolor]`), DrawPoint
  (`0x07 [x y kolor]`), DrawIcon (`0x08 [x y plik(16) 0]`), DrawBox (`0x1b [x y w h kolor]`),
  ShowButtons (`0x03`) — format ramek znany (sterownik CLU je wysyła), panel ich jeszcze nie rysuje.
  PrintFloat przychodzi jako zwykły PrintText (`0x0a`).
- **Zbliżenie, wygaszanie ekranu i czujnik światła** — płytka nie ma czujnika zbliżeniowego ani
  światła. Wygaszanie liczy `ProximityTimeout` od ostatniego dotyku lub stuknięcia (prawdziwy panel:
  od ostatniego wykrycia zbliżenia); dotyk, stuknięcie w panel (IMU), `SwitchOnDisplay` (TFBUS_CMD
  `0x00`) albo polecenie LED lub ekranu z CLU (LED_CMD z niepustą maską, PrintText, ClearScreen,
  Draw / DisplayContent, SetNextPage / SetPrevPage / SetPageNr, zmiana etykiety lub ikony
  przycisku) budzi ekran, także wygaszony, i liczy `ProximityTimeout` od nowa; ustawienia i ikony
  gestów nie budzą. Sekwencja inicjalizacji CLU (`SetPageNr 1`) też budzi ekran. Panel wysyła
  rekord ekranu (`80`, bajt 3: `01` OnDisplayOn / `00` OnDisplayOff) w formacie, który dekoduje
  sterownik CLU ESP32; dotyk lub stuknięcie budzące ekran wysyła potem jeszcze flagę zbliżenia (`01`,
  OnProximityDetect), jak prawdziwy panel po wybudzeniu. Gesty to przesunięcia palcem
  po ekranie (prawdziwy panel rozpoznaje je bezdotykowo).
- **Mapowanie ustawień TFBUS_CMD** (`0x02` ProximityTimeout, `0x0c` BuzzerValue, `0x14`
  ButtonsLEDMode) wywnioskowane z kolejności wartości w zrzucie magistrali, niepotwierdzone.
  `0x15` PageControlMode potwierdzone zrzutem (`SetPageControlMode` → `31 15 nn`): w trybie
  Command (0) przesunięcie palcem nie zmienia strony, działają tylko polecenia z CLU.
- **Kolizje DISCOVER**: prawdziwe CLU czeka po DISCOVER ok. 1 s i adresuje każdy moduł, który
  w tym czasie odpowiedział (zrzut: ten panel po 369 ms, RELAY po 577 ms, oba dostały adres).
  Moduły unikają kolizji tylko różnym opóźnieniem: panel odpowiada w jednej z 32 szczelin co 25 ms
  (20–520 ms albo 625–875 ms, z pominięciem okolic 577 ms, gdzie odpowiada prawdziwy moduł) wybranej
  z SN i numeru próby, po zakończeniu cudzej odpowiedzi. Gdy CLU nada ramkę przed szczeliną, panel
  rezygnuje i zgłasza się na kolejne DISCOVER. Nie wiadomo, czy opóźnienie prawdziwych modułów jest stałe, czy zależy od SN.
- **Polskie znaki**: fonty mają tylko ASCII i `°`; tekst UTF-8 z CLU jest transliterowany
  („Światło” → „Swiatlo”).
- **Prawdziwe CLU Grenton** wysyła DISCOVER tylko przy wykrywaniu CLU w OM i przy
  `req_refresh_modules` („Clear CLU”): RESET, ok. 230 ms, DISCOVER, ADDR_ASSIGN dla każdej
  odpowiedzi, kolejne DISCOVER aż do ciszy. Przy starcie wysyła tylko RESET, SEEK i ADDR_ASSIGN po
  SN modułów, które już zna, więc nowy panel pojawia się dopiero po wykrywaniu w OM. Sprawdzone:
  prawdziwe CLU znajduje panel i nadaje mu adres; nie odpytuje go, dopóki nie ma go w OM.LUA.

## Co ma ponad oryginał

- Etykiety przycisków i stan diod widoczne na ekranie przy każdym przycisku.
- Kolorowe ikony PNG z przezroczystością na przyciskach (IconA / IconB z karty SD).
- Multi-touch: każda ćwiartka to osobny przycisk, do 5 palców jednocześnie (śledzone po track id
  GT911; palec zostaje przy ćwiartce, w której zaczął). Przeciągnięcie palca (>24 px) nie jest
  naciśnięciem: naciśnięcie trafia do CLU dopiero po 80 ms bez ruchu albo przy puszczeniu.
- Pasek stanu z połączeniem z CLU, adresem RS485 i temperaturą.
- Numer seryjny na ekranie (dopóki CLU nie nada adresu) i na USB, a gotowa linia do OM.LUA na USB
  przy starcie.
- Diagnostyka na USB: co 5 s, jeśli przyszły nowe bajty, statystyki RS485 (`I (…) rs485: rx … errors,
  frames ok/bad, polls, tx, addr, last rx`), co 30 s surowy odczyt temperatury.
- Podgląd UI i testy bez sprzętu, w tym odtwarzanie prawdziwego zrzutu magistrali.

## Sprzęt

- **[Waveshare RP2350-Touch-LCD-4](https://www.waveshare.com/wiki/RP2350-Touch-LCD-4)** — RP2350, LCD 480×480 (ST7701), dotyk GT911, IMU QMI8658
  (temperatura), RS485, buzzer.
- **Magistrala TFBUS** z CLU: prawdziwe CLU Grenton albo
  [ESP32 CLU](https://github.com/psobiech/opengr8on-clu-esp32) (np. na płytce
  [Waveshare ESP32-S3-RS485-CAN](https://www.waveshare.com/wiki/ESP32-S3-RS485-CAN)).
- Przewód do RS485: **A/B płytki → A/B TFBUS, wspólna masa**. Transceiver na płytce sam przełącza
  kierunek (brak pinu DE), więc nadaje, gdy TX jest nisko. Zalecany **pull-up 4,7–10 kΩ z GPIO 8
  (TX) do 3V3**: bez niego reset albo wgrywanie panelu blokuje magistralę i pozostałe moduły tracą
  adres (zob. [Magistrala](#magistrala)).
- Zasilanie płytki zgodnie z [dokumentacją Waveshare](https://www.waveshare.com/wiki/RP2350-Touch-LCD-4) (np. USB-C).
- Kabel USB do wgrania firmware i podglądu logów.

## Budowanie

Wymagania:

- `arm-none-eabi-gcc` + `arm-none-eabi-newlib`
- CMake ≥ 3.13, `make` lub `ninja`, Python 3 (wymaga go Pico SDK), git
- [Pico SDK](https://github.com/raspberrypi/pico-sdk) ≥ 2.1 (sprawdzone na 2.2.0) z submodułem `tinyusb`

```bash
git clone --recurse-submodules https://github.com/psobiech/opengr8on-smartpanel-rp2350.git
cd opengr8on-smartpanel-rp2350   # w istniejącym klonie: git submodule update --init

git clone --depth 1 -b 2.2.0 https://github.com/raspberrypi/pico-sdk ~/pico-sdk
(cd ~/pico-sdk && git submodule update --init --depth 1 lib/tinyusb)

cmake -B build -DPICO_SDK_PATH=~/pico-sdk
cmake --build build -j
```

Wynik: `build/smartpanel.uf2`, `build/smartpanel.bin` (do aktualizacji z karty SD) i
`build/partition_table.uf2` (tablica partycji A/B).

Gotowe pliki są też w [wydaniach](https://github.com/psobiech/opengr8on-smartpanel-rp2350/releases)
(budowane przez CI z tagów `v*`): `opengr8on-smartpanel-rp2350-<tag>.uf2` i `.bin` odpowiadają
`smartpanel.uf2` i `smartpanel.bin`, wariant `-noblank` jest zbudowany z `-DPANEL_DISPLAY_BLANK=OFF`,
a `opengr8on-smartpanel-rp2350-<tag>-partition_table.uf2` to `partition_table.uf2` (wspólny dla obu
wariantów). Archiwum `.zip` zawiera też `.elf` i `VERSION`.

Wgrywanie: przytrzymaj **BOOT**, podłącz USB i skopiuj plik na dysk RP2350, który się pojawi.

- **Bez aktualizacji z karty SD** wystarczy sam `build/smartpanel.uf2` (firmware działa od początku
  flash; aktualizacja z karty jest wtedy pomijana z komunikatem na USB).
- **Z aktualizacją z karty SD** najpierw, jednorazowo, `build/partition_table.uf2`: płytka wraca do
  trybu BOOTSEL (brak firmware), wtedy skopiuj `build/smartpanel.uf2`. Później wystarczy sam
  `build/smartpanel.uf2` albo karta SD (zob. [Aktualizacja z karty SD](#aktualizacja-z-karty-sd)).
  Wgranie tablicy partycji kasuje obecny firmware.

Firmware ma flagę TBYB (try before you buy): bootrom uruchamia nowy obraz tylko po wgraniu (UF2,
picotool, karta SD), a obraz zatwierdza się sam po 5 s pracy i jednym restarcie (do tego czasu
różowa kropka CLU). Obraz wgrany debuggerem (SWD) i
uruchomiony zwykłym resetem nie jest zatwierdzony, więc bootrom go pomija.

Fonty (`src/font_aa.h`, Noto Sans, SIL Open Font License 1.1) są w repo. Do ich ponownego
wygenerowania potrzeba Pillow i Noto Sans: `python3 tools/gen_font.py > src/font_aa.h`.

## Konfiguracja

### Opcje budowania

| Opcja | Domyślnie | Jak ustawić |
|---|---|---|
| Numer seryjny | `0x0f05fxxx` z unikalnego ID pamięci flash | `cmake -B build -DPANEL_SN=0x0f05xxxx` |
| Jasność podświetlenia | `70` % | `cmake -B build -DPANEL_DISPLAY_BRIGHTNESS=50` (do 100) |
| Jasność przyciemnionego ekranu | `5` % | `cmake -B build -DPANEL_DISPLAY_DIM_BRIGHTNESS=10` (0..jasność podświetlenia) |
| Uśpiony ekran | wygaszany po 10 s przyciemnienia | `cmake -B build -DPANEL_DISPLAY_BLANK=OFF` (tylko przyciemniony) |
| Budzenie stuknięciem | włączone | `cmake -B build -DPANEL_TAP_WAKE=OFF` |
| Czułość stuknięcia | szczyt `0.5` g², cisza `0.2` g² | `cmake -B build -DPANEL_TAP_PEAK_G2=0.3 -DPANEL_TAP_QUIET_G2=0.1` (cisza < szczyt) |
| Czułość dotyku (GT911) | dotyk `60`, puszczenie `40` (fabrycznie `80` / `60`: lekkie stuknięcia opuszkiem gubione) | `cmake -B build -DPANEL_TOUCH_LEVEL=50 -DPANEL_TOUCH_LEAVE_LEVEL=30` (niżej = czulej, puszczenie < dotyk; zapisywane w GT911, zostaje po zmianie firmware) |
| Dłoń: rozmiar kontaktu | `165` | `cmake -B build -DPANEL_PALM_SIZE=150` — kontakt co najmniej tak duży (jednostki GT911) to dłoń (opuszki 19..37, cały kciuk 125..170, dłoń 56..153) |
| Dłoń: kontakty naraz | `3` | `cmake -B build -DPANEL_PALM_CONTACTS=0` (wyłączone: można nacisnąć naraz tyle pól, ile palców). Dłoń (flaga dużego dotyku GT911, kontakt ≥ rozmiaru wyżej albo tyle kontaktów naraz) trzyma przycisk 1 aż do jej zdjęcia. Wykryta dłoń trafia do logu (`touch: palm ...`), a każdy dotyk po zdjęciu z największym kontaktem, liczbą kontaktów i flagą GT911 (`touch: touch ended ...`) |
| Korekta temperatury | `-6.8` °C (samonagrzewanie płytki) | `cmake -B build -DCMAKE_C_FLAGS=-DPANEL_TEMP_OFFSET=-5.0f` |

**Uśpienie ekranu** (ochrona LCD przed utrwaleniem obrazu): po `ProximityTimeout` (domyślnie 5 s,
ustawiane z OM) bez dotyku ekran zasypia (CLU dostaje OnDisplayOff): podświetlenie w 1 s spada do
`PANEL_DISPLAY_DIM_BRIGHTNESS` (domyślnie 5%), ekran jest dalej czytelny, a przyciski działają. Po kolejnych 10 s ekran jest wygaszany:
podświetlenie i wyjście ST7701 (Display Off) są wyłączane, a dotyk, który go budzi, nie trafia do
CLU (nie widać, co się dotyka). Wygaszony ST7701 jest usypiany (Sleep In), po 120 ms zatrzymywane
jest wysyłanie obrazu (PIO + DMA), a pętla główna śpi (WFE) między przerwaniami — TFBUS jest dalej
obsługiwany z przerwania UART, a GT911 budzi ją przerwaniem INT. Wybudzenie z wygaszenia trwa
~120 ms (Sleep Out). Z `PANEL_DISPLAY_BLANK=OFF` ekran zostaje przyciemniony. Dotyk
budzi ekran od razu, do pełnej jasności (`PANEL_DISPLAY_BRIGHTNESS`).

**Budzenie stuknięciem**: stuknięcie w szybkę lub obudowę działa jak dotyk — budzi ekran i liczy
`ProximityTimeout` od nowa (zamiast czujnika zbliżenia prawdziwego panelu). Wykrywa je układ
stuknięć w IMU QMI8658 (akcelerometr 500 Hz, ±8 g; żyroskop wyłączony): szczyt powyżej
`PANEL_TAP_PEAK_G2`, a potem w ciągu 100 ms spokój poniżej `PANEL_TAP_QUIET_G2`; podwójne
stuknięcie liczy się jak pojedyncze. Pętla główna
czyta stan co 20 ms. Dotyk, który przychodzi razem ze stuknięciem budzącym wygaszony ekran, nie
trafia do CLU. Każde stuknięcie jest wypisywane na USB (`I (…) tap: display woken`). Tak
można dobrać czułość: zmniejsz progi, jeśli stuknięcia nie budzą ekranu, albo zwiększ je, jeśli budzi
go trzaśnięcie drzwiami. Kroków w pokoju IMU nie wykrywa: drgania ściany są poniżej szumu czujnika.
Obraz przesuwa się też o 1 piksel po obwodzie kwadratu ±2 px (najwyżej co 2 min, 16 pozycji), żeby
ostre statyczne krawędzie (narożniki, kropki stanu i stron) nie utrwalały się w jednym miejscu —
tylko gdy ekran jest przyciemniony lub wygaszony, nigdy przy pełnej jasności. Przesuwany jest tylko
tablica adresów wierszy DMA, bez przerysowania; przy górnym lub dolnym brzegu może być widoczny pasek
czerni do 2 px, a przy bocznym — sąsiednie piksele tła (w wierszach OLED-a powtórzony skrajny piksel).

Punktów „OLED-a” nie ma w buforze ramki (313 KB zamiast 461 KB): drugi rdzeń (core1) składa każdy
wiersz przechodzący przez OLED z jego 1-bitowej zawartości tuż przed wysłaniem go do LCD
(`src/scanout.c`), więc zmiana treści OLED-a nigdy nie rwie obrazu. Wiersz złożony za późno pokazuje
przez jedną klatkę starą treść; ich liczba jest wypisywana na USB (`W (…) scanout: … OLED rows composed late`).

Wyliczane numery seryjne leżą w zakresie `0x0f05f000..0x0f05ffff`, z dala od zakresu, w którym
widziano prawdziwe panele (`0x0f057bxx`).

**Temperatura** pochodzi z czujnika w IMU QMI8658 (zapasowo: wewnętrzny czujnik RP2350), odczyt raz
na sekundę. Odrzucane są nieudane transfery I2C i wartości spoza -30..85 °C; CLU dostaje medianę z
5 ostatnich poprawnych próbek, obciętą do 0 °C. Układ leży obok RP2350 i podświetlenia LCD, więc
pokazuje więcej niż temperatura pokoju. Kalibracja: korekta (`PANEL_TEMP_OFFSET`) = temperatura
pokoju − wartość `temp: raw` wypisywana na USB co 30 s.

### Ikony przycisków

IconA / IconB z `PANEL_BUTTON` (`SetIconA` / `SetIconB`, nazwa do 16 znaków, łącznie z `~`) to pliki PNG na
karcie SD (FAT32 / exFAT) w katalogu `icons`: ikona `lampa` → `/icons/lampa.png`, `~lampa` → ten sam
plik w negatywie (odwrócone kolory, przezroczystość bez zmian). Ikona jest rysowana pośrodku
przycisku (w jego rogu ekranu, obok etykiety), w kolorze i z przezroczystością:

- przycisk bistabilny włączony (`Value` = 1): IconB, jeśli ustawiona, w każdym innym stanie IconA,
- obraz do 96×96 px, wyświetlany najwyżej 64×64 (większe zmniejszane z zachowaniem proporcji),
  dowolny typ koloru i głębia PNG, bez przeplotu (interlace),
- etykieta (Label) nie zależy od ikony; brakujący plik po prostu nie jest rysowany (przyczyna na USB).

Karta jest montowana przy starcie, a pliki czytane przy pierwszym użyciu ikony (kilka ms); w
pamięci mieści się 5 ikon naraz (wymieniane te dawno niewidoczne). Ikona widoczna na ekranie, której
nie udało się wczytać (brak karty, brak pliku, błąd odczytu), jest próbowana ponownie co 30 s —
także montowanie karty (bez karty blokuje pętlę do ~1 s). Zmieniony plik już wczytanej ikony pojawi
się po restarcie. Na USB: `I (…) icons: 0:/icons/lampa.png: 48x48` albo przyczyna błędu. OLED-a ikony nie
zmieniają (widok przycisków na OLED-zie jest pusty).

### Aktualizacja z karty SD

Skopiuj `build/smartpanel.bin` (albo `opengr8on-smartpanel-rp2350-<tag>.bin` z wydania) do
głównego katalogu karty SD jako `smartpanel.bin` i uruchom panel ponownie. Przy starcie, zanim
ruszy wyświetlacz, firmware:

1. zapisuje plik do partycji (A albo B), z której nie działa (kilka sekund),
2. zmienia nazwę pliku na `smartpanel.bin.done` (instalacja tylko raz),
3. uruchamia nowy firmware na próbę (flash update reboot, TBYB).

Nowy firmware na próbie świeci kropką CLU na pasku stanu na różowo. Po udanym starcie i 5 s pracy
pętli głównej restartuje się (ok. 2 s) i na samym początku następnego startu, zanim ruszy cokolwiek
innego, zatwierdza się (`rom_explicit_buy`); bootrom kasuje wtedy pierwszy sektor poprzedniego
(RP2350 datasheet 5.1.17), a kropka wraca do zwykłego koloru. Zapis do flash przy działającym
całym panelu (core1, DMA, 240 MHz) zawieszał go. Jeśli nowy firmware zawiesi
się albo zrestartuje wcześniej, watchdog bootromu (16,7 s) i kolejny start wracają do poprzedniego
firmware; nieudane zatwierdzenie zostawia różową kropkę do tego powrotu. Pin TX RS485 jest w stanie wysokim przez
cały zapis; panel nie odpowiada CLU do startu nowego firmware.

Odrzucany jest plik większy niż partycja (2044 KB), plik bez nagłówka obrazu RP2350 (np. `.uf2`)
oraz cała aktualizacja bez tablicy partycji A/B (zob. [Budowanie](#budowanie)). Nie udało się
zmienić nazwy pliku (karta tylko do odczytu)? Nowy firmware nie jest uruchamiany. Na USB:
`update: …` (przyczyna albo postęp).

### Magistrala

115200 8N1. Odpowiedź wychodzi 800 µs po zapytaniu — szybsza kolidowała z ESP32 CLU, które jeszcze
trzymało DE, i pierwsze bajty ginęły.

Pin TX jest ustawiany w stan wysoki jako pierwsza rzecz w `main()`. Po resecie ma domyślny
pull-down, a transceiver z automatycznym kierunkiem nadaje, gdy TX jest nisko. Do czasu
inicjalizacji UART (ok. 1,3 s, po wyświetlaczu i dotyku) magistrala była zablokowana, a
prawdziwe moduły Grenton traciły wtedy adres. Zostaje czas, gdy przycisk reset jest wciśnięty,
plus bootrom, do pierwszej linii `main()` (zmierzone ok. 150 ms), restart po aktualizacji z karty
SD (to samo okno), oraz cały tryb BOOTSEL (wgrywanie przez USB). Wtedy pin nadal jest nisko i to wystarcza, żeby prawdziwy moduł Grenton
na tej samej magistrali stracił adres. ESP32 CLU adresuje go ponownie w ok. 1 s, ale prawdziwe
CLU ponawia ADDR_ASSIGN tylko co ok. 3 s. Firmware tego nie naprawi: pomaga tylko rezystor pull-up
4,7–10 kΩ z wejścia TX transceivera (GPIO 8) do 3V3, silniejszy niż wewnętrzny pull-down
(ok. 50 kΩ).

### Dodanie panelu do CLU

Panel przedstawia się jako hwType `0x03`, fwType `3`, fwApiVer `4`. Numer seryjny i linia do OM.LUA
są wypisywane przy starcie na USB; numer seryjny (dziesiętnie) widać też na ekranie, dopóki CLU nie
nada adresu.

- **Ręcznie (ESP32 CLU)** — dopisz moduł i obiekty do OM.LUA, np.:
  ```lua
  mm_252047651 = OBJECT:new(2, 0x0f05f123, 0x03, "0f05f123") -- 252047651 03 04
  PAN0001 = OBJECT:new(29, mm_252047651, 0, "PAN0001")
  PBU0001 = OBJECT:new(30, mm_252047651, 0, "PBU0001")   -- przycisk 1 (kanał 0)
  ```
- **Wykrywanie** — panel bez adresu odpowiada na rozgłoszenie DISCOVER (`0x08`) swoim SN i typem
  (z opóźnieniem, patrz „Kolizje DISCOVER”).
  ESP32 CLU dopisuje go do `a:\config.txt` (`0f05xxxx:03:03:04`, lista czytana przez OM) i
  `a:\CONFIG.JSON`, więc wykrywanie CLU w OM / „Clear CLU” pokazuje go jako nowy SMART_PANEL_FM_4 i
  zapisuje do OM.LUA.

## Testy

> **Pokrycie testami:** Ponad 490 sprawdzeń, pokryte 98,8% linii (83,3% gałęzi) kodu C
> kompilowanego w testach hosta (`core/`, `src/`, `board/bsp/`).
> Testy hosta zastępują Pico SDK zaślepkami: nie sprawdzają PIO, DMA, RS485 ani zegarów na
> prawdziwym sprzęcie.

Wymagania: `gcc` lub `clang` z AddressSanitizer/UBSan, `make`; do podglądu dodatkowo Python 3 z
Pillow. Submoduł `external/clu-esp32` musi być pobrany. Pliki PNG do testów (`test/host/fixtures`)
są w repo; generuje je `python3 tools/gen_png_fixtures.py` (Pillow).

```bash
make -C test/host test                     # testy na hoście (binarki w test/host/out/)
make -C test/host test CAPTURE="/ścieżka/tfbus_capture_20261014_171505.log"  # + odtworzenie zrzutu magistrali
make -C test/host coverage                 # pokrycie (gcov); FAIL_UNDER=<%> = próg, VERBOSE=1 = niepokryte linie
make -C test/host preview                  # podgląd UI -> test/host/preview_*.png
```

`make coverage` zapisuje też `test/host/out/coverage/summary.md` (tabela Markdown) i `coverage.json`;
wymaga tylko `gcc`/`gcov` i `python3`. CI wymaga co najmniej 95% pokrycia linii.

Kod z `src/` (`main.c`, `icons.c`, `scanout.c`) i `board/bsp/` test dołącza przez `#include`, z zaślepkami Pico SDK i
FatFS z `test/host/stubs/` (same deklaracje; atrapy sprzętu definiuje każdy test).

Test sprawdza na hoście:

- wykrywanie i bajty statusu względem odpowiedzi prawdziwego panelu,
- ACK na sekwencję inicjalizacji panelu z prawdziwego CLU,
- odporność na szum na magistrali: śmieci, złe sumy kontrolne, ucięte i nieznane ramki, unicast RESET,
- dotyk → zdarzenia przycisków, diody, PrintText / Draw / Beep, IconA / IconB według stanu,
- dotyk na płytce (`test_main`): tapnięcie, przytrzymanie, przeciągnięcie, gesty, kilka palców,
  środek OLED tylko dla gestów, debounce, zawieszony GT911, przełączanie stron, dłoń (przycisk 1),
- uśpienie ekranu: przyciemnianie, wygaszenie (ST7701), połykanie budzącego dotyku, budzenie stuknięciem,
  przesuwanie obrazu; mediana temperatury, buzzer, opóźnienie odpowiedzi RS485, start i pętla główna,
- skanowanie ekranu (`test_scanout`): adresy tablicy linii w granicach bufora dla każdego przesunięcia,
  bufor wierszy OLED, spóźnione wiersze; odświeżanie tylko zmienionego obszaru UI, mapowanie dotyku,
- pamięć ikon z karty SD (`test_icons`): kolejka, brak / utrata karty i ponowienie, nazwy plików od CLU,
  błędne pliki, negatyw, wymiana ikon spoza ekranu,
- dekoder PNG ikon: typy koloru, głębie, filtry wierszy, przezroczystość, zmniejszanie, błędne pliki,
  ucięte i uszkodzone pliki (pod AddressSanitizer),
- sterowniki płytki (`test_bsp`, emulowana magistrala I2C): zapis progów dotyku GT911 (tylko dwa bajty,
  suma kontrolna, Config_Fresh, tylko przy zmianie), raporty dotyku i obroty, QMI8658: wyszukiwanie,
  temperatura, konfiguracja wykrywania stuknięć (CTRL9, timeout), błędy transmisji,
- sterowniki ekranu (`test_display`): przerwania DMA, inicjalizacja ST7701 po 9-bitowym SPI, podświetlenie,
  skanowanie z tablicy linii (kanał pikseli + kanał sterujący), kolejność zatrzymania / wznowienia
  zgodna z erratą RP2350-E5,
- że każda wysłana ramka przechodzi przez parser ramek ESP32 CLU.

Odtworzenie zrzutu podaje ~44 tys. prawdziwych ramek z magistrali (wszystkie moduły) i sprawdza, że
panel odpowiada dokładnie na ramki adresowane do niego.

## Licencje

Kod źródłowy projektu jest objęty licencją [AGPLv3](LICENSE.txt), z wyjątkiem komponentów
zewnętrznych wymienionych niżej.

- `board/` — definicja płytki i sterowniki skopiowane z pakietu demo Waveshare; obowiązują ich
  licencje (szczegóły w [board/README.md](board/README.md)).
- `src/font_aa.h` — font Noto Sans, [SIL Open Font License 1.1](https://openfontlicense.org).
- `external/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico` — sterownik karty SD i FatFS (Apache 2.0, FatFS:
  licencja BSD-1), submoduł.
- `external/puff` — dekompresor deflate z zlib (`contrib/puff`, v1.3.1; licencja zlib).

Opisy protokołów, na których opiera się firmware, pochodzą z
[opengr8on-node](https://github.com/psobiech/opengr8on-node) (dokumentacja: CC BY-SA 4.0).

## Zastrzeżenie prawne

Projekt nie jest popierany przez, bezpośrednio powiązany z, utrzymywany, autoryzowany ani
sponsorowany przez Grenton Sp. z o.o. ani Waveshare.

Użycie jakichkolwiek nazw handlowych lub znaków towarowych służy wyłącznie celom identyfikacyjnym i
referencyjnym i nie implikuje żadnego związku z właścicielem znaku towarowego ani jego marką
produktową.

Wszelkie nazwy produktów, logotypy, marki i inne znaki towarowe lub obrazy wymienione na tej stronie
stanowią własność ich odpowiednich właścicieli.

Korzystanie z tego oprogramowania — w tym podłączanie urządzenia z tym firmware do magistrali
TF-Bus i CLU Grenton — może naruszać warunki gwarancji urządzeń Grenton. Użytkownik ponosi
wyłączną odpowiedzialność za ocenę zgodności z warunkami gwarancji producenta przed użyciem tego
oprogramowania z urządzeniami objętymi gwarancją.

Zdarzenia przycisków z panelu mogą w CLU sterować fizycznymi urządzeniami (przekaźniki, rolety,
oświetlenie). Błędy w oprogramowaniu, sprzęcie lub konfiguracji mogą spowodować nieoczekiwane
zdarzenia i załączenie lub wyłączenie obwodów. Nie używaj go do sterowania obwodami, od których
zależy bezpieczeństwo ludzi lub mienia. Instalację elektryczną powinna wykonywać osoba z
odpowiednimi uprawnieniami.

Oprogramowanie jest dostarczane w stanie „takim, jaki jest” (as-is), bez jakichkolwiek gwarancji,
wyraźnych ani dorozumianych, w tym między innymi bez gwarancji przydatności handlowej, przydatności
do określonego celu ani nienaruszania praw osób trzecich. O ile wyraźnie nie zaznaczono inaczej,
osoba która powiązała utwór z niniejszą adnotacją nie udziela żadnych gwarancji dotyczących tego
utworu i zrzeka się odpowiedzialności za wszelkie sposoby jego użycia, w najszerszym zakresie
dopuszczalnym przez obowiązujące prawo.

---

### Licenses

Project source code is licensed under [AGPLv3](LICENSE.txt), except for the third-party components
listed below.

- `board/` — board definition and drivers copied from the Waveshare demo package; their own licences
  apply (see [board/README.md](board/README.md)).
- `src/font_aa.h` — Noto Sans font, [SIL Open Font License 1.1](https://openfontlicense.org).
- `external/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico` — SD card driver and FatFS (Apache 2.0, FatFS: BSD-1
  licence), submodule.
- `external/puff` — zlib's deflate decoder (`contrib/puff`, v1.3.1; zlib licence).

Protocol descriptions the firmware is based on come from
[opengr8on-node](https://github.com/psobiech/opengr8on-node) (documentation: CC BY-SA 4.0).

### Disclaimer

This project is not endorsed by, directly affiliated with, maintained, authorized, or sponsored by
Grenton Sp. z o.o. or Waveshare.

The use of any trade name or trademark is for identification and reference purposes only and does
not imply any association with the trademark holder of their product brand.

Any product names, logos, brands, and other trademarks or images featured or referred to within this
page are the property of their respective trademark holders.

Use of this software — including connecting a device running this firmware to the TF-Bus and to a
Grenton CLU — may void the warranty of your Grenton devices. It is solely your responsibility to
evaluate whether using this software with warranted hardware complies with the manufacturer's
warranty terms.

Button events from this panel may control physical equipment through the CLU (relays, roller
shutters, lighting). Bugs in the software, hardware or configuration may cause unexpected events and
switch circuits on or off. Do not use it to control circuits on which the safety of people or
property depends. Electrical installation work should be done by a qualified person.

This software is provided "as-is", without warranty of any kind, express or implied, including but
not limited to the warranties of merchantability, fitness for a particular purpose, and
non-infringement. Unless expressly stated otherwise, the person who associated a work with this deed
makes no warranties about the work, and disclaims liability for all uses of the work, to the fullest
extent permitted by applicable law.
