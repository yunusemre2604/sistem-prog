/*
 * utils.h — Yardımcı fonksiyon bildirimleri ve sabitleri
 *
 * Bu başlık; güvenli I/O sarmalayıcıları, ASCII doğrulama
 * ve temizlik fonksiyonlarını dışa aktarır.
 *
 * Tüm modüller tarafından #include edilebilir; bağımlılık yoktur.
 */

#ifndef UTILS_H
#define UTILS_H

#include <stddef.h>   /* size_t  */
#include <sys/types.h> /* ssize_t */

/* ── I/O Sabitleri ────────────────────────────────────────────────
 *
 * CHUNK_SIZE: Dosya okuma/yazma tamponunun boyutu (64 KB).
 *   - Çoğu Linux sisteminde L1 önbelleğine sığar.
 *   - 200 MB dosya için ~3 200 sistem çağrısı yeterli olur.
 *   - Stack yerine BSS/heap'te tutulacak (stack overflow riski yok).
 */
#define CHUNK_SIZE  65536

/* ── ASCII Doğrulama Dönüş Kodları ──────────────────────────────*/
#define VALIDATE_OK        0   /* Dosya tamamen ASCII          */
#define VALIDATE_NOT_ASCII 1   /* ASCII olmayan byte bulundu   */
#define VALIDATE_IO_ERROR  (-1) /* Dosya açılamadı / okunamadı */

/* ── Fonksiyon Bildirimleri ──────────────────────────────────────
 *
 * validate_ascii:
 *   'path' dosyasını 64 KB'lık parçalar halinde okur.
 *   Her byte'ın 0x00–0x7F (ASCII) aralığında olduğunu doğrular.
 *
 *   Dönüş:
 *     VALIDATE_OK        → Dosya tamamen ASCII
 *     VALIDATE_NOT_ASCII → En az bir byte > 127
 *     VALIDATE_IO_ERROR  → open(2) veya read(2) başarısız
 */
int validate_ascii(const char *path);

/*
 * validate_ascii_fd:
 *   Aynı işlemi zaten açık bir fd üzerinden yapar.
 *   Dosyanın başına (offset 0) giderek okur;
 *   bitince fd'yi tekrar başa şalar (lseek SEEK_SET 0).
 *
 *   TOCTOU: validate ve write fazının aynı fd'yi kullanmasını sağlar.
 *
 *   Dönüş:
 *     VALIDATE_OK        → Tamamen ASCII
 *     VALIDATE_NOT_ASCII → En az bir byte > 127
 *     VALIDATE_IO_ERROR  → lseek veya read başarısız
 */
int validate_ascii_fd(int fd);

/*
 * safe_read:
 *   EINTR sinyali tarafından kesilen read(2) çağrısını otomatik
 *   olarak yeniden dener. Kısmi okumayı takip etmez; tek bir
 *   read(2) çağrısına karşılık gelir.
 *
 *   Dönüş:
 *     > 0  → Okunan byte sayısı
 *       0  → EOF (dosya sonu)
 *      -1  → Hata (errno set)
 */
ssize_t safe_read(int fd, void *buf, size_t n);

/*
 * safe_write:
 *   Tüm 'n' byte'ın diske yazıldığını garanti eder.
 *   Kısmi yazım (partial write) oluşursa döngüyle tamamlar.
 *   EINTR sinyali durumunda otomatik yeniden dener.
 *
 *   Dönüş:
 *     0  → Tüm byte'lar başarıyla yazıldı
 *    -1  → Yazım hatası (errno set)
 */
int safe_write(int fd, const void *buf, size_t n);

/*
 * cleanup_output:
 *   Yarım kalan arşiv dosyasını unlink(2) ile siler.
 *   Başarısız yazım sonrası bütünlüğü korumak için çağrılır.
 *   'path' NULL veya boş ise işlem yapmaz.
 */
void cleanup_output(const char *path);

#endif /* UTILS_H */
