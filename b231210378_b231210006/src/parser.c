/*
 * parser.c — SAU arşiv formatı metadata ayrıştırıcısı
 *
 * Sorumluluklar:
 *   1. 10-byte ASCII header'ı okuyup metadata boyutunu parse et
 *   2. Metadata bloğunu güvenli şekilde belleğe al
 *   3. Her |dosyaAdi,izinler,boyut| kaydını ayrıştır
 *   4. Tüm alanları doğrula (boyut, izin, dosya adı)
 *   5. Arşivdeki veri offset'lerini hesapla
 *
 * Bu modül yalnızca OKUMA/PARSING yapar.
 * Dosya çıkarma, yazma veya permission restore içermez.
 *
 * Güvenlik önlemleri:
 *   - NULL pointer: tüm pointer argümanları giriş noktasında kontrol edilir
 *   - Buffer overflow: sabit boyutlu dizilere boyut sınırlı kopyalama
 *   - strtok kullanılmaz: pozisyon tabanlı elle parsing uygulanır
 *   - Integer overflow: size/permission dönüşümlerinde sınır kontrolleri
 *   - Partial read: metadata bloğunun tamamının okunduğu doğrulanır
 *   - Malformed archive: her format ihlali ayrı hata kodu ile raporlanır
 *   - Undefined behavior: imzalı/imzasız karşılaştırmalar typedef ile yönetilir
 */

#include "parser.h"
#include "utils.h"   /* safe_read() */

#include <stdio.h>   /* fprintf, stderr          */
#include <stdlib.h>  /* malloc, free, strtoul    */
#include <string.h>  /* memset, memcpy, strlen   */
#include <unistd.h>  /* lseek(2)                 */
#include <errno.h>   /* errno                    */
#include <ctype.h>   /* isdigit, isprint         */
#include <limits.h>  /* LONG_MAX, LLONG_MAX      */

/* ── Modül içi sabitler ───────────────────────────────────────────*/

/*
 * Tek bir metadata kaydı için güvenli maksimum uzunluk:
 *   '|' + 255(ad) + ',' + 4(perm: maks "0777") + ',' + 19(boyut: maks long long) + '|'
 *   = 1 + 255 + 1 + 4 + 1 + 19 + 1 = 282 → 300 ile yuvarla
 */
#define RECORD_MAX_LEN  300

/* ── Statik yardımcı fonksiyon bildirimleri ──────────────────────*/
static ParseResult read_header(int fd, size_t *meta_size_out);
static ParseResult read_meta_block(int fd, size_t meta_size,
                                   char **block_out);
static ParseResult parse_records(const char *block, size_t block_len,
                                 ParsedMetadata *out);
static ParseResult parse_single_record(const char *rec_start,
                                       size_t      rec_len,
                                       ParsedEntry *entry);
static int         is_valid_filename_char(char c);
static ParseResult validate_filename(const char *name, size_t len);

/* =================================================================
 * parse_metadata — Ana giriş noktası
 *
 * Akış:
 *   1. Argüman doğrulama
 *   2. fd başa sar (SEEK_SET 0)
 *   3. 10-byte header oku → metadata boyutunu çıkar
 *   4. Metadata bloğunu heap'e oku
 *   5. Kayıtları ayrıştır, out->entries[] doldur
 *   6. Arşiv veri offset'lerini hesapla
 *   7. Heap belleği serbest bırak ve dön
 *
 * Kalıcı heap tahsisi yoktur: block malloc/free bu fonksiyon içinde
 * tamamlanır, çağıran herhangi bir şeyi free() etmez.
 * =================================================================*/
ParseResult parse_metadata(int archive_fd, ParsedMetadata *out)
{
    /* ── Argüman doğrulama ────────────────────────────────────────*/
    if (archive_fd < 0) {
        fprintf(stderr,
                "parser: Gecersiz dosya tanimlayicisi (%d).\n",
                archive_fd);
        return PARSE_ERR_NULL_ARG;
    }
    if (out == NULL) {
        fprintf(stderr, "parser: Cikis yapisi NULL.\n");
        return PARSE_ERR_NULL_ARG;
    }

    /* ── out yapısını sıfırla ────────────────────────────────────
     * Kısmi başarı durumunda çağıran yanlışlıkla eski veriyi
     * okuyamaz; her alan belirli ve temiz bir başlangıç değeri alır.
     */
    memset(out, 0, sizeof(*out));

    /* ── fd başa sar (SEEK_SET 0) ─────────────────────────────────
     * Çağıran fd'yi herhangi bir konumda bırakmış olabilir.
     * Parsing her zaman arşivin başından yapılmalıdır.
     */
    if (lseek(archive_fd, 0, SEEK_SET) < 0) {
        fprintf(stderr,
                "parser: Dosya konumlandirma hatasi (lseek): %s\n",
                strerror(errno));
        return PARSE_ERR_IO;
    }

    /* ── Aşama 1: Header okuma → metadata boyutu ─────────────────*/
    size_t meta_size = 0;
    ParseResult ret  = read_header(archive_fd, &meta_size);
    if (ret != PARSE_OK) {
        return ret;
    }

    out->meta_size  = meta_size;
    out->data_start = (off_t)(PARSER_HEADER_SIZE + meta_size);

    /* ── Sıfır boyutlu metadata özel durumu ──────────────────────
     * meta_size == 0 → arşiv boş; kayıt yok, bu geçerlidir.
     */
    if (meta_size == 0) {
        out->count = 0;
        return PARSE_OK;
    }

    /* ── Aşama 2: Metadata bloğunu belleğe oku ───────────────────*/
    char *block = NULL;
    ret = read_meta_block(archive_fd, meta_size, &block);
    if (ret != PARSE_OK) {
        return ret; /* block NULL olduğu için free gerekmez */
    }

    /* ── Aşama 3: Kayıtları ayrıştır ────────────────────────────*/
    ret = parse_records(block, meta_size, out);

    /* block her durumda serbest bırakılır */
    free(block);

    if (ret != PARSE_OK) {
        return ret;
    }

    /* ── Aşama 4: Veri offset'lerini hesapla ─────────────────────
     *
     * Dosya içerikleri arşivde art arda tutulur; ayırıcı yoktur.
     * Her dosyanın başlangıç offseti şöyle hesaplanır:
     *
     *   entries[0].data_offset = data_start
     *   entries[i].data_offset = entries[i-1].data_offset
     *                            + entries[i-1].size
     *
     * Bu hesaplama extraction aşaması için hazırlık niteliğindedir;
     * parsing sonucu olarak kayıt altına alınır.
     */
    off_t cursor = out->data_start;
    for (int i = 0; i < out->count; i++) {
        out->entries[i].data_offset = cursor;

        /*
         * Taşma koruması: cursor + size, off_t'nin pozitif sınırını
         * aşmamalıdır. off_t signed 64-bit'te maks ~ 9.2 × 10^18.
         * MAX_TOTAL_SIZE (200 MB) katbekat altında kalır; kontrol
         * sembolik olarak burada da yapılır.
         */
        if (out->entries[i].size < 0) {
            /* Bu noktaya ulaşılmamalı; parse_single_record zaten engeller */
            fprintf(stderr,
                    "parser: Dahili hata — negatif boyut (kayit %d).\n", i);
            return PARSE_ERR_SIZE;
        }

        /* Overflow kontrolü: LLONG_MAX (off_t max) - cursor >= size */
        if (out->entries[i].size > 0 &&
            cursor > (off_t)(LLONG_MAX) - out->entries[i].size) {
            fprintf(stderr,
                    "parser: Offset hesaplamasi tasima riski (kayit %d).\n", i);
            return PARSE_ERR_SIZE;
        }

        cursor += out->entries[i].size;
    }

    return PARSE_OK;
}

/* =================================================================
 * read_header — 10-byte ASCII header'ı okur ve parse eder
 *
 * Beklenen format: 10 ASCII rakam, sıfır dolgulu, null yok.
 * Örnek: "0000000125" → meta_size = 125
 *
 * Güvenlik:
 *   - Tam 10 byte okunduğu doğrulanır (partial read tespiti).
 *   - Her karakter ASCII rakam olmalıdır; diğerleri format hatası.
 *   - strtoul kullanılır: overflow durumunda errno = ERANGE.
 *   - Sonuç PARSER_MAX_META_SIZE ile sınırlandırılır.
 * =================================================================*/
static ParseResult read_header(int fd, size_t *meta_size_out)
{
    char header_buf[PARSER_HEADER_SIZE + 1]; /* +1 null terminator */
    memset(header_buf, 0, sizeof(header_buf));

    /* Tam PARSER_HEADER_SIZE byte oku */
    ssize_t n = safe_read(fd, header_buf, (size_t)PARSER_HEADER_SIZE);

    if (n < 0) {
        fprintf(stderr,
                "parser: Header okuma hatasi: %s\n", strerror(errno));
        return PARSE_ERR_IO;
    }

    if (n == 0) {
        fprintf(stderr,
                "parser: Arsiv bos; header bulunamadi (EOF).\n");
        return PARSE_ERR_HEADER_FMT;
    }

    if (n < (ssize_t)PARSER_HEADER_SIZE) {
        fprintf(stderr,
                "parser: Header eksik — beklenen %d byte, okunan %zd byte.\n",
                PARSER_HEADER_SIZE, n);
        return PARSE_ERR_HEADER_FMT;
    }

    /* Null-terminate: strtoul için gerekli */
    header_buf[PARSER_HEADER_SIZE] = '\0';

    /* Her karakter ASCII rakam olmalı ──────────────────────────────
     *
     * Whitespace, negatif işaret, harf vb. SAU formatında geçersizdir.
     * Erken doğrulama strtoul'un beklenmedik girdilerle çalışmasını engeller.
     */
    for (int i = 0; i < PARSER_HEADER_SIZE; i++) {
        if (!isdigit((unsigned char)header_buf[i])) {
            fprintf(stderr,
                    "parser: Header %d. karakter gecersiz: 0x%02X "
                    "(ASCII rakam bekleniyor).\n",
                    i, (unsigned char)header_buf[i]);
            return PARSE_ERR_HEADER_FMT;
        }
    }

    /* strtoul ile sayısal dönüşüm ──────────────────────────────────
     *
     * Taban 10; endptr sonunda null karakterini göstermeli.
     * errno = ERANGE → değer unsigned long sınırını aştı.
     */
    errno = 0;
    char        *endptr   = NULL;
    unsigned long parsed  = strtoul(header_buf, &endptr, 10);

    if (errno == ERANGE) {
        fprintf(stderr,
                "parser: Header degeri unsigned long sinirini asiyor: "
                "\"%s\".\n", header_buf);
        return PARSE_ERR_META_SIZE;
    }

    /*
     * endptr, tüm rakamlar tüketildikten sonra null karakterini
     * göstermelidir. Göstermiyorsa dönüşüm tamamlanmamış demektir.
     */
    if (endptr == NULL || *endptr != '\0') {
        fprintf(stderr,
                "parser: Header sayisal donusum tamamlanamadi: \"%s\".\n",
                header_buf);
        return PARSE_ERR_HEADER_FMT;
    }

    /* PARSER_MAX_META_SIZE güvenlik sınırı ─────────────────────────
     *
     * Çok büyük bir boyut değeri bellek tükenmesine yol açar.
     * 1 MB üzerindeki değerler malformed archive işareti olarak reddedilir.
     */
    if (parsed > PARSER_MAX_META_SIZE) {
        fprintf(stderr,
                "parser: Metadata boyutu siniri asiyor: %lu (maks %lu).\n",
                parsed, (unsigned long)PARSER_MAX_META_SIZE);
        return PARSE_ERR_META_SIZE;
    }

    *meta_size_out = (size_t)parsed;
    return PARSE_OK;
}

/* =================================================================
 * read_meta_block — Metadata bloğunu heap'e kopyalar
 *
 * meta_size byte okunur ve null-terminate edilmiş bir tampon
 * malloc ile ayrılır. Çağıran *block_out'u free() ile serbest bırakmalıdır.
 *
 * Güvenlik:
 *   - malloc(0) edge case'i: sıfır boyutluysa çağrılmaz (parse_metadata engeller).
 *   - malloc başarısızsa PARSE_ERR_ALLOC; *block_out = NULL.
 *   - Tam meta_size byte okunduğu byte-byte doğrulanır.
 *   - Null terminator her zaman açıkça yazılır.
 * =================================================================*/
static ParseResult read_meta_block(int fd, size_t meta_size,
                                   char **block_out)
{
    /* meta_size == 0 bu fonksiyona ulaşmadan engellenir; savunma amaçlı */
    if (meta_size == 0) {
        *block_out = NULL;
        return PARSE_OK;
    }

    /*
     * meta_size + 1 byte ayır: son bayta null terminator eklenir.
     * Ayrıca strncmp/strchr gibi string fonksiyonlarının güvenli
     * çalışması için null terminator zorunludur.
     */
    char *block = (char *)malloc(meta_size + 1);
    if (block == NULL) {
        fprintf(stderr,
                "parser: Metadata tamponu icin bellek ayrilamadi "
                "(%zu byte).\n", meta_size + 1);
        *block_out = NULL;
        return PARSE_ERR_ALLOC;
    }

    /* Temiz başlangıç: malloc içeriği tanımsızdır */
    memset(block, 0, meta_size + 1);

    /* Metadata bloğunu oku */
    ssize_t n = safe_read(fd, block, meta_size);

    if (n < 0) {
        fprintf(stderr,
                "parser: Metadata blogu okuma hatasi: %s\n",
                strerror(errno));
        free(block);
        *block_out = NULL;
        return PARSE_ERR_IO;
    }

    /* Kısmi okuma tespiti ─────────────────────────────────────────
     *
     * Header'da belirtilen boyut ile gerçekte okunan byte sayısı
     * eşleşmiyorsa arşiv bütünlüğü bozuk demektir.
     * Bu, truncate edilmiş veya başka bir programla hasar görmüş
     * arşivi gösterir (malformed archive).
     */
    if ((size_t)n < meta_size) {
        fprintf(stderr,
                "parser: Metadata blogu eksik — "
                "beklenen %zu byte, okunan %zd byte. "
                "Arsiv bozuk olabilir.\n",
                meta_size, n);
        free(block);
        *block_out = NULL;
        return PARSE_ERR_META_READ;
    }

    /* Null-terminate: string işlemleri için güvenlik garantisi */
    block[meta_size] = '\0';

    *block_out = block;
    return PARSE_OK;
}

/* =================================================================
 * parse_records — Metadata bloğunu kayıt kayıt ayrıştırır
 *
 * Beklenen blok formatı: |kayit1||kayit2|...|kayitN|
 *
 * Algoritma:
 *   Blok başından sona kadar '|' karakterleri aranır.
 *   Her |...| çifti arasındaki içerik bir kayıt olarak değerlendirilir.
 *
 * strtok KULLANILMAZ:
 *   strtok global durum tutar, ardışık '||' karakterlerini yok sayar
 *   ve thread-unsafe'dir. Bunun yerine elle pointer aritmetiği uygulanır.
 *
 * Güvenlik:
 *   - Açık '|' bulunamadığında format hatası
 *   - Kapatan '|' bulunamadığında format hatası
 *   - Boş kayıt (||) hata olarak işlenir
 *   - PARSER_MAX_RECORDS aşılırsa hata
 * =================================================================*/
static ParseResult parse_records(const char *block, size_t block_len,
                                 ParsedMetadata *out)
{
    /*
     * block NULL değildir (read_meta_block bunu garanti eder).
     * Yine de savunma amaçlı kontrol eklenir.
     */
    if (block == NULL) {
        fprintf(stderr, "parser: Metadata blogu NULL (ic hata).\n");
        return PARSE_ERR_NULL_ARG;
    }

    out->count = 0;
    const char *p   = block;         /* Mevcut pozisyon işaretçisi */
    const char *end = block + block_len; /* Blok sonu (exclusive)  */

    while (p < end) {
        /* ── Açıcı '|' ara ──────────────────────────────────────
         *
         * Boşluk, satır sonu vb. beklenmedik karakterler hata olarak
         * değil, sessizce atlanmaz. Her byte anlam taşımalıdır.
         * Açıcı '|' bulunamazsa blok bitti veya format hatalı.
         */
        if (*p != '|') {
            /*
             * Blok sonu: p >= end kontrolü yukarıdaki while'da.
             * Buraya gelindiyse format beklentisi dışı bir karakter var.
             */
            fprintf(stderr,
                    "parser: Kayit basinda '|' bekleniyor, "
                    "0x%02X bulundu (blok offseti: %zu).\n",
                    (unsigned char)*p,
                    (size_t)(p - block));
            return PARSE_ERR_RECORD_FMT;
        }

        const char *rec_start = p + 1; /* '|' sonrası kayıt başlangıcı */

        /* ── Kapatan '|' ara ──────────────────────────────────────
         *
         * rec_start'tan itibaren end'e kadar '|' karakteri ara.
         * Manuel arama: block null-terminated olsa da
         * block_len güvenlik sınırı olarak kullanılır.
         */
        const char *rec_end = NULL;
        for (const char *q = rec_start; q < end; q++) {
            if (*q == '|') {
                rec_end = q;
                break;
            }
        }

        if (rec_end == NULL) {
            fprintf(stderr,
                    "parser: Kapatici '|' bulunamadi "
                    "(blok offseti: %zu). Arsiv bozuk.\n",
                    (size_t)(rec_start - block));
            return PARSE_ERR_RECORD_FMT;
        }

        /* ── Kayıt uzunluğu hesapla ──────────────────────────────*/
        size_t rec_len = (size_t)(rec_end - rec_start);

        /* Boş kayıt: || — geçersiz */
        if (rec_len == 0) {
            fprintf(stderr,
                    "parser: Bos kayit tespit edildi '||' "
                    "(blok offseti: %zu).\n",
                    (size_t)(rec_start - block));
            return PARSE_ERR_RECORD_FMT;
        }

        /* ── Maksimum kayıt sayısı kontrolü ──────────────────────*/
        if (out->count >= PARSER_MAX_RECORDS) {
            fprintf(stderr,
                    "parser: Maksimum kayit sayisi asildi (%d).\n",
                    PARSER_MAX_RECORDS);
            return PARSE_ERR_TOO_MANY;
        }

        /* ── Tek kaydı ayrıştır ──────────────────────────────────*/
        ParseResult ret = parse_single_record(rec_start, rec_len,
                                              &out->entries[out->count]);
        if (ret != PARSE_OK) {
            return ret;
        }

        out->count++;

        /* ── Bir sonraki kayda geç ───────────────────────────────
         * rec_end kapatan '|' işaretçisidir; bir ilerle.
         */
        p = rec_end + 1;
    }

    return PARSE_OK;
}

/* =================================================================
 * parse_single_record — |dosyaAdi,izinler,boyut| kaydını ayrıştırır
 *
 * Parametreler:
 *   rec_start : Açıcı '|' sonrasındaki ilk karakterin adresi
 *   rec_len   : Kayıt uzunluğu (kapatan '|' dahil değil)
 *   entry     : Sonucun yazılacağı ParsedEntry yapısı
 *
 * Beklenen format içeriği: dosyaAdi,izinler,boyut
 * Alan ayırıcısı: ','
 *
 * Parsing stratejisi:
 *   strtok yerine elle ',' pozisyonlarını bul.
 *   İki ',' bulunmalıdır; daha az veya fazlası format hatasıdır.
 *
 * Güvenlik:
 *   - rec_start NULL değilse rec_len > 0 garanti (parse_records engeller).
 *   - RECORD_MAX_LEN aşan kayıtlar reddedilir.
 *   - Dosya adı boş olamaz; yasaklı karakterler kontrol edilir.
 *   - İzin değeri strtoul ile parse edilir; ERANGE ve 0777 üstü reddedilir.
 *   - Boyut değeri strtoull ile parse edilir; negatif ve ULLONG_MAX reddedilir.
 * =================================================================*/
static ParseResult parse_single_record(const char *rec_start,
                                       size_t      rec_len,
                                       ParsedEntry *entry)
{
    /* ── Savunma kontrolleri ─────────────────────────────────────*/
    if (rec_start == NULL || entry == NULL) {
        fprintf(stderr, "parser: parse_single_record NULL arguman.\n");
        return PARSE_ERR_NULL_ARG;
    }

    /* Aşırı uzun kayıt: tampon taşması riski önceden engellenir */
    if (rec_len > RECORD_MAX_LEN) {
        fprintf(stderr,
                "parser: Kayit cok uzun: %zu byte (maks %d).\n",
                rec_len, RECORD_MAX_LEN);
        return PARSE_ERR_RECORD_FMT;
    }

    /*
     * Kayıt içeriğini yerel tampona kopyala (null-terminate için).
     * rec_start doğrudan kullanılabilirdi (block null-terminate),
     * ama lokal kopya strtoul/strtoull güvenliğini arttırır ve
     * değişiklik yapılmadan orijinal blok korunur.
     */
    char buf[RECORD_MAX_LEN + 1];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, rec_start, rec_len); /* rec_len <= RECORD_MAX_LEN garantili */
    buf[rec_len] = '\0';

    /* ── İki ',' pozisyonunu bul ─────────────────────────────────
     *
     * Format: dosyaAdi,izinler,boyut
     * Birinci ',' : dosya adı / izin sınırı
     * İkinci ','  : izin / boyut sınırı
     *
     * Döngü tabanlı arama: strchr kullanılabilirdi, ancak
     * elle arama nekaç ',' bulunduğunu tam olarak saymamızı sağlar
     * ve fazla alan kontrolü yapılabilir.
     */
    int   comma_pos[2]; /* İki virgülün buf içindeki indeksleri */
    int   comma_count = 0;

    for (int i = 0; i < (int)rec_len && comma_count < 3; i++) {
        if (buf[i] == ',') {
            if (comma_count < 2) {
                comma_pos[comma_count] = i;
            }
            comma_count++;
        }
    }

    /* Tam iki ',' olmalı */
    if (comma_count < 2) {
        fprintf(stderr,
                "parser: Kayit eksik alan — beklenen 2 virgul, "
                "bulunan %d. Kayit: \"%s\"\n",
                comma_count, buf);
        return PARSE_ERR_RECORD_FMT;
    }

    if (comma_count > 2) {
        fprintf(stderr,
                "parser: Kayit fazla alan iceriyor — "
                "beklenen 2 virgul, bulunan %d. Kayit: \"%s\"\n",
                comma_count, buf);
        return PARSE_ERR_RECORD_FMT;
    }

    /* ── Alan sınırlarını hesapla ─────────────────────────────────
     *
     * Alan 1 (dosya adı) : buf[0 .. comma_pos[0]-1]
     * Alan 2 (izin)      : buf[comma_pos[0]+1 .. comma_pos[1]-1]
     * Alan 3 (boyut)     : buf[comma_pos[1]+1 .. rec_len-1]
     */
    int fname_start = 0;
    int fname_len   = comma_pos[0];          /* kaç karakter */
    int perm_start  = comma_pos[0] + 1;
    int perm_len    = comma_pos[1] - perm_start;
    int size_start  = comma_pos[1] + 1;
    int size_len    = (int)rec_len - size_start;

    /* ── Alan 1: Dosya adı doğrulama ve kopyalama ────────────────*/
    if (fname_len <= 0) {
        fprintf(stderr, "parser: Bos dosya adi.\n");
        return PARSE_ERR_FILENAME;
    }

    if (fname_len > PARSER_MAX_FILENAME) {
        fprintf(stderr,
                "parser: Dosya adi cok uzun: %d karakter (maks %d).\n",
                fname_len, PARSER_MAX_FILENAME);
        return PARSE_ERR_FILENAME;
    }

    /* Dosya adı karakter geçerlilik kontrolü */
    ParseResult vret = validate_filename(buf + fname_start, (size_t)fname_len);
    if (vret != PARSE_OK) {
        return vret;
    }

    /* Güvenli kopyalama: tam fname_len karakter + null terminator */
    memset(entry->filename, 0, sizeof(entry->filename));
    memcpy(entry->filename, buf + fname_start, (size_t)fname_len);
    entry->filename[fname_len] = '\0';

    /* ── Alan 2: İzin değeri doğrulama ──────────────────────────
     *
     * Format: octal sayı, örn "644", "755", "777".
     * strtoul taban-8 ile kullanılır.
     * Geçerli aralık: 0 ≤ permission ≤ 0777 (octal).
     */
    if (perm_len <= 0) {
        fprintf(stderr,
                "parser: Bos izin alani. Kayit: \"%s\"\n", buf);
        return PARSE_ERR_PERM;
    }

    if (perm_len > 4) {
        /* Octal 0777 = "777", 4 karakterden uzun olamaz */
        fprintf(stderr,
                "parser: Izin alani cok uzun: %d karakter. Kayit: \"%s\"\n",
                perm_len, buf);
        return PARSE_ERR_PERM;
    }

    /* İzin alanını null-terminate geçici tampona al */
    char perm_str[8];
    memset(perm_str, 0, sizeof(perm_str));
    memcpy(perm_str, buf + perm_start, (size_t)perm_len);
    perm_str[perm_len] = '\0';

    /* Yalnızca octal rakam (0-7) içermeli */
    for (int i = 0; i < perm_len; i++) {
        if (perm_str[i] < '0' || perm_str[i] > '7') {
            fprintf(stderr,
                    "parser: Izin alani gecersiz karakter: '%c' "
                    "(0-7 arasi bekleniyor). Kayit: \"%s\"\n",
                    perm_str[i], buf);
            return PARSE_ERR_PERM;
        }
    }

    errno = 0;
    char         *perm_end = NULL;
    unsigned long perm_val = strtoul(perm_str, &perm_end, 8);

    if (errno == ERANGE) {
        fprintf(stderr,
                "parser: Izin degeri tasmasi: \"%s\".\n", perm_str);
        return PARSE_ERR_PERM;
    }

    if (perm_end == NULL || *perm_end != '\0') {
        fprintf(stderr,
                "parser: Izin degeri donusturulemedi: \"%s\".\n", perm_str);
        return PARSE_ERR_PERM;
    }

    if (perm_val > PARSER_MAX_PERM) {
        fprintf(stderr,
                "parser: Izin degeri siniri asiyor: 0%lo (maks 0%o). "
                "Kayit: \"%s\"\n",
                perm_val, PARSER_MAX_PERM, buf);
        return PARSE_ERR_PERM;
    }

    entry->permission = (mode_t)perm_val;

    /* ── Alan 3: Dosya boyutu doğrulama ─────────────────────────
     *
     * Format: ondalık sayı, örn "120", "0", "1048576".
     * strtoull ile parse edilir (negatif değeri otomatik engeller).
     * Negatif işaret veya boşlukla başlaması kabul edilmez.
     */
    if (size_len <= 0) {
        fprintf(stderr,
                "parser: Bos boyut alani. Kayit: \"%s\"\n", buf);
        return PARSE_ERR_SIZE;
    }

    /* Boyut alanını null-terminate geçici tampona al */
    char size_str[24]; /* 2^63 = 9223372036854775808 = 19 rakam, +null */
    memset(size_str, 0, sizeof(size_str));

    if (size_len >= (int)sizeof(size_str)) {
        fprintf(stderr,
                "parser: Boyut alani cok uzun: %d karakter. Kayit: \"%s\"\n",
                size_len, buf);
        return PARSE_ERR_SIZE;
    }

    memcpy(size_str, buf + size_start, (size_t)size_len);
    size_str[size_len] = '\0';

    /* Yalnızca ondalık rakam (0-9) içermeli; işaret veya boşluk yok */
    for (int i = 0; i < size_len; i++) {
        if (!isdigit((unsigned char)size_str[i])) {
            fprintf(stderr,
                    "parser: Boyut alani gecersiz karakter: '%c' "
                    "(0-9 arasi bekleniyor). Kayit: \"%s\"\n",
                    size_str[i], buf);
            return PARSE_ERR_SIZE;
        }
    }

    errno = 0;
    char               *size_end = NULL;
    unsigned long long  size_val = strtoull(size_str, &size_end, 10);

    if (errno == ERANGE) {
        fprintf(stderr,
                "parser: Boyut degeri tasmasi: \"%s\".\n", size_str);
        return PARSE_ERR_SIZE;
    }

    if (size_end == NULL || *size_end != '\0') {
        fprintf(stderr,
                "parser: Boyut degeri donusturulemedi: \"%s\".\n", size_str);
        return PARSE_ERR_SIZE;
    }

    /*
     * off_t genellikle signed 64-bit'tir. LLONG_MAX'ı (~ 9.2 × 10^18 byte)
     * aşan bir değer off_t'ye sığmaz ve cast sonrası negatif olur.
     */
    if (size_val > (unsigned long long)LLONG_MAX) {
        fprintf(stderr,
                "parser: Boyut degeri off_t sinirini asiyor: \"%s\".\n",
                size_str);
        return PARSE_ERR_SIZE;
    }

    entry->size = (off_t)size_val;
    /* data_offset, parse_metadata tarafından doldurulacak */
    entry->data_offset = 0;

    return PARSE_OK;
}

/* =================================================================
 * is_valid_filename_char — Dosya adında kullanılabilecek karakteri denetler
 *
 * SAU metadata formatında '|' ve ',' kayıt/alan ayırıcısıdır.
 * Bu karakterlerin dosya adında bulunması parsing'i bozar.
 *
 * Ayrıca:
 *   '/'  → yol bileşeni; basename alınmış olmalı ama çift güvence
 *   '\0' → null terminator; string sınırını bozar
 *   '\n' → satır sonu; log/parse karışıklığı
 *   '\r' → satır başı
 *
 * Kabul edilen karakterler: isprint() && yukarıdaki istisnalar dışı
 * =================================================================*/
static int is_valid_filename_char(char c)
{
    if (c == '\0') return 0;
    if (c == '|')  return 0;
    if (c == ',')  return 0;
    if (c == '/')  return 0;
    if (c == '\n') return 0;
    if (c == '\r') return 0;
    /* Yazdırılamayan / kontrol karakterleri reddedilir */
    if (!isprint((unsigned char)c)) return 0;
    return 1;
}

/* =================================================================
 * validate_filename — Dosya adının tamamını doğrular
 *
 * Parametreler:
 *   name : Dosya adı başlangıcı (null-terminated olmak zorunda değil)
 *   len  : Karakter sayısı
 *
 * Güvenlik:
 *   - len == 0: boş dosya adı reddedilir
 *   - len > PARSER_MAX_FILENAME: zaten parse_single_record'da engellendi
 *   - Her karakter is_valid_filename_char ile kontrol edilir
 * =================================================================*/
static ParseResult validate_filename(const char *name, size_t len)
{
    if (name == NULL || len == 0) {
        fprintf(stderr, "parser: Bos dosya adi.\n");
        return PARSE_ERR_FILENAME;
    }

    for (size_t i = 0; i < len; i++) {
        if (!is_valid_filename_char(name[i])) {
            fprintf(stderr,
                    "parser: Dosya adinda gecersiz karakter: "
                    "0x%02X ('%c') pozisyon %zu.\n",
                    (unsigned char)name[i],
                    isprint((unsigned char)name[i]) ? name[i] : '?',
                    i);
            return PARSE_ERR_FILENAME;
        }
    }

    return PARSE_OK;
}

/* =================================================================
 * parse_strerror — ParseResult kodunu Türkçe mesaja çevirir
 *
 * Döndürülen string statik bellektedir; free() ile serbest bırakılmamalıdır.
 * =================================================================*/
const char *parse_strerror(ParseResult code)
{
    switch (code) {
    case PARSE_OK:             return "Basarili";
    case PARSE_ERR_NULL_ARG:   return "NULL pointer arguman";
    case PARSE_ERR_IO:         return "I/O hatasi (okuma/konumlandirma)";
    case PARSE_ERR_HEADER_FMT: return "Gecersiz header formati";
    case PARSE_ERR_META_SIZE:  return "Metadata boyutu sinir disi";
    case PARSE_ERR_META_READ:  return "Metadata blogu eksik okundu";
    case PARSE_ERR_RECORD_FMT: return "Bozuk kayit formati";
    case PARSE_ERR_FILENAME:   return "Gecersiz dosya adi";
    case PARSE_ERR_PERM:       return "Gecersiz izin degeri";
    case PARSE_ERR_SIZE:       return "Gecersiz boyut degeri";
    case PARSE_ERR_TOO_MANY:   return "Maksimum kayit sayisi asildi";
    case PARSE_ERR_ALLOC:      return "Bellek ayirma basarisiz";
    default:                   return "(bilinmeyen hata kodu)";
    }
}

/* =================================================================
 * parser_dump — ParsedMetadata içeriğini stderr'e yazar (debug)
 *
 * Sadece geliştirme/hata ayıklama amaçlıdır.
 * =================================================================*/
void parser_dump(const ParsedMetadata *out)
{
    if (out == NULL) {
        fprintf(stderr, "[parser_dump] out == NULL\n");
        return;
    }

    fprintf(stderr, "=== ParsedMetadata ===\n");
    fprintf(stderr, "  meta_size  : %zu\n",  out->meta_size);
    fprintf(stderr, "  data_start : %lld\n", (long long)out->data_start);
    fprintf(stderr, "  count      : %d\n",   out->count);

    for (int i = 0; i < out->count; i++) {
        const ParsedEntry *e = &out->entries[i];
        fprintf(stderr,
                "  [%d] filename=\"%s\" perm=0%o size=%lld "
                "data_offset=%lld\n",
                i,
                e->filename,
                (unsigned int)e->permission,
                (long long)e->size,
                (long long)e->data_offset);
    }

    fprintf(stderr, "======================\n");
}
