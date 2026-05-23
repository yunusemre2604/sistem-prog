/*
 * utils.c — Yardımcı fonksiyon implementasyonları
 *
 * İçerik:
 *   validate_ascii  — Dosyanın tamamen ASCII olduğunu doğrular
 *   safe_read       — EINTR-güvenli read(2) sarmalayıcısı
 *   safe_write      — Kısmi yazımı döngüyle tamamlayan write(2) sarmalayıcısı
 *   cleanup_output  — Başarısız yazım sonrası dosyayı siler
 */

#include "utils.h"

#include <fcntl.h>   /* open(2)   */
#include <unistd.h>  /* read(2), write(2), close(2), unlink(2) */
#include <errno.h>   /* errno     */

/* ── Statik I/O tamponu ─────────────────────────────────────────
 *
 * 64 KB'lık tampon BSS segmentinde (static) tutulur.
 * Stack'e koymak (char buf[65536]) stack overflow riski taşır;
 * static ile program ömrü boyunca sabit bir adres garantilenir.
 *
 * NOT: Bu tampon validate_ascii tarafından kullanılır.
 *      archive.c'deki kopyalama işlemi kendi statik tamponunu
 *      kullanır, çakışma riski yoktur.
 */
static unsigned char s_validate_buf[CHUNK_SIZE];

/* ─────────────────────────────────────────────────────────────────
 * validate_ascii
 *
 * Algoritma:
 *   1. Dosyayı salt-okunur aç.
 *   2. 64 KB chunk'lar halinde oku.
 *   3. Her byte için 0x00–0x7F aralığını kontrol et.
 *   4. İlk uyumsuz byte'da erken çık (VALIDATE_NOT_ASCII).
 *   5. EOF'a ulaşılırsa VALIDATE_OK döndür.
 *
 * Dönüş kodları utils.h'da tanımlıdır (VALIDATE_*).
 * ─────────────────────────────────────────────────────────────────*/
int validate_ascii(const char *path)
{
    /* Dosyayı salt-okunur aç */
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return VALIDATE_IO_ERROR; /* open başarısız; errno set */
    }

    ssize_t n;
    while ((n = safe_read(fd, s_validate_buf, sizeof(s_validate_buf))) > 0) {
        /*
         * Her byte'ı kontrol et.
         * Standart ASCII: 0x00–0x7F (0–127).
         * unsigned char kullanımı, negatif değer karşılaştırmasını engeller.
         */
        for (ssize_t i = 0; i < n; i++) {
            if (s_validate_buf[i] > 127) {
                close(fd);
                return VALIDATE_NOT_ASCII;
            }
        }
    }

    close(fd);

    /* read(2) hata döndürdüyse IO hatası; EOF ise tamamen ASCII */
    return (n < 0) ? VALIDATE_IO_ERROR : VALIDATE_OK;
}

/* ─────────────────────────────────────────────────────────────────
 * validate_ascii_fd
 *
 * Zaten açık olan bir fd üzerinden ASCII doğrulaması yapar.
 * Bu fonksiyon şu sorunu çözer (TOCTOU):
 *   lstat() → validate_ascii() → write_file_data() üç farklı open()
 *   anlamına gelir. Aralarında başka bir process dosyayı değiştirebilir.
 *   Bunun yerine: open() → fstat() → validate_ascii_fd() → write
 *   hepsi aynı fd üzerinden çalışır; dosya değiştirilemez.
 *
 * Algoritma:
 *   1. fd'yi başa sar (lseek SEEK_SET 0).
 *   2. 64 KB chunk'larla oku ve her byte'ı kontrol et.
 *   3. Bitince fd'yi tekrar başa sar (write fazı için).
 * ─────────────────────────────────────────────────────────────────*/
int validate_ascii_fd(int fd)
{
    /* Dosyanın başına git */
    if (lseek(fd, 0, SEEK_SET) < 0) {
        return VALIDATE_IO_ERROR;
    }

    ssize_t n;
    while ((n = safe_read(fd, s_validate_buf, sizeof(s_validate_buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (s_validate_buf[i] > 127) {
                /* Hata durumunda da fd'yi başa sar (tutarlı durum) */
                lseek(fd, 0, SEEK_SET);
                return VALIDATE_NOT_ASCII;
            }
        }
    }

    /* Başarı veya IO hatası — write fazı için fd'yi başa sar */
    if (lseek(fd, 0, SEEK_SET) < 0) {
        return VALIDATE_IO_ERROR;
    }

    return (n < 0) ? VALIDATE_IO_ERROR : VALIDATE_OK;
}

/* ─────────────────────────────────────────────────────────────────
 * safe_read

 *
 * Linux'ta read(2), sinyal alındığında EINTR ile kesintiye uğrayabilir.
 * Bu sarmalayıcı, EINTR durumunda çağrıyı otomatik olarak yeniler.
 *
 * Kısmi okuma (partial read) takip edilmez; tek bir başarılı
 * read(2) çağrısına karşılık gelir. Döngü yalnızca EINTR için.
 * ─────────────────────────────────────────────────────────────────*/
ssize_t safe_read(int fd, void *buf, size_t n)
{
    ssize_t ret;
    do {
        ret = read(fd, buf, n);
    } while (ret < 0 && errno == EINTR);
    return ret;
}

/* ─────────────────────────────────────────────────────────────────
 * safe_write
 *
 * POSIX standardına göre write(2), istenen byte sayısından az
 * yazabilir (partial write). Bu özellikle disk dolması durumunda
 * veya EINTR sinyalinde gerçekleşir.
 *
 * Bu fonksiyon iki güvence sağlar:
 *   1. EINTR durumunda çağrıyı otomatik yeniler.
 *   2. Kısmi yazım durumunda geri kalan byte'lar için döngü yapar.
 *
 * Tüm 'n' byte başarıyla yazıldığında 0 döndürür.
 * Herhangi bir hata durumunda -1 döndürür (errno set).
 * ─────────────────────────────────────────────────────────────────*/
int safe_write(int fd, const void *buf, size_t n)
{
    const char *ptr       = (const char *)buf;
    size_t      remaining = n;

    while (remaining > 0) {
        ssize_t written;

        /* EINTR sinyali durumunda yenile */
        do {
            written = write(fd, ptr, remaining);
        } while (written < 0 && errno == EINTR);

        if (written < 0) {
            return -1; /* Gerçek yazım hatası; errno set */
        }

        ptr       += written;
        remaining -= (size_t)written;
    }

    return 0; /* Tüm byte'lar yazıldı */
}

/* ─────────────────────────────────────────────────────────────────
 * cleanup_output
 *
 * Yazım sırasında bir hata oluştuğunda çağrılır.
 * Yarım kalan .sau dosyasını unlink(2) ile siler.
 *
 * Amaç: Sistemde bozuk arşiv kalmamasını garanti etmek.
 * unlink başarısız olursa sessizce devam edilir (zaten hata durumu).
 * ─────────────────────────────────────────────────────────────────*/
void cleanup_output(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        unlink(path); /* Hata dönüşü göz ardı edilir */
    }
}
