/*
 * parser.h — SAU arşiv formatı metadata ayrıştırıcısının arayüzü
 *
 * SAU Arşiv Formatı:
 *   [10-byte ASCII header] [metadata bloğu] [dosya içerikleri...]
 *
 *   Header  : Metadata bloğunun byte cinsinden boyutu.
 *             10 karakter, ASCII rakamlarla, sıfır dolgulu.
 *             Örnek: "0000000125"
 *
 *   Metadata kayıt formatı:
 *             |dosyaAdi,izinler,boyut|
 *             Örnek: |test.txt,644,120|
 *
 *   Dosya içerikleri:
 *             Metadata bloğunun hemen ardından başlar.
 *             Dosyalar arasında herhangi bir ayırıcı yoktur;
 *             her dosyanın boyutu metadata'dan okunur.
 *
 * Bu başlık yalnızca metadata parsing API'sini dışa aktarır.
 * Extraction, dosya yazma ve permission restore bu modüle dahil değildir.
 */

#ifndef PARSER_H
#define PARSER_H

#include <stddef.h>    /* size_t      */
#include <sys/types.h> /* off_t       */
#include <sys/stat.h>  /* mode_t      */

/* ── Sabitler ─────────────────────────────────────────────────────*/

/*
 * SAU header'ın sabit byte uzunluğu.
 * İlk 10 byte her zaman ASCII rakamlardan oluşan metadata boyutudur.
 * archive.h'daki HEADER_SIZE ile aynı değer; ikisi arasında çakışma
 * olmaması için burada bağımsız tanımlanmıştır.
 */
#define PARSER_HEADER_SIZE   10

/*
 * Bir metadata kaydının içerebileceği maksimum dosya adı uzunluğu.
 * archive.h'daki MAX_FILENAME (255) ile birebir eşleşir.
 */
#define PARSER_MAX_FILENAME  255

/*
 * Bir arşivde desteklenen maksimum kayıt sayısı.
 * archive.h'daki MAX_FILES (32) ile birebir eşleşir.
 */
#define PARSER_MAX_RECORDS   32

/*
 * Metadata bloğunun desteklenen maksimum byte boyutu.
 * 10 haneli header en fazla 9 999 999 999 değerini ifade edebilir;
 * ancak pratikte 32 kayıt × ~300 byte ≈ 9 600 byte yeterlidir.
 * Güvenlik sınırı olarak 1 MB seçilmiştir.
 */
#define PARSER_MAX_META_SIZE (1024UL * 1024UL)

/*
 * İzin değerinin geçerli üst sınırı (octal 777 = decimal 511).
 * S_IRWXU | S_IRWXG | S_IRWXO karşılığıdır.
 */
#define PARSER_MAX_PERM      0777u

/* ── Hata Kodları ─────────────────────────────────────────────────
 *
 * Tüm parser fonksiyonları bu değerlerden birini döndürür.
 * Negatif değerler hata; 0 başarıdır.
 */
typedef enum {
    PARSE_OK               =  0,  /* Ayrıştırma başarılı                   */
    PARSE_ERR_NULL_ARG     = -1,  /* NULL pointer argüman                  */
    PARSE_ERR_IO           = -2,  /* read(2) / lseek(2) başarısız          */
    PARSE_ERR_HEADER_FMT   = -3,  /* Header 10 ASCII rakam içermiyor       */
    PARSE_ERR_META_SIZE    = -4,  /* Metadata boyutu sınır dışı            */
    PARSE_ERR_META_READ    = -5,  /* Metadata bloğu tam okunamadı          */
    PARSE_ERR_RECORD_FMT   = -6,  /* Kayıt formatı bozuk (| , eksik vb.)  */
    PARSE_ERR_FILENAME     = -7,  /* Geçersiz veya boş dosya adı           */
    PARSE_ERR_PERM         = -8,  /* Geçersiz izin değeri                  */
    PARSE_ERR_SIZE         = -9,  /* Geçersiz boyut değeri                 */
    PARSE_ERR_TOO_MANY     = -10, /* PARSER_MAX_RECORDS sınırı aşıldı      */
    PARSE_ERR_ALLOC        = -11  /* malloc başarısız                      */
} ParseResult;

/* ── ParsedEntry — Tek kayıt ──────────────────────────────────────
 *
 * Metadata bloğundan ayrıştırılan bir dosya kaydını temsil eder.
 *
 * filename  : Dosya adı (null-terminated, en fazla PARSER_MAX_FILENAME karakter).
 * permission: Octal izin bitleri (örn: 0644, 0755).  mode_t tipinde.
 * size      : Dosya içeriğinin byte cinsinden boyutu.  off_t tipinde.
 * data_offset: Arşiv dosyasında dosya içeriğinin başladığı offset.
 *              Bu alan parse_metadata() tarafından hesaplanır.
 *              İlk dosyanın offset'i = PARSER_HEADER_SIZE + meta_size.
 *              Her sonraki dosya bir öncekinin bittiği yerden başlar.
 *              Extraction aşaması bu değeri doğrudan kullanacaktır.
 */
typedef struct {
    char   filename[PARSER_MAX_FILENAME + 1]; /* +1 null terminator için */
    mode_t permission;
    off_t  size;
    off_t  data_offset; /* Arşiv içindeki veri başlangıç pozisyonu */
} ParsedEntry;

/* ── ParsedMetadata — Tüm parsing sonucu ─────────────────────────
 *
 * parse_metadata() çağrısının ürettiği tam sonuç yapısıdır.
 *
 * entries    : Ayrıştırılmış kayıtlar dizisi (statik boyutlu, heap yok).
 * count      : Geçerli kayıt sayısı (0 ≤ count ≤ PARSER_MAX_RECORDS).
 * meta_size  : Header'dan okunan metadata bloğu boyutu (byte).
 * data_start : Arşivde dosya içeriklerinin başladığı offset.
 *              = PARSER_HEADER_SIZE + meta_size
 */
typedef struct {
    ParsedEntry entries[PARSER_MAX_RECORDS];
    int         count;
    size_t      meta_size;  /* Header'dan okunan metadata boyutu */
    off_t       data_start; /* Dosya verilerinin başladığı arşiv offseti */
} ParsedMetadata;

/* ── API Fonksiyonları ────────────────────────────────────────────
 *
 * parse_metadata:
 *   Açık bir arşiv dosya tanımlayıcısı üzerinden SAU metadata bloğunu
 *   ayrıştırır ve 'out' yapısını doldurur.
 *
 *   Parametreler:
 *     archive_fd : Okunabilir, seekable arşiv dosya tanımlayıcısı.
 *                  Fonksiyon fd'nin mevcut pozisyonunu sıfırlar (SEEK_SET 0).
 *                  Fonksiyon döndüğünde fd'nin konumu tanımsızdır;
 *                  çağıran ihtiyaç duyduğunda lseek ile konumlandırmalıdır.
 *     out        : Sonuçların yazılacağı ParsedMetadata yapısı.
 *                  Çağıran tarafından sağlanmalı, NULL olmamalıdır.
 *
 *   Dönüş:
 *     PARSE_OK ve türevleri (yukarıdaki enum).
 *
 *   Güvenceler:
 *     - Başarılı dönüşte out->count, out->meta_size, out->data_start
 *       ve out->entries[] tamamen doldurulmuştur.
 *     - Hata durumunda out içeriği kısmi/tanımsız olabilir;
 *       çağıran hata kodunu kontrol etmeden out'u kullanmamalıdır.
 *     - Fonksiyon hiçbir koşulda exit() veya abort() çağırmaz.
 *     - Bellek tahsisi yapılmaz; out tamamen stack/caller tarafından yönetilir.
 *
 * parse_strerror:
 *   ParseResult hata kodunu insan okunabilir Türkçe mesaja çevirir.
 *   Dönüş değeri statik string'dir; free() ile serbest bırakılmamalıdır.
 *   Bilinmeyen kod için "(bilinmeyen hata kodu)" döndürür.
 *
 * parser_dump:
 *   ParsedMetadata içeriğini stderr'e yazdırır.
 *   Yalnızca hata ayıklama amaçlıdır; üretim kodunda çağrılmamalıdır.
 *   out NULL ise hiçbir şey yazmaz.
 */
ParseResult parse_metadata(int archive_fd, ParsedMetadata *out);

const char *parse_strerror(ParseResult code);

void        parser_dump(const ParsedMetadata *out);

#endif /* PARSER_H */
