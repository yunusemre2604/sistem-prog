/*
 * extract.h — Arşiv açma modülünün (-a) arayüzü
 *
 * Bu başlık, -a modunun argümanlarını taşıyan ExtractContext yapısını
 * ve ana iş mantığını yürüten run_extract() fonksiyonunu tanımlar.
 */

#ifndef EXTRACT_H
#define EXTRACT_H

/* Dosya yolları için güvenli maksimum uzunluk */
#define EXTRACT_MAX_PATH 4096

/* ── ExtractContext ──────────────────────────────────────────────
 *
 * -a modu için komut satırı argümanlarını barındırır.
 *
 * archive_file : Çözümlenecek arşiv dosyasının (.sau) yolu
 * target_dir   : Çıkarılacak hedefin dizin yolu
 */
typedef struct {
    char archive_file[EXTRACT_MAX_PATH];
    char target_dir[EXTRACT_MAX_PATH];
} ExtractContext;

/* ── Fonksiyonlar ───────────────────────────────────────────────
 *
 * run_extract:
 *   -a modunun pipeline'ını işletir:
 *     1. Arşiv dosyasının uzantısının .sau olduğunu doğrular.
 *     2. Arşivi güvenli şekilde açar.
 *     3. Metadata parsing işlemini (parse_metadata) çağırır.
 *     4. Geçersiz arşiv formatı, boyutu veya arızalı kayıt durumunda
 *        ekrana istenilen hata mesajını basarak güvenli çıkış sağlar.
 *     5. Hedef dizin kontrolü yapar; yoksa oluşturur.
 *
 *   Dönüş:
 *     Başarı durumunda 0, hata durumunda -1.
 */
int run_extract(ExtractContext *ctx);

#endif /* EXTRACT_H */
