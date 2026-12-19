# DengarAman — SSIES

Aplikasi pendamping Flutter untuk ESP32 TinyML SSIES melalui Bluetooth Low Energy (BLE).

## Fitur

- Scan BLE untuk perangkat bernama `SSIES-ESP32`, sambungkan, dan putuskan koneksi.
- Membaca config ESP32 saat konek dan mengirim pembaruan JSON ke karakteristik Config.
- Pengaturan `min_rms`, `min_skor`, kekuatan global, kekuatan tiap kelas, jumlah getar, durasi pulsa, jeda pulsa, dan jeda Aman.
- Tombol **Saya Aman** mengirim `{"aksi":"aman"}` agar firmware menghentikan motor dan menjalankan jeda senyap.
- Status real-time dari NOTIFY: kelas suara, skor, arah, dan motor aktif/mati.
- Status MTU BLE dan peringatan jika hasil negosiasi di bawah 247.

## Menjalankan

Di folder proyek, jalankan:

```sh
flutter pub get
flutter run
```

Jalankan di ponsel Android/iOS yang mendukung BLE. Web dan sebagian target desktop tercakup oleh scaffold, tetapi koneksi BLE aplikasi ini ditargetkan untuk Android/iOS.

## Kontrak GATT

- Service: `4fafc201-1fb5-459e-8fcc-c5c9c331914b`
- Config (READ/WRITE): `beb5483e-36e1-4688-b7f5-ea07361b26a8`
- Command (WRITE): sesuai UUID firmware SSIES
- Status (READ/NOTIFY): `d4b2a302-36e1-4688-b7f5-ea07361b26aa`

> **Periksa UUID Command:** UUID yang tertulis pada spesifikasi yang diterima tampak kurang satu digit sehingga bukan UUID standar 36 karakter. Aplikasi mencoba mencocokkan nilai itu, lalu memakai satu-satunya karakteristik WRITE selain Config sebagai fallback. Jika service memiliki beberapa karakteristik WRITE, perbaiki UUID Command pada kode agar cocok tepat dengan firmware.

Config yang dikirim memakai bentuk:

```json
{"min_rms":150,"min_skor":0.85,"kekuatan_global":100,"kekuatan_kelas":[0,100,100,100,100],"jumlah_getar_kelas":[0,1,2,3,255],"pulsa_ms":150,"jeda_pulsa_ms":120,"jeda_aman_ms":5000}
```

ESP32 bertanggung jawab menyimpan config secara permanen, mengendalikan dua motor kiri/kanan, menjalankan klasifikasi tiap 192 ms, dan tetap mendeteksi suara ketika ponsel terputus. Aplikasi hanya mengirim dan menampilkan data dari protokol tersebut.

## Catatan perangkat

- `flutter_blue_plus` versi 2.3.16 digunakan untuk BLE; izin Android dan deskripsi izin Bluetooth iOS sudah ditambahkan.
- MTU diminta 247 saat koneksi Android. Nilai aktual tetap mengikuti dukungan ponsel dan negosiasi BLE; iOS dapat menegosiasikan MTU yang lebih rendah.
- Tombol **Tes Getaran Ponsel** hanya mengetes haptik ponsel. Spesifikasi firmware belum menyediakan command untuk mengetes motor headphone secara manual.
- Jika perangkat tidak ditemukan, pastikan ESP32 sedang mengiklankan nama BLE yang tepat dan service UUID aktif.
