# scorboard-pingpong

Papan skor pingpong berbasis **ESP32 + Panel LED Matrix HUB75 64×32** dengan kontrol WebSocket real-time dari HP, pengaturan warna & nama rolling, standar aturan pertandingan pingpong, serta **OTA Update otomatis dari GitHub Release** maupun upload `.bin` offline via AP ESP32.

## Fitur Utama
- **Panel 64×32 HUB75 (Zero-Flicker Diff Buffer)**:
  - Skor besar (`12×20` px) dengan warna per pemain yang bisa diatur.
  - Warna **Set** otomatis senada dengan warna skor pemain masing-masing (tidak sama persis, tetap kontras).
  - **Nama pemain hingga 8 karakter** di bawah skor (`3×5` / `4×6` px): otomatis diam rapi jika muat, dan **rolling text** dengan margin bersih terhadap Skor & Set jika panjang.
  - **Penanda Pindah Bola (Servis)** deterministik standar ITTF (pindah tiap 2 poin, tiap 1 poin saat deuce `≥10–10`, tetap akurat saat revisi skor `−` atau `Undo`).
  - **Format Best of 3 / Best of 5 / Best of 7**.
  - **Tukar Posisi Otomatis + Kedip `TUKAR POSISI`**: aktif setiap akhir set (selama belum ada pemenang) dan pada **set penentu saat skor 5**.
  - **Pop-up Setup Pertandingan Baru** saat pertama terhubung & tombol **Konfirmasi Kemenangan** yang menjalankan animasi perayaan juara terus-menerus hingga wasit memulai pertandingan baru.
- **Menu Tersembunyi WiFi & OTA (`⚙ Menu WiFi & Update Firmware`)**:
  - **WiFi Manager (AP + STA)**: AP `SKOR_PINGPONG` (`pingpong123`, `http://192.168.4.1/`) + DNS Captive Portal selalu aktif, sekaligus bisa memindai & menyambung ke WiFi internet.
  - **Update Online dari GitHub**: klik **Periksa Pembaruan** → **Update Sekarang** (otomatis mengunduh `firmware.bin` terbaru dari GitHub Release `latest`).
  - **Upload Manual Offline (`.bin`)**: tetap bisa upload file `.bin` langsung dari HP via AP `SKOR_PINGPONG`.

## Cara Merilis Update Firmware Baru (Untuk Developer)
1. Edit kode di `SkorPingpongCepat/SkorPingpongCepat.ino`.
2. Naikkan `#define FW_VERSION` (misalnya `"2.0.0"` → `"2.0.1"`).
3. `git add . && git commit -m "deskripsi perubahan" && git push origin main`.
4. GitHub Actions (`.github/workflows/build-ota.yml`) otomatis mengompilasi `.bin` dan mempublikasikan `firmware.bin` + `version.json` ke GitHub Release `latest`.
5. Kabari pengguna untuk konekkan ESP32 ke WiFi internet → buka menu tersembunyi → **Periksa Pembaruan** → **Update Sekarang**.
