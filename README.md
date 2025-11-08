# ESP32 Room Temperature Hub

Tento projekt poskytuje centrální jednotku pro ESP32, která:

* vytváří vlastní Wi-Fi Access Point bez potřeby připojení k internetu,
* přijímá měření z místnostních jednotek přes HTTP (JSON),
* ukládá data do interní flash paměti (SPIFFS/LittleFS) a udržuje pouze posledních 7 dní,
* zpřístupňuje webovou aplikaci s přehledovým grafem, kartami pro jednotlivé místnosti a rozhraním pro ruční nastavení času,
* umožňuje ruční synchronizaci času, aby časová razítka odpovídala realitě i bez přístupu na internet.

## Požadavky

* PlatformIO (doporučeno) nebo Arduino IDE s podporou ESP32.
* Knihovna [ArduinoJson](https://arduinojson.org/) – PlatformIO ji stáhne automaticky podle `platformio.ini`.

## Jak to funguje

1. **Access Point** – ESP32 spustí vlastní síť `RoomTempHub` s heslem `esp32logger`. Po připojení otevřete `http://192.168.4.1/`.
2. **Webová aplikace** – Na titulní stránce najdete přehledový graf, samostatné grafy pro každou místnost, tabulku posledních hodnot a formulář pro nastavení času.
3. **Ukládání dat** – Každý záznam se ukládá do souboru `/measurements.log` ve SPIFFS. Při zapnutí se data načtou a zobrazí.
4. **Retence** – Po nastavení času se při každém přijetí měření smažou záznamy starší než 7 dní.
5. **Synchronizace času** – Protože zařízení funguje offline, čas nastavíte ručně přes webové rozhraní (sekce „Synchronizace času“).

## Odesílání měření z místnostních jednotek

Centrální jednotka očekává POST požadavek na `/api/push` s JSON tělem:

```bash
curl -X POST http://192.168.4.1/api/push \
     -H "Content-Type: application/json" \
     -d '{"room":"obyvak","temperature":22.6,"timestamp":1700000000}'
```

* `room` – název místnosti (text, povinné).
* `temperature` – teplota v °C (číslo, povinné).
* `timestamp` – unixový čas v sekundách (volitelné). Pokud není uveden, použije se aktuální čas centrální jednotky.

## Nastavení času

Na hlavní stránce vyplňte datum a čas (ve vašem místním časovém pásmu) a odešlete formulář. ESP32 uloží čas pomocí `settimeofday()` a okamžitě jej použije pro další měření.

Alternativně lze čas nastavit pomocí API:

```bash
curl -X POST http://192.168.4.1/api/time \
     -H "Content-Type: application/json" \
     -d '{"epoch":1700000000}'
```

Aktuální čas zařízení získáte přes:

```bash
curl http://192.168.4.1/api/time
```

## Struktura HTTP rozhraní

| Endpoint        | Metoda | Popis                                              |
|-----------------|--------|----------------------------------------------------|
| `/`             | GET    | Webová aplikace s grafem a nastavením času.        |
| `/api/data`     | GET    | Všechna uložená měření ve formátu JSON.            |
| `/api/push`     | POST   | Přidání nového měření (JSON: room, temperature …). |
| `/api/time`     | GET    | Aktuální čas zařízení (`epoch`, `iso`).            |
| `/api/time`     | POST   | Nastavení času (`{"epoch": <sekundy>}`).          |

## Vestavěná simulace měření

Pro rychlé vyzkoušení je v projektu zapnutá simulace pěti místností. Simulace:

* vytváří umělá měření v rozsahu zhruba 12–28 °C s realistickým ohříváním/vychládáním,
* používá zrychlení času 10× – každá skutečná vteřina odpovídá deseti simulovaným sekundám,
* ukládá naměřené hodnoty stejně jako skutečná zařízení, takže je uvidíte v grafech i po opětovném připojení.

Simulace se spouští automaticky při startu firmwaru. Po ručním nastavení času přes web se jí také přizpůsobí, aby časová razítka odpovídala vámi zadanému času. Pokud později připojíte reálné senzory, stačí v `src/main.cpp` nastavit `kEnableSimulation` na `false`.

## Ukládání dat

Každý řádek v `/measurements.log` má tvar `timestamp|room|temperature`. Soubor se při každém zápisu znovu vytvoří, aby se udržela konzistence a odstranila zastaralá data. Pokud flash paměť selže, informace se vypíše do sériové konzole.

## Změna nastavení

* **SSID/heslo** – upravte konstanty `kApSsid`, `kApPassword` v `src/main.cpp`.
* **Doba retence** – změňte `kRetentionDays` (výchozí 7 dní).
* **Maximální počet klientů Wi-Fi** – konstanta `kApMaxConnections`.

## Poznámky k provozu

* Webová aplikace nevyužívá externí knihovny, takže funguje i v izolované síti bez internetu.
* Soubory ve SPIFFS/LittleFS zůstávají zachovány i po restartu či ztrátě napájení.
* Čas zařízení se po restartu resetuje – po zapnutí je nutné jej znovu nastavit ručně (pokud není k dispozici NTP nebo RTC modul).

## Další kroky

* Přidat autentizaci k API, pokud je síť dostupná více uživatelům.
* Doplnit NTP synchronizaci s fallbackem na ruční nastavení (pokud bude k dispozici internet).
* Vytvořit jednoduchého klienta pro místnostní ESP32 (ESP-NOW, HTTP, MQTT) podle zvolené architektury.
