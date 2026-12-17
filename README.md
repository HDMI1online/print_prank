# Printer Prank

🚧 **Under development / work in progress** — not finished yet, things may change
or be broken. Meant as a **harmless prank among friends**: it prints "YOU GOT
PRANKED" on a printer in the same (your own/authorized) network — no data is read
or modified, it only prints one text page.

Finds network printers via **mDNS** and prints **`YOU GOT PRANKED`** on the
selected printer — choose **1x** (one page) or **100x** (a hundred pages).

Raw printing over **port 9100** (JetDirect/RAW): plain text + form feed. Prints
directly on practically all office/home laser and multifunction printers, no
driver needed. Pure PostScript-only devices may ignore plain text — then nothing
happens.

Target firmware: **stable v2.0.0** of the [Flipper-Zero-ESP32-Port](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port)
on the LilyGo T-Embed CC1101 (Plus). See `FLASHING.md`.

> Use only on your **own or explicitly authorized** network. 100x = 100 actual
> sheets of paper.

## Connect to Wi-Fi first (outside the app)
The app does **not** bring its own Wi-Fi setup. Connect the device **beforehand**
via the firmware's normal **Wi-Fi menu**. The app only reads the existing STA
connection (its own IP via `esp_netif`). If you're not connected, the app says
"Not on Wi-Fi" — connect, then press OK to check again.

## Installation
Copy `dist/print_prank.fap` (see [Releases](../../releases)) to `/ext/apps/Tools/`
on the SD card (USB storage, web filesystem, or qT-Embed).

## Controls (T-Embed: wheel = Up/Down, click = OK, side button = Back)
- **"Not on Wi-Fi":** OK = check again, Back = exit.
- **Printer list:**
  | Input | Effect |
  |---|---|
  | Turn wheel | Select **copies row**, **printer**, or **rescan** |
  | OK on "Copies" | Toggle 1x ↔ 100x |
  | OK on a printer | Send `YOU GOT PRANKED` to it |
  | OK on "Rescan" | Check Wi-Fi + search for printers again |
  | Back | Exit app (while printing: cancels) |

Flow: `Checking Wi-Fi` → (connected?) → `Searching printers (mDNS)` → printer list.

## How printer discovery works
mDNS query (`_ipp._tcp.local` + `_pdl-datastream._tcp.local`) as a unicast request
(QU bit). The printer's IP is the **sender** of the mDNS reply — no A-record
parsing needed (trick borrowed from the port's `wlan_printhijack.c`). Printing
always goes to **port 9100**, regardless of the advertised port. Max. 16 printers,
scan takes ~3.5 s.

## Building (v2.0.0)
```sh
git clone -b v2.0.0 --depth 1 https://github.com/Sor3nt/Flipper-Zero-ESP32-Port.git
cp -r <this-folder> Flipper-Zero-ESP32-Port/applications_user/print_prank
cd Flipper-Zero-ESP32-Port                       # ESP-IDF 5.4.1 activated
idf.py -B build_t_embed set-target esp32s3
idf.py -B build_t_embed -DFLIPPER_BOARD=lilygo_t_embed_cc1101 reconfigure build
FAP_BOARD=lilygo_t_embed_cc1101 FAP_FW_BUILD_DIR=build_t_embed \
  ./buildFap.sh applications_user/print_prank    # -> build_t_embed/fap/print_prank.fap
```

## Files
- `print_prank.c` — the complete app (mDNS scan, port-9100 printing, GUI)
- `application.fam` — app manifest
- `dist/print_prank.fap` — built app
- `firmware/` — stable v2.0.0 firmware + `flash.sh`
