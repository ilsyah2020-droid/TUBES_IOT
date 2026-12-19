#include <Arduino.h>
#include <ArduinoJson.h>
#include <BLE2902.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <Chirale_TensorFlowLite.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "model_data.h"
#include "mel_bank.h"

// Pin sesuai rangkaian saat ini.
constexpr int MIC_SCK = 26;
constexpr int MIC_WS = 25;
constexpr int MIC_SD = 33;
constexpr int MOTOR_KIRI = 14;
constexpr int MOTOR_KANAN = 27;
constexpr bool AKTIF_HIGH = true;

// Nilai bawaan jika belum ada pengaturan tersimpan dari aplikasi DengarAman.
constexpr float MIN_RMS_DEFAULT = 150.0f;
constexpr float MIN_SKOR_DEFAULT = 0.85f;
constexpr uint8_t KEKUATAN_GLOBAL_DEFAULT = 100;
constexpr uint32_t PULSA_MS_DEFAULT = 150;
constexpr uint32_t JEDA_PULSA_MS_DEFAULT = 120;
constexpr uint32_t JEDA_AMAN_MS_DEFAULT = 5000;
constexpr uint8_t GETAR_KONTINU = 255;

constexpr float AMBANG_ARAH = 0.15f;  // Di sekitar nol: Seimbang.
constexpr uint32_t PWM_FREQ_HZ = 20000;
constexpr uint8_t PWM_RES_BIT = 8;
constexpr size_t ARENA_SIZE = 24 * 1024;  // Model butuh ~11,8 KB; sisakan RAM internal untuk BLE.

// Konfigurasi BLE GATT sesuai aplikasi Flutter DengarAman.
constexpr char BLE_DEVICE_NAME[] = "SSIES-ESP32";
constexpr char SERVICE_UUID[] = "4fafc201-1fb5-459e-8fcc-c5c9c331914b";
constexpr char CONFIG_CHAR_UUID[] = "beb5483e-36e1-4688-b7f5-ea07361b26a8";
constexpr char COMMAND_CHAR_UUID[] = "c3a1f201-36e1-4688-b7f5-ea07361b26a9";
constexpr char STATUS_CHAR_UUID[] = "d4b2a302-36e1-4688-b7f5-ea07361b26aa";

constexpr uint8_t KELAS_DARI_OUTPUT[] = { 0, 1, 2, 3, 4 };
constexpr size_t JUMLAH_OUTPUT =
  sizeof(KELAS_DARI_OUTPUT) / sizeof(KELAS_DARI_OUTPUT[0]);

constexpr uint8_t KEKUATAN_KELAS_DEFAULT[JUMLAH_OUTPUT] = { 0, 100, 100, 100, 100 };
constexpr uint8_t JUMLAH_GETAR_DEFAULT[JUMLAH_OUTPUT] = { 0, 1, 2, 3, GETAR_KONTINU };

const char *const NAMA_KELAS[JUMLAH_OUTPUT] = {
  "Hening / suara latar", "Klakson", "Sirene", "Teriakan", "Bayi menangis"
};

// Konfigurasi fitur untuk model INT8 dengan input [1, 12, 80, 1].
constexpr int SAMPLE_RATE = 16000;
constexpr int N_FFT = 1024;
constexpr int FRAME = 12;
constexpr int MEL = 80;
// Periksa jendela baru setiap 3 blok = 192 ms pada 16 kHz.
constexpr int LANGKAH_FRAME = 3;
// Jumlah hasil berturut-turut tanpa alarm sebelum kelas yang sama bisa dipicu lagi.
constexpr uint8_t FRAME_TANPA_ALARM = 2;
constexpr float LOG_FLOOR = 1e-10f;

struct PengaturanAlat {
  float minRms = MIN_RMS_DEFAULT;
  float minSkor = MIN_SKOR_DEFAULT;
  uint8_t kekuatanGlobal = KEKUATAN_GLOBAL_DEFAULT;
  uint8_t kekuatanKelas[JUMLAH_OUTPUT] = {
    KEKUATAN_KELAS_DEFAULT[0], KEKUATAN_KELAS_DEFAULT[1],
    KEKUATAN_KELAS_DEFAULT[2], KEKUATAN_KELAS_DEFAULT[3], KEKUATAN_KELAS_DEFAULT[4]
  };
  uint8_t jumlahGetarKelas[JUMLAH_OUTPUT] = {
    JUMLAH_GETAR_DEFAULT[0], JUMLAH_GETAR_DEFAULT[1],
    JUMLAH_GETAR_DEFAULT[2], JUMLAH_GETAR_DEFAULT[3], JUMLAH_GETAR_DEFAULT[4]
  };
  uint32_t pulsaMs = PULSA_MS_DEFAULT;
  uint32_t jedaPulsaMs = JEDA_PULSA_MS_DEFAULT;
  uint32_t jedaAmanMs = JEDA_AMAN_MS_DEFAULT;
};

I2SClass i2s;
Preferences prefs;
tflite::MicroMutableOpResolver<7> resolver;
tflite::MicroInterpreter *interpreter = nullptr;
TfLiteTensor *input = nullptr;
TfLiteTensor *output = nullptr;

BLEServer *bleServer = nullptr;
BLECharacteristic *configChar = nullptr;
BLECharacteristic *commandChar = nullptr;
BLECharacteristic *statusChar = nullptr;

portMUX_TYPE bleMux = portMUX_INITIALIZER_UNLOCKED;
char bufConfigMasuk[384] = {};
char bufCommandMasuk[128] = {};
volatile bool adaConfigBaru = false;
volatile bool adaCommandBaru = false;
volatile bool bleTerhubung = false;
volatile bool perluMulaiIklan = false;

PengaturanAlat pengaturan;

int32_t stereo[N_FFT * 2];
float re[N_FFT], im[N_FFT];
bool pwmSiap = false;
float hann[N_FFT];
int melAwal[MEL], melAkhir[MEL];

int8_t fiturAudio[FRAME][MEL];
float rmsKiri[FRAME], rmsKanan[FRAME], arahAudio[FRAME];
int posisiFrame = 0, frameTerisi = 0, frameBaru = 0;

uint8_t kelasAktif = 0, kekuatanAktif = 0, hasilTanpaAlarm = 0, sisaPulsa = 0;
bool pulsaMenyala = false, modeKontinuAktif = false, motorSedangMenyala = false;
bool sisiKiri = false, sisiKanan = false;
uint32_t waktuTahapMotor = 0;

bool jedaAmanAktif = false;
uint32_t mulaiAmanMs = 0;

uint8_t kelasStatusTerakhir = 0;
float skorStatusTerakhir = 0.0f;
const char *arahStatusTerakhir = "-";
uint32_t waktuStatusBleTerakhir = 0;

uint8_t dutyMati() {
  return AKTIF_HIGH ? 0 : 255;
}

uint8_t dutyDariPersen(uint8_t persen) {
  const uint8_t p = persen > 100 ? 100 : persen;
  const uint8_t aktif = static_cast<uint8_t>((static_cast<uint16_t>(p) * 255U + 50U) / 100U);
  return AKTIF_HIGH ? aktif : static_cast<uint8_t>(255U - aktif);
}

uint8_t kekuatanUntukKelas(uint8_t kelas) {
  if (kelas >= JUMLAH_OUTPUT) return 0;
  const uint8_t global = pengaturan.kekuatanGlobal > 100 ? 100 : pengaturan.kekuatanGlobal;
  const uint8_t perKelas = pengaturan.kekuatanKelas[kelas] > 100 ? 100 : pengaturan.kekuatanKelas[kelas];
  return static_cast<uint8_t>((static_cast<uint16_t>(global) * perKelas + 50U) / 100U);
}

void motor(bool kiri, bool kanan, uint8_t persen = 0) {
  motorSedangMenyala = (kiri || kanan) && (persen > 0);
  if (pwmSiap) {
    ledcWrite(MOTOR_KIRI, kiri ? dutyDariPersen(persen) : dutyMati());
    ledcWrite(MOTOR_KANAN, kanan ? dutyDariPersen(persen) : dutyMati());
    return;
  }
  digitalWrite(MOTOR_KIRI, (kiri && persen > 0) == AKTIF_HIGH ? HIGH : LOW);
  digitalWrite(MOTOR_KANAN, (kanan && persen > 0) == AKTIF_HIGH ? HIGH : LOW);
}

void kirimStatusBle(uint8_t kelas, float skor, const char *arah, bool motorAktif, bool paksa = false) {
  if (statusChar == nullptr) return;

  const uint32_t sekarang = millis();
  if (!paksa && (sekarang - waktuStatusBleTerakhir) < 400) return;
  waktuStatusBleTerakhir = sekarang;

  JsonDocument doc;
  doc["kelas"] = kelas;
  doc["nama"] = kelas < JUMLAH_OUTPUT ? NAMA_KELAS[kelas] : "Tidak dikenal";
  doc["skor"] = roundf(constrain(skor, 0.0f, 1.0f) * 100.0f) / 100.0f;
  doc["arah"] = arah ? arah : "-";
  doc["motor_aktif"] = motorAktif;

  char payload[192];
  const size_t n = serializeJson(doc, payload, sizeof(payload));
  if (n == 0 || n >= sizeof(payload)) return;

  statusChar->setValue(reinterpret_cast<uint8_t *>(payload), n);
  if (bleTerhubung) statusChar->notify();
}

void hentikanGetar() {
  const bool sebelumnyaMenyala = motorSedangMenyala;
  motor(false, false, 0);
  kelasAktif = 0;
  kekuatanAktif = 0;
  hasilTanpaAlarm = 0;
  sisaPulsa = 0;
  pulsaMenyala = false;
  modeKontinuAktif = false;
  if (sebelumnyaMenyala) {
    kirimStatusBle(kelasStatusTerakhir, skorStatusTerakhir, arahStatusTerakhir, false, true);
  }
}

void rapikanPengaturan() {
  pengaturan.minRms = constrain(pengaturan.minRms, 50.0f, 500.0f);
  pengaturan.minSkor = constrain(pengaturan.minSkor, 0.60f, 0.95f);
  if (pengaturan.kekuatanGlobal > 100) pengaturan.kekuatanGlobal = 100;
  for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
    if (pengaturan.kekuatanKelas[i] > 100) pengaturan.kekuatanKelas[i] = 100;
    uint8_t jml = pengaturan.jumlahGetarKelas[i];
    if (jml != GETAR_KONTINU && jml > 10) jml = 10;
    pengaturan.jumlahGetarKelas[i] = jml;
  }
  pengaturan.pulsaMs = constrain(pengaturan.pulsaMs, 50UL, 2000UL);
  pengaturan.jedaPulsaMs = constrain(pengaturan.jedaPulsaMs, 0UL, 2000UL);
  pengaturan.jedaAmanMs = constrain(pengaturan.jedaAmanMs, 0UL, 60000UL);
}

void muatPengaturan() {
  if (prefs.begin("ssies", true)) {
    pengaturan.minRms = prefs.getFloat("min_rms", MIN_RMS_DEFAULT);
    pengaturan.minSkor = prefs.getFloat("min_skor", MIN_SKOR_DEFAULT);
    pengaturan.kekuatanGlobal = prefs.getUChar("kek_global", KEKUATAN_GLOBAL_DEFAULT);
    pengaturan.pulsaMs = prefs.getULong("pulsa_ms", PULSA_MS_DEFAULT);
    pengaturan.jedaPulsaMs = prefs.getULong("jeda_pulsa", JEDA_PULSA_MS_DEFAULT);
    pengaturan.jedaAmanMs = prefs.getULong("jeda_aman", JEDA_AMAN_MS_DEFAULT);
    for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
      char keyKek[12];
      char keyJml[12];
      snprintf(keyKek, sizeof(keyKek), "kek_%u", static_cast<unsigned>(i));
      snprintf(keyJml, sizeof(keyJml), "jml_%u", static_cast<unsigned>(i));
      pengaturan.kekuatanKelas[i] = prefs.getUChar(keyKek, KEKUATAN_KELAS_DEFAULT[i]);
      pengaturan.jumlahGetarKelas[i] = prefs.getUChar(keyJml, JUMLAH_GETAR_DEFAULT[i]);
    }
    prefs.end();
  }
  rapikanPengaturan();
}

void simpanPengaturan() {
  if (!prefs.begin("ssies", false)) return;
  prefs.putFloat("min_rms", pengaturan.minRms);
  prefs.putFloat("min_skor", pengaturan.minSkor);
  prefs.putUChar("kek_global", pengaturan.kekuatanGlobal);
  prefs.putULong("pulsa_ms", pengaturan.pulsaMs);
  prefs.putULong("jeda_pulsa", pengaturan.jedaPulsaMs);
  prefs.putULong("jeda_aman", pengaturan.jedaAmanMs);
  for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
    char keyKek[12];
    char keyJml[12];
    snprintf(keyKek, sizeof(keyKek), "kek_%u", static_cast<unsigned>(i));
    snprintf(keyJml, sizeof(keyJml), "jml_%u", static_cast<unsigned>(i));
    prefs.putUChar(keyKek, pengaturan.kekuatanKelas[i]);
    prefs.putUChar(keyJml, pengaturan.jumlahGetarKelas[i]);
  }
  prefs.end();
}

String buatJsonConfig() {
  JsonDocument doc;
  doc["min_rms"] = lroundf(pengaturan.minRms);
  doc["min_skor"] = roundf(pengaturan.minSkor * 100.0f) / 100.0f;
  doc["kekuatan_global"] = pengaturan.kekuatanGlobal;

  JsonArray kek = doc["kekuatan_kelas"].to<JsonArray>();
  JsonArray jml = doc["jumlah_getar_kelas"].to<JsonArray>();
  for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
    kek.add(pengaturan.kekuatanKelas[i]);
    jml.add(pengaturan.jumlahGetarKelas[i]);
  }

  doc["pulsa_ms"] = pengaturan.pulsaMs;
  doc["jeda_pulsa_ms"] = pengaturan.jedaPulsaMs;
  doc["jeda_aman_ms"] = pengaturan.jedaAmanMs;

  String out;
  serializeJson(doc, out);
  return out;
}

bool terapkanJsonConfig(const char *jsonText) {
  JsonDocument doc;
  if (deserializeJson(doc, jsonText)) return false;

  if (doc["min_rms"].is<float>()) pengaturan.minRms = doc["min_rms"].as<float>();
  if (doc["min_skor"].is<float>()) pengaturan.minSkor = doc["min_skor"].as<float>();
  if (doc["kekuatan_global"].is<int>()) {
    const int v = doc["kekuatan_global"].as<int>();
    pengaturan.kekuatanGlobal = static_cast<uint8_t>(constrain(v, 0, 100));
  }

  if (doc["kekuatan_kelas"].is<JsonArray>()) {
    JsonArray arr = doc["kekuatan_kelas"].as<JsonArray>();
    if (arr.size() == JUMLAH_OUTPUT) {
      for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
        if (arr[i].is<int>()) {
          pengaturan.kekuatanKelas[i] = static_cast<uint8_t>(constrain(arr[i].as<int>(), 0, 100));
        }
      }
    }
  }

  if (doc["jumlah_getar_kelas"].is<JsonArray>()) {
    JsonArray arr = doc["jumlah_getar_kelas"].as<JsonArray>();
    if (arr.size() == JUMLAH_OUTPUT) {
      for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
        if (arr[i].is<int>()) {
          const int v = arr[i].as<int>();
          pengaturan.jumlahGetarKelas[i] =
            v == GETAR_KONTINU ? GETAR_KONTINU : static_cast<uint8_t>(constrain(v, 0, 10));
        }
      }
    }
  }

  if (doc["pulsa_ms"].is<long>()) {
    pengaturan.pulsaMs = static_cast<uint32_t>(constrain(doc["pulsa_ms"].as<long>(), 50L, 2000L));
  }
  if (doc["jeda_pulsa_ms"].is<long>()) {
    pengaturan.jedaPulsaMs = static_cast<uint32_t>(constrain(doc["jeda_pulsa_ms"].as<long>(), 0L, 2000L));
  }
  if (doc["jeda_aman_ms"].is<long>()) {
    pengaturan.jedaAmanMs = static_cast<uint32_t>(constrain(doc["jeda_aman_ms"].as<long>(), 0L, 60000L));
  }

  rapikanPengaturan();
  simpanPengaturan();
  if (configChar != nullptr) {
    configChar->setValue(buatJsonConfig());
  }
  return true;
}

void tombolAman() {
  hentikanGetar();
  if (pengaturan.jedaAmanMs > 0) {
    jedaAmanAktif = true;
    mulaiAmanMs = millis();
  } else {
    jedaAmanAktif = false;
  }
  kirimStatusBle(kelasStatusTerakhir, skorStatusTerakhir, arahStatusTerakhir, false, true);
  Serial.printf("Tombol Aman: motor dimatikan (%lu ms).\n",
                static_cast<unsigned long>(pengaturan.jedaAmanMs));
}

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *pServer) override {
    bleTerhubung = true;
  }
  void onDisconnect(BLEServer *pServer) override {
    bleTerhubung = false;
    perluMulaiIklan = true;
  }
};

class ConfigCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *pCharacteristic) override {
    const String val = pCharacteristic->getValue();
    if (val.length() == 0 || val.length() >= sizeof(bufConfigMasuk)) return;
    portENTER_CRITICAL(&bleMux);
    memcpy(bufConfigMasuk, val.c_str(), val.length() + 1);
    adaConfigBaru = true;
    portEXIT_CRITICAL(&bleMux);
  }
};

class CommandCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *pCharacteristic) override {
    const String val = pCharacteristic->getValue();
    if (val.length() == 0 || val.length() >= sizeof(bufCommandMasuk)) return;
    portENTER_CRITICAL(&bleMux);
    memcpy(bufCommandMasuk, val.c_str(), val.length() + 1);
    adaCommandBaru = true;
    portEXIT_CRITICAL(&bleMux);
  }
};

void mulaiBle() {
  BLEDevice::init(BLE_DEVICE_NAME);
  BLEDevice::setMTU(247);

  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new ServerCallbacks());
#if !defined(CONFIG_BT_NIMBLE_EXT_ADV) || defined(CONFIG_BLUEDROID_ENABLED)
  bleServer->advertiseOnDisconnect(true);
#endif

  BLEService *service = bleServer->createService(SERVICE_UUID);
  configChar = service->createCharacteristic(
    CONFIG_CHAR_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  configChar->setCallbacks(new ConfigCallbacks());
  configChar->setValue(buatJsonConfig());

  commandChar = service->createCharacteristic(
    COMMAND_CHAR_UUID,
    BLECharacteristic::PROPERTY_WRITE);
  commandChar->setCallbacks(new CommandCallbacks());

  statusChar = service->createCharacteristic(
    STATUS_CHAR_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  statusChar->addDescriptor(new BLE2902());
  kirimStatusBle(0, 0.0f, "-", false, true);

  service->start();
  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
}

void prosesBle() {
  if (perluMulaiIklan) {
    perluMulaiIklan = false;
    BLEDevice::startAdvertising();
    Serial.println("BLE terputus. Mulai advertising ulang.");
  }

  if (adaConfigBaru) {
    char salinan[sizeof(bufConfigMasuk)];
    portENTER_CRITICAL(&bleMux);
    memcpy(salinan, bufConfigMasuk, sizeof(salinan));
    adaConfigBaru = false;
    portEXIT_CRITICAL(&bleMux);

    if (terapkanJsonConfig(salinan)) {
      Serial.println("Pengaturan BLE diterima & disimpan permanen.");
    } else {
      Serial.println("Format JSON pengaturan BLE tidak valid.");
    }
  }

  if (adaCommandBaru) {
    char salinan[sizeof(bufCommandMasuk)];
    portENTER_CRITICAL(&bleMux);
    memcpy(salinan, bufCommandMasuk, sizeof(salinan));
    adaCommandBaru = false;
    portEXIT_CRITICAL(&bleMux);

    JsonDocument doc;
    if (!deserializeJson(doc, salinan)) {
      const char *aksi = doc["aksi"] | "";
      if (strcasecmp(aksi, "aman") == 0) {
        tombolAman();
      }
    } else if (strcasecmp(salinan, "aman") == 0) {
      tombolAman();
    }
  }
}

void gagal(const char *pesan) {
  hentikanGetar();
  Serial.printf("ERROR: %s\n", pesan);
  while (true) delay(1000);
}

bool bacaAudio() {
  size_t total = 0;

  while (total < sizeof(stereo)) {
    const size_t n = i2s.readBytes(
      reinterpret_cast<char *>(stereo) + total, sizeof(stereo) - total);
    if (n == 0) return false;
    total += n;
  }
  return true;
}

float sampel(int i, int kanal) {
  return static_cast<float>(stereo[2 * i + kanal] >> 16);
}

void fft() {
  for (int i = 1, j = 0; i < N_FFT; ++i) {
    int bit = N_FFT >> 1;
    while (j & bit) {
      j ^= bit;
      bit >>= 1;
    }
    j ^= bit;

    if (i < j) {
      const float r = re[i], q = im[i];
      re[i] = re[j];
      im[i] = im[j];
      re[j] = r;
      im[j] = q;
    }
  }

  for (int len = 2; len <= N_FFT; len *= 2) {
    const float sudut = -2.0f * PI / len;
    const float wr = cosf(sudut), wi = sinf(sudut);

    for (int i = 0; i < N_FFT; i += len) {
      float ur = 1.0f, ui = 0.0f;

      for (int j = 0; j < len / 2; ++j) {
        const int k = i + j, m = k + len / 2;
        const float tr = ur * re[m] - ui * im[m];
        const float ti = ur * im[m] + ui * re[m];

        re[m] = re[k] - tr;
        im[m] = im[k] - ti;
        re[k] += tr;
        im[k] += ti;

        const float berikutUr = ur * wr - ui * wi;
        ui = ur * wi + ui * wr;
        ur = berikutUr;
      }
    }
  }
}

const char *namaArah(float arah) {
  if (arah > AMBANG_ARAH) return "Kiri";
  if (arah < -AMBANG_ARAH) return "Kanan";
  return "Seimbang";
}

void perbaruiMotor() {
  if (sisaPulsa == 0) return;

  const uint32_t sekarang = millis();
  const uint32_t durasi = pulsaMenyala ? pengaturan.pulsaMs : pengaturan.jedaPulsaMs;
  if (sekarang - waktuTahapMotor < durasi) return;

  waktuTahapMotor = sekarang;
  if (pulsaMenyala) {
    motor(false, false, 0);
    pulsaMenyala = false;
    --sisaPulsa;
    if (sisaPulsa == 0) {
      kirimStatusBle(kelasStatusTerakhir, skorStatusTerakhir, arahStatusTerakhir, false, true);
    }
  } else {
    motor(sisiKiri, sisiKanan, kekuatanAktif);
    pulsaMenyala = true;
  }
}

void terimaHasil(uint8_t kelas, float skor, float arah) {
  if (jedaAmanAktif) {
    if ((millis() - mulaiAmanMs) < pengaturan.jedaAmanMs) {
      return;
    }
    jedaAmanAktif = false;
  }

  if (kelas == 0) {
    if (kelasAktif != 0 && hasilTanpaAlarm < FRAME_TANPA_ALARM) {
      ++hasilTanpaAlarm;
    }
    if (hasilTanpaAlarm >= FRAME_TANPA_ALARM && sisaPulsa == 0) {
      hentikanGetar();
    }
    return;
  }

  hasilTanpaAlarm = 0;
  const uint8_t targetGetar = kelas < JUMLAH_OUTPUT ? pengaturan.jumlahGetarKelas[kelas] : 0;
  const uint8_t kekuatan = kekuatanUntukKelas(kelas);
  if (targetGetar == 0 || kekuatan == 0) {
    if (modeKontinuAktif && sisaPulsa == 0) hentikanGetar();
    return;
  }

  if (modeKontinuAktif && kelas == kelasAktif && targetGetar == GETAR_KONTINU && sisaPulsa == 0) {
    sisiKiri = arah >= -AMBANG_ARAH;
    sisiKanan = arah <= AMBANG_ARAH;
    kekuatanAktif = kekuatan;
    motor(sisiKiri, sisiKanan, kekuatanAktif);
    return;
  }

  // Selesaikan urutan pulsa yang sedang berjalan agar jumlahnya tetap utuh.
  if (kelas == kelasAktif || sisaPulsa != 0) return;

  kelasAktif = kelas;
  kekuatanAktif = kekuatan;
  sisiKiri = arah >= -AMBANG_ARAH;
  sisiKanan = arah <= AMBANG_ARAH;
  modeKontinuAktif = (targetGetar == GETAR_KONTINU);
  sisaPulsa = modeKontinuAktif ? 0 : targetGetar;
  pulsaMenyala = !modeKontinuAktif;
  waktuTahapMotor = millis();
  motor(sisiKiri, sisiKanan, kekuatanAktif);
  kirimStatusBle(kelasAktif, skor, namaArah(arah), true, true);
  Serial.printf("Deteksi: kelas %u %s | Motor mulai | %s | Kekuatan %u%%\n",
                static_cast<unsigned>(kelasAktif), NAMA_KELAS[kelasAktif],
                namaArah(arah), static_cast<unsigned>(kekuatanAktif));
}

void setup() {
  pinMode(MOTOR_KIRI, OUTPUT);
  pinMode(MOTOR_KANAN, OUTPUT);
  digitalWrite(MOTOR_KIRI, AKTIF_HIGH ? LOW : HIGH);
  digitalWrite(MOTOR_KANAN, AKTIF_HIGH ? LOW : HIGH);
  Serial.begin(115200);

  if (!ledcAttach(MOTOR_KIRI, PWM_FREQ_HZ, PWM_RES_BIT) ||
      !ledcAttach(MOTOR_KANAN, PWM_FREQ_HZ, PWM_RES_BIT)) {
    gagal("PWM motor gagal diinisialisasi");
  }
  pwmSiap = true;
  hentikanGetar();
  delay(200);

  muatPengaturan();

  const tflite::Model *model = tflite::GetModel(model_data);
  if (model->version() != TFLITE_SCHEMA_VERSION) gagal("Schema model berbeda");

  i2s.setPins(MIC_SCK, MIC_WS, -1, MIC_SD);
  bool i2sSiap = false;
  for (int percobaan = 0; percobaan < 3; ++percobaan) {
    if (i2s.begin(I2S_MODE_STD, SAMPLE_RATE,
                  I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO)) {
      i2sSiap = true;
      break;
    }
    delay(200);
  }
  if (!i2sSiap) {
    gagal("I2S gagal diinisialisasi");
  }
  i2s.setTimeout(150);

  auto *arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(
    16, ARENA_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (arena == nullptr) gagal("RAM internal tidak cukup untuk tensor arena");

  if (resolver.AddMul() != kTfLiteOk || resolver.AddAdd() != kTfLiteOk || resolver.AddConv2D() != kTfLiteOk || resolver.AddMaxPool2D() != kTfLiteOk || resolver.AddMean() != kTfLiteOk || resolver.AddFullyConnected() != kTfLiteOk || resolver.AddSoftmax() != kTfLiteOk) {
    gagal("Operator model gagal didaftarkan");
  }

  static tflite::MicroInterpreter instance(model, resolver, arena, ARENA_SIZE);
  interpreter = &instance;
  if (interpreter->AllocateTensors() != kTfLiteOk) gagal("AllocateTensors gagal");
  input = interpreter->input(0);
  output = interpreter->output(0);

  if (!input || !output || input->type != kTfLiteInt8 || output->type != kTfLiteInt8 || input->bytes != FRAME * MEL || output->bytes != JUMLAH_OUTPUT || input->params.scale <= 0.0f || output->params.scale <= 0.0f) {
    gagal("Tipe, ukuran, atau skala tensor tidak cocok");
  }

  for (int i = 0; i < N_FFT; ++i) {
    hann[i] = 0.5f - 0.5f * cosf(2.0f * PI * i / (N_FFT - 1));
  }
  for (int m = 0; m < MEL; ++m) {
    int awal = 0, akhir = N_FFT / 2;
    while (awal < akhir && mel_bank[awal][m] == 0.0f) ++awal;
    while (akhir > awal && mel_bank[akhir - 1][m] == 0.0f) --akhir;
    melAwal[m] = awal;
    melAkhir[m] = akhir;
  }

  mulaiBle();

  Serial.printf("Siap. BLE '%s' & deteksi aktif (tanpa command). Arena: %u byte.\n",
                BLE_DEVICE_NAME, static_cast<unsigned>(interpreter->arena_used_bytes()));
}

void prosesBlok() {
  float mean[2] = {}, rms[2] = {};
  for (int i = 0; i < N_FFT; ++i) {
    for (int ch = 0; ch < 2; ++ch) mean[ch] += sampel(i, ch) / N_FFT;
  }
  for (int i = 0; i < N_FFT; ++i) {
    for (int ch = 0; ch < 2; ++ch) {
      const float v = sampel(i, ch) - mean[ch];
      rms[ch] += v * v / N_FFT;
    }
  }

  rms[0] = sqrtf(rms[0]);
  rms[1] = sqrtf(rms[1]);
  rmsKiri[posisiFrame] = rms[0];
  rmsKanan[posisiFrame] = rms[1];
  arahAudio[posisiFrame] = (rms[0] - rms[1]) / (rms[0] + rms[1] + 1e-9f);

  const int kanal = rms[0] >= rms[1] ? 0 : 1;
  for (int i = 0; i < N_FFT; ++i) {
    re[i] = (sampel(i, kanal) - mean[kanal]) * hann[i];
    im[i] = 0.0f;
  }
  fft();
  for (int k = 0; k < N_FFT / 2; ++k) re[k] = hypotf(re[k], im[k]);

  for (int m = 0; m < MEL; ++m) {
    float mel = 0.0f;
    for (int k = melAwal[m]; k < melAkhir[m]; ++k) mel += re[k] * mel_bank[k][m];

    // Rescaling sudah ada di dalam model.
    const float fitur = 10.0f * log10f(fmaxf(mel, LOG_FLOOR));
    const long q = lroundf(fitur / input->params.scale) + input->params.zero_point;
    fiturAudio[posisiFrame][m] =
      static_cast<int8_t>(constrain(q, -128L, 127L));
  }

  posisiFrame = (posisiFrame + 1) % FRAME;
}

void nilaiJendela() {
  float kiri = 0, kanan = 0, arah = 0;
  for (int frame = 0; frame < FRAME; ++frame) {
    kiri += rmsKiri[frame];
    kanan += rmsKanan[frame];
    arah += arahAudio[frame];
  }
  kiri /= FRAME;
  kanan /= FRAME;
  arah /= FRAME;
  const bool suaraCukup = fmaxf(kiri, kanan) >= pengaturan.minRms;
  if (!suaraCukup) {
    terimaHasil(0, 0.0f, arah);
    return;
  }

  for (int frame = 0; frame < FRAME; ++frame) {
    memcpy(input->data.int8 + frame * MEL, fiturAudio[(posisiFrame + frame) % FRAME], MEL);
  }
  if (interpreter->Invoke() != kTfLiteOk) {
    hentikanGetar();
    Serial.println("Inferensi gagal.");
    return;
  }
  perbaruiMotor();

  float skor[JUMLAH_OUTPUT];
  size_t terbaik = 0;
  for (size_t i = 0; i < JUMLAH_OUTPUT; ++i) {
    skor[i] = (output->data.int8[i] - output->params.zero_point) * output->params.scale;
    if (skor[i] > skor[terbaik]) terbaik = i;
  }

  const uint8_t kelas = KELAS_DARI_OUTPUT[terbaik];
  const float skorTerbaik = skor[terbaik];
  const bool diterima = kelas != 0 && skorTerbaik >= pengaturan.minSkor;
  const char *arahTeks = namaArah(arah);

  kelasStatusTerakhir = kelas;
  skorStatusTerakhir = skorTerbaik;
  arahStatusTerakhir = arahTeks;

  terimaHasil(diterima ? kelas : 0, skorTerbaik, arah);
  kirimStatusBle(kelas, skorTerbaik, arahTeks, motorSedangMenyala, false);
  Serial.printf("RMS L=%.0f R=%.0f | %s %.0f%% | %s | %s\n",
                kiri, kanan, NAMA_KELAS[kelas], 100.0f * skorTerbaik,
                diterima ? "GETAR" : "Abaikan", arahTeks);
}

void loop() {
  prosesBle();
  perbaruiMotor();
  if (!bacaAudio()) {
    hentikanGetar();
    posisiFrame = frameTerisi = frameBaru = 0;
    Serial.println("Pembacaan audio gagal.");
    return;
  }

  perbaruiMotor();
  prosesBlok();
  if (frameTerisi < FRAME) ++frameTerisi;
  ++frameBaru;
  if (frameTerisi == FRAME && frameBaru >= LANGKAH_FRAME) {
    frameBaru = 0;
    nilaiJendela();
  }
  perbaruiMotor();
}
