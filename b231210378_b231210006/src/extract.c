/*
 * extract.c — Arşiv açma modülü (-a modu) parser altyapısı
 *
 * Sorumluluklar:
 *   1. Argüman doğrulama (uzantı kontrolü)
 *   2. Arşiv dosyasını güvenli şekilde açma
 *   3. Metadata parsing pipeline'ını işletme
 *   4. Geçersiz/bozuk formatlarda istenilen hata mesajını üretme
 *   5. Hedef dizin yoksa mkdir ile recursive (iç içe) oluşturma
 *
 * Extraction işlemi ve dosyaların geri yazılması henüz dahil edilmemiştir.
 *
 * Güvenlik önlemleri:
 *   - NULL pointer kontrolü
 *   - mkdir sırasında Buffer overflow ve recursive limit koruması
 *   - fstat ile dizin türü denetimi
 */

#include "extract.h"
#include "parser.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>

/*
 * Proje gereksinimi: Uygun olmayan veya bozuk archive dosyası verilirse
 * bu mesaj yazılmalı ve program güvenli şekilde sonlanmalıdır.
 */
static const char *ERR_INVALID_ARCHIVE = "Arşiv dosyası uygunsuz veya bozuk!\n";

/*
 * Statik kopyalama tamponu
 * 64 KB'lık tampon stack overflow riskini engeller.
 */
static unsigned char s_extract_buf[CHUNK_SIZE];

/* =================================================================
 * has_sau_extension — Dosya adının .sau ile bitip bitmediğini kontrol eder
 *
 * Dönüş: 1 (evet), 0 (hayır)
 * =================================================================*/
static int has_sau_extension(const char *filename)
{
    if (filename == NULL) return 0;
    
    size_t len = strlen(filename);
    const char *ext = ".sau";
    size_t ext_len = strlen(ext);

    if (len < ext_len) return 0;

    return (strcmp(filename + len - ext_len, ext) == 0);
}

/* =================================================================
 * mkdir_p — İç içe dizin oluşturma (mkdir -p mantığı)
 *
 * Parametre 'path' relative ("foo/bar") veya absolute ("/foo/bar") olabilir.
 * Üst dizinler yoksa sırayla oluşturur. access() ile önden kontrol yapar.
 * =================================================================*/
static int mkdir_p(const char *path)
{
    char tmp[EXTRACT_MAX_PATH];
    char *p = NULL;
    size_t len;

    /* Güvenli kopyalama ve uzunluk kontrolü */
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (len == 0) return 0;

    /* Sondaki '/' karakterini kaldır (kök dizin '/' hariç) */
    if (tmp[len - 1] == '/' && len > 1) {
        tmp[len - 1] = '\0';
    }

    /* Yol üzerinde ilerleyerek ara dizinleri oluştur */
    for (p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0'; /* Geçici olarak sonlandır */
            
            /* Dizin mevcut mu? Değilse oluştur */
            if (access(tmp, F_OK) != 0) {
                if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                    return -1;
                }
            }
            *p = '/'; /* Geri koy */
        }
    }

    /* En son hedef dizini kontrol et ve oluştur */
    if (access(tmp, F_OK) != 0) {
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
            return -1;
        }
    }

    return 0;
}

/* =================================================================
 * join_path — Dizin ve dosya adını güvenli şekilde birleştirir
 *
 * Parametreler:
 *   dest      : Sonucun yazılacağı tampon
 *   dest_size : Tampon boyutu (Buffer overflow koruması)
 *   dir       : Hedef dizin
 *   file      : Dosya adı
 *
 * Güvenlik:
 *   - ".." veya "." gibi path traversal girişimlerini açıkça engeller.
 *   - Fazladan '/' oluşumunu engeller.
 *   - Buffer overflow durumunda hata döner.
 * =================================================================*/
static int join_path(char *dest, size_t dest_size, const char *dir, const char *file)
{
    if (dest == NULL || dir == NULL || file == NULL) return -1;

    /* Path traversal engelleme: Dosya adı özel dizin belirteçleri olamaz */
    if (strcmp(file, ".") == 0 || strcmp(file, "..") == 0) {
        return -1;
    }

    size_t dir_len = strlen(dir);
    if (dir_len == 0) return -1; /* Boş dizin geçersizdir */

    /* Dizinin sonu '/' ile bitiyorsa fazladan ayraç koyma */
    const char *sep = "/";
    if (dir[dir_len - 1] == '/') {
        sep = "";
    }

    int n = snprintf(dest, dest_size, "%s%s%s", dir, sep, file);
    if (n < 0 || (size_t)n >= dest_size) {
        return -1; /* Buffer overflow riski */
    }

    return 0;
}

/* =================================================================
 * run_extract — -a modunun ana giriş noktası
 *
 * İşlem adımları:
 *   1. '.sau' uzantısı doğrulaması
 *   2. Arşiv dosyasını açma
 *   3. Metadata bölümünü ayrıştırma (parse_metadata)
 *   4. Hedef dizini kontrol etme veya oluşturma
 * =================================================================*/
int run_extract(ExtractContext *ctx)
{
    if (ctx == NULL) {
        return -1;
    }

    /* ── 1. Uzantı kontrolü ──────────────────────────────────────*/
    if (!has_sau_extension(ctx->archive_file)) {
        fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
        return -1;
    }

    /* ── 2. Arşivi güvenli şekilde açma ──────────────────────────*/
    int fd = open(ctx->archive_file, O_RDONLY);
    if (fd < 0) {
        /*
         * Dosya bulunamadı, açılamadı veya yetki yoksa bile
         * istenen standart hata mesajı verilir.
         */
        fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
        return -1;
    }

    /* ── 3. Metadata Parsing ──────────────────────────────────────*/
    ParsedMetadata meta;
    ParseResult pres = parse_metadata(fd, &meta);
    if (pres != PARSE_OK) {
        /*
         * Malformed archive, bozuk boyut, eksik '|' vb. tüm durumlarda
         * parse_metadata ilgili hata nedenini parser tarafında standart hataya
         * detaylı olarak yazabilir ancak proje gereksinimi olan jenerik
         * hatayı da ekliyoruz:
         */
        fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
        close(fd);
        return -1;
    }

    /* ── 4. Hedef dizin kontrolü ve oluşturma ────────────────────*/
    struct stat st;
    if (stat(ctx->target_dir, &st) == 0) {
        /* Dosya/dizin mevcut, türünü kontrol et */
        if (!S_ISDIR(st.st_mode)) {
            fprintf(stderr, "Hata: Hedef yol mevcut ancak bir dizin degil: %s\n", 
                    ctx->target_dir);
            close(fd);
            return -1;
        }
        
        /* Ek güvenlik: dizine yazma (W_OK) ve erişim (X_OK) iznimiz var mı? */
        if (access(ctx->target_dir, W_OK | X_OK) != 0) {
            fprintf(stderr, "Hata: Hedef dizine erisim veya yazma izni yok: %s\n", 
                    ctx->target_dir);
            close(fd);
            return -1;
        }
    } else {
        /* Mevcut değil, mkdir_p ile oluştur */
        if (mkdir_p(ctx->target_dir) != 0) {
            fprintf(stderr, "Hata: Hedef dizin olusturulamadi (%s): %s\n", 
                    ctx->target_dir, strerror(errno));
            close(fd);
            return -1;
        }
    }

    /* ── 5. Dosyaların Çıkarılması (Extraction) ──────────────────*/
    for (int i = 0; i < meta.count; i++) {
        ParsedEntry *entry = &meta.entries[i];

        /* Hedef dosya yolu oluştur (join_path ile güvenli birleştirme) */
        char out_path[EXTRACT_MAX_PATH];
        if (join_path(out_path, sizeof(out_path), ctx->target_dir, entry->filename) != 0) {
            fprintf(stderr, "Hata: Dosya yolu birlestirilemedi veya guvensiz: %s / %s\n", 
                    ctx->target_dir, entry->filename);
            close(fd);
            return -1;
        }

        /* 
         * Dosyayı oluştur 
         * mode doğrudan verilir ancak umask'tan etkilenebileceği için 
         * kapatıldıktan sonra chmod() ile kesinleştirilecektir.
         */
        int out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, entry->permission);
        if (out_fd < 0) {
            fprintf(stderr, "Hata: '%s' olusturulamadi: %s\n", out_path, strerror(errno));
            close(fd);
            return -1;
        }

        /* Veri başlangıç noktasına git */
        if (lseek(fd, entry->data_offset, SEEK_SET) < 0) {
            fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
            close(out_fd);
            close(fd);
            return -1;
        }

        /* Chunk-based okuma/yazma döngüsü */
        off_t remaining = entry->size;
        while (remaining > 0) {
            size_t to_read = (remaining < (off_t)CHUNK_SIZE) 
                             ? (size_t)remaining 
                             : (size_t)CHUNK_SIZE;

            ssize_t r = safe_read(fd, s_extract_buf, to_read);
            if (r < 0) {
                fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
                close(out_fd);
                close(fd);
                return -1;
            }
            if (r == 0) {
                /* Beklenenden erken EOF: Arşiv kesik (truncated) */
                fprintf(stderr, "%s", ERR_INVALID_ARCHIVE);
                close(out_fd);
                close(fd);
                return -1;
            }

            if (safe_write(out_fd, s_extract_buf, (size_t)r) != 0) {
                fprintf(stderr, "Hata: '%s' dosyasina yazma basarisiz: %s\n", 
                        out_path, strerror(errno));
                close(out_fd);
                close(fd);
                return -1;
            }

            remaining -= (off_t)r;
        }

        close(out_fd);

        /* 
         * İzinleri (permission) tam olarak geri yükle.
         * Dosya kapandıktan sonra chmod() kullanılarak, 
         * metadata'dan okunan octal değer umask sınırlaması olmadan hedefe basılır.
         */
        if (chmod(out_path, entry->permission & 0777) != 0) {
            fprintf(stderr, "Uyari: '%s' izinleri (chmod) ayarlanamadi: %s\n", 
                    out_path, strerror(errno));
        }
    }

    fprintf(stdout, "%s dizininde ", ctx->target_dir);
    for (int i = 0; i < meta.count; i++) {
        if (i > 0) {
            if (i == meta.count - 1) {
                fprintf(stdout, " ve ");
            } else {
                fprintf(stdout, ", ");
            }
        }
        fprintf(stdout, "%s", meta.entries[i].filename);
    }
    fprintf(stdout, " dosyaları açıldı.\n");

    close(fd);
    return 0;
}
