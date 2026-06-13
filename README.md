# BIL304 İşletim Sistemleri Projesi 1 - Güvenilir OTA (Over-the-Air) Firmware Aktarımı

Bu depo, Contiki-NG işletim sistemi ve Cooja simülatörü üzerinde, kablosuz algılayıcı düğümler arasında büyük boyutlu bellenim (firmware) dosyalarının güvenilir şekilde yayılması ve bütünlük doğrulamasının yapılması için geliştirilen OTA protokolü uygulamasını ve ilgili teknik raporu içermektedir.

## Proje Sunum Videosu
Projenin Cooja ortamında çalıştırılması, kod yapısı ve teorik açıklamaları içeren yüksek çözünürlüklü YouTube videosuna aşağıdaki linkten erişebilirsiniz:

👉 **[PROJE SUNUM VİDEOSU LİNKİ - YOUTUBE](BURAYA_YOUTUBE_LINIZI_EKLEYINIZ)**

---

## 1. Uygulanan Yöntemler ve Sistem Mimarisi

Sistem, 3 düğümlü lineer bir ağ topolojisinde çalışmaktadır:
- **Node 1 (RPL Kökü / Sunucu / Gönderici):** Elindeki güncel firmware dosyasını (`new-firmware.z1`) Coffee Dosya Sistemi'nden (CFS) okuyup paketler halinde gönderir.
- **Node 2 (İstemci / Alıcı):** Paketleri alıp doğrular, sıraya göre `slot-b.bin` dosyasına kaydeder ve bütünlük kontrolü (CRC32) yapar.
- **Node 3 (Yönlendirici / Router):** Node 1 ve Node 2 menzil dışında olduğu için aradaki iletişimi RPL Lite üzerinden şeffaf yönlendirir.

### Güvenilirlik Stratejisi: Durdur-ve-Bekle (Stop-and-Wait)
UDP bağlantısı güvensiz olduğu için paket kayıplarını engellemek amacıyla **Stop-and-Wait (Durdur-ve-Bekle)** protokolü tasarlanmıştır. Sunucu, her bloğu gönderdikten sonra alıcıdan başarılı bir onay (ACK) gelene kadar bekler. ACK gelmezse veya zaman aşımı (2 saniye) oluşursa paketi yeniden gönderir (maksimum 5 kez).

```
   Node 1 (Server)                       Node 3 (Router)                     Node 2 (Client)
         |                                      |                                   |
         |---------------- OTA_REQ ------------>|---------------- OTA_REQ --------->|  (Ağa Bağlanma)
         |<-- Received ACK (Block 0) -----------|<-- Send ACK (Block 0) ------------|  (El Sıkışma)
         |                                      |                                   |
         |=== Send Block 1 (XOR Checksum) =====>|=== Forward Block 1 ==============>|  (Blok Gönderimi)
         |<-- Received ACK (Block 1) -----------|<-- Send ACK (Block 1) ------------|  (Onaylama)
```

---

## 2. Paket Yapısı ve Paket Uzunlukları

IEEE 802.15.4 (Zigbee) ağ standartlarında maksimum paket boyutu (MTU) 127 bayttır. IPv6 ve UDP başlıkları çıkarıldığında geriye kalan güvenli alan göz önünde bulundurularak blok boyutu **64 bayt** olarak sınırlandırılmıştır.

### Uygulama Katmanı Paket Yapısı (`ota_packet_t`):
```c
typedef struct {
  uint16_t block_id;    // Sıra numarası (Sequence Number)
  uint16_t data_len;    // Veri uzunluğu (Maks. 64 bayt)
  uint16_t checksum;    // Paket bütünlüğü için XOR checksum
  uint8_t payload[64];  // 64-baytlık veri bloğu
} ota_packet_t;
```

### Onay Paketi Yapısı (`ota_ack_t`):
```c
typedef struct {
  uint16_t block_id;    // Başarıyla alınan bloğun numarası
  uint8_t status;       // Durum kodu (0: Başarılı, 1: Hatalı)
} ota_ack_t;
```

---

## 3. Alınan Önlemler ve Hata Kurtarma

### A. XOR Checksum ile Paket Bütünlük Kontrolü
Her paketin havada bozulup bozulmadığını anlamak için basit ve hızlı bir XOR checksum uygulanmıştır. Alıcı, paketi aldığında veriyi XOR işleminden geçirir ve paket başlığındaki `checksum` ile karşılaştırır. Eşleşmezse paket çöpe atılır ve sunucuda zaman aşımı tetiklenir.

```c
static uint16_t calculate_checksum(const uint8_t *payload, uint16_t len) {
  uint16_t sum = 0;
  for(uint16_t i = 0; i < len; i++) {
    sum ^= payload[i];
  }
  return sum;
}
```

### B. Mükerrer Paket Yönetimi (Duplicate Handling)
Gönderilen ACK paketinin yolda kaybolması durumunda, sunucu aynı bloğu tekrar gönderir. Alıcı, gelen bloğun numarasını (`block_id`) beklenen numara (`expected_block_id`) ile karşılaştırır. Eğer eski bir blok geldiyse, bunu diske yazmaz (flash ömrünü korur) ancak sunucuya tekrar ACK gönderir.

```c
if(packet.block_id == expected_block_id) {
  // Diske yazma ve işlemleri yap
  expected_block_id++;
} else if(packet.block_id < expected_block_id) {
  // Mükerrer paket: Yazma yapma, sadece tekrar ACK gönder
  send_ack(sender_addr, packet.block_id, 0);
}
```

### C. Z1 RAM Limitleri için Adım Adım (Iterative) CRC32 Hesaplama
Z1 platformunda bellenim imajının (`129760 bayt`) bütünlük doğrulaması için **CRC32** kullanılmıştır. Cihazın RAM'i (8KB) yetersiz olduğundan dosyanın tamamı belleğe alınamaz. Çözüm olarak dosya diskten (CFS) 64 baytlık bloklar halinde okunarak iterative olarak hesaplanmıştır:

```c
static uint32_t calculate_file_crc32(const char *filename) {
  int fd = cfs_open(filename, CFS_READ);
  if(fd < 0) return 0;
  
  uint32_t crc = 0xFFFFFFFFu;
  static uint8_t buf[64];
  int len;
  
  while((len = cfs_read(fd, buf, sizeof(buf))) > 0) {
    for(int i = 0; i < len; i++) {
      crc ^= buf[i];
      for(int bit = 0; bit < 8; bit++) {
        if(crc & 1u) {
          crc = (crc >> 1) ^ 0xEDB88320u; // IEEE 802.3 polinomial sabit
        } else {
          crc >>= 1;
        }
      }
    }
  }
  cfs_close(fd);
  return ~crc;
}
```

---

## 4. Proje Dosyaları ve Dizin Yapısı

Proje dosyaları `contiki-ng/examples/rpl-udp` veya doğrudan examples altında bağımsız bir klasör olarak derlenebilir:
- `udp-server.c`: Sunucu / Gönderici kaynak kodu (RPL Kökü).
- `udp-client.c`: Alıcı / İstemci ve İletici kaynak kodu.
- `cooja-simulation.csc`: Detaylı test ve doğrulama için Cooja simülasyon senaryosu.
- `Makefile`: Derleme betiği.
- `ota-metadata.h` & `ota-metadata.c`: Boot staging ve doğrulama kütüphaneleri.

---

## 5. Simülasyon Çalıştırma Adımları

Simülasyonu GUI olmadan (headless) test etmek için terminalde şu komutu çalıştırabilirsiniz:

```bash
cd contiki-ng/tools/cooja
./gradlew run --args="--no-gui ../../../rpl-udp-extracted/rpl-udp/cooja-simulation.csc"
```

Simülasyon tamamlandığında log ekranında şu çıktıyı görmeniz gerekir:
```text
2: [INFO: App       ] EOF block received. Firmware download complete!
2: [INFO: App       ] Computed CRC32 of slot-b.bin: 0xAC3CF580
2: [INFO: App       ] OTA metadata updated: slot B staged for activation
SUCCESS: Slot B staged for activation.
TEST OK
```
Orijinal `new-firmware.z1` dosyasının CRC32 hash değeri (`0xac3cf580`) ile alıcının diske yazdıktan sonra hesapladığı değer birebir eşleşmektedir.
