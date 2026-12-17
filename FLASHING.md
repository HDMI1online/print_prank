# Installieren & Flashen — T-Embed CC1101 Plus (STABIL v2.0.0)

**Wichtig:** Der vorherige Build kam vom `main`-HEAD und war instabil (Hängen/
Crashen). Diese Version ist der **stabile Release v2.0.0** des Flipper-Zero-ESP32-
Ports — genau der Tag, den deine projector_ok-README als Zielfirmware nennt. Fap und
Firmware stammen aus **demselben v2.0.0-Build**, ABI passt garantiert
(`[OK] All 85 symbols resolved`).

## 1) Stabile Firmware flashen (behebt das Crashen)
1. T-Embed per USB-C anstecken. Port meist `/dev/ttyACM0` (`ls /dev/ttyACM*`).
2. In einer **aktivierten ESP-IDF-5.4.1-Umgebung** (wegen esptool), sonst vorher
   `pip install esptool`:
   ```sh
   cd firmware
   ./flash.sh /dev/ttyACM0
   ```
   Hängt der Reset: BOOT halten, RST kurz tippen, BOOT lösen, dann flashen.

   Alternative ohne Terminal: Sor3nts Web-Flasher
   <https://sor3nt.github.io/interface.html> (Chrome/Edge) mit derselben v2.0.0.

## 2) WLAN verbinden + App starten
1. Am Gerät **zuerst** über das normale **WLAN-Menü der Firmware** mit deinem Netz
   verbinden. Die App bringt kein eigenes WLAN mit.
2. `dist/print_prank.fap` nach `/ext/apps/Tools/` kopieren.
3. **Apps → Tools → Printer Prank**.

## Bedienung
- **„Nicht im WLAN":** OK = erneut prüfen, Back = beenden. (Erst Firmware-WLAN
  verbinden.)
- **Druckerliste:** Rad wählt Kopien (1x/100x) / Drucker / Rescan, OK handelt,
  Back = App beenden.

> WLAN läuft bewusst **außerhalb** der App (über die Firmware), damit auf stabilem
> v2.0.0 kein Scan/Passwort/Tastatur-Kram nötig ist. Nur im eigenen/autorisierten
> Netz drucken. 100x = 100 echte Seiten.

## Selbst neu bauen (Referenz, v2.0.0)
```sh
# Port-Quellbaum auf Tag v2.0.0, ESP-IDF 5.4.1 aktiviert:
git clone -b v2.0.0 --depth 1 https://github.com/Sor3nt/Flipper-Zero-ESP32-Port.git
cp -r <dieser-ordner> Flipper-Zero-ESP32-Port/applications_user/print_prank
cd Flipper-Zero-ESP32-Port
idf.py -B build_t_embed set-target esp32s3
idf.py -B build_t_embed -DFLIPPER_BOARD=lilygo_t_embed_cc1101 reconfigure build
FAP_BOARD=lilygo_t_embed_cc1101 FAP_FW_BUILD_DIR=build_t_embed \
  ./buildFap.sh applications_user/print_prank
# -> build_t_embed/fap/print_prank.fap
```
