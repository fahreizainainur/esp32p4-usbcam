# PurrStation – Test USB Camera Web Stream (ESP32-P4)

Firmware uji untuk menampilkan video **kamera USB UVC (MJPEG)** yang dicolok ke
**Waveshare ESP32-P4** secara langsung di browser melalui WiFi.

ESP32-P4 bertindak sebagai **USB Host**, menerima frame MJPEG dari webcam, lalu
menyajikannya lewat web server bawaan (halaman viewer, snapshot, dan live stream).

---

## Fitur

- USB Host UVC: kamera dideteksi otomatis saat dicolok, dan stream dibuka ulang
  otomatis jika kamera dicabut lalu dicolok lagi.
- Pemilihan resolusi otomatis dari descriptor kamera (prioritas 640x480 MJPEG,
  maksimal 1280x720), dengan daftar mode cadangan.
- Watchdog: jika stream terbuka tapi tidak ada frame dalam 5 detik, mode berikutnya dicoba.
- Web viewer dengan status kamera, resolusi, FPS kamera, dan FPS stream.
- Live stream MJPEG (multi-client) di port terpisah agar halaman tetap responsif.
- Snapshot foto JPEG tunggal.
- Pembatas FPS stream untuk menghemat bandwidth WiFi.

## Hardware

| Komponen | Keterangan |
|---|---|
| Board | Waveshare ESP32-P4 (chip rev v3.x, flash 32 MB, PSRAM) |
| WiFi | ESP32-C6 companion on-board, lewat **esp-hosted** (SDIO) |
| Kamera | Webcam USB **UVC** yang mendukung format **MJPEG** |
| Port | Kamera dicolok ke port **USB-A (USB 2.0 High-Speed)** board |

> Pastikan board mendapat daya yang cukup, karena kamera USB mengambil daya dari board.

## Software

- **ESP-IDF v6.0.2**
- Dependensi (otomatis diunduh oleh IDF Component Manager, lihat `main/idf_component.yml`):
  - `espressif/esp_wifi_remote`
  - `espressif/esp_hosted`
  - `espressif/usb` `^1.6.1`
- Driver UVC **lokal yang sudah ditambal** di `components/usb_host_uvc`
  (salinan `espressif/usb_host_uvc` v2.6.1). Driver ini melewati endpoint isochronous
  *high-bandwidth* yang belum didukung host USB ESP32-P4 di IDF v6.0.2.
  Detail ada di [`components/usb_host_uvc/README_PATCH.md`](components/usb_host_uvc/README_PATCH.md).

## Struktur Folder

```
test_usbcam/
├── CMakeLists.txt
├── sdkconfig.defaults        # konfigurasi dasar (esp-hosted, PSRAM, flash, USB, buffer TCP)
├── dependencies.lock
├── main/
│   ├── CMakeLists.txt
│   ├── idf_component.yml     # dependensi component manager
│   └── test_usbcam_main.c    # program utama (USB UVC + WiFi + web server)
└── components/
    └── usb_host_uvc/         # driver UVC lokal (ditambal)
```

Folder `build/`, `managed_components/`, `.cache/`, dan file `sdkconfig` tidak ikut di
repo (dibuat ulang otomatis saat build).

## Konfigurasi

Buka `main/test_usbcam_main.c` dan isi kredensial WiFi (ESP32-P4 dan laptop harus
tersambung ke WiFi yang sama):

```c
#define WIFI_STA_SSID "YOUR_WIFI_SSID"
#define WIFI_STA_PASS "YOUR_WIFI_PASSWORD"
```

Pengaturan lain yang bisa diubah:

| Konstanta | Default | Fungsi |
|---|---|---|
| `STREAM_MAX_FPS` | `15` | Batas FPS yang dikirim ke browser (turunkan jika WiFi lambat) |
| `k_uvc_modes[]` | 640x480@30, 640x480@15, 1280x720@15, 800x600@15, 320x240@30 | Mode cadangan yang dicoba berurutan |
| `UVC_FRAME_BUF_SIZE` | 1 MB | Ukuran maksimal satu frame MJPEG |
| `NO_FRAME_WATCHDOG_MS` | 5000 | Batas waktu tanpa frame sebelum mencoba mode lain |

## Build & Flash

Dari terminal ESP-IDF v6.0.2:

```bash
cd test_usbcam
idf.py set-target esp32p4
idf.py build
idf.py -p COMx flash monitor
```

Ganti `COMx` dengan port serial board.

## Cara Pakai

1. Flash firmware, buka serial monitor.
2. Tunggu log WiFi tersambung, akan muncul alamat IP, contoh:
   ```
   IP ESP32-P4      : 192.168.1.50
   Buka di browser  : http://192.168.1.50
   Stream langsung  : http://192.168.1.50:81/stream
   ```
3. Colok kamera USB ke port USB-A.
4. Buka `http://<IP>` di browser.

### Endpoint

| URL | Port | Keterangan |
|---|---|---|
| `/` | 80 | Halaman viewer (stream + status + tombol snapshot) |
| `/status` | 80 | JSON: `connected`, `res`, `fps`, `target_fps`, `stream_fps`, `stream_max`, `clients` |
| `/capture` | 80 | Snapshot satu foto JPEG |
| `/stream` | 81 | Live stream MJPEG (`multipart/x-mixed-replace`) |

## Troubleshooting

| Gejala | Kemungkinan penyebab / solusi |
|---|---|
| `Belum ada kamera UVC terdeteksi` | Pastikan kamera di port USB-A, kabel baik, dan daya board cukup. |
| `Kamera ini TIDAK mendukung MJPEG` | Program hanya mendukung MJPEG; gunakan webcam lain. |
| Stream terbuka tapi tidak ada frame | Biasanya endpoint ISOC high-bandwidth; pastikan driver lokal `components/usb_host_uvc` yang dipakai. Program otomatis mencoba mode lain. |
| `WiFi belum tersambung` | Cek SSID/password di kode dan jarak ke router. |
| Stream patah-patah | Turunkan `STREAM_MAX_FPS` atau resolusi; power save WiFi sudah dimatikan dan buffer TCP sudah diperbesar di `sdkconfig.defaults`. |

Jika mengubah `sdkconfig.defaults`, hapus file `sdkconfig` lalu build ulang agar
perubahan diterapkan.
