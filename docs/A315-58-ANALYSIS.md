# Acer Aspire A315-58: Pil Koruma Sürücüsü — Analiz ve Teknik Tasarım

Durum: **Analiz aşaması. Henüz hiçbir WMI metodu çağrılmadı, hiçbir ayar değiştirilmedi.**
Tarih: 2026-11-29

---

## 1. Sistemden toplanan bilgiler (salt okunur, root gerekmeden)

| Öğe | Değer |
|---|---|
| DMI | Acer / Aspire A315-58 / board `Camellia_TL` (Intel Tiger Lake) |
| BIOS / EC | V1.35 (07/10/2023), EC firmware 1.35 |
| Kernel | 7.2.11-arch1-1 (`linux-headers 7.2.11` kurulu ✔; ayrıca `linux-cachyos-headers 7.3.0` da var) |
| DKMS | 3.4.4 kurulu ✔ |
| WMI cihazı | `79772EC5-04B1-4BFD-843C-61E7F77B6CC9-4`, `object_id=BE` → ACPI metodu **`WMBE`**, `instance_count=1`, `expensive=0` |
| Sürücü bağlı mı | **Hayır**: GUID hiçbir sürücüye bağlı değil, `modules.alias` içinde de karşılığı yok (çekirdekte bu GUID için bir sürücü yok) |
| BAT1 | COSMX AP20CBL, Li-ion; `charge_control_end_threshold`, `charge_types` ve `charge_behaviour` dosyaları yok |
| Yüklü modüller | `acer_wmi`, `wmi_bmof`, `wmi` (acer_wmi bu GUID'i kullanmıyor; çakışma yok) |
| Binary MOF | 3 adet (`...-12`: 12839 B, `-15`, `-17`); sadece root okuyabiliyor |
| Firmware uyarısı | `WMBF method block execution control method not found`: başka bir GUID'le ilgili, zararsız |

**Ne biliyoruz:** Arayüzün varlığı doğrulandı (GUID, method-type ve ACPI'ye `WMBE` olarak bağlı).
**Ne bilmiyoruz:** `WMBE`'nin 19/20/21 numaralı metot kimliklerini gerçekten işleyip işlemediği ve tampon formatları. Bu sorular ancak DSDT/SSDT disassembly ile cevaplanabilir; bu da root gerektiriyor (bkz. §4, Aşama T0).

## 2. Mevcut sürücünün analizi (`acer-wmi-battery.c`, 396 satır)

### 2.1 Protokol (Acer Care Center'dan tersine mühendislikle çıkarılmış)

| Metot ID | İşlev | Giriş | Beklenen çıkış |
|---|---|---|---|
| 19 | GetBatteryInformation | `u32 index, u32 battery` (8 B); index 0x8 = sıcaklık (SBS) | 4 B, `le32` |
| 20 | GetBatteryHealthControlStatus | `{BatteryNo=1, FunctionQuery=1, rsv[2]}` (4 B) | 8 B: `FunctionList`, `Return[2]`, `FunctionStatus[5]` |
| 21 | SetBatteryHealthControl | `{BatteryNo=1, FunctionMask, FunctionStatus, rsv[5]}` (8 B) | 4 B bekleniyor (bkz. hata #2) |

`FunctionList`: bit0 = health mode, bit1 = calibration mode. `FunctionStatus[0]` health durumunu, `FunctionStatus[1]` kalibrasyon durumunu verir.

Önemli nokta: Sürücü, özelliğin desteklenip desteklenmediğini firmware'in kendi bildirdiği `FunctionList` bitlerine bakarak anlıyor. Doğru bir yaklaşım bu. Bir DMI beyaz listesi kullanılmıyor, `force` parametresi de yok.

### 2.2 Tespit edilen hatalar ve riskler

| # | Yer | Sorun | Etki |
|---|---|---|---|
| 1 | `get_battery_health_control_status` | `ret = *(struct ...*)obj->buffer.pointer` uzunluk kontrolünden **önce** yapılıyor | Firmware 8 B'tan kısa tampon döndürürse sınır dışı okuma olur. A315-58 gibi henüz doğrulanmamış bir modelde gerçek bir risk |
| 2 | `set_battery_health_control` | Çıkış struct'ı 2 B, kontrol ise `length != 4`; ayrıca `uReturn` hiç kontrol edilmiyor | Firmware "başarısız" dese bile sürücü başarılı sayıyor. 2 B dönerse yine sınır dışı okuma |
| 3 | `get_..._status` | `uReturn[2]` (firmware hata kodu) yok sayılıyor | Desteklenmeyen bir çağrının dönüşü geçerli veri gibi okunabilir |
| 4 | `health_mode_store` / `calibration_mode_store` | Özellik yoksa `return 0` dönüyor; set hatası da yok sayılıp `count` dönüyor | `echo` sonsuz döngüye girebilir; başarısız yazma başarılı görünür. "Desteklenmeyeni destekleniyormuş gibi gösterme" kuralına aykırı |
| 5 | `acer_battery_init` | `enable_health_mode` parametresi, özelliğin desteklendiği **kontrol edilmeden önce** set çağrısı yapıyor | Bilinmeyen firmware'e doğrulamadan yazma. Güvenlik gereksinimine aykırı |
| 6 | `module_param(..., S_IWUSR...)` | Parametre çalışma anında yazılabilir ama yazılması hiçbir etki yapmıyor | Yanıltıcı arayüz |
| 7 | `wmi_driver` | `id_table` ve `probe` yok (tablo tanımlanmış ama kullanılmıyor); GUID tabanlı eski `wmi_evaluate_method()`/`wmi_has_guid()` API'si kullanılıyor | Cihaz sürücüye hiç bağlanmıyor; sysfs `/sys/bus/wmi/drivers/...` altında global. Modern WMI API'si (`wmidev_evaluate_method`) ve upstream'e kabul açısından uygun değil |
| 8 | Global `battery_status`, kilit yok | Eşzamanlı yazmalarda yarış durumu oluşabilir | Küçük ama gerçek |
| 9 | `update_state` | Hata dönüşünü yok sayıyor, eski değeri tutuyor | Sysfs bayat değer gösterebilir |
| 10 | `calibration_mode` yazılabilir | Kalibrasyonu başlatıyor | Proje gereksinimi: test amacıyla başlatılmamalı. Varsayılan olarak salt okunur olmalı |
| 11 | `*_show` | `sprintf` kullanılıyor | `sysfs_emit` kullanılmalı (kozmetik) |
| 12 | Makefile | DKMS yok, `dkms.conf` `.gitignore`'da | Kurulum hedefleri karşılanmıyor |

### 2.3 Mevcut sürücüyle A315-58'de ne olur?

Modül, yalnızca GUID var diye yüklenir (bizde var). Sonrasında `init_state()` metot 20'yi çağırır:

- `WMBE` metot 20'yi tanımıyorsa büyük olasılıkla boş/0 veya kısa bir tampon döner. Bu durumda ya `-EIO` alınır ya da hata #1 yüzünden **çöp okunur**.
- Tanıyorsa `available modes: health mode[, calibration mode]` mesajı basılır.

A315-56 sahibinin "modül yükleniyor ama etkisi yok" raporu (issue #94; log paylaşılmamış) bu belirsizliğin pratikte yaşandığını gösteriyor. Olası nedenler: firmware'in set çağrısını reddetmesi (hata #2 yüzünden gizleniyor) ya da EC'nin bayrağı kabul edip uygulamaması.

## 3. A315-58 uyumluluk değerlendirmesi

Kanıtlar:

- ✔ GUID mevcut ve doğru ACPI nesnesine (`WMBE`) bağlı. Arayüz en azından bildirilmiş.
- ✔ Aynı aileden A315-59 (Alder Lake) ve A315-510P çalışıyor. A315-24PT ve A315-44P (AMD) de çalışıyor.
- ✘ A315-56 (Ice Lake, A315-58'den bir önceki nesil Intel) çalışmıyor.
- A315-58 (Tiger Lake, 2021) bu iki nesil arasında kalıyor. Yani **ne olumlu ne olumsuz bir öncül var; sonuç ancak DSDT ile netleşir.**

**Karar kriteri (DSDT'de `WMBE` içinde aranacaklar):**

1. `Arg1 == 0x13/0x14/0x15` (19/20/21) dalları var mı?
2. Metot 20 dalı yalnızca EC alanlarını **okuyor** mu (yazma yok)? Varsa hangi EC alanlarını okuyor (ör. `BHMS`, `CHGL` gibi)?
3. Metot 21 dalı health bayrağını hangi EC alanına yazıyor ve dönüş tamponunun boyutu ne?
4. Dönüş tampon boyutları sürücüdeki 4/8/4 B ile uyuşuyor mu?
5. MOF'ta (bmof `-12`, 12 KB) `GetBatteryHealthControlStatus` ve benzeri metot imzaları var mı?

Senaryolar:

| DSDT bulgusu | Karar |
|---|---|
| 19/20/21 dalları var, formatlar eşleşiyor | Mevcut sürücü, hatalar düzeltilerek kullanılır. A315-58 için kod değişikliği gerekmez; MODELS.md'ye eklenir |
| Dallar var ama formatlar veya bitler farklı | Mevcut sürücüye A315-58 için bir quirk eklenir (DMI eşleşmesi ve doğrulanmış format) |
| Dallar yok, ama EC'de şarj sınırı alanı başka bir yoldan erişilebilir | Ayrı bir mekanizma gerekir. **Bu proje kapsamında EC'ye doğrudan yazılmaz**, ayrıca değerlendirilir |
| Hiçbir iz yok | Firmware desteklemiyor. Sürücü bunu dürüstçe raporlar (`-ENODEV`), özellik varmış gibi gösterilmez |

### 3.1 T0 sonuçları (2026-11-29, SSDT10)

`WMBE` (SSDT10.dsl:3216) özeti:

```
CTID = 0x4542            // "BE"
WSMI(Arg1, Arg2)         // MTID = metot ID, WMIB = giriş tamponu, 0xD0 -> SMI portu
Case 0x13: BEBI = WMIB -> Return (4 B)
Case 0x14: BEGB = WMIB -> Return (8 B)
Case 0x15: BESB = WMIB -> Return (4 B)
```

Sonuçlar:

- **19, 20 ve 21 dalları mevcut.** Dönüş boyutları 4/8/4 B ve sürücünün beklediğiyle **birebir aynı**. Kriter 1, 4 ve 5 (MOF hariç) olumlu.
- Asıl işlemi ACPI değil, **BIOS SMM** (SMI `0xD0`) yapıyor. EC alanları ACPI'de görünmüyor. Bu yüzden kriter 2 ve 3 (metot 20'nin yalnızca okuduğu ve metot 21'in neyi yazdığı) statik analizle **kanıtlanamaz**. Bu yapı, sürücünün çalıştığı diğer Acer modelleriyle aynı (WMID SMI mailbox).
- İkinci `Switch` bloğu ölü kod: ilkinde zaten `Return` var, oraya hiç ulaşılmıyor.
- Metot 21'in dönüşü 4 B. Sürücüdeki `set_battery_health_control_output` struct'ı (2 B) yanlış tanımlanmış; `length != 4` kontrolü ise doğru.
- Sonuç: **ACPI katmanı uyumlu.** Geriye kalan tek belirsizlik SMM davranışı. Bu ancak T1'deki salt okunur çağrıyla görülebilir.

### 3.2 T1 sonuçları (2026-11-29 14:12, `probe/acer-wmi-battery-probe.ko`)

```
method 20: returned 8 bytes: 03 00 00 00 00 00 00 00
  function_list=0x03  return=0x0000  -> health: supported, disabled
                                       calibration: supported, inactive
method 19: returned 4 bytes: cc 0b 00 00 -> 3020 dK = 28.9 C
```

- Dönüş boyutları beklenen değerlerle aynı (8 ve 4 B), firmware dönüş kodu 0.
- **Firmware health ve calibration modlarını destekliyor** (`function_list` = 0x03). Health mode şu an **kapalı**.
- Sıcaklık (28.9 °C, pil %39, şarjda) makul. Bu, giriş ve çıkış formatının doğru yorumlandığını gösteriyor.
- Herhangi bir yan etki gözlenmedi: BAT1 durumu `Charging` olarak kaldı.
- Sonuç: **T1 geçti.** T2'ye (health mode yazma testi) geçmek için kullanıcının açık onayı gerekiyor.

### 3.3 T2 sonuçları (2026-11-29)

- 14:18:58: `health_mode` 1 yapıldı. Firmware dönüş kodu 0, geri okunan değer 1.
- Şarj AC bağlıyken %46'dan devam etti ve 15:44:35'te **%80'de `Not charging` durumuna geçti** (akım 0.34 A'e düştü).
- Sonuç: **A315-58'de health mode gerçekten uygulanıyor.** A315-56'da bildirilen "ayar kabul ediliyor ama etkisi yok" sorunu bu modelde yok.

## 4. Güvenli doğrulama test planı

Her aşama bir öncekinin olumlu sonucuna bağlı. Bir aşama başarısız olursa durulur.

**T0: Pasif analiz (firmware'e hiçbir çağrı yapılmaz)**

```
sudo pacman -S acpica
sudo ./tools/a315-58-probe.sh
```

Script tabloları kopyalar, `iasl` ile disassemble eder, `WMBE` gövdesini çıkarır ve MOF'u çözer (`bmf2mof` kuruluysa). §3'teki 5 soru bu çıktıyla cevaplanır.

**T1: Tek salt okunur WMI çağrısı.** Yalnızca T0'da metot 20'nin yan etkisiz olduğu doğrulandıktan sonra yapılır.
- Sadece metot 20 (status query) ve metot 19 (sıcaklık) çağrılır. Bu iş için düzeltilmiş sürücü kullanılır: tüm yazma yolları kapalı, ham tampon `dev_dbg`/`dev_info` ile loglanır.
- Beklenen: 8 B tampon, `Return` = 0, `FunctionList` bit0 = 1.
- Sıcaklık okuması `BAT1`/`hwmon2` değeriyle makul ölçüde tutarlı olmalı (protokolün doğru yorumlandığına dair çapraz kontrol).

**T2: Health mode yazma testi.** Yalnızca senin açık onayınla yapılır.
- Ön koşul: T1'de `FunctionList` bit0 = 1 olmalı. Mevcut değer kaydedilir, böylece eski hale dönmek mümkün olur.
- Pil %80'in altındayken health mode açılır. `FunctionStatus[0]` = 1 okunmalı ve `Return` = 0 olmalı.
- Gözlem: şarj ~%80'de durmalı (`status` → `Not charging`). Bilinen davranış: %80'in üstündeyken açılırsa pil deşarj edilmez.
- Kapatılır, şarjın %100'e devam ettiği gözlenir.
- **Kalibrasyon (bit1) hiçbir aşamada yazılmaz.**

**T3: Kalıcılık.** Reboot, soğuk açılış ve AC çıkar/tak sonrasında ayarın firmware tarafından korunup korunmadığı kontrol edilir. Sonuç, açılışta ayarın geri yüklenmesine gerek olup olmadığını belirler.

## 5. Teknik tasarım: mevcut sürücüde yapılacak değişiklikler

Öneri: **yeni bir modül yazmak yerine mevcut sürücüyü düzeltip modernize etmek.** Protokol aynı GUID'i kullanıyor; ayrı bir sürücü ancak T0 "format farklı" çıkarsa düşünülür, o durumda bile quirk yaklaşımı yeterli olabilir.

### 5.1 Değişecek bölümler

| Bölüm | Değişiklik |
|---|---|
| Sürücü modeli | `wmi_driver`'a `id_table` + `probe`/`remove` eklenecek; `wmidev_evaluate_method(wdev, 0, id, ...)` kullanılacak; durum `struct acer_battery_priv` içinde `devm_kzalloc` ile tutulacak, `mutex` ile korunacak. `wmi_has_guid` init kontrolü kaldırılacak (modalias ile otomatik eşleşme yeterli) |
| Tampon ayrıştırma | Her çağrıda önce `type == ACPI_TYPE_BUFFER` ve `length >= sizeof(struct)` kontrol edilecek, sonra `memcpy` yapılacak (hata #1, #2) |
| Firmware dönüş kodu | `Return`/`uReturn` ≠ 0 → `-EIO` (ya da `-EOPNOTSUPP`); ham değer loglanacak (hata #2, #3) |
| Yeniden okuma doğrulaması | Set sonrası metot 20 tekrar okunacak; istenen değer görülmezse `-EIO` dönülecek (A315-56 tipi "sessizce etkisiz" durumunu yakalamak için) |
| `store` dönüşleri | Desteklenmiyorsa `-EOPNOTSUPP`, hata varsa `-EIO`; ayrıca attribute'un kendisi `is_visible` ile gizlenecek (hata #4) |
| `enable_health_mode` | Kaldırılacak. Gerekirse, destek doğrulandıktan *sonra* uygulanacak ve `0444` olacak (hata #5, #6). Varsayılan: hiçbir ayara dokunulmaz |
| `calibration_mode` | Varsayılan olarak **salt okunur**. Yazma yalnızca `allow_calibration=1` gibi bilinçli bir opt-in parametresiyle açılacak (hata #10) |
| Debug | `dev_dbg` ile ham giriş/çıkış dump'ı (`dyndbg` ile açılabilir). T1 için gerekli |
| Sıcaklık | Mevcut haliyle korunacak (`sysfs_emit` + hata kontrolü) |

### 5.2 Kullanıcı arayüzü (sysfs)

İki katman:

1. **Geriye uyumluluk:** `/sys/bus/wmi/devices/<GUID>/health_mode` (0/1), `calibration_mode` (salt okunur), `temperature`. Device attribute'u olur; eski driver-attribute yolu için `README`'de not düşülür.
2. **Standart arayüz (KDE'nin göreceği yol):** Çekirdek 6.15+ ile gelen `power_supply` extension API'si (`power_supply_register_extension`) kullanılarak `BAT1` üzerinde `charge_types` (`Standard` / `Long_Life`) yayınlanır. Bu arayüz `upower` ve Plasma'nın "pil koruma" ayarıyla uyumlu çalışabilir. Battery hook'u `acpi_battery_hook` ile bağlanır.
   - Not: `charge_control_end_threshold` **yayınlanmayacak**, çünkü firmware yalnızca sabit ~%80 açık/kapalı sunuyor. Ayarlanabilir eşik varmış gibi göstermek gereksinimlere aykırı olur. Değer salt okunur `80` olarak da gösterilmeyecek; bu yalnızca T2'de gerçek davranış ölçülürse ayrıca değerlendirilir.

### 5.3 DKMS ve açılışta yükleme

- Eklenecek dosyalar: `dkms.conf` (`PACKAGE_NAME=acer-wmi-battery`, `BUILT_MODULE_NAME[0]=acer-wmi-battery`, `DEST_MODULE_LOCATION[0]=/updates/dkms`, `AUTOINSTALL=yes`). `dkms.conf`, `.gitignore`'dan çıkarılacak. Makefile'a `KVER ?=` desteği ve `install`/`dkms-install` hedefleri eklenecek.
- Hem `linux` hem `linux-cachyos` header'ları kurulu olduğu için DKMS iki çekirdek için de derleyecek.
- **Otomatik yükleme:** `MODULE_DEVICE_TABLE(wmi, ...)` sayesinde udev, GUID modalias'ını görünce modülü kendisi yükler. `/etc/modules-load.d` gerekmez; T1 öncesinde istenirse `/etc/modprobe.d` ile blacklist edilebilir.
- **Ayarın açılışta geri yüklenmesi:** Yalnızca T3'te firmware'in ayarı unuttuğu görülürse, modül parametresi yerine bir udev kuralı ya da `systemd-tmpfiles` ile kullanıcının açıkça seçtiği değer yazılır.
- Secure Boot açıksa DKMS modülünün imzalanması gerekir (MOK). Bu, kurulum dokümanında ayrıca ele alınacak.

### 5.4 Kapsam dışı (bilinçli olarak)

- `force` / DMI ile uyumluluk kontrolünü atlama.
- EC registerlarına (`ec_write`) doğrudan erişim.
- Metot 19/20/21 dışındaki WMI metot kimliklerini deneme.
- Kalibrasyonu otomatik başlatma.

## 6. Bir sonraki adım

1. `sudo pacman -S acpica` (isteğe bağlı: `bmfdec` AUR'dan)
2. `sudo ./tools/a315-58-probe.sh`
3. `summary.txt`, `WMBE.asl` ve `.mof` çıktıları paylaşılır. Bu dosyalarla §3'teki karar verilir ve kod aşamasına (§5.1) geçilir.
