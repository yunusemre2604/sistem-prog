/*
 * archive.h — Arşiv oluşturma modülünün arayüzü
 *
 * Veri yapılarını (FileEntry, ArchiveContext) ve
 * run_archive() giriş noktasını dışa aktarır.
 *
 * Extraction kodu bu başlığa bağımlı değildir; ileride
 * ayrı bir extract.h/extract.c ile genişletilebilir.
 */

#ifndef ARCHIVE_H
#define ARCHIVE_H

#include <sys/types.h>  /* off_t, mode_t */
#include <sys/stat.h>   /* mode_t        */

/* ── Program Limitleri ──────────────────────────────────────────*/

/* Tek arşivde desteklenen maksimum giriş dosyası sayısı */
#define MAX_FILES        32

/* İzin verilen maksimum toplam kaynak dosya boyutu: 200 MB */
#define MAX_TOTAL_SIZE   (200UL * 1024UL * 1024UL)

/* SAU formatı: ilk alanın sabit bayt uzunluğu */
#define HEADER_SIZE      10

/* Arşivde saklanacak dosya adının maksimum karakter sayısı */
#define MAX_FILENAME     255

/* Dosya yolu için tampon boyutu (PATH_MAX genellikle 4096) */
#define MAX_PATH         4096

/* ── FileEntry ──────────────────────────────────────────────────
 *
 * Tek bir kaynak dosyaya ait metadata kaydını temsil eder.
 *
 * filename : Arşiv içinde saklanacak ad (basename; yol kısmı yok)
 * filepath : Dosyayı okumak için kullanılacak tam yol
 * permission: st_mode & 0777 (octal, örn: 0644)
 * size     : Dosya boyutu (byte)
 */
typedef struct {
    char   filename[MAX_FILENAME + 1];
    char   filepath[MAX_PATH];  /* hata mesajları için saklanır          */
    mode_t permission;
    off_t  size;
    int    fd;                  /* açık dosya tanımlayıcısı; -1 = kapalı */
} FileEntry;

/* ── ArchiveContext ──────────────────────────────────────────────
 *
 * Tek bir arşivleme işleminin tüm durumunu taşır.
 * main() tarafından doldurulur, run_archive() tarafından tüketilir.
 *
 * entries    : Giriş dosyası kayıtları dizisi
 * count      : Geçerli kayıt sayısı
 * total_size : entries[].size değerlerinin toplamı
 * output     : Yazılacak .sau dosyasının yolu
 */
typedef struct {
    FileEntry entries[MAX_FILES];
    int       count;
    off_t     total_size;
    char      output[MAX_PATH];
} ArchiveContext;

/* ── Giriş Noktası ──────────────────────────────────────────────
 *
 * run_archive:
 *   Arşivleme pipeline'ını başlatır:
 *     1. Dosya doğrulama (ASCII, boyut, erişim)
 *     2. Metadata string'i oluşturma
 *     3. .sau dosyasına yazma
 *
 *   Başarıda 0, herhangi bir hata durumunda -1 döndürür.
 *   Hata mesajı her zaman stderr'e yazılmış olur.
 *   Başarısız yazım durumunda yarım dosya unlink ile silinir.
 */
int run_archive(ArchiveContext *ctx);

#endif /* ARCHIVE_H */
