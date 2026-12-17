# Printer Prank

🚧 **Under development / Work in progress** — noch nicht fertig, Dinge können sich
ändern oder kaputt sein. Gedacht als **harmloser Streich unter Freunden**: man druckt
„YOU GOT PRANKED" auf einem Drucker im selben (eigenen/autorisierten) WLAN – keine
Daten werden ausgelesen oder verändert, es wird nur eine Textseite gedruckt.

Findet Netzwerkdrucker im WLAN per **mDNS** und druckt **`YOU GOT PRANKED`** auf
dem gewählten Drucker – wählbar **1x** (eine Seite) oder **100x** (hundert Seiten).

Roher Druck über **Port 9100** (JetDirect/RAW): Klartext + Form-Feed. Druckt auf
praktisch allen Büro-/Heim-Laser- und Multifunktionsdruckern direkt, ohne Treiber.
Reine PostScript-only-Geräte ignorieren Klartext ggf. – dann passiert nichts.

Ziel-Firmware: **stabiles v2.0.0** des [Flipper-Zero-ESP32-Ports](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port)
auf dem LilyGo T-Embed CC1101 (Plus). Siehe `FLASHING.md`.

> Nur im **eigenen oder ausdrücklich autorisierten** Netzwerk benutzen. 100x = 100
> echte Seiten Papier.

## WLAN zuerst verbinden (außerhalb der App)
Die App bringt **kein** eigenes WLAN mit. Verbinde das Gerät **vorher** über das
normale **WLAN-Menü der Firmware** mit deinem Netz. Die App liest nur die bestehende
STA-Verbindung (eigene IP über `esp_netif`). Bist du nicht verbunden, sagt die App
„Nicht im WLAN" – dann verbinden und mit OK erneut prüfen.

## Installation
`dist/print_prank.fap` nach `/ext/apps/Tools/` auf die SD-Karte kopieren
(USB-Storage, Web-Filesystem oder qT-Embed).

## Bedienung (T-Embed: Rad = Up/Down, Klick = OK, Seitentaste = Back)
- **„Nicht im WLAN":** OK = erneut prüfen, Back = beenden.
- **Druckerliste:**
  | Eingabe | Wirkung |
  |---|---|
  | Rad drehen | **Kopien-Zeile**, **Drucker** oder **Rescan** wählen |
  | OK auf „Kopien" | 1x ↔ 100x umschalten |
  | OK auf einem Drucker | `YOU GOT PRANKED` dorthin senden |
  | OK auf „Rescan" | WLAN prüfen + erneut nach Druckern suchen |
  | Back | App beenden (während des Druckens: bricht ab) |

Ablauf: `Pruefe WLAN` → (verbunden?) → `Suche Drucker (mDNS)` → Druckerliste.

## Wie die Druckererkennung funktioniert
mDNS-Query (`_ipp._tcp.local` + `_pdl-datastream._tcp.local`) als Unicast-Request
(QU-Bit). Die Drucker-IP ist der **Absender** der mDNS-Antwort – kein A-Record-Parsing
nötig (Trick aus `wlan_printhijack.c` des Ports). Gedruckt wird unabhängig vom
beworbenen Port immer auf **9100**. Max. 16 Drucker, Scan-Dauer ~3,5 s.

## Neu bauen (v2.0.0)
```sh
git clone -b v2.0.0 --depth 1 https://github.com/Sor3nt/Flipper-Zero-ESP32-Port.git
cp -r <dieser-ordner> Flipper-Zero-ESP32-Port/applications_user/print_prank
cd Flipper-Zero-ESP32-Port                       # ESP-IDF 5.4.1 aktiviert
idf.py -B build_t_embed set-target esp32s3
idf.py -B build_t_embed -DFLIPPER_BOARD=lilygo_t_embed_cc1101 reconfigure build
FAP_BOARD=lilygo_t_embed_cc1101 FAP_FW_BUILD_DIR=build_t_embed \
  ./buildFap.sh applications_user/print_prank    # -> build_t_embed/fap/print_prank.fap
```

## Dateien
- `print_prank.c` – komplette App (mDNS-Scan, 9100-Druck, GUI)
- `application.fam` – App-Manifest
- `dist/print_prank.fap` – fertige App
- `firmware/` – stabile v2.0.0-Firmware + `flash.sh`
